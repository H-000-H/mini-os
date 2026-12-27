/**
 * @file schedule.c
 * @author H-000-H
 * @brief Scheduler, CBS/GRUB deadline accounting, thread time wheel, and sync-wait implementation
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <schedule.h>

#include "critical_internal.h"
#include "minierr.h"
#include <ipi.h>
#include <list.h>
#if MINI_OS_WORKQUEUE
#include <workqueue.h>
#endif
#include <mini_config.h>
#if MINI_OS_MPU
#include <mpu.h>
#endif
#include <port.h>
#include <redef.h>
#include <semaphore.h>
#include <thread.h>
#include <timer.h>

mini_os_cpu_sched_t g_cpu_sched[MINI_OS_CPU_NUM];

static mini_os_atomic_uint8_t  s_smp_primary_ready = 0u;
static mini_os_atomic_uint32_t s_smp_online_mask = 0u;

mini_os_uint32_t mini_os_smp_online_mask(void) { return MINI_OS_ATOMIC_LOAD(&s_smp_online_mask, MINI_OS_ACQUIRE); }

mini_os_bool_t mini_os_smp_is_core_online(mini_os_uint32_t core_id)
{
    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_FALSE;
    return ((mini_os_smp_online_mask() & (1u << core_id)) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

void mini_os_smp_panic_halt(void)
{
#if MINI_OS_SMP
    mini_os_uint32_t self = mini_os_port_core_id();
    mini_os_uint32_t mask = mini_os_smp_online_mask();
    mini_os_uint32_t c;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        if (c != self && (mask & (1u << c)) != 0u)
            (void)mini_os_ipi_send(c, MINI_OS_IPI_OP_HALT);
    }
#endif
    mini_os_irq_disable();
    for (;;)
        mini_os_wfi();
}

static mini_os_smp_lock_t s_tick_lock = MINI_OS_SMP_LOCK_INIT;

#if MINI_OS_SMP
MINI_OS_ASSERT((MINI_OS_WAIT_LOCK_BUCKETS >= 1u) && ((MINI_OS_WAIT_LOCK_BUCKETS & (MINI_OS_WAIT_LOCK_BUCKETS - 1u)) == 0u), "MINI_OS_WAIT_LOCK_BUCKETS must be a power of 2");

static mini_os_smp_lock_t s_kernel_lock = MINI_OS_SMP_LOCK_INIT;
static mini_os_smp_lock_t s_thread_lock = MINI_OS_SMP_LOCK_INIT;
static mini_os_smp_lock_t s_mutex_pi_lock = MINI_OS_SMP_LOCK_INIT;
static mini_os_smp_lock_t s_wait_locks[MINI_OS_WAIT_LOCK_BUCKETS];
static mini_os_smp_lock_t s_sched_locks[MINI_OS_CPU_NUM];
static mini_os_smp_lock_t s_timer_lock = MINI_OS_SMP_LOCK_INIT;
static mini_os_smp_lock_t s_mpu_lock = MINI_OS_SMP_LOCK_INIT;
static mini_os_smp_lock_t s_registry_lock = MINI_OS_SMP_LOCK_INIT;
static mini_os_smp_lock_t s_hook_lock = MINI_OS_SMP_LOCK_INIT;

static void mini_os_lock_acquire_masked(mini_os_smp_lock_t* lock)
{
    mini_os_uint32_t owner_tag = mini_os_port_core_id() + 1u;

    if (MINI_OS_ATOMIC_LOAD(&lock->owner_plus_one, MINI_OS_RELAXED) == owner_tag)
    {
        lock->nest++;
        return;
    }
    while (MINI_OS_ATOMIC_TEST_AND_SET(&lock->locked, MINI_OS_ACQUIRE))
    {
        while (MINI_OS_ATOMIC_LOAD(&lock->locked, MINI_OS_RELAXED) != 0)
            mini_os_pause();
    }
    MINI_OS_ATOMIC_STORE(&lock->owner_plus_one, owner_tag, MINI_OS_RELAXED);
    lock->nest = 1u;
}

static void mini_os_lock_release_masked(mini_os_smp_lock_t* lock)
{
    if (lock->nest > 0u)
    {
        lock->nest--;
        if (lock->nest == 0u)
        {
            MINI_OS_ATOMIC_STORE(&lock->owner_plus_one, 0u, MINI_OS_RELAXED);
            MINI_OS_ATOMIC_STORE(&lock->locked, 0, MINI_OS_RELEASE);
        }
    }
}

void mini_os_lock_init(mini_os_smp_lock_t* lock)
{
    if (lock == MINI_OS_NULL)
        return;
    MINI_OS_ATOMIC_STORE(&lock->locked, 0, MINI_OS_RELAXED);
    MINI_OS_ATOMIC_STORE(&lock->owner_plus_one, 0u, MINI_OS_RELAXED);
    lock->nest = 0u;
    lock->saved_irq = 0;
}

mini_os_irq_t mini_os_lock_enter(mini_os_smp_lock_t* lock)
{
    mini_os_irq_t irq = mini_os_irq_save();

    mini_os_lock_acquire_masked(lock);
    return irq;
}

void mini_os_lock_exit(mini_os_smp_lock_t* lock, mini_os_irq_t irq_level)
{
    mini_os_lock_release_masked(lock);
    mini_os_irq_restore(irq_level);
}

mini_os_err_t mini_os_spinlock_init(mini_os_spinlock_t* spinlock)
{
    if (spinlock == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    mini_os_lock_init(spinlock);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_spinlock_lock(mini_os_spinlock_t* spinlock)
{
    mini_os_irq_t irq;

    if (spinlock == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_irq_save();
    mini_os_lock_acquire_masked(spinlock);
    if (spinlock->nest == 1u)
        spinlock->saved_irq = irq;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_spinlock_unlock(mini_os_spinlock_t* spinlock)
{
    mini_os_uint32_t owner_tag;

    if (spinlock == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    owner_tag = mini_os_port_core_id() + 1u;
    if (MINI_OS_ATOMIC_LOAD(&spinlock->owner_plus_one, MINI_OS_RELAXED) != owner_tag || spinlock->nest == 0u)
        return MINI_OS_ERR_INVAL;
    if (spinlock->nest > 1u)
    {
        spinlock->nest--;
        return MINI_OS_OK;
    }
    {
        mini_os_irq_t irq = spinlock->saved_irq;

        spinlock->saved_irq = 0;
        mini_os_lock_release_masked(spinlock);
        mini_os_irq_restore(irq);
    }
    return MINI_OS_OK;
}

mini_os_err_t mini_os_spinlock_is_locked(mini_os_spinlock_t* spinlock, mini_os_bool_t* locked)
{
    if (spinlock == MINI_OS_NULL || locked == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *locked = (MINI_OS_ATOMIC_LOAD(&spinlock->locked, MINI_OS_RELAXED) != 0) ? MINI_OS_TRUE : MINI_OS_FALSE;
    return MINI_OS_OK;
}

mini_os_irq_t mini_os_critical_enter(void) { return mini_os_lock_enter(&s_kernel_lock); }

void mini_os_critical_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_kernel_lock, irq_level); }

void mini_os_critical_enter_raw(void)
{
    mini_os_irq_disable();
    mini_os_lock_acquire_masked(&s_kernel_lock);
}

void mini_os_critical_exit_raw(void)
{
    mini_os_lock_release_masked(&s_kernel_lock);
    mini_os_irq_enable();
}

mini_os_irq_t mini_os_thread_lock_enter(void) { return mini_os_lock_enter(&s_thread_lock); }

void mini_os_thread_lock_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_thread_lock, irq_level); }

mini_os_irq_t mini_os_mutex_lock_enter(void) { return mini_os_lock_enter(&s_mutex_pi_lock); }

void mini_os_mutex_lock_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_mutex_pi_lock, irq_level); }

mini_os_smp_lock_t* mini_os_mutex_lock_handle(void) { return &s_mutex_pi_lock; }

mini_os_smp_lock_t* mini_os_wait_lock_of(const void* obj)
{
    mini_os_size_t h = (mini_os_size_t)obj;
    mini_os_size_t idx = ((h >> 4) ^ (h >> 10)) & ((mini_os_size_t)MINI_OS_WAIT_LOCK_BUCKETS - 1u);

    return &s_wait_locks[idx];
}

mini_os_irq_t mini_os_wait_lock_enter(const void* obj) { return mini_os_lock_enter(mini_os_wait_lock_of(obj)); }

void mini_os_wait_lock_exit(const void* obj, mini_os_irq_t irq_level) { mini_os_lock_exit(mini_os_wait_lock_of(obj), irq_level); }

mini_os_irq_t mini_os_sched_lock_enter_core(mini_os_uint32_t core_id)
{
    mini_os_uint32_t c = (core_id < (mini_os_uint32_t)MINI_OS_CPU_NUM) ? core_id : 0u;

    return mini_os_lock_enter(&s_sched_locks[c]);
}

void mini_os_sched_lock_exit_core(mini_os_uint32_t core_id, mini_os_irq_t irq_level)
{
    mini_os_uint32_t c = (core_id < (mini_os_uint32_t)MINI_OS_CPU_NUM) ? core_id : 0u;

    mini_os_lock_exit(&s_sched_locks[c], irq_level);
}

mini_os_irq_t mini_os_sched_lock_enter_all(void)
{
    mini_os_irq_t    irq = mini_os_irq_save();
    mini_os_uint32_t c;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
        mini_os_lock_acquire_masked(&s_sched_locks[c]);
    return irq;
}

void mini_os_sched_lock_exit_all(mini_os_irq_t irq_level)
{
    mini_os_uint32_t c;

    for (c = (mini_os_uint32_t)MINI_OS_CPU_NUM; c > 0u; c--)
        mini_os_lock_release_masked(&s_sched_locks[c - 1u]);
    mini_os_irq_restore(irq_level);
}

mini_os_irq_t mini_os_timer_lock_enter(void) { return mini_os_lock_enter(&s_timer_lock); }

void mini_os_timer_lock_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_timer_lock, irq_level); }

mini_os_irq_t mini_os_mpu_lock_enter(void) { return mini_os_lock_enter(&s_mpu_lock); }

void mini_os_mpu_lock_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_mpu_lock, irq_level); }

mini_os_irq_t mini_os_registry_lock_enter(void) { return mini_os_lock_enter(&s_registry_lock); }

void mini_os_registry_lock_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_registry_lock, irq_level); }

mini_os_irq_t mini_os_hook_lock_enter(void) { return mini_os_lock_enter(&s_hook_lock); }

void mini_os_hook_lock_exit(mini_os_irq_t irq_level) { mini_os_lock_exit(&s_hook_lock, irq_level); }
#endif /* MINI_OS_SMP */

mini_os_uint32_t g_global_tick = 0;
#if MINI_OS_LONG_TIME
mini_os_uint32_t g_global_tick_overflow = 0;
#endif

MINI_OS_ASSERT(MINI_OS_PRIORITY >= 2 && MINI_OS_PRIORITY <= 32, "MINI_OS_PRIORITY must be in [2, 32] (single 32-bit ready bitmap)");
#if MINI_OS_TICK_WHEEL_OPT
MINI_OS_ASSERT(MINI_OS_TICK_WHEEL == 31u, "MINI_OS_TICK_WHEEL_OPT requires 31-slot Mersenne prime wheel");
#else
MINI_OS_ASSERT((MINI_OS_TICK_WHEEL & MINI_OS_TICK_WHEEL_MASK) == 0, "MINI_OS_TICK_WHEEL must be a power of 2");
#endif

#if MINI_OS_THREAD_DEADLINE
/* True for real DL tasks and mutex holders promoted via dl_deadline_inherit != 0 (so DL waiters
 * are not preempted by later-deadline DL tasks; promoted holders have dl_period == 0 and bypass CBS).
 * Caller holds IRQ lock. */
MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_dl_scheduled(const mini_os_thread_t* thread) { return (mini_os_bool_t)(thread->sched_policy == MINI_OS_SCHED_DEADLINE || thread->dl_deadline_inherit != 0); }
#endif /* MINI_OS_THREAD_DEADLINE */

#if MINI_OS_THREAD_DEADLINE
#define MINI_OS_DL_BW_SCALE (1u << 20)
#define MINI_OS_DL_BW_MAX ((mini_os_uint64_t)(95u) * MINI_OS_DL_BW_SCALE / 100u)

/* Task bandwidth (runtime / period) in 1/2^20 CPU units (ceiling prevents 0-bw admission bypass). */
static mini_os_uint64_t mini_os_dl_bw_of(mini_os_tick_t runtime, mini_os_tick_t period)
{
    if (runtime <= 0 || period <= 0)
        return 0u;
    return (((mini_os_uint64_t)runtime * (mini_os_uint64_t)MINI_OS_DL_BW_SCALE) + (mini_os_uint64_t)period - 1u) / (mini_os_uint64_t)period;
}

mini_os_err_t mini_os_dl_bandwidth_reserve_core(mini_os_uint32_t core_id, mini_os_tick_t runtime, mini_os_tick_t period)
{
    mini_os_cpu_sched_t* cpu;
    mini_os_uint64_t     add;
    mini_os_irq_t        irq;

    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_sched_lock_enter_core(core_id);
    cpu = &g_cpu_sched[core_id];
    add = mini_os_dl_bw_of(runtime, period);
    if (cpu->dl_this_bw + add > (mini_os_uint64_t)MINI_OS_DL_BW_MAX)
    {
        mini_os_sched_lock_exit_core(core_id, irq);
        return MINI_OS_ERR_BUSY;
    }
    cpu->dl_this_bw += add;
    mini_os_sched_lock_exit_core(core_id, irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_dl_bandwidth_reserve(mini_os_tick_t runtime, mini_os_tick_t period)
{
    return mini_os_dl_bandwidth_reserve_core(mini_os_cpu_id(), runtime, period);
}

void mini_os_dl_bandwidth_release_core(mini_os_uint32_t core_id, mini_os_tick_t runtime, mini_os_tick_t period)
{
    mini_os_cpu_sched_t* cpu;
    mini_os_uint64_t     sub;
    mini_os_irq_t        irq;

    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return;
    irq = mini_os_sched_lock_enter_core(core_id);
    cpu = &g_cpu_sched[core_id];
    sub = mini_os_dl_bw_of(runtime, period);
    cpu->dl_this_bw = (cpu->dl_this_bw >= sub) ? (cpu->dl_this_bw - sub) : 0u;
    mini_os_sched_lock_exit_core(core_id, irq);
}

void mini_os_dl_bandwidth_release(mini_os_tick_t runtime, mini_os_tick_t period)
{
    mini_os_dl_bandwidth_release_core(mini_os_cpu_id(), runtime, period);
}

static mini_os_dl_miss_hook_t s_dl_miss_hook = MINI_OS_NULL;
static void*                  s_dl_miss_param = MINI_OS_NULL;

mini_os_err_t mini_os_dl_miss_hook_set(mini_os_dl_miss_hook_t hook, void* param)
{
    mini_os_irq_t irq = mini_os_hook_lock_enter();

    s_dl_miss_hook = hook;
    s_dl_miss_param = (hook != MINI_OS_NULL) ? param : MINI_OS_NULL;
    mini_os_hook_lock_exit(irq);
    return MINI_OS_OK;
}

/* Count deadline miss and invoke hook before advancing dl_deadline_time. */
static void mini_os_dl_report_miss(mini_os_thread_t* thread)
{
    mini_os_dl_miss_hook_t hook;
    void*                  param;
    mini_os_irq_t          irq = mini_os_hook_lock_enter();

    hook = s_dl_miss_hook;
    param = s_dl_miss_param;
    mini_os_hook_lock_exit(irq);

    thread->dl_miss_count++;
    if (hook != MINI_OS_NULL)
        hook(thread, thread->dl_deadline_time, param);
}

static mini_os_dl_finish_hook_t s_dl_finish_hook = MINI_OS_NULL;
static void*                    s_dl_finish_param = MINI_OS_NULL;

mini_os_err_t mini_os_dl_finish_hook_set(mini_os_dl_finish_hook_t hook, void* param)
{
    mini_os_irq_t irq = mini_os_hook_lock_enter();

    s_dl_finish_hook = hook;
    s_dl_finish_param = (hook != MINI_OS_NULL) ? param : MINI_OS_NULL;
    mini_os_hook_lock_exit(irq);
    return MINI_OS_OK;
}

/* Count completed job and invoke hook in thread context. */
static void mini_os_dl_report_finish(mini_os_thread_t* thread)
{
    mini_os_dl_finish_hook_t hook;
    void*                    param;
    mini_os_irq_t            irq = mini_os_hook_lock_enter();

    hook = s_dl_finish_hook;
    param = s_dl_finish_param;
    mini_os_hook_lock_exit(irq);

    thread->dl_finish_count++;
    if (hook != MINI_OS_NULL)
        hook(thread, thread->dl_deadline_time, param);
}

static void mini_os_dl_new_job(mini_os_thread_t* thread, mini_os_uint32_t now);
static void mini_os_dl_list_insert(mini_os_cpu_sched_t* cpu, mini_os_thread_t* thread);
#endif /* MINI_OS_THREAD_DEADLINE */

mini_os_err_t mini_os_schedule_init(void)
{
    mini_os_uint32_t c;
    mini_os_uint32_t i;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        mini_os_cpu_sched_t* cpu = &g_cpu_sched[c];

        cpu->priority = 0u;
        cpu->runnable_count = 0u;
        cpu->current_priority = 0u;
        for (i = 0u; i < (mini_os_uint32_t)MINI_OS_PRIORITY; i++)
            mini_os_list_init(&cpu->ready_running_list[i]);
        for (i = 0u; i < (mini_os_uint32_t)MINI_OS_TICK_WHEEL; i++)
        {
            mini_os_list_init(&cpu->wheel[i]);
#if MINI_OS_TICK_WHEEL_OPT
            cpu->wheel_min_expire[i] = 0u;
#endif
        }
#if MINI_OS_TICK_WHEEL_OPT
        cpu->wheel_bitmap = 0u;
        cpu->wheel_nearest_expire = 0u;
        cpu->wheel_nearest_valid = MINI_OS_FALSE;
        cpu->wheel_nearest_dirty = MINI_OS_FALSE;
#endif
#if MINI_OS_THREAD_DEADLINE
        mini_os_list_init(&cpu->dl_ready_list);
        mini_os_list_init(&cpu->dl_all_list);
        cpu->dl_this_bw = 0u;
        cpu->dl_running_bw = 0u;
#endif
    }
    mini_os_ipi_init();
    MINI_OS_ATOMIC_STORE(&s_smp_primary_ready, 0u, MINI_OS_RELAXED);
    MINI_OS_ATOMIC_STORE(&s_smp_online_mask, 0u, MINI_OS_RELAXED);
    return MINI_OS_OK;
}

static void mini_os_schedule_start_local(void)
{
    /* Lowest implemented NVIC priority field for PendSV; one step higher for SysTick when
     * MINI_OS_IRQ_MAX_SYSCALL_PRIORITY permits, else share lowest priority under BASEPRI cap. */
    const mini_os_uint8_t lowest_prio = (mini_os_uint8_t)(((1u << MINI_OS_NVIC_PRIO_BITS) - 1u) << (8u - MINI_OS_NVIC_PRIO_BITS));
#if MINI_OS_IRQ_USE_BASEPRI
    const mini_os_uint8_t second_prio = ((MINI_OS_IRQ_MAX_SYSCALL_PRIORITY) < ((1u << MINI_OS_NVIC_PRIO_BITS) - 1u))
                                            ? (mini_os_uint8_t)(((1u << MINI_OS_NVIC_PRIO_BITS) - 2u) << (8u - MINI_OS_NVIC_PRIO_BITS))
                                            : lowest_prio;
#else
    const mini_os_uint8_t second_prio = (mini_os_uint8_t)(((1u << MINI_OS_NVIC_PRIO_BITS) - 2u) << (8u - MINI_OS_NVIC_PRIO_BITS));
#endif
    {
        mini_os_uint32_t shpr3 = MINI_OS_SCB_SHPR3;

        /* 32-bit word write on SHPR3 (ARMv6-M forbids byte writes on SCS registers). */
        shpr3 = (shpr3 & 0x0000FFFFu) | ((mini_os_uint32_t)lowest_prio << 16u) | ((mini_os_uint32_t)second_prio << 24u);
        MINI_OS_SCB_SHPR3 = shpr3;
    }
    mini_os_psp_set(MINI_OS_NONE_THREAD_TO_RESTORE);
    mini_os_yield_trigger();
    mini_os_irq_enable();
}

/* Leave CONTROL.SPSEL untouched: PSP holds MINI_OS_NONE_THREAD_TO_RESTORE (0), so
 * switching SPSEL before PendSV entry would stack onto 0xFFFFFFE0; PendSV's EXC_RETURN
 * switches Thread mode onto PSP once the first thread's SP is loaded. */
mini_os_err_t mini_os_schedule_start(void)
{
    (void)MINI_OS_ATOMIC_FETCH_OR(&s_smp_online_mask, 1u, MINI_OS_ACQ_REL);
    MINI_OS_ATOMIC_STORE(&s_smp_primary_ready, 1u, MINI_OS_RELEASE);
    mini_os_sev();
    mini_os_schedule_start_local();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_schedule_start_secondary(void)
{
#if MINI_OS_SMP
    mini_os_uint32_t core = mini_os_port_core_id();

    if (core == 0u || core >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_ERR_INVAL;
    while (MINI_OS_ATOMIC_LOAD(&s_smp_primary_ready, MINI_OS_ACQUIRE) == 0u)
        mini_os_wfe();
    mini_os_port_secondary_cpu_init();
#if MINI_OS_SMP_PER_CORE_SYSTICK
    mini_os_systick_init(0u);
#endif
    (void)MINI_OS_ATOMIC_FETCH_OR(&s_smp_online_mask, (1u << core), MINI_OS_ACQ_REL);
    mini_os_schedule_start_local();
    return MINI_OS_OK;
#else
    return MINI_OS_ERR_NOTSUPP;
#endif
}

/* Select next runnable thread on @p core and publish in mini_os_current_threads[core] (called from PendSV). */
mini_os_err_t mini_os_schedule_switch_core(mini_os_uint32_t core)
{
    mini_os_irq_t        irq_level;
    mini_os_cpu_sched_t* cpu;
    mini_os_thread_t*    cur;
    mini_os_list_t*      next_node;
    mini_os_thread_t*    next_thread;

    if (core >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        core = 0u;
    irq_level = mini_os_sched_lock_enter_core(core);
    cpu = &g_cpu_sched[core];
    cur = mini_os_current_threads[core];

    if (cur != MINI_OS_NULL)
    {
#if MINI_OS_STACK_OVERFLOW_CHECK
        if (cur->stack_addr != MINI_OS_NULL &&
            (*(volatile mini_os_uint32_t*)cur->stack_addr != MINI_OS_STACK_MAGIC ||
             (mini_os_uint8_t*)cur->sp < (mini_os_uint8_t*)cur->stack_addr + sizeof(mini_os_uint32_t)))
        {
            mini_os_sched_lock_exit_core(core, irq_level);
            mini_os_smp_panic_halt();
        }
#endif
        if (cur->sp != MINI_OS_NULL && cur->stack_addr != MINI_OS_NULL)
        {
            const mini_os_uint8_t* sp_ptr = (const mini_os_uint8_t*)cur->sp;
            const mini_os_uint8_t* stack_top = (const mini_os_uint8_t*)cur->stack_addr + cur->stack_size;

            if (sp_ptr >= (const mini_os_uint8_t*)cur->stack_addr && sp_ptr < stack_top)
                mini_os_port_smp_cache_evict(sp_ptr, (mini_os_size_t)(stack_top - sp_ptr));
        }
        if (cur->state == MINI_OS_THREAD_STATE_RUNNING)
        {
#if MINI_OS_SMP
            if ((cur->cpu_affinity & (1u << core)) == 0u && (cur->cpu_affinity & MINI_OS_CPU_AFFINITY_ALL) != 0u)
            {
                mini_os_thread_t* evict = cur;
                mini_os_uint32_t  dst_core = core;

                /* Keep on_cpu == TRUE across lock swap so concurrent delete/suspend waits safely. */
                mini_os_sched_lock_exit_core(core, irq_level);
                irq_level = mini_os_sched_lock_enter_all();
                if (evict->state == MINI_OS_THREAD_STATE_RUNNING &&
                    (mini_os_uint32_t)evict->core_id == core &&
                    (evict->cpu_affinity & (1u << core)) == 0u)
                {
                    evict->state = MINI_OS_THREAD_STATE_READY;
                    MINI_OS_ATOMIC_STORE(&evict->on_cpu, MINI_OS_FALSE, MINI_OS_RELEASE);
                    dst_core = mini_os_schedule_pick_core(evict->cpu_affinity,
#if MINI_OS_THREAD_DEADLINE
                                                          (mini_os_bool_t)(evict->sched_policy == MINI_OS_SCHED_DEADLINE), evict->dl_run_time, (mini_os_tick_t)evict->dl_period
#else
                                                          MINI_OS_FALSE, 0, 0
#endif
                    );
                    if (dst_core != core && mini_os_schedule_migrate_locked(evict, dst_core, MINI_OS_FALSE) != MINI_OS_OK)
                        dst_core = core;
                }
                else
                {
                    MINI_OS_ATOMIC_STORE(&evict->on_cpu, MINI_OS_FALSE, MINI_OS_RELEASE);
                }
                mini_os_current_threads[core] = MINI_OS_NULL;
                mini_os_sched_lock_exit_all(irq_level);
                if (dst_core != core)
                    mini_os_schedule_preempt_core(dst_core);
                irq_level = mini_os_sched_lock_enter_core(core);
                cpu = &g_cpu_sched[core];
                cur = MINI_OS_NULL;
            }
            else
#endif
            {
                cur->state = MINI_OS_THREAD_STATE_READY;
            }
        }
        if (cur != MINI_OS_NULL)
            MINI_OS_ATOMIC_STORE(&cur->on_cpu, MINI_OS_FALSE, MINI_OS_RELEASE);
    }

#if MINI_OS_THREAD_DEADLINE
    if (mini_os_list_is_empty(&cpu->dl_ready_list) == MINI_OS_FALSE)
    {
        next_node = cpu->dl_ready_list.next;
    }
    else
#endif
    {
        mini_os_uint8_t old_priority = cpu->current_priority;
        mini_os_uint8_t next_priority = mini_os_cpu_highest_priority(cpu);

        if (next_priority >= (mini_os_uint8_t)MINI_OS_PRIORITY)
        {
            mini_os_sched_lock_exit_core(core, irq_level);
            return MINI_OS_ERR_NODEV;
        }
        cpu->current_priority = next_priority;

        next_node = cpu->ready_running_list[next_priority].next;

#if MINI_OS_THREAD_EDF
        /* EDF heads never round-robin; only NORMAL peers rotate. */
        if (mini_os_container_of(next_node, mini_os_thread_t, list_node)->sched_policy == MINI_OS_SCHED_NORMAL)
#endif
        {
            /* Verify current->priority == next_priority because mutex PI can re-link
             * the running thread into another bucket without updating cpu->current_priority. */
            if (cur != MINI_OS_NULL && next_priority == old_priority && cur->priority == next_priority && cur->state == MINI_OS_THREAD_STATE_READY && cur->list_node.next != &cur->list_node)
            {
                next_node = cur->list_node.next;
                if (next_node == &cpu->ready_running_list[next_priority])
                    next_node = next_node->next; /* wrap past sentinel */
            }
        }
    }

    next_thread = mini_os_container_of(next_node, mini_os_thread_t, list_node);
    if (next_thread != cur && cur != MINI_OS_NULL && cur->priority == next_thread->priority &&
        cur->state == MINI_OS_THREAD_STATE_READY && cur->list_node.next != &cur->list_node
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        && cur->sched_policy == MINI_OS_SCHED_NORMAL
#endif
    )
    {
        mini_os_list_remove(&cur->list_node);
        (void)mini_os_list_tail(&cur->list_node, &cpu->ready_running_list[cur->priority]);
    }
    if (next_thread != cur && (mini_os_uint8_t)core != next_thread->last_core &&
        next_thread->sp != MINI_OS_NULL && next_thread->stack_addr != MINI_OS_NULL)
    {
        const mini_os_uint8_t* sp_ptr = (const mini_os_uint8_t*)next_thread->sp;
        const mini_os_uint8_t* stack_top = (const mini_os_uint8_t*)next_thread->stack_addr + next_thread->stack_size;

        if (sp_ptr >= (const mini_os_uint8_t*)next_thread->stack_addr && sp_ptr < stack_top)
            mini_os_port_smp_cache_evict(sp_ptr, (mini_os_size_t)(stack_top - sp_ptr));
    }
    next_thread->last_core = (mini_os_uint8_t)core;
#if MINI_OS_TIME_SLICE
    if (next_thread != cur && next_thread->init_tick_num > 0 && next_thread->remain_tick == 0)
        next_thread->remain_tick = next_thread->init_tick_num;
#endif
    next_thread->state = MINI_OS_THREAD_STATE_RUNNING;
    MINI_OS_ATOMIC_STORE(&next_thread->on_cpu, MINI_OS_TRUE, MINI_OS_RELEASE);
    mini_os_current_threads[core] = next_thread;
#if MINI_OS_MPU
    mini_os_mpu_switch_thread(next_thread);
#endif
    mini_os_sched_lock_exit_core(core, irq_level);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_schedule_switch(void) { return mini_os_schedule_switch_core(mini_os_cpu_id()); }

mini_os_err_t mini_os_schedule_yield(void)
{
    mini_os_irq_t irq_level = mini_os_irq_save();
    mini_os_yield_trigger();
    mini_os_irq_restore(irq_level);
    mini_os_barrier();
    return MINI_OS_OK;
}

void mini_os_schedule_preempt_core(mini_os_uint32_t core_id)
{
    mini_os_irq_t        irq_level;
    mini_os_cpu_sched_t* cpu;
    mini_os_thread_t*    cur;

    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return;

    irq_level = mini_os_sched_lock_enter_core(core_id);
    cpu = &g_cpu_sched[core_id];
    cur = mini_os_current_threads[core_id];

    if (cur != MINI_OS_NULL)
    {
        mini_os_bool_t preempt = MINI_OS_FALSE;

#if MINI_OS_THREAD_DEADLINE
        if (mini_os_list_is_empty(&cpu->dl_ready_list) == MINI_OS_FALSE)
        {
            if (cpu->dl_ready_list.next != &cur->list_node)
                preempt = MINI_OS_TRUE;
        }
        else
#endif
        {
            mini_os_uint8_t highest = mini_os_cpu_highest_priority(cpu);

            if (highest < cur->priority)
                preempt = MINI_OS_TRUE;
#if MINI_OS_THREAD_EDF
            else if (highest == cur->priority && highest < (mini_os_uint8_t)MINI_OS_PRIORITY)
            {
                /* Same-priority EDF head has an earlier deadline than the running thread. */
                mini_os_list_t* head = cpu->ready_running_list[highest].next;

                if (head != &cpu->ready_running_list[highest] && head != &cur->list_node && mini_os_container_of(head, mini_os_thread_t, list_node)->sched_policy == MINI_OS_SCHED_EDF)
                    preempt = MINI_OS_TRUE;
            }
#endif
        }
        if (preempt == MINI_OS_TRUE)
        {
            if (core_id == mini_os_cpu_id())
                mini_os_yield_trigger();
            else
                mini_os_port_ipi_yield(core_id);
        }
    }
    mini_os_sched_lock_exit_core(core_id, irq_level);
}

mini_os_err_t mini_os_schedule_yield_isr(void)
{
    mini_os_schedule_preempt_core(mini_os_cpu_id());
    return MINI_OS_OK;
}

mini_os_err_t mini_os_schedule_preempt(void)
{
    (void)mini_os_schedule_yield_isr();
    mini_os_barrier();
    return MINI_OS_OK;
}

#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
/* Insert @p thread into @p head in ascending effective-deadline order (FIFO on ties),
 * taking an O(1) head fast path when empty, when the head is NORMAL, or when @p thread
 * has a strictly earlier deadline than the current head. */
static void mini_os_deadline_list_insert(mini_os_list_t* head, mini_os_thread_t* thread, mini_os_bool_t stop_at_normal)
{
    mini_os_list_t* node = head->next;
    mini_os_tick_t  new_dl;

    if (node == head)
    {
        (void)mini_os_list_add(head, head, &thread->list_node);
        return;
    }

    {
        mini_os_thread_t* first = mini_os_container_of(node, mini_os_thread_t, list_node);

        if (stop_at_normal != MINI_OS_FALSE && first->sched_policy == MINI_OS_SCHED_NORMAL)
        {
            (void)mini_os_list_add(node, head, &thread->list_node);
            return;
        }
        new_dl = mini_os_thread_effective_deadline(thread);
        if (mini_os_deadline_before(new_dl, mini_os_thread_effective_deadline(first)) == MINI_OS_TRUE)
        {
            (void)mini_os_list_add(node, head, &thread->list_node);
            return;
        }
    }

    if (head->prev != node)
    {
        mini_os_thread_t* tail = mini_os_container_of(head->prev, mini_os_thread_t, list_node);

        if ((stop_at_normal == MINI_OS_FALSE || tail->sched_policy != MINI_OS_SCHED_NORMAL) &&
            mini_os_deadline_before(new_dl, mini_os_thread_effective_deadline(tail)) == MINI_OS_FALSE)
        {
            (void)mini_os_list_tail(&thread->list_node, head);
            return;
        }
    }

    for (node = node->next; node != head; node = node->next)
    {
        mini_os_thread_t* ready = mini_os_container_of(node, mini_os_thread_t, list_node);

        if (stop_at_normal != MINI_OS_FALSE && ready->sched_policy == MINI_OS_SCHED_NORMAL)
            break;
        if (mini_os_deadline_before(new_dl, mini_os_thread_effective_deadline(ready)) == MINI_OS_TRUE)
            break;
    }
    (void)mini_os_list_add(node, node->prev, &thread->list_node);
}
#endif /* MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE */

mini_os_err_t mini_os_add_thread_to_ready_running_list(mini_os_thread_t* thread)
{
    mini_os_cpu_sched_t* cpu;
    mini_os_uint32_t     core;
    mini_os_irq_t        irq_level;

    if (!thread || thread->state == MINI_OS_THREAD_STATE_READY || thread->state == MINI_OS_THREAD_STATE_RUNNING || thread->priority >= MINI_OS_PRIORITY)
        return MINI_OS_ERR_INVAL;
    core = (mini_os_uint32_t)thread->core_id;
    irq_level = mini_os_sched_lock_enter_core(core);
    cpu = mini_os_cpu_sched_of(thread);
    thread->state = MINI_OS_THREAD_STATE_READY;
    if (thread->priority < (mini_os_uint8_t)(MINI_OS_PRIORITY - 1))
        cpu->runnable_count++;
#if MINI_OS_THREAD_DEADLINE
    if (mini_os_dl_scheduled(thread) != MINI_OS_FALSE)
    {
        /* Only real DL tasks run non-deferrable CBS and bandwidth accounting (promoted holders have period 0). */
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
        {
            if ((mini_os_int32_t)((mini_os_tick_t)g_global_tick - thread->dl_deadline_time) >= 0)
            {
                if (thread->dl_job_done == MINI_OS_FALSE)
                    mini_os_dl_report_miss(thread);
                mini_os_dl_new_job(thread, g_global_tick);
            }
        }
        mini_os_dl_list_insert(cpu, thread);
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
            cpu->dl_running_bw += mini_os_dl_bw_of(thread->dl_run_time, (mini_os_tick_t)thread->dl_period);
    }
    else
#endif /* MINI_OS_THREAD_DEADLINE */
#if MINI_OS_THREAD_EDF
    if (thread->sched_policy == MINI_OS_SCHED_EDF)
    {
        /* Queue EDF threads by effective deadline ahead of all NORMAL peers (O(1) fast path when head). */
        mini_os_deadline_list_insert(&cpu->ready_running_list[thread->priority], thread, MINI_OS_TRUE);
        cpu->priority |= (1u << thread->priority);
    }
    else
#endif /* MINI_OS_THREAD_EDF */
    {
        (void)mini_os_list_tail(&thread->list_node, &cpu->ready_running_list[thread->priority]);
        cpu->priority |= (1u << thread->priority);
    }
    mini_os_sched_lock_exit_core(core, irq_level);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_remove_thread_from_ready_running_list(mini_os_thread_t* thread)
{
    mini_os_cpu_sched_t* cpu;
    mini_os_uint32_t     core;
    mini_os_irq_t        irq_level;

    if (!thread || (thread->state != MINI_OS_THREAD_STATE_READY && thread->state != MINI_OS_THREAD_STATE_RUNNING) || thread->priority >= MINI_OS_PRIORITY)
        return MINI_OS_ERR_INVAL;

    core = (mini_os_uint32_t)thread->core_id;
    irq_level = mini_os_sched_lock_enter_core(core);
    cpu = mini_os_cpu_sched_of(thread);
    if (thread->priority < (mini_os_uint8_t)(MINI_OS_PRIORITY - 1) && cpu->runnable_count > 0u)
        cpu->runnable_count--;

    mini_os_list_remove(&thread->list_node);

#if MINI_OS_THREAD_DEADLINE
    if (mini_os_dl_scheduled(thread) != MINI_OS_FALSE)
    {
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
        {
            mini_os_uint64_t bw = mini_os_dl_bw_of(thread->dl_run_time, (mini_os_tick_t)thread->dl_period);

            cpu->dl_running_bw = (cpu->dl_running_bw >= bw) ? (cpu->dl_running_bw - bw) : 0u;
        }
        mini_os_sched_lock_exit_core(core, irq_level);
        return MINI_OS_OK;
    }
#endif
    if (mini_os_list_is_empty(&cpu->ready_running_list[thread->priority]))
        cpu->priority &= ~(1u << thread->priority);

    mini_os_sched_lock_exit_core(core, irq_level);
    return MINI_OS_OK;
}

mini_os_uint32_t mini_os_schedule_pick_core(mini_os_uint32_t cpu_mask, mini_os_bool_t is_dl, mini_os_tick_t runtime, mini_os_tick_t period)
{
#if MINI_OS_SMP
    mini_os_uint32_t valid_mask = cpu_mask & MINI_OS_CPU_AFFINITY_ALL;
    mini_os_uint32_t online_mask = mini_os_smp_online_mask();
    mini_os_irq_t    irq;
    mini_os_uint32_t best_core;
    mini_os_uint32_t c;
#if MINI_OS_THREAD_DEADLINE
    mini_os_uint64_t add_bw = (is_dl != MINI_OS_FALSE && period > 0) ? mini_os_dl_bw_of(runtime, period) : 0u;
#else
    (void)is_dl;
    (void)runtime;
    (void)period;
#endif

    if (valid_mask == 0u)
        return mini_os_cpu_id();
    if ((valid_mask & online_mask) != 0u)
        valid_mask &= online_mask;
    best_core = (mini_os_uint32_t)MINI_OS_CTZ(valid_mask);

    irq = mini_os_sched_lock_enter_all();
    {
        mini_os_uint32_t bm = valid_mask;

        while (bm != 0u)
        {
            c = (mini_os_uint32_t)MINI_OS_CTZ(bm);
            bm &= (bm - 1u);
#if MINI_OS_THREAD_DEADLINE
            if (is_dl != MINI_OS_FALSE)
            {
                if (g_cpu_sched[c].dl_this_bw + add_bw > (mini_os_uint64_t)MINI_OS_DL_BW_MAX)
                    continue;
                if ((g_cpu_sched[best_core].dl_this_bw + add_bw > (mini_os_uint64_t)MINI_OS_DL_BW_MAX) ||
                    g_cpu_sched[c].dl_this_bw < g_cpu_sched[best_core].dl_this_bw ||
                    (g_cpu_sched[c].dl_this_bw == g_cpu_sched[best_core].dl_this_bw && g_cpu_sched[c].runnable_count < g_cpu_sched[best_core].runnable_count))
                    best_core = c;
            }
            else
#endif
            {
                if (g_cpu_sched[c].runnable_count < g_cpu_sched[best_core].runnable_count)
                    best_core = c;
            }
        }
    }
    mini_os_sched_lock_exit_all(irq);
    return best_core;
#else
    (void)cpu_mask;
    (void)is_dl;
    (void)runtime;
    (void)period;
    return 0u;
#endif
}

/* Move an off-CPU thread from its owning core to @p dst_core (updates ready list, DL bw/all_list, and cooldown). */
mini_os_err_t mini_os_schedule_migrate_locked(mini_os_thread_t* thread, mini_os_uint32_t dst_core, mini_os_bool_t stamp_cooldown)
{
    mini_os_uint32_t     src_core;
    mini_os_cpu_sched_t* src_cpu;
    mini_os_cpu_sched_t* dst_cpu;
    mini_os_bool_t       was_ready;
#if MINI_OS_THREAD_DEADLINE
    mini_os_uint64_t     task_bw = 0u;
#endif

    if (thread == MINI_OS_NULL || dst_core >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_ERR_INVAL;
    src_core = (mini_os_uint32_t)thread->core_id;
    if (src_core >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_ERR_INVAL;
    if (src_core == dst_core)
        return MINI_OS_OK;
    if (thread->on_cpu != MINI_OS_FALSE || thread->state == MINI_OS_THREAD_STATE_RUNNING)
        return MINI_OS_ERR_BUSY;

    src_cpu = &g_cpu_sched[src_core];
    dst_cpu = &g_cpu_sched[dst_core];
    (void)src_cpu;
    (void)dst_cpu;
    was_ready = (mini_os_bool_t)(thread->state == MINI_OS_THREAD_STATE_READY);

#if MINI_OS_THREAD_DEADLINE
    if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
    {
        task_bw = mini_os_dl_bw_of(thread->dl_run_time, (mini_os_tick_t)thread->dl_period);
        if (dst_cpu->dl_this_bw + task_bw > (mini_os_uint64_t)MINI_OS_DL_BW_MAX)
            return MINI_OS_ERR_BUSY;
    }
#endif
    if (was_ready != MINI_OS_FALSE)
    {
        (void)mini_os_remove_thread_from_ready_running_list(thread);
        /* Clear READY transiently so mini_os_add_thread_to_ready_running_list accepts dst_core. */
        thread->state = MINI_OS_THREAD_STATE_SUSPENDED;
    }
#if MINI_OS_THREAD_DEADLINE
    if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
    {
        src_cpu->dl_this_bw = (src_cpu->dl_this_bw >= task_bw) ? (src_cpu->dl_this_bw - task_bw) : 0u;
        dst_cpu->dl_this_bw += task_bw;
        mini_os_list_remove(&thread->dl_all_node);
        mini_os_list_tail(&thread->dl_all_node, &dst_cpu->dl_all_list);
    }
#endif
    thread->core_id = (mini_os_uint8_t)dst_core;
    thread->last_core = 0xFFu;
    if (was_ready != MINI_OS_FALSE)
        (void)mini_os_add_thread_to_ready_running_list(thread);

#if MINI_OS_SMP
    if (stamp_cooldown != MINI_OS_FALSE)
    {
        thread->last_migrate_tick = g_global_tick;
        thread->has_migrated = MINI_OS_TRUE;
    }
    if (thread->sp != MINI_OS_NULL && thread->stack_addr != MINI_OS_NULL)
    {
        const mini_os_uint8_t* sp_ptr = (const mini_os_uint8_t*)thread->sp;
        const mini_os_uint8_t* stack_top = (const mini_os_uint8_t*)thread->stack_addr + thread->stack_size;

        if (sp_ptr >= (const mini_os_uint8_t*)thread->stack_addr && sp_ptr < stack_top)
            mini_os_port_smp_cache_sync(sp_ptr, (mini_os_size_t)(stack_top - sp_ptr), MINI_OS_TRUE);
    }
    mini_os_port_smp_cache_sync(thread, sizeof(*thread), MINI_OS_TRUE);
#else
    (void)stamp_cooldown;
#endif
    return MINI_OS_OK;
}

mini_os_err_t mini_os_wheel_remove(mini_os_thread_t* thread)
{
    mini_os_uint32_t core;
    mini_os_irq_t    irq_level;

    if (!thread || thread->state != MINI_OS_THREAD_STATE_BLOCKED)
        return MINI_OS_ERR_INVAL;

    core = (mini_os_uint32_t)thread->core_id;
    irq_level = mini_os_sched_lock_enter_core(core);

#if MINI_OS_TICK_WHEEL_OPT
    mini_os_cpu_sched_t* cpu = mini_os_cpu_sched_of(thread);
    mini_os_uint32_t     s = thread->wheel_slot;

    mini_os_list_remove(&thread->list_node);
    if (s < (mini_os_uint32_t)MINI_OS_TICK_WHEEL)
    {
        if (mini_os_list_is_empty(&cpu->wheel[s]))
        {
            cpu->wheel_bitmap &= ~(1u << s);
            if (cpu->wheel_bitmap == 0u)
            {
                cpu->wheel_nearest_valid = MINI_OS_FALSE;
                cpu->wheel_nearest_dirty = MINI_OS_FALSE;
            }
            else if (cpu->wheel_nearest_valid != MINI_OS_FALSE && thread->expire_tick == cpu->wheel_nearest_expire)
            {
                cpu->wheel_nearest_dirty = MINI_OS_TRUE;
            }
        }
        else
        {
            cpu->wheel_min_expire[s] = mini_os_container_of(cpu->wheel[s].next, mini_os_thread_t, list_node)->expire_tick;
            if (cpu->wheel_nearest_valid != MINI_OS_FALSE && thread->expire_tick == cpu->wheel_nearest_expire)
                cpu->wheel_nearest_dirty = MINI_OS_TRUE;
        }
    }
    thread->expire_tick = 0u;
    thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
#else
    mini_os_list_remove(&thread->list_node);
    thread->round = 0;
    thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
#endif

    mini_os_sched_lock_exit_core(core, irq_level);
    return MINI_OS_OK;
}

#if MINI_OS_THREAD_DEADLINE
/* Insert into cpu->dl_ready_list by effective deadline (FIFO on ties). Caller holds IRQ lock. */
static void mini_os_dl_list_insert(mini_os_cpu_sched_t* cpu, mini_os_thread_t* thread)
{
    mini_os_deadline_list_insert(&cpu->dl_ready_list, thread, MINI_OS_FALSE);
}

/* Refill CBS budget and advance dl_deadline_time by whole periods past now. Caller holds IRQ lock. */
static void mini_os_dl_new_job(mini_os_thread_t* thread, mini_os_uint32_t now)
{
    thread->dl_budget = thread->dl_run_time;
    thread->dl_budget_frac = 0u;
    do
    {
        thread->dl_deadline_time += (mini_os_tick_t)thread->dl_period;
    } while ((mini_os_int32_t)(thread->dl_deadline_time - (mini_os_tick_t)now) <= 0);
    thread->dl_throttled = MINI_OS_FALSE;
    thread->dl_job_done = MINI_OS_FALSE;
}

void mini_os_dl_all_list_add(mini_os_thread_t* thread)
{
    mini_os_uint32_t core = (thread != MINI_OS_NULL) ? (mini_os_uint32_t)thread->core_id : 0u;
    mini_os_irq_t    irq = mini_os_sched_lock_enter_core(core);

    mini_os_list_tail(&thread->dl_all_node, &mini_os_cpu_sched_of(thread)->dl_all_list);
    mini_os_sched_lock_exit_core(core, irq);
}

void mini_os_dl_all_list_remove(mini_os_thread_t* thread)
{
    mini_os_uint32_t core = (thread != MINI_OS_NULL) ? (mini_os_uint32_t)thread->core_id : 0u;
    mini_os_irq_t    irq = mini_os_sched_lock_enter_core(core);

    mini_os_list_remove(&thread->dl_all_node);
    mini_os_sched_lock_exit_core(core, irq);
}

/* Sweep cpu->dl_all_list for expired own deadlines: report misses even for blocked tasks
 * (non-deferrable CBS) and re-sort only runnable ones in cpu->dl_ready_list. Caller holds IRQ lock. */
static void mini_os_dl_replenish_due(mini_os_cpu_sched_t* cpu)
{
    mini_os_uint32_t now = g_global_tick;
    mini_os_list_t*  node;
    mini_os_list_t*  next;

    for (node = cpu->dl_all_list.next; node != &cpu->dl_all_list; node = next)
    {
        mini_os_thread_t* thread  = mini_os_container_of(node, mini_os_thread_t, dl_all_node);
        mini_os_bool_t    on_ready;

        next = node->next;
        if (thread->sched_policy != MINI_OS_SCHED_DEADLINE ||
            thread->state == MINI_OS_THREAD_STATE_INVALID || thread->state == MINI_OS_THREAD_STATE_TERMINATED)
            continue;
        if ((mini_os_int32_t)((mini_os_tick_t)now - thread->dl_deadline_time) < 0)
            continue;

        on_ready = (mini_os_bool_t)(thread->state == MINI_OS_THREAD_STATE_READY ||
                                    thread->state == MINI_OS_THREAD_STATE_RUNNING);
        if (thread->dl_job_done == MINI_OS_FALSE)
            mini_os_dl_report_miss(thread);
        if (on_ready != MINI_OS_FALSE)
            mini_os_list_remove(&thread->list_node);
        mini_os_dl_new_job(thread, now);
        if (on_ready != MINI_OS_FALSE)
            mini_os_dl_list_insert(cpu, thread);
    }
}

/* Park budget-exhausted DL task in the time wheel until its deadline and pend switch. Caller holds IRQ lock. */
static void mini_os_dl_throttle(mini_os_thread_t* thread)
{
    mini_os_uint32_t remain;

    (void)mini_os_remove_thread_from_ready_running_list(thread);
    thread->dl_throttled = MINI_OS_TRUE;
    thread->dl_throttle_count++;
    remain = mini_os_tick_until((mini_os_tick_t)thread->dl_deadline_time);
    if (remain == 0u)
        remain = 1u;
    (void)mini_os_wheel_insert(thread, remain);
    mini_os_yield_trigger();
}

/* Charge running DL task at GRUB rate (running_bw / this_bw) in 1/2^20 sub-ticks
 * so blocked DL bandwidth is reclaimed proportionally. Caller holds IRQ lock. */
static void mini_os_dl_tick_decrement(mini_os_cpu_sched_t* cpu, mini_os_thread_t* current)
{
    mini_os_uint64_t denom;
    mini_os_uint64_t delta;

    if (cpu->dl_this_bw == 0u || cpu->dl_running_bw == 0u)
        return;
    if (current == MINI_OS_NULL || current->sched_policy != MINI_OS_SCHED_DEADLINE || current->dl_throttled == MINI_OS_TRUE)
        return;

    denom = (cpu->dl_this_bw >= cpu->dl_running_bw) ? cpu->dl_this_bw : cpu->dl_running_bw;
    delta = (cpu->dl_running_bw * (mini_os_uint64_t)MINI_OS_DL_BW_SCALE) / denom;
    if (delta == 0u)
        delta = 1u;

    current->dl_budget_frac = (mini_os_uint32_t)(current->dl_budget_frac + (mini_os_uint32_t)delta);
    while (current->dl_budget_frac >= (mini_os_uint32_t)MINI_OS_DL_BW_SCALE)
    {
        current->dl_budget_frac = (mini_os_uint32_t)(current->dl_budget_frac - (mini_os_uint32_t)MINI_OS_DL_BW_SCALE);
        if (current->dl_budget > 0)
            current->dl_budget--;
    }
    if (current->dl_budget == 0)
        mini_os_dl_throttle(current);
}

/* Mark job done (reporting a miss here if already late so the boundary does not double-count),
 * then sleep in the time wheel until the period boundary starts the next job. */
mini_os_err_t mini_os_deadline_job_finish(void)
{
    mini_os_thread_t* current = mini_os_current_thread;
    mini_os_uint32_t  core;
    mini_os_uint32_t  remain;
    mini_os_bool_t    late;
    mini_os_irq_t     irq;

    if (current == MINI_OS_NULL || current->sched_policy != MINI_OS_SCHED_DEADLINE)
        return MINI_OS_ERR_INVAL;

    core = mini_os_cpu_id();
    irq = mini_os_sched_lock_enter_core(core);
    late = (mini_os_tick_until((mini_os_tick_t)current->dl_deadline_time) == 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
    current->dl_job_done = MINI_OS_TRUE;
    mini_os_sched_lock_exit_core(core, irq);

    mini_os_dl_report_finish(current);
    if (late == MINI_OS_TRUE)
        mini_os_dl_report_miss(current);

    irq = mini_os_sched_lock_enter_core(core);
    remain = mini_os_tick_until((mini_os_tick_t)current->dl_deadline_time);
    if (remain == 0u)
        remain = 1u;
    mini_os_remove_thread_from_ready_running_list(current);
    mini_os_wheel_insert(current, remain);
    mini_os_sched_lock_exit_core(core, irq);
    (void)mini_os_schedule_yield();
    return MINI_OS_OK;
}
#endif /* MINI_OS_THREAD_DEADLINE */

#if MINI_OS_SMP
static void mini_os_smp_try_push_locked(mini_os_thread_t* thread);
#endif

#if MINI_OS_THREAD_DEADLINE
/* Callers holding appropriate sched lock run deadline miss/new-job update before waking. */
#endif
static void mini_os_wheel_fire_expired_node_locked(mini_os_thread_t* thread, mini_os_uint32_t now)
{
#if MINI_OS_THREAD_DEADLINE
    if (thread->sched_policy == MINI_OS_SCHED_DEADLINE && thread->dl_throttled == MINI_OS_TRUE)
    {
        if (thread->dl_job_done == MINI_OS_FALSE)
            mini_os_dl_report_miss(thread);
        mini_os_dl_new_job(thread, now);
    }
#else
    (void)now;
#endif
    if (thread->wait_list != MINI_OS_NULL)
    {
        mini_os_sync_wake_thread(thread, MINI_OS_FALSE);
    }
    else
    {
#if MINI_OS_SMP
        mini_os_smp_try_push_locked(thread);
#endif
        (void)mini_os_add_thread_to_ready_running_list(thread);
#if MINI_OS_SMP
        if ((mini_os_uint32_t)thread->core_id != mini_os_cpu_id())
            mini_os_schedule_preempt_core((mini_os_uint32_t)thread->core_id);
#endif
    }
}

#if MINI_OS_TICK_WHEEL_OPT
/* Pop head node of cpu->wheel[slot] if expired <= now and matching optional wait-lock guard. */
static mini_os_bool_t mini_os_wheel_pop_one_opt_locked(mini_os_cpu_sched_t* cpu, mini_os_uint32_t slot, mini_os_uint32_t now, mini_os_bool_t check_guard, mini_os_smp_lock_t* exp_wlock,
                                                       mini_os_bool_t exp_mutex)
{
    mini_os_list_t*   head = &cpu->wheel[slot];
    mini_os_thread_t* thread;

    if (mini_os_list_is_empty(head) != MINI_OS_FALSE)
        return MINI_OS_FALSE;
    thread = mini_os_container_of(head->next, mini_os_thread_t, list_node);
    if ((mini_os_int32_t)(thread->expire_tick - now) > 0)
    {
        cpu->wheel_min_expire[slot] = thread->expire_tick;
        return MINI_OS_FALSE;
    }
    if (check_guard != MINI_OS_FALSE)
    {
#if MINI_OS_SMP
        mini_os_smp_lock_t* wlock = (thread->wait_list != MINI_OS_NULL) ? thread->wait_lock : MINI_OS_NULL;
        mini_os_bool_t      has_mutex = (mini_os_bool_t)(thread->wait_mutex != MINI_OS_NULL);

        if (wlock != exp_wlock || has_mutex != exp_mutex)
            return MINI_OS_FALSE;
#else
        (void)exp_wlock;
        (void)exp_mutex;
#endif
    }

    mini_os_list_remove(&thread->list_node);
    thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
    if (cpu->wheel_nearest_valid != MINI_OS_FALSE && thread->expire_tick == cpu->wheel_nearest_expire)
        cpu->wheel_nearest_dirty = MINI_OS_TRUE;
    thread->expire_tick = 0u;

    if (mini_os_list_is_empty(head))
    {
        cpu->wheel_bitmap &= ~(1u << slot);
        if (cpu->wheel_bitmap == 0u)
        {
            cpu->wheel_nearest_valid = MINI_OS_FALSE;
            cpu->wheel_nearest_dirty = MINI_OS_FALSE;
        }
    }
    else
    {
        cpu->wheel_min_expire[slot] = mini_os_container_of(head->next, mini_os_thread_t, list_node)->expire_tick;
    }

    mini_os_wheel_fire_expired_node_locked(thread, now);
    return MINI_OS_TRUE;
}

/* Process due threads in slot while upholding Level 2/3 -> Level 4 lock hierarchy (caller holds *sched_irq on core). */
static void mini_os_wheel_process_slot_safe(mini_os_uint32_t core, mini_os_uint32_t slot, mini_os_uint32_t now, mini_os_irq_t* sched_irq)
{
    mini_os_cpu_sched_t* cpu = &g_cpu_sched[core];
    mini_os_list_t*      head = &cpu->wheel[slot];

    (void)sched_irq;
    if ((cpu->wheel_bitmap & (1u << slot)) == 0u)
        return;
    if ((mini_os_int32_t)(cpu->wheel_min_expire[slot] - now) > 0)
        return;

    while (mini_os_list_is_empty(head) == MINI_OS_FALSE)
    {
        mini_os_thread_t* thread = mini_os_container_of(head->next, mini_os_thread_t, list_node);

        if ((mini_os_int32_t)(thread->expire_tick - now) > 0)
        {
            cpu->wheel_min_expire[slot] = thread->expire_tick;
            break;
        }
#if MINI_OS_SMP
        if (thread->wait_list != MINI_OS_NULL || mini_os_smp_online_mask() > 1u)
        {
            mini_os_smp_lock_t* wlock = (thread->wait_list != MINI_OS_NULL) ? thread->wait_lock : MINI_OS_NULL;
            mini_os_bool_t      has_mutex = (mini_os_bool_t)(thread->wait_list != MINI_OS_NULL && thread->wait_mutex != MINI_OS_NULL);
            mini_os_irq_t       m_irq = 0;
            mini_os_irq_t       w_irq = 0;
            mini_os_irq_t       a_irq;

            mini_os_sched_lock_exit_core(core, *sched_irq);
            if (has_mutex != MINI_OS_FALSE)
                m_irq = mini_os_mutex_lock_enter();
            if (wlock != MINI_OS_NULL)
                w_irq = mini_os_lock_enter(wlock);
            a_irq = mini_os_sched_lock_enter_all();
            if (wlock == MINI_OS_NULL && has_mutex == MINI_OS_FALSE)
            {
                while (mini_os_wheel_pop_one_opt_locked(cpu, slot, now, MINI_OS_TRUE, MINI_OS_NULL, MINI_OS_FALSE) != MINI_OS_FALSE)
                {
                }
            }
            else
            {
                (void)mini_os_wheel_pop_one_opt_locked(cpu, slot, now, MINI_OS_TRUE, wlock, has_mutex);
            }
            mini_os_sched_lock_exit_all(a_irq);
            if (wlock != MINI_OS_NULL)
                mini_os_lock_exit(wlock, w_irq);
            if (has_mutex != MINI_OS_FALSE)
                mini_os_mutex_lock_exit(m_irq);
            *sched_irq = mini_os_sched_lock_enter_core(core);
            continue;
        }
#endif
        (void)mini_os_wheel_pop_one_opt_locked(cpu, slot, now, MINI_OS_FALSE, MINI_OS_NULL, MINI_OS_FALSE);
    }
}

static mini_os_uint32_t mini_os_wheel_next_expire_delta_locked(mini_os_cpu_sched_t* cpu, mini_os_uint32_t now);

/* Sweep due wheel slots derived from @p now without skipping overdue slots across SMP skew or wrap. */
static void mini_os_wheel_process_due_locked(mini_os_uint32_t core, mini_os_uint32_t now, mini_os_irq_t* sched_irq)
{
    mini_os_cpu_sched_t* cpu = &g_cpu_sched[core];
    mini_os_uint32_t     bm;

    if (cpu->wheel_bitmap == 0u)
        return;
    if (cpu->wheel_nearest_valid != MINI_OS_FALSE && cpu->wheel_nearest_dirty == MINI_OS_FALSE &&
        (mini_os_int32_t)(cpu->wheel_nearest_expire - now) > 0)
        return;

    bm = cpu->wheel_bitmap;
    while (bm != 0u)
    {
        mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);

        bm &= (bm - 1u);
        if ((mini_os_int32_t)(cpu->wheel_min_expire[s] - now) <= 0)
            mini_os_wheel_process_slot_safe(core, s, now, sched_irq);
    }
    if (cpu->wheel_bitmap != 0u && (cpu->wheel_nearest_valid == MINI_OS_FALSE || cpu->wheel_nearest_dirty != MINI_OS_FALSE))
        (void)mini_os_wheel_next_expire_delta_locked(cpu, now);
}

static void mini_os_tick_decrement_safe(mini_os_uint32_t core, mini_os_irq_t* sched_irq)
{
    mini_os_wheel_process_due_locked(core, MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE), sched_irq);
}

/* Return ticks until earliest thread wakeup in cpu->wheel (MINI_OS_UINT32_MAX if empty). Caller holds core sched lock. */
static mini_os_uint32_t mini_os_wheel_next_expire_delta_locked(mini_os_cpu_sched_t* cpu, mini_os_uint32_t now)
{
    if (cpu->wheel_bitmap == 0u)
        return MINI_OS_UINT32_MAX;

    if (cpu->wheel_nearest_valid == MINI_OS_FALSE || cpu->wheel_nearest_dirty != MINI_OS_FALSE)
    {
        mini_os_uint32_t bm = cpu->wheel_bitmap;
        mini_os_uint32_t best = 0u;
        mini_os_bool_t   first = MINI_OS_TRUE;

        while (bm != 0u)
        {
            mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);
            mini_os_uint32_t smin = cpu->wheel_min_expire[s];

            bm &= (bm - 1u);
            if (first != MINI_OS_FALSE || (mini_os_int32_t)(smin - best) < 0)
            {
                best = smin;
                first = MINI_OS_FALSE;
            }
        }
        cpu->wheel_nearest_expire = best;
        cpu->wheel_nearest_valid = MINI_OS_TRUE;
        cpu->wheel_nearest_dirty = MINI_OS_FALSE;
    }

    if ((mini_os_int32_t)(cpu->wheel_nearest_expire - now) <= 0)
        return 0u;
    return cpu->wheel_nearest_expire - now;
}
#else
static mini_os_bool_t mini_os_wheel_pop_one_classic_locked(mini_os_cpu_sched_t* cpu, mini_os_uint32_t slot, mini_os_uint32_t now, mini_os_bool_t check_guard, mini_os_smp_lock_t* exp_wlock,
                                                           mini_os_bool_t exp_mutex)
{
    mini_os_list_t* node;

    for (node = cpu->wheel[slot].next; node != &cpu->wheel[slot]; node = node->next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, list_node);

        if (thread->round > 0)
            continue;
        if (check_guard != MINI_OS_FALSE)
        {
#if MINI_OS_SMP
            mini_os_smp_lock_t* wlock = (thread->wait_list != MINI_OS_NULL) ? thread->wait_lock : MINI_OS_NULL;
            mini_os_bool_t      has_mutex = (mini_os_bool_t)(thread->wait_list != MINI_OS_NULL && thread->wait_mutex != MINI_OS_NULL);

            if (wlock != exp_wlock || has_mutex != exp_mutex)
                continue;
#else
            (void)exp_wlock;
            (void)exp_mutex;
#endif
        }
        mini_os_list_remove(&thread->list_node);
        thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
        mini_os_wheel_fire_expired_node_locked(thread, now);
        return MINI_OS_TRUE;
    }
    return MINI_OS_FALSE;
}

/* Advance classic wheel one slot, draining due round==0 waiters lock-safely before decrementing remaining rounds. */
static void mini_os_tick_decrement_safe(mini_os_uint32_t core, mini_os_irq_t* sched_irq)
{
    mini_os_cpu_sched_t* cpu = &g_cpu_sched[core];
    mini_os_uint32_t     slot;
    mini_os_uint32_t     now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_list_t*      node;

    (void)sched_irq;
    slot = now & MINI_OS_TICK_WHEEL_MASK;

    for (;;)
    {
        mini_os_thread_t* due = MINI_OS_NULL;

        for (node = cpu->wheel[slot].next; node != &cpu->wheel[slot]; node = node->next)
        {
            mini_os_thread_t* cand = mini_os_container_of(node, mini_os_thread_t, list_node);

            if (cand->round == 0)
            {
                due = cand;
                break;
            }
        }
        if (due == MINI_OS_NULL)
            break;
#if MINI_OS_SMP
        if (due->wait_list != MINI_OS_NULL || mini_os_smp_online_mask() > 1u)
        {
            mini_os_smp_lock_t* wlock = (due->wait_list != MINI_OS_NULL) ? due->wait_lock : MINI_OS_NULL;
            mini_os_bool_t      has_mutex = (mini_os_bool_t)(due->wait_list != MINI_OS_NULL && due->wait_mutex != MINI_OS_NULL);
            mini_os_irq_t       m_irq = 0;
            mini_os_irq_t       w_irq = 0;
            mini_os_irq_t       a_irq;

            mini_os_sched_lock_exit_core(core, *sched_irq);
            if (has_mutex != MINI_OS_FALSE)
                m_irq = mini_os_mutex_lock_enter();
            if (wlock != MINI_OS_NULL)
                w_irq = mini_os_lock_enter(wlock);
            a_irq = mini_os_sched_lock_enter_all();
            (void)mini_os_wheel_pop_one_classic_locked(cpu, slot, now, MINI_OS_TRUE, wlock, has_mutex);
            mini_os_sched_lock_exit_all(a_irq);
            if (wlock != MINI_OS_NULL)
                mini_os_lock_exit(wlock, w_irq);
            if (has_mutex != MINI_OS_FALSE)
                mini_os_mutex_lock_exit(m_irq);
            *sched_irq = mini_os_sched_lock_enter_core(core);
            continue;
        }
#endif
        (void)mini_os_wheel_pop_one_classic_locked(cpu, slot, now, MINI_OS_FALSE, MINI_OS_NULL, MINI_OS_FALSE);
    }

    for (node = cpu->wheel[slot].next; node != &cpu->wheel[slot]; node = node->next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, list_node);

        if (thread->round > 0)
            thread->round--;
    }
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

mini_os_err_t mini_os_wheel_insert(mini_os_thread_t* thread, mini_os_uint32_t ticks)
{
    mini_os_cpu_sched_t* cpu;
#if MINI_OS_TICK_WHEEL_OPT
    mini_os_uint32_t slot;
    mini_os_uint32_t expire;
    mini_os_list_t*  head;

    if (thread == MINI_OS_NULL || ticks == 0u)
        return MINI_OS_ERR_INVAL;

    cpu = mini_os_cpu_sched_of(thread);
    {
        mini_os_uint32_t now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);

        expire = now + ticks;
        slot = mini_os_wheel_mod31(expire);
    }

    thread->expire_tick = expire;
    thread->wheel_slot = (mini_os_uint8_t)slot;
    thread->state = MINI_OS_THREAD_STATE_BLOCKED;

    head = &cpu->wheel[slot];
    if (mini_os_list_is_empty(head))
    {
        (void)mini_os_list_tail(&thread->list_node, head);
        cpu->wheel_min_expire[slot] = expire;
        cpu->wheel_bitmap |= (1u << slot);
    }
    else if ((mini_os_int32_t)(expire - cpu->wheel_min_expire[slot]) < 0)
    {
        (void)mini_os_list_head(&thread->list_node, head);
        cpu->wheel_min_expire[slot] = expire;
    }
    else
    {
        mini_os_thread_t* tail = mini_os_container_of(head->prev, mini_os_thread_t, list_node);

        if ((mini_os_int32_t)(expire - tail->expire_tick) >= 0)
        {
            (void)mini_os_list_tail(&thread->list_node, head);
        }
        else
        {
            mini_os_list_t* pos;

            if ((mini_os_uint32_t)(expire - cpu->wheel_min_expire[slot]) <= (mini_os_uint32_t)(tail->expire_tick - expire))
            {
                for (pos = head->next->next; pos != head; pos = pos->next)
                {
                    mini_os_thread_t* cur = mini_os_container_of(pos, mini_os_thread_t, list_node);

                    if ((mini_os_int32_t)(expire - cur->expire_tick) < 0)
                        break;
                }
                (void)mini_os_list_add(pos, pos->prev, &thread->list_node);
            }
            else
            {
                for (pos = head->prev->prev; pos != head; pos = pos->prev)
                {
                    mini_os_thread_t* cur = mini_os_container_of(pos, mini_os_thread_t, list_node);

                    if ((mini_os_int32_t)(expire - cur->expire_tick) >= 0)
                        break;
                }
                (void)mini_os_list_add(pos->next, pos, &thread->list_node);
            }
        }
    }

    if (cpu->wheel_nearest_valid == MINI_OS_FALSE)
    {
        cpu->wheel_nearest_expire = expire;
        cpu->wheel_nearest_valid = MINI_OS_TRUE;
        cpu->wheel_nearest_dirty = MINI_OS_FALSE;
    }
    else if (cpu->wheel_nearest_dirty == MINI_OS_FALSE && (mini_os_int32_t)(expire - cpu->wheel_nearest_expire) < 0)
    {
        cpu->wheel_nearest_expire = expire;
    }
    return MINI_OS_OK;
#else
    mini_os_uint32_t slot, round;

    if (thread == MINI_OS_NULL || ticks == 0u)
        return MINI_OS_ERR_INVAL;

    cpu = mini_os_cpu_sched_of(thread);
    slot = (MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE) + ticks) & MINI_OS_TICK_WHEEL_MASK;
    round = (ticks - 1u) >> (MINI_OS_CTZ(MINI_OS_TICK_WHEEL));

    thread->round = round;
    thread->wheel_slot = (mini_os_uint8_t)slot;
    thread->state = MINI_OS_THREAD_STATE_BLOCKED;
    mini_os_list_tail(&thread->list_node, &cpu->wheel[slot]);
    return MINI_OS_OK;
#endif
}

mini_os_uint32_t mini_os_wheel_remain(mini_os_thread_t* thread)
{
#if MINI_OS_TICK_WHEEL_OPT
    if (thread == MINI_OS_NULL || thread->wheel_slot >= MINI_OS_TICK_WHEEL)
        return 0u;
    return mini_os_tick_until(thread->expire_tick);
#else
    mini_os_uint32_t cur_slot;
    mini_os_uint32_t remain;

    if (thread == MINI_OS_NULL || thread->wheel_slot >= MINI_OS_TICK_WHEEL)
        return 0u;
    cur_slot = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE) & MINI_OS_TICK_WHEEL_MASK;
    remain = ((mini_os_uint32_t)thread->wheel_slot - cur_slot) & MINI_OS_TICK_WHEEL_MASK;
    if (remain == 0u)
        remain = MINI_OS_TICK_WHEEL; /* zero slot distance = full revolution (matches ticks - 1 round formula) */
    return remain + thread->round * MINI_OS_TICK_WHEEL;
#endif
}

void mini_os_schedule_delay(mini_os_uint32_t ticks)
{
    mini_os_uint32_t core;
    mini_os_irq_t    irq_level;

    if (mini_os_current_thread == MINI_OS_NULL || ticks == 0u)
        return;
    core = mini_os_cpu_id();
    irq_level = mini_os_sched_lock_enter_core(core);

    mini_os_remove_thread_from_ready_running_list(mini_os_current_thread);
    mini_os_wheel_insert(mini_os_current_thread, ticks);

    mini_os_sched_lock_exit_core(core, irq_level);
    mini_os_schedule_yield();
}

static mini_os_bool_t mini_os_sync_waiter_outranks(const mini_os_thread_t* a, const mini_os_thread_t* b)
{
#if MINI_OS_THREAD_DEADLINE
    mini_os_bool_t a_dl_sched = mini_os_dl_scheduled(a);
    mini_os_bool_t b_dl_sched = mini_os_dl_scheduled(b);

    if (a_dl_sched != b_dl_sched)
        return a_dl_sched;
    if (a_dl_sched != MINI_OS_FALSE)
    {
        mini_os_tick_t a_dl = mini_os_thread_effective_deadline(a);
        mini_os_tick_t b_dl = mini_os_thread_effective_deadline(b);

        if (a_dl == 0 || b_dl == 0)
            return (mini_os_bool_t)(a_dl != 0 && b_dl == 0);
        return mini_os_deadline_before(a_dl, b_dl);
    }
#endif
    if (a->priority != b->priority)
        return (mini_os_bool_t)(a->priority < b->priority);
#if MINI_OS_THREAD_EDF
    {
        mini_os_tick_t a_dl = mini_os_thread_effective_deadline(a);
        mini_os_tick_t b_dl = mini_os_thread_effective_deadline(b);

        if (a_dl != 0 && b_dl == 0)
            return MINI_OS_TRUE;
        if (a_dl != 0 && b_dl != 0)
            return mini_os_deadline_before(a_dl, b_dl);
    }
#endif
    return MINI_OS_FALSE;
}

void mini_os_sync_wait_insert_ranked(mini_os_list_t* wait_list, mini_os_thread_t* waiter)
{
    mini_os_list_t* node;

    if (wait_list->next == wait_list ||
        mini_os_sync_waiter_outranks(waiter, mini_os_container_of(wait_list->prev, mini_os_thread_t, wait_node)) == MINI_OS_FALSE)
    {
        mini_os_list_tail(&waiter->wait_node, wait_list);
        return;
    }
    for (node = wait_list->next; node != wait_list; node = node->next)
    {
        mini_os_thread_t* peer = mini_os_container_of(node, mini_os_thread_t, wait_node);

        if (mini_os_sync_waiter_outranks(waiter, peer) != MINI_OS_FALSE)
            break;
    }
    (void)mini_os_list_add(node, node->prev, &waiter->wait_node);
}

mini_os_err_t mini_os_sync_wait_park_ex(mini_os_list_t* wait_list, mini_os_uint32_t wait_mask, mini_os_tick_t timeout_tick, mini_os_irq_t irq_level, mini_os_obj_t* wait_obj, void* wait_storage, void* wait_aux_free, mini_os_size_t wait_size,
                                        mini_os_bool_t* out_ref_held)
{
    mini_os_thread_t* current;
    mini_os_uint32_t  core;
    mini_os_bool_t    status;
    mini_os_bool_t    held;
    mini_os_irq_t     sched_irq;
    mini_os_irq_t     irq;

    if (wait_list == MINI_OS_NULL || timeout_tick == 0 || mini_os_current_thread == MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(wait_obj, irq_level);
        return MINI_OS_ERR_INVAL;
    }

    /* Park inside caller's wait lock (Level 3 -> Level 4) via wait_node and time wheel. */
    current = mini_os_current_thread;
    core = (mini_os_uint32_t)current->core_id;
    current->wait_list = wait_list;
#if MINI_OS_SMP
    current->wait_lock = mini_os_wait_lock_of(wait_obj);
#endif
#if MINI_OS_EVENT
    current->wait_mask = wait_mask;
#else
    (void)wait_mask;
#endif
    current->wait_status = MINI_OS_SYNC_WAKE_TIMEOUT;
    mini_os_sync_wait_ref_push_ex(current, wait_obj, wait_storage, wait_aux_free, wait_size);
    if (current->wait_mutex != MINI_OS_NULL)
        mini_os_sync_wait_insert_ranked(wait_list, current);
    else
        mini_os_list_tail(&current->wait_node, wait_list);

    sched_irq = mini_os_sched_lock_enter_core(core);
    (void)mini_os_remove_thread_from_ready_running_list(current);
    current->state = MINI_OS_THREAD_STATE_BLOCKED;
    if (timeout_tick != (mini_os_tick_t)-1)
    {
        (void)mini_os_wheel_insert(current, (mini_os_uint32_t)timeout_tick);
    }
    mini_os_sched_lock_exit_core(core, sched_irq);
    mini_os_wait_lock_exit(wait_obj, irq_level);
    (void)mini_os_schedule_yield();

    irq = mini_os_wait_lock_enter(wait_obj);
    status = current->wait_status;
    current->wait_status = MINI_OS_SYNC_WAKE_OK;
#if MINI_OS_SMP
    current->wait_lock = MINI_OS_NULL;
#endif
    held = mini_os_sync_wait_ref_pop(current);
    mini_os_wait_lock_exit(wait_obj, irq);

    if (out_ref_held != MINI_OS_NULL)
        *out_ref_held = held;
    if (status == MINI_OS_SYNC_WAKE_DEAD)
        return MINI_OS_ERR_DEAD;
    return (status != MINI_OS_SYNC_WAKE_TIMEOUT) ? MINI_OS_OK : MINI_OS_ERR_TIMEOUT;
}

mini_os_err_t mini_os_sync_wait_park(mini_os_list_t* wait_list, mini_os_uint32_t wait_mask, mini_os_tick_t timeout_tick, mini_os_irq_t irq_level, mini_os_obj_t* wait_obj, void* wait_storage, mini_os_size_t wait_size)
{
    return mini_os_sync_wait_park_ex(wait_list, wait_mask, timeout_tick, irq_level, wait_obj, wait_storage, MINI_OS_NULL, wait_size, MINI_OS_NULL);
}

void mini_os_sync_wait_ref_push_ex(mini_os_thread_t* thread, mini_os_obj_t* obj, void* storage, void* aux_free, mini_os_size_t size)
{
    if (thread == MINI_OS_NULL || thread->wait_ref_depth >= (mini_os_uint8_t)MINI_OS_THREAD_WAIT_REF_MAX)
        return;

    thread->wait_refs[thread->wait_ref_depth].obj = obj;
    thread->wait_refs[thread->wait_ref_depth].storage = storage;
    thread->wait_refs[thread->wait_ref_depth].aux_free = aux_free;
    thread->wait_refs[thread->wait_ref_depth].size = size;
    thread->wait_ref_depth = (mini_os_uint8_t)(thread->wait_ref_depth + 1u);
}

void mini_os_sync_wait_ref_push(mini_os_thread_t* thread, mini_os_obj_t* obj, void* storage, mini_os_size_t size)
{
    mini_os_sync_wait_ref_push_ex(thread, obj, storage, MINI_OS_NULL, size);
}

mini_os_bool_t mini_os_sync_wait_ref_pop(mini_os_thread_t* thread)
{
    mini_os_obj_t* obj;

    if (thread == MINI_OS_NULL || thread->wait_ref_depth == 0u)
        return MINI_OS_FALSE;
    thread->wait_ref_depth = (mini_os_uint8_t)(thread->wait_ref_depth - 1u);
    obj = thread->wait_refs[thread->wait_ref_depth].obj;
    thread->wait_refs[thread->wait_ref_depth].obj = MINI_OS_NULL;
    return (obj != MINI_OS_NULL) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

void mini_os_sync_wait_ref_detach(mini_os_thread_t* thread, mini_os_obj_t* obj)
{
    mini_os_uint8_t i;

    if (thread == MINI_OS_NULL || obj == MINI_OS_NULL)
        return;
    for (i = 0u; i < thread->wait_ref_depth; i++)
    {
        if (thread->wait_refs[i].obj == obj)
        {
            if (obj->obj_ref > 0u)
                obj->obj_ref = (mini_os_uint8_t)(obj->obj_ref - 1u);
            thread->wait_refs[i].obj = MINI_OS_NULL;
        }
    }
}

void mini_os_sync_wait_ref_suspend_release(mini_os_thread_t* thread)
{
    mini_os_uint8_t i;

    if (thread == MINI_OS_NULL)
        return;
    for (i = thread->wait_ref_depth; i > 0u; i--)
    {
        mini_os_wait_ref_t* ref = &thread->wait_refs[i - 1u];
        mini_os_obj_t*      obj = ref->obj;

        if (obj != MINI_OS_NULL)
        {
            ref->obj = MINI_OS_NULL;
            mini_os_obj_release_ex(obj, ref->storage, ref->aux_free, ref->size);
        }
    }
}

void mini_os_sync_wait_ref_drop_all(mini_os_thread_t* thread)
{
    while (thread != MINI_OS_NULL && thread->wait_ref_depth > 0u)
    {
        mini_os_wait_ref_t* ref = &thread->wait_refs[thread->wait_ref_depth - 1u];
        mini_os_obj_t*      obj = ref->obj;

        thread->wait_ref_depth = (mini_os_uint8_t)(thread->wait_ref_depth - 1u);
        ref->obj = MINI_OS_NULL;
        if (obj != MINI_OS_NULL)
            mini_os_obj_release_ex(obj, ref->storage, ref->aux_free, ref->size);
    }
}

void mini_os_sync_wake_thread(mini_os_thread_t* thread, mini_os_bool_t succeeded)
{
    mini_os_uint32_t dst_core;
    mini_os_irq_t    sched_irq;

    mini_os_list_remove(&thread->wait_node);
    thread->wait_list = MINI_OS_NULL;
#if MINI_OS_SMP
    thread->wait_lock = MINI_OS_NULL;
#endif
    thread->wait_status = succeeded;

#if MINI_OS_SMP
    for (;;)
    {
        mini_os_uint32_t  core;
        mini_os_thread_t* src_cur;
        mini_os_bool_t    can_stay_local;

        core = (mini_os_uint32_t)MINI_OS_ATOMIC_LOAD(&thread->core_id, MINI_OS_ACQUIRE);
        sched_irq = mini_os_sched_lock_enter_core(core);
        if ((mini_os_uint32_t)thread->core_id != core)
        {
            mini_os_sched_lock_exit_core(core, sched_irq);
            continue;
        }
        src_cur = mini_os_current_threads[core];
        can_stay_local = (mini_os_bool_t)((thread->cpu_affinity & (1u << core)) != 0u &&
                                          (mini_os_smp_online_mask() <= 1u || src_cur == MINI_OS_NULL ||
                                           src_cur->priority >= (mini_os_uint8_t)(MINI_OS_PRIORITY - 1) ||
#if MINI_OS_THREAD_DEADLINE
                                           (thread->sched_policy != MINI_OS_SCHED_DEADLINE && src_cur->sched_policy != MINI_OS_SCHED_DEADLINE &&
                                            thread->priority < src_cur->priority)
#else
                                           (thread->priority < src_cur->priority)
#endif
                                          ));
        if (can_stay_local == MINI_OS_FALSE)
        {
            mini_os_sched_lock_exit_core(core, sched_irq);
            break;
        }
        if (thread->wheel_slot < MINI_OS_TICK_WHEEL)
            (void)mini_os_wheel_remove(thread);
        (void)mini_os_add_thread_to_ready_running_list(thread);
        dst_core = (mini_os_uint32_t)thread->core_id;
        mini_os_sched_lock_exit_core(core, sched_irq);
        if (dst_core != mini_os_cpu_id())
            mini_os_schedule_preempt_core(dst_core);
        return;
    }
#endif

    sched_irq = mini_os_sched_lock_enter_all();
    if (thread->wheel_slot < MINI_OS_TICK_WHEEL)
        (void)mini_os_wheel_remove(thread);
#if MINI_OS_SMP
    mini_os_smp_try_push_locked(thread);
#endif
    (void)mini_os_add_thread_to_ready_running_list(thread);
    dst_core = (mini_os_uint32_t)thread->core_id;
    mini_os_sched_lock_exit_all(sched_irq);
#if MINI_OS_SMP
    if (dst_core != mini_os_cpu_id())
        mini_os_schedule_preempt_core(dst_core);
#else
    (void)dst_core;
#endif
}

#if MINI_OS_SMP
/* Check core migration eligibility; mandatory=TRUE ignores load-balance cooldown and thresholds. */
static mini_os_bool_t mini_os_smp_can_migrate_core_locked(const mini_os_thread_t* thread, mini_os_uint32_t src_core, mini_os_uint32_t dst_core, mini_os_bool_t mandatory)
{
    const mini_os_cpu_sched_t* src_cpu;
    const mini_os_cpu_sched_t* dst_cpu;

    if (thread == MINI_OS_NULL || src_core == dst_core || dst_core >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_FALSE;
    if (thread->on_cpu != MINI_OS_FALSE || thread->priority >= (mini_os_uint8_t)(MINI_OS_PRIORITY - 1))
        return MINI_OS_FALSE;
    if ((thread->cpu_affinity & (1u << dst_core)) == 0u)
        return MINI_OS_FALSE;

    src_cpu = &g_cpu_sched[src_core];
    dst_cpu = &g_cpu_sched[dst_core];
    (void)src_cpu;
    (void)dst_cpu;

    if (mandatory == MINI_OS_FALSE)
    {
        if (MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS > 0u && thread->has_migrated != MINI_OS_FALSE)
        {
            if ((mini_os_int32_t)(g_global_tick - thread->last_migrate_tick) < (mini_os_int32_t)MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS)
                return MINI_OS_FALSE;
        }
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        /* Do not auto-migrate mutex PI-promoted non-DL holders mid-inheritance. */
        if (thread->sched_policy != MINI_OS_SCHED_DEADLINE && thread->dl_deadline_inherit != 0)
            return MINI_OS_FALSE;
#endif
    }
#if MINI_OS_THREAD_DEADLINE
    if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
    {
        mini_os_uint64_t task_bw;

        if (mandatory == MINI_OS_FALSE)
        {
            mini_os_uint64_t min_bw;

            if (MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT >= 100u || thread->dl_period <= 0)
                return MINI_OS_FALSE;
            min_bw = ((mini_os_uint64_t)MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT * (mini_os_uint64_t)MINI_OS_DL_BW_SCALE) / 100u;
            if (src_cpu->dl_this_bw < min_bw)
                return MINI_OS_FALSE;
        }
        task_bw = mini_os_dl_bw_of(thread->dl_run_time, (mini_os_tick_t)thread->dl_period);
        if (dst_cpu->dl_this_bw + task_bw > (mini_os_uint64_t)MINI_OS_DL_BW_MAX)
            return MINI_OS_FALSE;
        if (mandatory == MINI_OS_FALSE && dst_cpu->dl_this_bw + task_bw >= src_cpu->dl_this_bw)
            return MINI_OS_FALSE;
    }
#endif
    return MINI_OS_TRUE;
}

static mini_os_bool_t mini_os_smp_can_auto_migrate_locked(const mini_os_thread_t* thread, mini_os_uint32_t src_core, mini_os_uint32_t dst_core)
{
    return mini_os_smp_can_migrate_core_locked(thread, src_core, dst_core, MINI_OS_FALSE);
}

/* Push waking thread to an idle or less-loaded core, or evict immediately off a forbidden core. */
static void mini_os_smp_try_push_locked(mini_os_thread_t* thread)
{
    mini_os_uint32_t  src_core;
    mini_os_thread_t* src_cur;
    mini_os_uint32_t  best_core;
    mini_os_bool_t    best_is_idle = MINI_OS_FALSE;
    mini_os_bool_t    must_evict;
    mini_os_uint32_t  online_mask;
    mini_os_uint32_t  c;

    if (thread == MINI_OS_NULL)
        return;
    src_core = (mini_os_uint32_t)thread->core_id;
    src_cur = mini_os_current_threads[src_core];
    online_mask = mini_os_smp_online_mask();
    must_evict = (mini_os_bool_t)((thread->cpu_affinity & (1u << src_core)) == 0u);

    /* Prefer owning core only when it remains permitted by cpu_affinity. */
    if (must_evict == MINI_OS_FALSE)
    {
        if (src_cur == MINI_OS_NULL || src_cur->priority >= (mini_os_uint8_t)(MINI_OS_PRIORITY - 1))
            return;
#if MINI_OS_THREAD_DEADLINE
        if (thread->sched_policy != MINI_OS_SCHED_DEADLINE && src_cur->sched_policy != MINI_OS_SCHED_DEADLINE && thread->priority < src_cur->priority)
            return;
#else
        if (thread->priority < src_cur->priority)
            return;
#endif
    }

    best_core = src_core;
    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        mini_os_thread_t* dst_cur;
        mini_os_bool_t    dst_idle;

        if (c == src_core || (online_mask & (1u << c)) == 0u ||
            mini_os_smp_can_migrate_core_locked(thread, src_core, c, must_evict) == MINI_OS_FALSE)
            continue;
        dst_cur = mini_os_current_threads[c];
        dst_idle = (mini_os_bool_t)(dst_cur == MINI_OS_NULL || dst_cur->priority >= (mini_os_uint8_t)(MINI_OS_PRIORITY - 1));
        if (dst_idle != MINI_OS_FALSE)
        {
            best_core = c;
            best_is_idle = MINI_OS_TRUE;
            break;
        }
#if MINI_OS_THREAD_DEADLINE
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
        {
            if (best_core == src_core || g_cpu_sched[c].dl_this_bw < g_cpu_sched[best_core].dl_this_bw)
                best_core = c;
        }
        else if (must_evict != MINI_OS_FALSE || (dst_cur->sched_policy != MINI_OS_SCHED_DEADLINE && thread->priority < dst_cur->priority))
#else
        if (must_evict != MINI_OS_FALSE || thread->priority < dst_cur->priority)
#endif
        {
            if (best_is_idle == MINI_OS_FALSE &&
                (best_core == src_core || dst_cur->priority > mini_os_current_threads[best_core]->priority))
                best_core = c;
        }
    }

    if (best_core != src_core)
        (void)mini_os_schedule_migrate_locked(thread, best_core, (must_evict == MINI_OS_FALSE) ? MINI_OS_TRUE : MINI_OS_FALSE);
}
#endif /* MINI_OS_SMP */

mini_os_bool_t mini_os_schedule_idle_pull(void)
{
#if MINI_OS_SMP
    mini_os_irq_t        irq;
    mini_os_uint32_t     self = mini_os_cpu_id();
    mini_os_cpu_sched_t* self_cpu = &g_cpu_sched[self];
    mini_os_uint32_t     c;
    mini_os_thread_t*    stolen = MINI_OS_NULL;
    mini_os_bool_t       cand_steal = MINI_OS_FALSE;

    /* Lockless pre-scan: avoid freezing all cores when no peer has stealable surplus. */
    if (MINI_OS_ATOMIC_LOAD(&self_cpu->runnable_count, MINI_OS_RELAXED) > 0u)
        return MINI_OS_FALSE;
    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        mini_os_uint32_t cnt;

        if (c == self)
            continue;
        cnt = MINI_OS_ATOMIC_LOAD(&g_cpu_sched[c].runnable_count, MINI_OS_RELAXED);
        if (cnt > 1u)
        {
            cand_steal = MINI_OS_TRUE;
            break;
        }
        if (cnt == 1u)
        {
            mini_os_thread_t* cur_c = MINI_OS_ATOMIC_LOAD(&mini_os_current_threads[c], MINI_OS_RELAXED);

            if (cur_c == MINI_OS_NULL || cur_c->priority >= (mini_os_uint8_t)(MINI_OS_PRIORITY - 1))
            {
                cand_steal = MINI_OS_TRUE;
                break;
            }
        }
    }
    if (cand_steal == MINI_OS_FALSE)
        return MINI_OS_FALSE;

    irq = mini_os_sched_lock_enter_all();

#if MINI_OS_THREAD_DEADLINE
    if (mini_os_list_is_empty(&self_cpu->dl_ready_list) == MINI_OS_FALSE)
    {
        mini_os_sched_lock_exit_all(irq);
        return MINI_OS_FALSE;
    }
#endif
    if (mini_os_cpu_highest_priority(self_cpu) < (mini_os_uint8_t)(MINI_OS_PRIORITY - 1))
    {
        mini_os_sched_lock_exit_all(irq);
        return MINI_OS_FALSE;
    }

    {
        const mini_os_uint32_t non_idle_mask = (1u << (MINI_OS_PRIORITY - 1)) - 1u;
        mini_os_uint32_t       off;

        for (off = 1u; off < (mini_os_uint32_t)MINI_OS_CPU_NUM && stolen == MINI_OS_NULL; off++)
        {
            mini_os_cpu_sched_t* src_cpu;
            mini_os_thread_t*    src_cur;
            mini_os_uint32_t     bmp;

            c = self + off;
            if (c >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
                c -= (mini_os_uint32_t)MINI_OS_CPU_NUM;
            src_cpu = &g_cpu_sched[c];
            src_cur = mini_os_current_threads[c];

            if (src_cpu->runnable_count == 0u ||
                (src_cur != MINI_OS_NULL && src_cur->priority < (mini_os_uint8_t)(MINI_OS_PRIORITY - 1) && src_cpu->runnable_count <= 1u))
                continue;

#if MINI_OS_THREAD_DEADLINE
            {
                mini_os_list_t* node;

                for (node = src_cpu->dl_ready_list.next; node != &src_cpu->dl_ready_list; node = node->next)
                {
                    mini_os_thread_t* cand = mini_os_container_of(node, mini_os_thread_t, list_node);

                    if (cand != src_cur && mini_os_smp_can_auto_migrate_locked(cand, c, self) != MINI_OS_FALSE)
                    {
                        stolen = cand;
                        break;
                    }
                }
                if (stolen != MINI_OS_NULL)
                    break;
            }
#endif
            bmp = src_cpu->priority & non_idle_mask;
            while (bmp != 0u)
            {
                mini_os_uint32_t p = (mini_os_uint32_t)MINI_OS_CTZ(bmp);
                mini_os_list_t*  node;

                bmp &= (bmp - 1u);
                for (node = src_cpu->ready_running_list[p].next; node != &src_cpu->ready_running_list[p]; node = node->next)
                {
                    mini_os_thread_t* cand = mini_os_container_of(node, mini_os_thread_t, list_node);

                    if (cand != src_cur && mini_os_smp_can_auto_migrate_locked(cand, c, self) != MINI_OS_FALSE)
                    {
                        stolen = cand;
                        break;
                    }
                }
                if (stolen != MINI_OS_NULL)
                    break;
            }
        }
    }

    if (stolen != MINI_OS_NULL && mini_os_schedule_migrate_locked(stolen, self, MINI_OS_TRUE) == MINI_OS_OK)
    {
        mini_os_sched_lock_exit_all(irq);
        return MINI_OS_TRUE;
    }
    mini_os_sched_lock_exit_all(irq);
#endif
    return MINI_OS_FALSE;
}

mini_os_bool_t mini_os_sync_wake_one(mini_os_list_t* wait_list)
{
    mini_os_thread_t* thread;

    if (wait_list == MINI_OS_NULL || mini_os_list_is_empty(wait_list))
        return MINI_OS_FALSE;
    thread = mini_os_container_of(wait_list->next, mini_os_thread_t, wait_node);
    mini_os_sync_wake_thread(thread, MINI_OS_SYNC_WAKE_OK);
    return MINI_OS_TRUE;
}

mini_os_bool_t mini_os_sync_wake_all(mini_os_list_t* wait_list, mini_os_bool_t succeeded)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;

    for (node = wait_list->next; node != wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
        mini_os_sync_wake_thread(thread, succeeded);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

mini_os_bool_t mini_os_sync_kill_wait_list(mini_os_obj_t* obj, mini_os_list_t* wait_list, mini_os_bool_t detach_static, mini_os_bool_t wake_code)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;

    for (node = wait_list->next; node != wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
#if MINI_OS_EVENT
        thread->wait_mask = 0u;
#endif
        if (detach_static != MINI_OS_FALSE)
            mini_os_sync_wait_ref_detach(thread, obj);
        mini_os_sync_wake_thread(thread, wake_code);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

#if MINI_OS_TIME_SLICE
/* Charge running NORMAL thread's quantum; refill and yield on expiry. Caller holds IRQ lock. */
static void mini_os_tick_slice_decrement(mini_os_cpu_sched_t* cpu)
{
    mini_os_thread_t* current_thread = mini_os_current_thread;

    if (current_thread == MINI_OS_NULL || current_thread->init_tick_num == 0)
        return;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    if (current_thread->sched_policy != MINI_OS_SCHED_NORMAL || current_thread->dl_deadline_inherit != 0)
        return;
#endif
    if (current_thread->remain_tick > 0)
        current_thread->remain_tick--;
    if (current_thread->remain_tick == 0)
    {
        mini_os_list_t* head = &cpu->ready_running_list[current_thread->priority];

        current_thread->remain_tick = current_thread->init_tick_num;
        /* Rotate only when a same-priority peer is linked; a lone thread keeps running without a PendSV. */
        if (current_thread->priority < (mini_os_uint8_t)MINI_OS_PRIORITY && current_thread->list_node.next != &current_thread->list_node &&
            (current_thread->list_node.next != head || current_thread->list_node.prev != head))
            mini_os_yield_trigger();
    }
}
#endif

static void mini_os_global_tick_advance_locked(mini_os_uint32_t delta)
{
    mini_os_irq_t    tick_irq = mini_os_lock_enter(&s_tick_lock);
    mini_os_uint32_t prev = g_global_tick;
    mini_os_uint32_t next = prev + delta;

    MINI_OS_ATOMIC_STORE(&g_global_tick, next, MINI_OS_RELEASE);
#if MINI_OS_LONG_TIME
    if (next < prev)
        g_global_tick_overflow++;
#else
    (void)prev;
#endif
    mini_os_lock_exit(&s_tick_lock, tick_irq);
}

static void mini_os_tick_core_locked(mini_os_uint32_t core, mini_os_bool_t advance_global, mini_os_irq_t* sched_irq)
{
    if (advance_global != MINI_OS_FALSE)
        mini_os_global_tick_advance_locked(1u);
    mini_os_tick_decrement_safe(core, sched_irq);
#if MINI_OS_TIME_SLICE
    mini_os_tick_slice_decrement(&g_cpu_sched[core]);
#endif
#if MINI_OS_THREAD_DEADLINE
    {
        mini_os_cpu_sched_t* cpu = &g_cpu_sched[core];

        /* Replenish due periods after g_global_tick advances so DL helpers see updated now. */
        mini_os_dl_replenish_due(cpu);
        mini_os_dl_tick_decrement(cpu, mini_os_current_thread);
    }
#endif
}

#if MINI_OS_TICKLESS_IDLE
static mini_os_uint32_t s_tickless_pending_ticks = 0u;
#endif

void mini_os_systick_handler(void)
{
    mini_os_uint32_t core;
    mini_os_irq_t    irq_level;
    mini_os_bool_t   is_primary;

#if MINI_OS_TICKLESS_IDLE
    {
        mini_os_uint32_t primask = mini_os_primask_save();
        mini_os_uint32_t pending = s_tickless_pending_ticks;

        if (pending > 0u)
        {
            s_tickless_pending_ticks = 0u;
            mini_os_primask_restore(primask);
            mini_os_tickless_step(pending);
            return;
        }
        mini_os_primask_restore(primask);
    }
#endif

    core = mini_os_cpu_id();
    irq_level = mini_os_sched_lock_enter_core(core);
    is_primary = (mini_os_bool_t)(core == 0u);

    mini_os_tick_core_locked(core, is_primary, &irq_level);
    mini_os_sched_lock_exit_core(core, irq_level);

#if MINI_OS_TIMER
    if (is_primary != MINI_OS_FALSE)
        mini_os_timer_tick();
#endif

#if MINI_OS_SMP && !MINI_OS_SMP_PER_CORE_SYSTICK
    if (is_primary != MINI_OS_FALSE)
    {
        mini_os_uint32_t mask = mini_os_smp_online_mask();
        mini_os_uint32_t c;

        for (c = 1u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
        {
            if ((mask & (1u << c)) != 0u)
                (void)mini_os_ipi_send(c, MINI_OS_IPI_OP_TICK);
        }
    }
#endif

    (void)mini_os_schedule_yield_isr();
}

#if MINI_OS_TICK_WHEEL_OPT
#if MINI_OS_THREAD_DEADLINE
/* Return ticks until earliest live SCHED_DEADLINE period boundary on cpu (MINI_OS_UINT32_MAX if none). Caller holds core sched lock. */
static mini_os_uint32_t mini_os_dl_next_deadline_delta_locked(const mini_os_cpu_sched_t* cpu, mini_os_uint32_t now)
{
    const mini_os_list_t* node;
    mini_os_uint32_t      best = MINI_OS_UINT32_MAX;

    for (node = cpu->dl_all_list.next; node != &cpu->dl_all_list; node = node->next)
    {
        const mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, dl_all_node);
        mini_os_int32_t         diff;
        mini_os_uint32_t        rem;

        if (thread->sched_policy != MINI_OS_SCHED_DEADLINE ||
            thread->state == MINI_OS_THREAD_STATE_INVALID || thread->state == MINI_OS_THREAD_STATE_TERMINATED)
            continue;
        diff = (mini_os_int32_t)(thread->dl_deadline_time - (mini_os_tick_t)now);
        rem = (diff <= 0) ? 0u : (mini_os_uint32_t)diff;
        if (rem < best)
            best = rem;
    }
    return best;
}
#endif

mini_os_uint32_t mini_os_tickless_next_delta(void)
{
    mini_os_uint32_t     core = mini_os_cpu_id();
    mini_os_irq_t        irq = mini_os_sched_lock_enter_core(core);
    mini_os_cpu_sched_t* cpu = &g_cpu_sched[core];
    mini_os_uint32_t     now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_uint32_t     delta = mini_os_wheel_next_expire_delta_locked(cpu, now);

#if MINI_OS_THREAD_DEADLINE
    {
        mini_os_uint32_t dl_delta = mini_os_dl_next_deadline_delta_locked(cpu, now);

        if (dl_delta < delta)
            delta = dl_delta;
    }
#endif

    mini_os_sched_lock_exit_core(core, irq);

#if MINI_OS_TIMER
    if (core == 0u)
    {
        mini_os_uint32_t t_delta = mini_os_timer_next_expire_delta();

        if (t_delta < delta)
            delta = t_delta;
    }
#endif
    return delta;
}

void mini_os_tickless_step(mini_os_uint32_t elapsed_ticks)
{
    mini_os_irq_t    irq;
    mini_os_uint32_t core;
    mini_os_bool_t   is_primary;
    mini_os_uint32_t now;

    if (elapsed_ticks == 0u)
        return;

    core = mini_os_cpu_id();
    irq = mini_os_sched_lock_enter_core(core);
    is_primary = (mini_os_bool_t)(core == 0u);
    if (is_primary != MINI_OS_FALSE)
        mini_os_global_tick_advance_locked(elapsed_ticks);
    now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);

    mini_os_wheel_process_due_locked(core, now, &irq);

#if MINI_OS_THREAD_DEADLINE
    mini_os_dl_replenish_due(&g_cpu_sched[core]);
#endif
    mini_os_sched_lock_exit_core(core, irq);

#if MINI_OS_TIMER
    if (is_primary != MINI_OS_FALSE)
        mini_os_timer_tick_advance(elapsed_ticks);
#endif

    (void)mini_os_schedule_yield_isr();
}

#if MINI_OS_TICKLESS_IDLE
static mini_os_uint32_t        s_systick_reload_cycles = 0u;
static mini_os_uint32_t        s_subtick_cycles = 0u;
static mini_os_atomic_uint32_t s_lp_wake_locks = 0u;
static mini_os_lp_ops_t        s_lp_ops = {MINI_OS_NULL, MINI_OS_NULL, MINI_OS_NULL};
static mini_os_lp_stats_t      s_lp_stats = {0u, 0u, 0u, 0u, 0u};

/* Commit post-sleep clock restore and defer tickless advance to genuine SysTick ISR context. */
static void mini_os_tickless_finish_sleep(mini_os_uint32_t elapsed, mini_os_uint32_t primask)
{
    s_lp_stats.total_slept_ticks += elapsed;
    mini_os_lp_exit_sleep(elapsed);
    if (elapsed > 0u)
    {
        s_tickless_pending_ticks += elapsed;
        MINI_OS_SCB_ICSR = MINI_OS_SCB_ICSR_PENDSTSET;
    }
    mini_os_primask_restore(primask);
}

mini_os_err_t mini_os_lp_set_ops(const mini_os_lp_ops_t* ops)
{
    mini_os_uint32_t primask = mini_os_primask_save();

    if (ops != MINI_OS_NULL)
        s_lp_ops = *ops;
    else
    {
        s_lp_ops.enter = MINI_OS_NULL;
        s_lp_ops.exit = MINI_OS_NULL;
        s_lp_ops.param = MINI_OS_NULL;
    }
    mini_os_primask_restore(primask);
    return MINI_OS_OK;
}

MINI_OS_WEAK mini_os_lp_sleep_result_t mini_os_lp_enter_sleep(mini_os_uint32_t expected_ticks, mini_os_uint32_t* out_elapsed_ticks)
{
    if (s_lp_ops.enter != MINI_OS_NULL)
        return s_lp_ops.enter(expected_ticks, out_elapsed_ticks, s_lp_ops.param);
    (void)expected_ticks;
    (void)out_elapsed_ticks;
    return MINI_OS_LP_SLEEP_FALLBACK;
}

MINI_OS_WEAK void mini_os_lp_exit_sleep(mini_os_uint32_t elapsed_ticks)
{
    if (s_lp_ops.exit != MINI_OS_NULL)
        s_lp_ops.exit(elapsed_ticks, s_lp_ops.param);
    else
        (void)elapsed_ticks;
}

mini_os_err_t mini_os_lp_wake_lock(void)
{
    mini_os_uint32_t cur = MINI_OS_ATOMIC_LOAD(&s_lp_wake_locks, MINI_OS_RELAXED);

    for (;;)
    {
        if (cur == MINI_OS_UINT32_MAX)
            return MINI_OS_ERR_NOMEM;
        if (MINI_OS_ATOMIC_CAS(&s_lp_wake_locks, &cur, cur + 1u, MINI_OS_ACQ_REL, MINI_OS_RELAXED))
            return MINI_OS_OK;
    }
}

mini_os_err_t mini_os_lp_wake_unlock(void)
{
    mini_os_uint32_t cur = MINI_OS_ATOMIC_LOAD(&s_lp_wake_locks, MINI_OS_RELAXED);

    for (;;)
    {
        if (cur == 0u)
            return MINI_OS_ERR_INVAL;
        if (MINI_OS_ATOMIC_CAS(&s_lp_wake_locks, &cur, cur - 1u, MINI_OS_ACQ_REL, MINI_OS_RELAXED))
            return MINI_OS_OK;
    }
}

mini_os_uint32_t mini_os_lp_wake_lock_count(void) { return MINI_OS_ATOMIC_LOAD(&s_lp_wake_locks, MINI_OS_ACQUIRE); }

mini_os_err_t mini_os_lp_get_stats(mini_os_lp_stats_t* out_stats)
{
    mini_os_uint32_t primask;

    if (out_stats == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    primask = mini_os_primask_save();
    *out_stats = s_lp_stats;
    mini_os_primask_restore(primask);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_lp_reset_stats(void)
{
    mini_os_uint32_t primask = mini_os_primask_save();

    s_lp_stats.tickless_entries = 0u;
    s_lp_stats.custom_entries = 0u;
    s_lp_stats.wfi_fallbacks = 0u;
    s_lp_stats.early_wakeups = 0u;
    s_lp_stats.total_slept_ticks = 0u;
    mini_os_primask_restore(primask);
    return MINI_OS_OK;
}

/* Single-core automatic Tickless low-power sleep invoked from Idle thread. */
void mini_os_tickless_idle_sleep(void)
{
    mini_os_uint32_t          primask = mini_os_primask_save();
    mini_os_cpu_sched_t*      cpu = &g_cpu_sched[0];
    mini_os_uint32_t          expected_ticks;
    mini_os_uint32_t          custom_elapsed = 0u;
    mini_os_lp_sleep_result_t res;
    mini_os_uint32_t          reload_1tick;
    mini_os_uint32_t          max_ticks;
    mini_os_uint32_t          sleep_ticks;
    mini_os_uint32_t          ctrl;
    mini_os_uint32_t          base_ctrl;
    mini_os_uint32_t          v_now;
    mini_os_uint32_t          sub_spent;
    mini_os_uint64_t          full_span;
    mini_os_uint64_t          credit;
    mini_os_uint32_t          target_cycles;
    mini_os_uint32_t          prog_reload;
    mini_os_uint32_t          comp;
    mini_os_uint32_t          wake_ctrl;
    mini_os_uint32_t          v_after;
    mini_os_uint32_t          elapsed = 0u;

    /* Abort immediately without WFI if any higher-priority thread or PendSV became pending. */
    if (cpu->runnable_count > 0u ||
#if MINI_OS_THREAD_DEADLINE
        mini_os_list_is_empty(&cpu->dl_ready_list) == MINI_OS_FALSE ||
#endif
        (MINI_OS_SCB_ICSR & MINI_OS_SCB_ICSR_PENDSVSET) != 0u)
    {
        mini_os_primask_restore(primask);
        return;
    }

    if (MINI_OS_ATOMIC_LOAD(&s_lp_wake_locks, MINI_OS_ACQUIRE) > 0u)
    {
        s_lp_stats.wfi_fallbacks++;
        mini_os_sleep_wfi();
        mini_os_primask_restore(primask);
        return;
    }

    expected_ticks = mini_os_tickless_next_delta();
#if MINI_OS_TICKLESS_MAX_TICKS > 0u
    if (expected_ticks > (mini_os_uint32_t)MINI_OS_TICKLESS_MAX_TICKS)
        expected_ticks = (mini_os_uint32_t)MINI_OS_TICKLESS_MAX_TICKS;
#endif
    if (expected_ticks < (mini_os_uint32_t)MINI_OS_TICKLESS_MIN_TICKS)
    {
        s_lp_stats.wfi_fallbacks++;
        mini_os_sleep_wfi();
        mini_os_primask_restore(primask);
        return;
    }

    res = mini_os_lp_enter_sleep(expected_ticks, &custom_elapsed);
    if (res == MINI_OS_LP_SLEEP_ABORT)
    {
        s_lp_stats.wfi_fallbacks++;
        mini_os_sleep_wfi();
        mini_os_primask_restore(primask);
        return;
    }
    if (res == MINI_OS_LP_SLEEP_HANDLED)
    {
        s_lp_stats.custom_entries++;
        mini_os_tickless_finish_sleep(custom_elapsed, primask);
        return;
    }

    reload_1tick = s_systick_reload_cycles;
    if (reload_1tick == 0u)
    {
        reload_1tick = (MINI_OS_SYSTICK_RELOAD & 0x00FFFFFFu) + 1u;
        s_systick_reload_cycles = reload_1tick;
    }
    max_ticks = (reload_1tick > 0u) ? (0x00FFFFFFu / reload_1tick) : 0u;
    if (max_ticks < (mini_os_uint32_t)MINI_OS_TICKLESS_MIN_TICKS)
    {
        s_lp_stats.wfi_fallbacks++;
        mini_os_sleep_wfi();
        mini_os_primask_restore(primask);
        return;
    }
    sleep_ticks = (expected_ticks > max_ticks) ? max_ticks : expected_ticks;

    /* Freeze SysTick and check COUNTFLAG / PENDSTSET so a boundary rollover is never lost. */
    ctrl = MINI_OS_SYSTICK_CTRL;
    base_ctrl = ctrl & ~MINI_OS_SYSTICK_CTRL_COUNTFLAG;
    MINI_OS_SYSTICK_CTRL = base_ctrl & ~MINI_OS_SYSTICK_CTRL_ENABLE;
    v_now = MINI_OS_SYSTICK_VAL & 0x00FFFFFFu;

    if ((ctrl & MINI_OS_SYSTICK_CTRL_COUNTFLAG) != 0u || (MINI_OS_SCB_ICSR & MINI_OS_SCB_ICSR_PENDSTSET) != 0u)
    {
        MINI_OS_SYSTICK_CTRL = base_ctrl | MINI_OS_SYSTICK_CTRL_ENABLE;
        s_lp_stats.wfi_fallbacks++;
        mini_os_primask_restore(primask);
        return;
    }

    sub_spent = (v_now > 0u && v_now <= reload_1tick) ? (reload_1tick - v_now) : 0u;
    full_span = (mini_os_uint64_t)sleep_ticks * (mini_os_uint64_t)reload_1tick;
    credit = (mini_os_uint64_t)sub_spent + (mini_os_uint64_t)s_subtick_cycles;
    if (credit >= full_span)
        credit = full_span - 1u;

    target_cycles = (mini_os_uint32_t)(full_span - credit);
    comp = (mini_os_uint32_t)MINI_OS_TICKLESS_STOP_COMP_CYCLES;
    if (target_cycles > comp + 1u)
        target_cycles -= comp;
    else
        target_cycles = 1u;
    prog_reload = target_cycles - 1u;

    MINI_OS_SYSTICK_RELOAD = prog_reload;
    MINI_OS_SYSTICK_VAL = 0u;
    MINI_OS_SYSTICK_CTRL = base_ctrl | MINI_OS_SYSTICK_CTRL_ENABLE;

    mini_os_sleep_wfi();

    wake_ctrl = MINI_OS_SYSTICK_CTRL;
    MINI_OS_SYSTICK_CTRL = base_ctrl & ~MINI_OS_SYSTICK_CTRL_ENABLE;
    v_after = MINI_OS_SYSTICK_VAL & 0x00FFFFFFu;

    if ((wake_ctrl & MINI_OS_SYSTICK_CTRL_COUNTFLAG) != 0u || (MINI_OS_SCB_ICSR & MINI_OS_SCB_ICSR_PENDSTSET) != 0u)
    {
        mini_os_uint32_t wrap_past = (v_after > 0u && v_after <= prog_reload) ? (prog_reload - v_after + 1u) : 0u;

        elapsed = sleep_ticks;
        s_subtick_cycles = wrap_past % reload_1tick;
    }
    else
    {
        mini_os_uint32_t actual_rem = (v_after <= prog_reload) ? v_after : prog_reload;
        mini_os_uint64_t completed = (full_span > (mini_os_uint64_t)actual_rem) ? (full_span - (mini_os_uint64_t)actual_rem) : 0u;

        s_lp_stats.early_wakeups++;
        elapsed = (mini_os_uint32_t)(completed / (mini_os_uint64_t)reload_1tick);
        s_subtick_cycles = (mini_os_uint32_t)(completed % (mini_os_uint64_t)reload_1tick);
    }

    MINI_OS_SCB_ICSR = MINI_OS_SCB_ICSR_PENDSTCLR;
    MINI_OS_SYSTICK_RELOAD = reload_1tick - 1u;
    MINI_OS_SYSTICK_VAL = 0u;
    MINI_OS_SYSTICK_CTRL = base_ctrl | MINI_OS_SYSTICK_CTRL_ENABLE;

    s_lp_stats.tickless_entries++;
    mini_os_tickless_finish_sleep(elapsed, primask);
}
#endif /* MINI_OS_TICKLESS_IDLE */
#endif /* MINI_OS_TICK_WHEEL_OPT */

#if MINI_OS_LONG_TIME
mini_os_err_t mini_os_get_tick_long_time(mini_os_uint32_t* tick, mini_os_uint32_t* overflow)
{
    mini_os_irq_t irq;

    if (tick == MINI_OS_NULL || overflow == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_lock_enter(&s_tick_lock);
    *tick = g_global_tick;
    *overflow = g_global_tick_overflow;
    mini_os_lock_exit(&s_tick_lock, irq);
    return MINI_OS_OK;
}
#endif

mini_os_err_t mini_os_get_tick(mini_os_tick_t* tick)
{
    if (tick == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *tick = (mini_os_tick_t)MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    return MINI_OS_OK;
}

mini_os_uint32_t mini_os_tick_until(mini_os_uint32_t deadline)
{
    mini_os_uint32_t now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);

    if ((mini_os_int32_t)(deadline - now) <= 0)
        return 0u;
    return deadline - now;
}

MINI_OS_WEAK void mini_os_systick_init(mini_os_uint32_t ticks_per_ms)
{
    mini_os_uint32_t reload;

    if (ticks_per_ms == 0u)
        ticks_per_ms = 1000u / MINI_OS_DEFAULT_SYSTICK;

    reload = (MINI_OS_CPU_CLOCK_HZ / 1000u) * ticks_per_ms;
    if (reload == 0u)
        reload = 1u;
#if MINI_OS_TICKLESS_IDLE
    s_systick_reload_cycles = reload;
    s_subtick_cycles = 0u;
#endif

    MINI_OS_SYSTICK_RELOAD = reload - 1u;
    MINI_OS_SYSTICK_VAL = 0u;
    MINI_OS_SYSTICK_CTRL = MINI_OS_SYSTICK_CTRL_CLKSOURCE | MINI_OS_SYSTICK_CTRL_TICKINT | MINI_OS_SYSTICK_CTRL_ENABLE;
}

static mini_os_ipi_mailbox_t s_ipi_mbox[MINI_OS_CPU_NUM];
static mini_os_ipi_fn_t      s_ipi_handlers[MINI_OS_IPI_OP_MAX];

void mini_os_ipi_init(void)
{
    mini_os_uint32_t c;
    mini_os_uint32_t i;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        MINI_OS_ATOMIC_STORE(&s_ipi_mbox[c].pending_mask, 0u, MINI_OS_RELAXED);
        MINI_OS_ATOMIC_STORE(&s_ipi_mbox[c].msg_head, (mini_os_ipi_msg_t*)MINI_OS_NULL, MINI_OS_RELAXED);
    }
    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_IPI_OP_MAX; i++)
        s_ipi_handlers[i] = MINI_OS_NULL;
}

mini_os_err_t mini_os_ipi_set_handler(mini_os_ipi_op_t op, mini_os_ipi_fn_t handler)
{
    if ((mini_os_uint32_t)op == (mini_os_uint32_t)MINI_OS_IPI_OP_NONE || (mini_os_uint32_t)op >= (mini_os_uint32_t)MINI_OS_IPI_OP_MAX)
        return MINI_OS_ERR_INVAL;
    s_ipi_handlers[(mini_os_uint32_t)op] = handler;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_ipi_send(mini_os_uint32_t core_id, mini_os_ipi_op_t op)
{
    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_ERR_INVAL;
    if ((mini_os_uint32_t)op == (mini_os_uint32_t)MINI_OS_IPI_OP_NONE || (mini_os_uint32_t)op >= (mini_os_uint32_t)MINI_OS_IPI_OP_MAX)
        return MINI_OS_ERR_INVAL;

    (void)MINI_OS_ATOMIC_FETCH_OR(&s_ipi_mbox[core_id].pending_mask, MINI_OS_IPI_BIT(op), MINI_OS_ACQ_REL);
    mini_os_port_ipi_trigger(core_id);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_ipi_send_msg(mini_os_uint32_t core_id, mini_os_ipi_msg_t* msg, mini_os_bool_t wait_done)
{
    mini_os_ipi_msg_t* old_head;

    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM || msg == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if ((mini_os_uint32_t)msg->op == (mini_os_uint32_t)MINI_OS_IPI_OP_NONE || (mini_os_uint32_t)msg->op >= (mini_os_uint32_t)MINI_OS_IPI_OP_MAX)
        return MINI_OS_ERR_INVAL;

    MINI_OS_ATOMIC_STORE(&msg->done, 0u, MINI_OS_RELEASE);
    mini_os_port_smp_cache_evict(msg, sizeof(*msg));
    old_head = MINI_OS_ATOMIC_LOAD(&s_ipi_mbox[core_id].msg_head, MINI_OS_RELAXED);
    do
    {
        msg->next = old_head;
        mini_os_port_smp_cache_evict(msg, sizeof(*msg));
    } while (!MINI_OS_ATOMIC_CAS(&s_ipi_mbox[core_id].msg_head, &old_head, msg, MINI_OS_RELEASE, MINI_OS_RELAXED));

    mini_os_port_ipi_trigger(core_id);

    if (wait_done != MINI_OS_FALSE && core_id != mini_os_cpu_id())
    {
        while (MINI_OS_ATOMIC_LOAD(&msg->done, MINI_OS_ACQUIRE) == 0u)
        {
            mini_os_port_smp_cache_sync(&msg->done, sizeof(msg->done), MINI_OS_FALSE);
            mini_os_pause();
        }
    }
    return MINI_OS_OK;
}

void mini_os_ipi_handler(void)
{
    mini_os_uint32_t       core_id = mini_os_cpu_id();
    mini_os_ipi_mailbox_t* mbox = &s_ipi_mbox[core_id];
    mini_os_uint32_t       mask = MINI_OS_ATOMIC_EXCHANGE(&mbox->pending_mask, 0u, MINI_OS_ACQ_REL);
    mini_os_ipi_msg_t*     raw = MINI_OS_ATOMIC_EXCHANGE(&mbox->msg_head, (mini_os_ipi_msg_t*)MINI_OS_NULL, MINI_OS_ACQ_REL);
    mini_os_ipi_msg_t*     fifo = MINI_OS_NULL;
    mini_os_uint32_t       msg_ops = 0u;
    mini_os_uint32_t       builtin_ops;
    mini_os_uint32_t       rem;

    /* Reverse MPSC LIFO stack into arrival FIFO order before dispatching payloads. */
    while (raw != MINI_OS_NULL)
    {
        mini_os_ipi_msg_t* next;

        mini_os_port_smp_cache_evict(raw, sizeof(*raw));
        next = raw->next;
        raw->next = fifo;
        fifo = raw;
        raw = next;
    }

    while (fifo != MINI_OS_NULL)
    {
        mini_os_ipi_msg_t* msg = fifo;
        mini_os_ipi_op_t   op = msg->op;
        mini_os_ipi_fn_t   fn = msg->fn;

        fifo = msg->next;
        msg->next = MINI_OS_NULL;
        if (fn == MINI_OS_NULL && (mini_os_uint32_t)op < (mini_os_uint32_t)MINI_OS_IPI_OP_MAX)
            fn = s_ipi_handlers[(mini_os_uint32_t)op];
        if (fn != MINI_OS_NULL)
            fn(op, msg->data);
        if ((mini_os_uint32_t)op < (mini_os_uint32_t)MINI_OS_IPI_OP_MAX)
            msg_ops |= MINI_OS_IPI_BIT(op);
        MINI_OS_ATOMIC_STORE(&msg->done, 1u, MINI_OS_RELEASE);
        mini_os_port_smp_cache_sync(msg, sizeof(*msg), MINI_OS_TRUE);
    }

    builtin_ops = mask | msg_ops;
    if ((builtin_ops & MINI_OS_IPI_BIT(MINI_OS_IPI_OP_HALT)) != 0u)
    {
        mini_os_irq_disable();
        for (;;)
            mini_os_wfi();
    }
    if ((builtin_ops & MINI_OS_IPI_BIT(MINI_OS_IPI_OP_TICK)) != 0u)
    {
        mini_os_irq_t tick_irq = mini_os_sched_lock_enter_core(core_id);

        mini_os_tick_core_locked(core_id, MINI_OS_FALSE, &tick_irq);
        mini_os_sched_lock_exit_core(core_id, tick_irq);
        (void)mini_os_schedule_yield_isr();
    }
#if MINI_OS_MPU
    if ((builtin_ops & MINI_OS_IPI_BIT(MINI_OS_IPI_OP_MPU_SYNC)) != 0u)
        mini_os_mpu_sync_local();
#endif
#if MINI_OS_WORKQUEUE
    if ((builtin_ops & MINI_OS_IPI_BIT(MINI_OS_IPI_OP_WORK)) != 0u)
        mini_os_workqueue_wake_isr();
#endif

    rem = mask &
          ~(MINI_OS_IPI_BIT(MINI_OS_IPI_OP_RESCHED) | MINI_OS_IPI_BIT(MINI_OS_IPI_OP_WORK) | MINI_OS_IPI_BIT(MINI_OS_IPI_OP_HALT) | MINI_OS_IPI_BIT(MINI_OS_IPI_OP_TICK) |
            MINI_OS_IPI_BIT(MINI_OS_IPI_OP_MPU_SYNC));
    while (rem != 0u)
    {
        mini_os_uint32_t op_idx = (mini_os_uint32_t)MINI_OS_CTZ(rem);
        mini_os_ipi_fn_t fn = s_ipi_handlers[op_idx];

        rem &= (rem - 1u);
        if (fn != MINI_OS_NULL)
            fn((mini_os_ipi_op_t)op_idx, MINI_OS_NULL);
    }

    if ((builtin_ops & MINI_OS_IPI_BIT(MINI_OS_IPI_OP_RESCHED)) != 0u)
        mini_os_yield_trigger();
}

const mini_os_ipi_mailbox_t* mini_os_ipi_mailbox_get(mini_os_uint32_t core_id)
{
    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_NULL;
    return &s_ipi_mbox[core_id];
}

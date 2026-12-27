/**
 * @file thread.c
 * @author H-000-H
 * @brief Thread lifecycle, priority/deadline inheritance hooks, and idle reclamation
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <thread.h>

#include "critical_internal.h"
#include "minierr.h"
#include <list.h>
#include <memory.h>
#include <mini_config.h>
#if MINI_OS_MPU
#include <mpu.h>
#include <permission.h>
#endif
#include <mutex.h>
#include <port.h>
#include <redef.h>
#include <schedule.h>
#include <semaphore.h>
#if MINI_OS_FIND_BY_NAME
static mini_os_list_t g_threads_list;

/* Init sentinel before main() so threads created pre-scheduler can register. */
MINI_OS_CONSTRUCTOR(MINI_OS_FIND_BY_NAME_CONSTRUCTOR) void mini_os_global_list_init(void) { mini_os_list_init(&g_threads_list); }
#endif

/* Link thread into the global name registry under IRQ lock (only on final publish). */
static void mini_os_thread_registry_add(mini_os_thread_t* thread)
{
#if MINI_OS_FIND_BY_NAME
    mini_os_irq_t irq = mini_os_thread_lock_enter();
    mini_os_list_tail(&thread->g_list_node, &g_threads_list);
    mini_os_thread_lock_exit(irq);
#else
    (void)thread;
#endif
}

/* Unlink thread from the global name registry under IRQ lock (idempotent). */
static void mini_os_thread_registry_remove(mini_os_thread_t* thread)
{
#if MINI_OS_FIND_BY_NAME
    mini_os_irq_t irq = mini_os_thread_lock_enter();
    if (!mini_os_list_is_empty(&thread->g_list_node))
        mini_os_list_remove(&thread->g_list_node);
    mini_os_thread_lock_exit(irq);
#else
    (void)thread;
#endif
}

/* Pend PendSV if outranked; trailing barrier makes the switch synchronous when unmasked. */
static void mini_os_thread_reschedule_if_preempted(void)
{
    (void)mini_os_schedule_preempt();
}

/* Atomically register and ready a thread; rolls back registry on failure. */
static mini_os_err_t mini_os_thread_start(mini_os_thread_t* thread)
{
    mini_os_err_t err;
    mini_os_irq_t irq = mini_os_thread_lock_enter();

    if ((mini_os_uint32_t)thread->core_id != mini_os_cpu_id())
    {
        mini_os_port_smp_cache_evict(thread->stack_addr, thread->stack_size);
        mini_os_port_smp_cache_evict(thread, sizeof(*thread));
    }
    mini_os_thread_registry_add(thread);
    err = mini_os_add_thread_to_ready_running_list(thread);
    if (err != MINI_OS_OK)
        mini_os_thread_registry_remove(thread);
    mini_os_thread_lock_exit(irq);
    if (err == MINI_OS_OK)
    {
        mini_os_schedule_preempt_core((mini_os_uint32_t)thread->core_id);
        if ((mini_os_uint32_t)thread->core_id == mini_os_cpu_id() && !mini_os_port_in_isr())
            mini_os_barrier();
    }
    return err;
}

static void mini_os_thread_entry_wrapper(void* param);
#if MINI_OS_MPU
static void mini_os_thread_unpriv_entry_wrapper(void (*entry)(void*), void* param);
#endif

/* Build initial Cortex-M exception + callee-saved frame growing down from stack top. */
static void* mini_os_thread_stack_init_ex(mini_os_uint8_t* stack_buf, mini_os_uint32_t stack_size, void (*entry)(void*), void* param, mini_os_bool_t is_unprivileged)
{
    volatile mini_os_uint32_t* sp = (volatile mini_os_uint32_t*)(stack_buf + stack_size);
    *(--sp) = 0x01000000u; /* xPSR (Thumb bit) */
#if MINI_OS_MPU
    if (is_unprivileged != MINI_OS_FALSE)
    {
        *(--sp) = (mini_os_uint32_t)(mini_os_size_t)mini_os_thread_unpriv_entry_wrapper & ~1u;
        *(--sp) = 0xFFFFFFFFu;
        *(--sp) = 0u;
        *(--sp) = 0u;
        *(--sp) = 0u;
        *(--sp) = (mini_os_uint32_t)(mini_os_size_t)param; /* R1: param */
        *(--sp) = (mini_os_uint32_t)(mini_os_size_t)entry; /* R0: entry */
    }
    else
#else
    (void)entry;
    (void)is_unprivileged;
#endif
    {
        *(--sp) = (mini_os_uint32_t)(mini_os_size_t)mini_os_thread_entry_wrapper & ~1u; /* PC: halfword-aligned */
        *(--sp) = 0xFFFFFFFFu;                                                         /* LR */
        *(--sp) = 0u;
        *(--sp) = 0u;
        *(--sp) = 0u;
        *(--sp) = 0u;
        *(--sp) = (mini_os_uint32_t)(mini_os_size_t)param;                             /* R0: entry param */
    }

    *(--sp) = 0u;                                                                      /* R11..R4 */
    *(--sp) = 0u;
    *(--sp) = 0u;
    *(--sp) = 0u;
    *(--sp) = 0u;
    *(--sp) = 0u;
    *(--sp) = 0u;
    *(--sp) = 0u;
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    *(--sp) = 0u;                                                                      /* 0 = s16-s31 not stacked */
#endif
#if MINI_OS_MPU
    *(--sp) = (is_unprivileged != MINI_OS_FALSE) ? MINI_OS_CONTROL_REGISTER_PSP_USER : MINI_OS_CONTROL_REGISTER_PSP_PRIVILEGE;
#endif
    return (void*)sp;
}

/* Initialize TCB invariants: self-linked list nodes, initial stack frame, detached NORMAL defaults. */
static mini_os_err_t mini_os_thread_init(mini_os_thread_t* thread, const char* name, mini_os_size_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param, mini_os_uint32_t* stack_buffer)
{
    if (entry == MINI_OS_NULL || priority >= MINI_OS_PRIORITY || stack_size < MINI_OS_THREAD_MIN_STACK_SIZE || (stack_size & 7u) != 0u || stack_buffer == MINI_OS_NULL || ((mini_os_size_t)stack_buffer & 7u) != 0u || thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    mini_os_set_name(thread->thread_name, name, MINI_OS_THREADS_NAME_LEN);

    thread->entry = entry;
    thread->param = param;
    thread->stack_size = stack_size;
    thread->stack_addr = stack_buffer;
    thread->priority = priority;
    thread->base_priority = priority;
#if MINI_OS_FIND_BY_NAME
    mini_os_list_init(&thread->g_list_node);
#endif

    thread->state = MINI_OS_THREAD_STATE_INIT;
    thread->err = MINI_OS_OK;

    thread->sp = mini_os_thread_stack_init_ex((mini_os_uint8_t*)stack_buffer, stack_size, entry, param, MINI_OS_FALSE);
    thread->is_heap_owned = MINI_OS_FALSE;
#if MINI_OS_MPU
    thread->thread_magic = MINI_OS_THREAD_MAGIC;
    thread->is_unprivileged = MINI_OS_FALSE;
    thread->mpu_stack_rbar = 0u;
    thread->mpu_stack_rasr = 0u;
    MINI_OS_MEMSET(thread->mpu_regions, 0, sizeof(thread->mpu_regions));
#endif
#if MINI_OS_STACK_OVERFLOW_CHECK
    stack_buffer[0] = MINI_OS_STACK_MAGIC;
#endif
#if MINI_OS_TICK_WHEEL_OPT
    thread->expire_tick = 0u;
#else
    thread->round = 0;
#endif
    thread->resume_time = 0;
    thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
    thread->core_id = (mini_os_uint8_t)mini_os_cpu_id();
    thread->last_core = 0xFFu;
    thread->on_cpu = MINI_OS_FALSE;
    thread->cpu_affinity = MINI_OS_CPU_AFFINITY_ALL;
#if MINI_OS_SMP
    thread->last_migrate_tick = 0u;
    thread->has_migrated = MINI_OS_FALSE;
    thread->wait_lock = MINI_OS_NULL;
#endif
#if MINI_OS_TIME_SLICE
    thread->init_tick_num = (priority < (mini_os_uint8_t)(MINI_OS_PRIORITY - 1)) ? (mini_os_tick_t)MINI_OS_DEFAULT_TIME_SLICE : 0;
    thread->remain_tick = thread->init_tick_num;
#endif

    mini_os_list_init(&thread->list_node);
    mini_os_list_init(&thread->wait_node);
    mini_os_list_init(&thread->hold_list);
    thread->wait_list = MINI_OS_NULL;
    thread->wait_status = MINI_OS_TRUE;
    thread->wait_mutex = MINI_OS_NULL;
    thread->wait_ref_depth = 0u;
#if MINI_OS_EVENT
    thread->wait_mask = 0u;
#endif
#if MINI_OS_PERMISSION
    {
        static mini_os_uint32_t s_thread_uid_seq = 0u;
        mini_os_irq_t           uid_irq = mini_os_thread_lock_enter();

        s_thread_uid_seq++;
        if (s_thread_uid_seq == 0u)
            s_thread_uid_seq = 1u;
        thread->thread_uid = s_thread_uid_seq;
        mini_os_thread_lock_exit(uid_irq);
    }
#endif

    thread->thread_cleanup = MINI_OS_NULL;
    thread->thread_cleanup_arg = MINI_OS_NULL;
    thread->user_data = 0;

#if MINI_OS_THREAD_DETACH
    thread->is_detach = MINI_OS_TRUE;
    thread->is_joining = MINI_OS_FALSE;
    thread->is_terminated = MINI_OS_FALSE;
    thread->exit_retval = MINI_OS_NULL;
    thread->join_wait_sem = MINI_OS_NULL;
#endif

#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    /* Must be initialized before publish; scheduler reads sched_policy on every switch. */
    thread->sched_policy = MINI_OS_SCHED_NORMAL;
    thread->dl_deadline_time = 0;
    thread->dl_deadline_inherit = 0;
#endif
#if MINI_OS_THREAD_DEADLINE
    thread->dl_run_time = 0;
    thread->dl_budget = 0;
    thread->dl_budget_frac = 0u;
    thread->dl_period = 0;
    thread->dl_throttled = MINI_OS_FALSE;
    thread->dl_job_done = MINI_OS_FALSE;
    thread->dl_miss_count = 0u;
    thread->dl_finish_count = 0u;
    thread->dl_throttle_count = 0u;
    mini_os_list_init(&thread->dl_all_node);
#endif

    return MINI_OS_OK;
}

#if MINI_OS_THREAD_DEADLINE
/* Return CBS admission reservation and unlink from s_dl_all_list on teardown. */
static void mini_os_dl_thread_release(mini_os_thread_t* thread)
{
    if (thread == MINI_OS_NULL || thread->sched_policy != MINI_OS_SCHED_DEADLINE)
        return;
    mini_os_dl_bandwidth_release_core((mini_os_uint32_t)thread->core_id, thread->dl_run_time, (mini_os_tick_t)thread->dl_period);
    mini_os_dl_all_list_remove(thread);
}

/* Enforce Linux SCHED_DEADLINE invariant: 0 < runtime <= deadline <= period. */
static mini_os_bool_t mini_os_dl_params_valid(mini_os_tick_t runtime, mini_os_tick_t deadline, mini_os_tick_t period) { return (mini_os_bool_t)(runtime > 0 && deadline > 0 && period > 0 && runtime <= deadline && deadline <= period); }

/* DL selection ignores priority (global EDF), but mutex PI uses waiter->priority
 * to boost blockers; set to 0 (highest) because DL outranks every priority level. */
#define MINI_OS_DL_THREAD_PRIORITY ((mini_os_uint8_t)0)

/* Populate CBS fields for the initial period (full budget, absolute deadline = now + dl_deadline). */
static mini_os_err_t mini_os_deadline_thread_init(mini_os_thread_t* thread, mini_os_tick_t dl_run_time, mini_os_tick_t dl_deadline, mini_os_tick_t dl_period)
{
    mini_os_tick_t now = 0;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    (void)mini_os_get_tick(&now);
    thread->sched_policy = MINI_OS_SCHED_DEADLINE;
    thread->dl_run_time = dl_run_time;
    thread->dl_budget = dl_run_time;
    thread->dl_budget_frac = 0u;
    thread->dl_deadline_time = now + dl_deadline;
    thread->dl_deadline_inherit = 0;
    thread->dl_period = dl_period;
    thread->dl_throttled = MINI_OS_FALSE;
    thread->dl_job_done = MINI_OS_FALSE;
    thread->dl_miss_count = 0u;
    thread->dl_finish_count = 0u;
    thread->dl_throttle_count = 0u;
#if MINI_OS_TIME_SLICE
    thread->init_tick_num = 0;
    thread->remain_tick = 0;
#endif
    return MINI_OS_OK;
}
#endif /* MINI_OS_THREAD_DEADLINE */

/* Running thread TCB per core; read directly by port context-switch assembly. */
mini_os_thread_t* mini_os_current_threads[MINI_OS_CPU_NUM] = {MINI_OS_NULL};

mini_os_thread_t* mini_os_thread_get_current(void) { return mini_os_current_thread; }

static mini_os_thread_t* s_idle_threads[MINI_OS_CPU_NUM] = {MINI_OS_NULL};

mini_os_thread_t* mini_os_thread_get_idle_handle(void) { return s_idle_threads[mini_os_cpu_id()]; }

/* Terminated TCBs awaiting reclamation by mini_os_thread_defunct_execute(). */
static mini_os_list_t s_defunct_list;

/* Enqueue exited TCB for idle reclamation (lazy-inits sentinel). Caller holds IRQ lock. */
static void mini_os_defunct_list_insert(mini_os_thread_t* thread)
{
    if (s_defunct_list.next == MINI_OS_NULL)
        mini_os_list_init(&s_defunct_list);
    mini_os_list_tail(&thread->list_node, &s_defunct_list);
}

/* Initial PC target so returning from entry() exits cleanly instead of faulting. */
static void mini_os_thread_entry_wrapper(void* param)
{
    mini_os_current_thread->entry(param);
    mini_os_thread_exit(MINI_OS_NULL);
}

#if MINI_OS_MPU
/* Unprivileged wrapper: never touches kernel globals; exits via .mini_os_syscalls gate. */
static void mini_os_thread_unpriv_entry_wrapper(void (*entry)(void*), void* param)
{
    entry(param);
    (void)mini_os_syscall(MINI_OS_SYS_THREAD_EXIT, 0u, 0u, 0u, 0u);
    for (;;)
    {
    }
}
#endif

/* Wait outside any kernel spinlock until @p thread clears on_cpu on a remote core. */
static void mini_os_thread_wait_off_cpu(const mini_os_thread_t* thread, mini_os_uint32_t remote_core, mini_os_bool_t send_ipi)
{
#if MINI_OS_SMP
    if (thread == MINI_OS_NULL)
        return;
    if (send_ipi != MINI_OS_FALSE && remote_core != mini_os_cpu_id() && remote_core < (mini_os_uint32_t)MINI_OS_CPU_NUM)
        mini_os_port_ipi_yield(remote_core);
    while (MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE)
        mini_os_pause();
#else
    (void)thread;
    (void)remote_core;
    (void)send_ipi;
#endif
}

/* Reclaim unpinned corpses from idle: unlink and mark INVALID under IRQ lock,
 * then free outside the critical section to bound interrupt latency. */
static void mini_os_thread_defunct_execute(void)
{
    for (;;)
    {
        mini_os_thread_t*    dead = MINI_OS_NULL;
        mini_os_semaphore_t* join_sem = MINI_OS_NULL;
        void*                stack_to_free = MINI_OS_NULL;
        mini_os_bool_t       free_tcb = MINI_OS_FALSE;
        mini_os_list_t*      node;
        mini_os_irq_t        irq = mini_os_thread_lock_enter();

        if (s_defunct_list.next != MINI_OS_NULL)
        {
            for (node = s_defunct_list.next; node != &s_defunct_list; node = node->next)
            {
                mini_os_thread_t* corpse = mini_os_container_of(node, mini_os_thread_t, list_node);
#if MINI_OS_THREAD_DETACH
                if (corpse->is_detach == MINI_OS_FALSE)
                    continue; /* pinned for join */
#endif
                if (MINI_OS_ATOMIC_LOAD(&corpse->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE)
                    continue; /* exiting thread still inside remote PendSV stack-leave window */
#if MINI_OS_THREAD_DETACH
                join_sem = corpse->join_wait_sem;
                corpse->join_wait_sem = MINI_OS_NULL;
#endif
                dead = corpse;
                break;
            }
        }
        if (dead != MINI_OS_NULL)
        {
            mini_os_list_remove(&dead->list_node);
            mini_os_thread_registry_remove(dead);
            dead->state = MINI_OS_THREAD_STATE_INVALID;
#if MINI_OS_MPU
            dead->thread_magic = 0u;
#endif
            if (dead->is_heap_owned != MINI_OS_FALSE)
            {
                stack_to_free = dead->stack_addr;
                free_tcb = MINI_OS_TRUE;
                dead->is_heap_owned = MINI_OS_FALSE;
            }
        }
        mini_os_thread_lock_exit(irq);

        if (dead == MINI_OS_NULL)
            return;
        if (join_sem != MINI_OS_NULL)
            (void)mini_os_semaphore_delete(join_sem);
        if (stack_to_free != MINI_OS_NULL)
            (void)mini_os_free(stack_to_free);
        if (free_tcb != MINI_OS_FALSE)
            (void)mini_os_free(dead);
    }
}

MINI_OS_NO_RETURN void mini_os_thread_exit(void* retval)
{
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
    {
        (void)mini_os_syscall(MINI_OS_SYS_THREAD_EXIT, (mini_os_uint32_t)(mini_os_size_t)retval, 0u, 0u, 0u);
        for (;;)
        {
        }
    }
#endif
    mini_os_thread_t* thread = mini_os_current_thread;
    void (*cleanup)(void*);
    mini_os_irq_t irq;

    if (thread == MINI_OS_NULL)
        while (1);

    cleanup = thread->thread_cleanup;
    thread->thread_cleanup = MINI_OS_NULL;
    if (cleanup != MINI_OS_NULL)
        cleanup(thread->thread_cleanup_arg);

    irq = mini_os_thread_lock_enter();

    (void)mini_os_mutex_kill_held(thread);
    mini_os_remove_thread_from_ready_running_list(thread);
#if MINI_OS_THREAD_DEADLINE
    mini_os_dl_thread_release(thread);
#endif

    thread->state = MINI_OS_THREAD_STATE_TERMINATED;
#if MINI_OS_MPU
    thread->thread_magic = 0u;
#endif
#if MINI_OS_THREAD_DETACH
    thread->is_terminated = MINI_OS_TRUE;
    thread->exit_retval = retval;
    if (thread->join_wait_sem != MINI_OS_NULL)
    {
        (void)mini_os_semaphore_give(thread->join_wait_sem);
    }
#else
    (void)retval;
#endif

    mini_os_defunct_list_insert(thread);

    /* Pend switch while masked so the published corpse never resumes before PendSV fires. */
    (void)mini_os_schedule_yield();
    mini_os_thread_lock_exit(irq);
    while (1)
    {
    }
}

static mini_os_irq_t mini_os_thread_sched_lock_pin(const mini_os_thread_t* thread, mini_os_uint32_t* out_core)
{
    for (;;)
    {
        mini_os_uint32_t c = (mini_os_uint32_t)MINI_OS_ATOMIC_LOAD(&thread->core_id, MINI_OS_ACQUIRE);
        mini_os_irq_t    irq = mini_os_sched_lock_enter_core(c);

        if ((mini_os_uint32_t)thread->core_id == c)
        {
            if (out_core != MINI_OS_NULL)
                *out_core = c;
            return irq;
        }
        mini_os_sched_lock_exit_core(c, irq);
    }
}

static mini_os_smp_lock_t* mini_os_thread_wait_lock_load(const mini_os_thread_t* thread)
{
#if MINI_OS_SMP
    return (mini_os_smp_lock_t*)MINI_OS_ATOMIC_LOAD(&thread->wait_lock, MINI_OS_ACQUIRE);
#else
    (void)thread;
    return MINI_OS_NULL;
#endif
}

/* Detach a thread from ready queues, waits, and time wheel into @p target_state under
 * proper lock hierarchy (Level 1 -> Level 2 -> pinned Level 3 -> pinned Level 4). Caller holds Level 1. */
static mini_os_err_t mini_os_thread_detach_to_state(mini_os_thread_t* thread, mini_os_thread_state_t target_state, mini_os_bool_t suspend_mode, mini_os_bool_t* out_was_on_cpu,
                                                     mini_os_uint32_t* out_core, mini_os_bool_t* out_recomputed)
{
    if (out_was_on_cpu != MINI_OS_NULL)
        *out_was_on_cpu = MINI_OS_FALSE;
    if (out_core != MINI_OS_NULL)
        *out_core = 0u;
    if (out_recomputed != MINI_OS_NULL)
        *out_recomputed = MINI_OS_FALSE;

    for (;;)
    {
        mini_os_smp_lock_t*    wlock_cand;
        mini_os_thread_state_t st = thread->state;

        if (suspend_mode != MINI_OS_FALSE && st == MINI_OS_THREAD_STATE_SUSPENDED)
        {
            mini_os_uint32_t c;
            mini_os_irq_t    s_irq = mini_os_thread_sched_lock_pin(thread, &c);

            if (out_was_on_cpu != MINI_OS_NULL)
                *out_was_on_cpu = (mini_os_bool_t)(MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE);
            if (out_core != MINI_OS_NULL)
                *out_core = c;
            mini_os_sched_lock_exit_core(c, s_irq);
            return MINI_OS_OK;
        }
        if (suspend_mode != MINI_OS_FALSE && st != MINI_OS_THREAD_STATE_READY && st != MINI_OS_THREAD_STATE_RUNNING && st != MINI_OS_THREAD_STATE_BLOCKED)
            return MINI_OS_ERR_BUSY;

        wlock_cand = (st == MINI_OS_THREAD_STATE_BLOCKED) ? mini_os_thread_wait_lock_load(thread) : MINI_OS_NULL;
        if (wlock_cand != MINI_OS_NULL || (st == MINI_OS_THREAD_STATE_BLOCKED && thread->wait_list != MINI_OS_NULL))
        {
            mini_os_mutex_t*    waited;
            mini_os_thread_t*   owner_to_recompute = MINI_OS_NULL;
            mini_os_smp_lock_t* wlock;
            mini_os_irq_t       m_irq = mini_os_mutex_lock_enter();
            mini_os_irq_t       w_irq;
            mini_os_uint32_t    c;
            mini_os_irq_t       s_irq;

            wlock = mini_os_thread_wait_lock_load(thread);
            w_irq = (wlock != MINI_OS_NULL) ? mini_os_lock_enter(wlock) : mini_os_irq_save();
            if (thread->state != MINI_OS_THREAD_STATE_BLOCKED || mini_os_thread_wait_lock_load(thread) != wlock || thread->wait_list == MINI_OS_NULL)
            {
                if (wlock != MINI_OS_NULL)
                    mini_os_lock_exit(wlock, w_irq);
                else
                    mini_os_irq_restore(w_irq);
                mini_os_mutex_lock_exit(m_irq);
                continue;
            }

            if (suspend_mode != MINI_OS_FALSE)
                thread->resume_time = 0;
            waited = thread->wait_mutex;
            if (waited != MINI_OS_NULL && thread->wait_list != &waited->semaphore.wait_list)
                waited = MINI_OS_NULL;
            mini_os_list_remove(&thread->wait_node);
            thread->wait_list = MINI_OS_NULL;
            thread->wait_mutex = MINI_OS_NULL;
            if (suspend_mode != MINI_OS_FALSE)
                thread->wait_status = MINI_OS_SYNC_WAKE_TIMEOUT;
#if MINI_OS_SMP
            thread->wait_lock = MINI_OS_NULL;
#endif
#if MINI_OS_EVENT
            thread->wait_mask = 0u;
#endif
            s_irq = mini_os_thread_sched_lock_pin(thread, &c);
            if (out_was_on_cpu != MINI_OS_NULL)
                *out_was_on_cpu = (mini_os_bool_t)(MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE);
            if (out_core != MINI_OS_NULL)
                *out_core = c;
            if (thread->wheel_slot < MINI_OS_TICK_WHEEL)
                (void)mini_os_wheel_remove(thread);
            else if (!mini_os_list_is_empty(&thread->list_node))
                mini_os_list_remove(&thread->list_node);
            thread->state = target_state;
            mini_os_sched_lock_exit_core(c, s_irq);

            if (wlock != MINI_OS_NULL)
                mini_os_lock_exit(wlock, w_irq);
            else
                mini_os_irq_restore(w_irq);
            if (waited != MINI_OS_NULL && waited->owner != MINI_OS_NULL)
                owner_to_recompute = waited->owner;
            if (owner_to_recompute != MINI_OS_NULL)
            {
                (void)mini_os_mutex_priority_recompute(owner_to_recompute);
                if (out_recomputed != MINI_OS_NULL)
                    *out_recomputed = MINI_OS_TRUE;
            }
            mini_os_mutex_lock_exit(m_irq);
            if (suspend_mode != MINI_OS_FALSE)
                mini_os_sync_wait_ref_suspend_release(thread);
            return MINI_OS_OK;
        }

        {
            mini_os_uint32_t c;
            mini_os_irq_t    s_irq = mini_os_thread_sched_lock_pin(thread, &c);

            st = thread->state;
            if (st == MINI_OS_THREAD_STATE_BLOCKED && (thread->wait_list != MINI_OS_NULL || mini_os_thread_wait_lock_load(thread) != MINI_OS_NULL))
            {
                mini_os_sched_lock_exit_core(c, s_irq);
                continue;
            }
            if (out_was_on_cpu != MINI_OS_NULL)
                *out_was_on_cpu = (mini_os_bool_t)(MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE);
            if (out_core != MINI_OS_NULL)
                *out_core = c;
            if (st == MINI_OS_THREAD_STATE_READY || st == MINI_OS_THREAD_STATE_RUNNING)
            {
                (void)mini_os_remove_thread_from_ready_running_list(thread);
            }
            else if (st == MINI_OS_THREAD_STATE_BLOCKED)
            {
                if (suspend_mode != MINI_OS_FALSE)
                    thread->resume_time = (mini_os_tick_t)mini_os_wheel_remain(thread);
                if (thread->wheel_slot < MINI_OS_TICK_WHEEL)
                    (void)mini_os_wheel_remove(thread);
                else if (!mini_os_list_is_empty(&thread->list_node))
                    mini_os_list_remove(&thread->list_node);
            }
            thread->state = target_state;
            mini_os_sched_lock_exit_core(c, s_irq);
            return MINI_OS_OK;
        }
    }
}

mini_os_err_t mini_os_thread_suspend(mini_os_thread_t* thread)
{
    mini_os_bool_t   recomputed = MINI_OS_FALSE;
    mini_os_bool_t   was_on_cpu = MINI_OS_FALSE;
    mini_os_uint32_t target_core = 0u;
    mini_os_err_t    err;
    mini_os_irq_t    irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    err = mini_os_thread_detach_to_state(thread, MINI_OS_THREAD_STATE_SUSPENDED, MINI_OS_TRUE, &was_on_cpu, &target_core, &recomputed);
    mini_os_thread_lock_exit(irq);

    if (err != MINI_OS_OK)
        return err;
    if (thread == mini_os_current_thread)
        (void)mini_os_schedule_yield();
    else if (was_on_cpu != MINI_OS_FALSE)
        mini_os_thread_wait_off_cpu(thread, target_core, MINI_OS_TRUE);
    if (recomputed != MINI_OS_FALSE)
        mini_os_thread_reschedule_if_preempted();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_resume(mini_os_thread_t* thread)
{
    mini_os_bool_t readied = MINI_OS_FALSE;
    mini_os_irq_t  irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if (thread->state != MINI_OS_THREAD_STATE_SUSPENDED)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    {
        mini_os_irq_t s_irq = mini_os_sched_lock_enter_core((mini_os_uint32_t)thread->core_id);

        if (thread->resume_time > 0)
        {
            mini_os_wheel_insert(thread, (mini_os_uint32_t)thread->resume_time);
            thread->resume_time = 0;
        }
        else
        {
            if (mini_os_add_thread_to_ready_running_list(thread) == MINI_OS_OK)
                readied = MINI_OS_TRUE;
        }
        if (readied != MINI_OS_FALSE)
            mini_os_schedule_preempt_core((mini_os_uint32_t)thread->core_id);
        mini_os_sched_lock_exit_core((mini_os_uint32_t)thread->core_id, s_irq);
    }
    mini_os_thread_lock_exit(irq);
    if (readied != MINI_OS_FALSE)
        mini_os_thread_reschedule_if_preempted();
    return MINI_OS_OK;
}

/* Align stack bytes (or round up to power-of-two when mpu_pow2 is set) and allocate TCB + stack pair. */
static mini_os_bool_t mini_os_thread_alloc_pair(mini_os_uint32_t stack_size, mini_os_bool_t mpu_pow2, mini_os_size_t* out_aligned, mini_os_thread_t** out_thread, mini_os_uint32_t** out_stack)
{
    mini_os_size_t    aligned;
    mini_os_thread_t* thread;
    mini_os_uint32_t* stack;

#if MINI_OS_MPU
    if (mpu_pow2 != MINI_OS_FALSE)
    {
        if (stack_size < MINI_OS_THREAD_MIN_STACK_SIZE)
            stack_size = MINI_OS_THREAD_MIN_STACK_SIZE;
        aligned = mini_os_mpu_align_size(stack_size);
    }
    else
#else
    (void)mpu_pow2;
#endif
    {
        aligned = MINI_OS_STACK_ALIGN_UP(stack_size);
    }
    if (aligned < stack_size)
        return MINI_OS_FALSE;

    thread = (mini_os_thread_t*)mini_os_malloc(sizeof(mini_os_thread_t));
    if (thread == MINI_OS_NULL)
        return MINI_OS_FALSE;

#if MINI_OS_MPU
    stack = (mpu_pow2 != MINI_OS_FALSE) ? (mini_os_uint32_t*)mini_os_malloc_aligned(aligned, aligned) : (mini_os_uint32_t*)mini_os_malloc(aligned);
#else
    stack = (mini_os_uint32_t*)mini_os_malloc(aligned);
#endif
    if (stack == MINI_OS_NULL)
    {
        (void)mini_os_free(thread);
        return MINI_OS_FALSE;
    }

    *out_aligned = aligned;
    *out_thread = thread;
    *out_stack = stack;
    return MINI_OS_TRUE;
}

mini_os_thread_t* mini_os_thread_create_affinity(const char* name, mini_os_uint32_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param, mini_os_uint32_t cpu_mask)
{
    mini_os_thread_t* thread;
    mini_os_uint32_t* stack;
    mini_os_size_t    aligned;
    mini_os_uint32_t  valid_mask = cpu_mask & MINI_OS_CPU_AFFINITY_ALL;

    if (stack_size == 0 || priority >= MINI_OS_PRIORITY || !entry || valid_mask == 0u)
        return MINI_OS_NULL;
    if (mini_os_thread_alloc_pair(stack_size, MINI_OS_FALSE, &aligned, &thread, &stack) == MINI_OS_FALSE)
        return MINI_OS_NULL;

    if (mini_os_thread_init(thread, name, aligned, priority, entry, param, stack) != MINI_OS_OK)
    {
        mini_os_free(stack);
        mini_os_free(thread);
        return MINI_OS_NULL;
    }
    thread->is_heap_owned = MINI_OS_TRUE;
    thread->cpu_affinity = valid_mask;
    thread->core_id = (mini_os_uint8_t)mini_os_schedule_pick_core(valid_mask, MINI_OS_FALSE, 0, 0);
    if (mini_os_thread_start(thread) != MINI_OS_OK)
    {
        mini_os_free(stack);
        mini_os_free(thread);
        return MINI_OS_NULL;
    }
    return thread;
}

mini_os_thread_t* mini_os_thread_create(const char* name, mini_os_uint32_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param)
{
    return mini_os_thread_create_affinity(name, stack_size, priority, entry, param, MINI_OS_CPU_AFFINITY_ALL);
}

#if MINI_OS_MPU
static mini_os_err_t mini_os_thread_configure_unprivileged(mini_os_thread_t* thread, mini_os_uint32_t stack_size, void (*entry)(void*), void* param, mini_os_uint32_t* stack_buffer)
{
    mini_os_mpu_region_t stack_reg;
    mini_os_err_t        err;

    err = mini_os_mpu_encode_region(stack_buffer, stack_size, MINI_OS_PERM_RW, MINI_OS_FALSE, &stack_reg);
    if (err != MINI_OS_OK)
        return err;
    thread->is_unprivileged = MINI_OS_TRUE;
    thread->mpu_stack_rbar = stack_reg.rbar;
    thread->mpu_stack_rasr = stack_reg.rasr;
    thread->sp = mini_os_thread_stack_init_ex((mini_os_uint8_t*)stack_buffer, stack_size, entry, param, MINI_OS_TRUE);
#if MINI_OS_STACK_OVERFLOW_CHECK
    stack_buffer[0] = MINI_OS_STACK_MAGIC;
#endif
    return MINI_OS_OK;
}

mini_os_thread_t* mini_os_thread_create_unprivileged(const char* name, mini_os_uint32_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param)
{
    mini_os_thread_t* thread;
    mini_os_uint32_t* stack;
    mini_os_size_t    aligned;

    if (stack_size == 0u || priority >= MINI_OS_PRIORITY || entry == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (mini_os_thread_alloc_pair(stack_size, MINI_OS_TRUE, &aligned, &thread, &stack) == MINI_OS_FALSE)
        return MINI_OS_NULL;

    if (mini_os_thread_init(thread, name, aligned, priority, entry, param, stack) != MINI_OS_OK ||
        mini_os_thread_configure_unprivileged(thread, (mini_os_uint32_t)aligned, entry, param, stack) != MINI_OS_OK)
    {
        (void)mini_os_free(stack);
        (void)mini_os_free(thread);
        return MINI_OS_NULL;
    }
    thread->is_heap_owned = MINI_OS_TRUE;
    thread->core_id = (mini_os_uint8_t)mini_os_schedule_pick_core(MINI_OS_CPU_AFFINITY_ALL, MINI_OS_FALSE, 0, 0);
    if (mini_os_thread_start(thread) != MINI_OS_OK)
    {
        (void)mini_os_free(stack);
        (void)mini_os_free(thread);
        return MINI_OS_NULL;
    }
    return thread;
}

mini_os_thread_t* mini_os_thread_create_unprivileged_static(const char* name, mini_os_uint32_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param, mini_os_uint32_t* stack_buffer,
                                                              mini_os_thread_t* task_buffer)
{
    if (task_buffer == MINI_OS_NULL || stack_buffer == MINI_OS_NULL || entry == MINI_OS_NULL || priority >= MINI_OS_PRIORITY || stack_size < MINI_OS_THREAD_MIN_STACK_SIZE)
        return MINI_OS_NULL;
    if (mini_os_thread_init(task_buffer, name, stack_size, priority, entry, param, stack_buffer) != MINI_OS_OK)
        return MINI_OS_NULL;
    if (mini_os_thread_configure_unprivileged(task_buffer, stack_size, entry, param, stack_buffer) != MINI_OS_OK)
        return MINI_OS_NULL;
    task_buffer->core_id = (mini_os_uint8_t)mini_os_schedule_pick_core(MINI_OS_CPU_AFFINITY_ALL, MINI_OS_FALSE, 0, 0);
    if (mini_os_thread_start(task_buffer) != MINI_OS_OK)
        return MINI_OS_NULL;
    return task_buffer;
}

void mini_os_thread_fault_terminate(mini_os_thread_t* thread)
{
    mini_os_uint32_t self_core;
    mini_os_uint32_t target_core;
    mini_os_irq_t    sched_irq;
    mini_os_irq_t    irq;

    if (thread == MINI_OS_NULL)
        return;
    irq = mini_os_thread_lock_enter();
    (void)mini_os_mutex_kill_held(thread);
    mini_os_remove_thread_from_ready_running_list(thread);
    mini_os_sync_wait_ref_drop_all(thread);
#if MINI_OS_THREAD_DEADLINE
    mini_os_dl_thread_release(thread);
#endif
    self_core = mini_os_port_core_id();
    target_core = (mini_os_uint32_t)thread->core_id;
    sched_irq = mini_os_sched_lock_enter_core(target_core);
    if (target_core == self_core && mini_os_current_threads[target_core] == thread)
    {
        mini_os_current_threads[target_core] = MINI_OS_NULL;
        MINI_OS_ATOMIC_STORE(&thread->on_cpu, MINI_OS_FALSE, MINI_OS_RELEASE);
    }
    mini_os_sched_lock_exit_core(target_core, sched_irq);
    thread->thread_magic = 0u;
    thread->state = MINI_OS_THREAD_STATE_TERMINATED;
#if MINI_OS_THREAD_DETACH
    thread->is_terminated = MINI_OS_TRUE;
    thread->exit_retval = (void*)(mini_os_size_t)MINI_OS_ERR_PERM;
    if (thread->join_wait_sem != MINI_OS_NULL)
        (void)mini_os_semaphore_give(thread->join_wait_sem);
#endif
    mini_os_defunct_list_insert(thread);
    (void)mini_os_yield_trigger();
    mini_os_thread_lock_exit(irq);
}
#endif /* MINI_OS_MPU */

/* Validate delete target and extract join_wait_sem for post-unlock deletion. Caller holds IRQ lock. */
static mini_os_err_t mini_os_thread_delete_gate(mini_os_thread_t* thread, mini_os_semaphore_t** join_sem)
{
    *join_sem = MINI_OS_NULL;
    if (thread == mini_os_current_thread || thread->state == MINI_OS_THREAD_STATE_INVALID)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_THREAD_DETACH
    if (thread->is_detach == MINI_OS_FALSE)
        return MINI_OS_ERR_BUSY;
    *join_sem = thread->join_wait_sem;
    thread->join_wait_sem = MINI_OS_NULL;
#endif
    return MINI_OS_OK;
}

/* Unlink live thread from scheduler/waits, drop in-flight object refs, and force-release held mutexes. Caller holds Level 1 lock. */
static mini_os_bool_t mini_os_thread_teardown_live(mini_os_thread_t* thread, mini_os_bool_t* out_was_on_cpu, mini_os_uint32_t* out_core)
{
    (void)mini_os_thread_detach_to_state(thread, MINI_OS_THREAD_STATE_INVALID, MINI_OS_FALSE, out_was_on_cpu, out_core, MINI_OS_NULL);
    mini_os_sync_wait_ref_drop_all(thread);
    return mini_os_mutex_kill_held(thread);
}

mini_os_err_t mini_os_thread_delete(mini_os_thread_t* thread)
{
    mini_os_semaphore_t* join_sem;
    void*                stack_to_free = MINI_OS_NULL;
    mini_os_bool_t       free_tcb;
    mini_os_bool_t       woken;
    mini_os_bool_t       was_on_cpu = MINI_OS_FALSE;
    mini_os_uint32_t     target_core = 0u;
    mini_os_irq_t        irq;
    mini_os_err_t        err;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if (thread->state == MINI_OS_THREAD_STATE_TERMINATED)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL; /* TERMINATED heap threads belong to the idle reaper */
    }
    err = mini_os_thread_delete_gate(thread, &join_sem);
    if (err != MINI_OS_OK)
    {
        mini_os_thread_lock_exit(irq);
        return err;
    }
    woken = mini_os_thread_teardown_live(thread, &was_on_cpu, &target_core);
#if MINI_OS_THREAD_DEADLINE
    mini_os_dl_thread_release(thread);
#endif
    mini_os_thread_registry_remove(thread);
#if MINI_OS_MPU
    thread->thread_magic = 0u;
#endif
    free_tcb = thread->is_heap_owned;
    if (free_tcb != MINI_OS_FALSE)
    {
        stack_to_free = thread->stack_addr;
        thread->is_heap_owned = MINI_OS_FALSE;
    }
    mini_os_thread_lock_exit(irq);

    if (was_on_cpu != MINI_OS_FALSE)
        mini_os_thread_wait_off_cpu(thread, target_core, MINI_OS_TRUE);
    if (join_sem != MINI_OS_NULL)
        (void)mini_os_semaphore_delete(join_sem);
    if (stack_to_free != MINI_OS_NULL)
        (void)mini_os_free(stack_to_free);
    if (free_tcb != MINI_OS_FALSE)
        (void)mini_os_free(thread);
    if (woken != MINI_OS_FALSE)
        mini_os_thread_reschedule_if_preempted();
    return MINI_OS_OK;
}

mini_os_thread_t* mini_os_thread_create_affinity_static(const char* name, mini_os_uint32_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param, mini_os_uint32_t* stack_buffer, mini_os_thread_t* task_buffer, mini_os_uint32_t cpu_mask)
{
    mini_os_uint32_t valid_mask = cpu_mask & MINI_OS_CPU_AFFINITY_ALL;

    if (stack_size == 0 || priority >= MINI_OS_PRIORITY || !entry || !stack_buffer || !task_buffer || valid_mask == 0u)
        return MINI_OS_NULL;
    /* Round down so caller-provided stack_buffer is never overrun. */
    stack_size &= ~(mini_os_uint32_t)(MINI_OS_STACK_ALIGN_SIZE - 1u);
    if (mini_os_thread_init(task_buffer, name, stack_size, priority, entry, param, stack_buffer) != MINI_OS_OK)
        return MINI_OS_NULL;
    task_buffer->cpu_affinity = valid_mask;
    task_buffer->core_id = (mini_os_uint8_t)mini_os_schedule_pick_core(valid_mask, MINI_OS_FALSE, 0, 0);
    if (mini_os_thread_start(task_buffer) != MINI_OS_OK)
        return MINI_OS_NULL;
    return task_buffer;
}

mini_os_thread_t* mini_os_thread_create_static(const char* name, mini_os_uint32_t stack_size, mini_os_uint8_t priority, void (*entry)(void*), void* param, mini_os_uint32_t* stack_buffer, mini_os_thread_t* task_buffer)
{
    return mini_os_thread_create_affinity_static(name, stack_size, priority, entry, param, stack_buffer, task_buffer, MINI_OS_CPU_AFFINITY_ALL);
}

/* Handle all 3 static TCB states (live, TERMINATED in s_defunct_list, or INVALID already
 * unlinked by idle) under IRQ lock, then scrub caller storage unmasked for O(1) IRQ latency. */
mini_os_err_t mini_os_thread_delete_static(mini_os_thread_t* thread, mini_os_uint32_t* stack_buffer, mini_os_thread_t* task_buffer)
{
    mini_os_semaphore_t* join_sem = MINI_OS_NULL;
    mini_os_size_t       stack_size;
    mini_os_bool_t       woken = MINI_OS_FALSE;
    mini_os_bool_t       was_on_cpu = MINI_OS_FALSE;
    mini_os_uint32_t     target_core = 0u;
    mini_os_irq_t        irq;

    if (!thread || !stack_buffer || !task_buffer || thread != task_buffer)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if (thread == mini_os_current_thread || thread->stack_addr != stack_buffer || thread->stack_size == 0u)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
#if MINI_OS_THREAD_DETACH
    if (thread->is_detach == MINI_OS_FALSE)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_BUSY;
    }
    join_sem = thread->join_wait_sem;
    thread->join_wait_sem = MINI_OS_NULL;
#endif

    if (thread->state == MINI_OS_THREAD_STATE_TERMINATED)
    {
        mini_os_irq_t s_irq = mini_os_thread_sched_lock_pin(thread, &target_core);

        was_on_cpu = (mini_os_bool_t)(MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE);
        mini_os_list_remove(&thread->list_node);
        thread->state = MINI_OS_THREAD_STATE_INVALID;
        mini_os_sched_lock_exit_core(target_core, s_irq);
        mini_os_thread_registry_remove(thread);
    }
    else if (thread->state != MINI_OS_THREAD_STATE_INVALID)
    {
        woken = mini_os_thread_teardown_live(thread, &was_on_cpu, &target_core);
#if MINI_OS_THREAD_DEADLINE
        mini_os_dl_thread_release(thread);
#endif
        mini_os_thread_registry_remove(thread);
    }

    stack_size = thread->stack_size;
#if MINI_OS_MPU
    thread->thread_magic = 0u;
#endif
    thread->stack_addr = MINI_OS_NULL;
    thread->stack_size = 0u;
    thread->state = MINI_OS_THREAD_STATE_INVALID;
    mini_os_thread_lock_exit(irq);

    if (was_on_cpu != MINI_OS_FALSE)
        mini_os_thread_wait_off_cpu(thread, target_core, MINI_OS_TRUE);
    if (join_sem != MINI_OS_NULL)
        (void)mini_os_semaphore_delete(join_sem);
    MINI_OS_MEMSET(task_buffer, 0, sizeof(mini_os_thread_t));
    MINI_OS_MEMSET(stack_buffer, 0, stack_size);
    if (woken != MINI_OS_FALSE)
        mini_os_thread_reschedule_if_preempted();
    return MINI_OS_OK;
}

#if MINI_OS_THREAD_DETACH
mini_os_err_t mini_os_thread_set_joinable(mini_os_thread_t* thread)
{
    mini_os_irq_t irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if (thread->state == MINI_OS_THREAD_STATE_INVALID)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    thread->is_detach = MINI_OS_FALSE;
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_detach(mini_os_thread_t* thread)
{
    mini_os_irq_t irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if (thread->state == MINI_OS_THREAD_STATE_INVALID)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    if (thread->is_joining != MINI_OS_FALSE)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_BUSY;
    }
    thread->is_detach = MINI_OS_TRUE;
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

/* Pin target (is_detach = FALSE, is_joining = TRUE) in the first critical section
 * before unmasking to allocate join_wait_sem so idle/delete/second joiners cannot race. */
mini_os_err_t mini_os_thread_join(mini_os_thread_t* thread, void** thread_return, mini_os_tick_t timeout_tick)
{
    mini_os_semaphore_t* fresh;
    mini_os_semaphore_t* wait_sem;
    mini_os_bool_t       owned_sem;
    mini_os_bool_t       was_detach;
    mini_os_bool_t       terminated;
    mini_os_err_t        ret;
    void*                retval;
    mini_os_irq_t        irq;

    if (thread == MINI_OS_NULL || thread == mini_os_current_thread || mini_os_current_thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if (thread->state == MINI_OS_THREAD_STATE_INVALID)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    if (thread->is_joining != MINI_OS_FALSE)
    {
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_BUSY;
    }
    terminated = thread->is_terminated;
    retval = thread->exit_retval;
    if (terminated || timeout_tick == 0)
    {
        if (terminated)
        {
#if MINI_OS_SMP
            if (MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE)
            {
                mini_os_uint32_t core = (mini_os_uint32_t)thread->core_id;

                thread->is_detach = MINI_OS_FALSE; /* pin TCB until remote core leaves stack */
                mini_os_thread_lock_exit(irq);
                mini_os_thread_wait_off_cpu(thread, core, MINI_OS_FALSE);
                irq = mini_os_thread_lock_enter();
            }
#endif
            thread->is_detach = MINI_OS_TRUE;
        }
        mini_os_thread_lock_exit(irq);
        if (!terminated)
            return MINI_OS_ERR_AGAIN;
        if (thread_return != MINI_OS_NULL)
            *thread_return = retval;
        return MINI_OS_OK;
    }
    was_detach = thread->is_detach;
    thread->is_detach = MINI_OS_FALSE;
    thread->is_joining = MINI_OS_TRUE;
    wait_sem = thread->join_wait_sem;
    owned_sem = MINI_OS_FALSE;
    mini_os_thread_lock_exit(irq);

    if (wait_sem == MINI_OS_NULL)
    {
        fresh = mini_os_semaphore_create(MINI_OS_NULL, 1u, 0u);
        if (fresh == MINI_OS_NULL)
        {
            irq = mini_os_thread_lock_enter();
            thread->is_joining = MINI_OS_FALSE;
            thread->is_detach = was_detach;
            mini_os_thread_lock_exit(irq);
            return MINI_OS_ERR_NOMEM;
        }
        irq = mini_os_thread_lock_enter();
        thread->join_wait_sem = fresh;
        wait_sem = fresh;
        owned_sem = MINI_OS_TRUE;
        terminated = thread->is_terminated;
        mini_os_thread_lock_exit(irq);
    }
    else
    {
        terminated = MINI_OS_FALSE;
    }

    if (terminated)
        ret = MINI_OS_OK; /* exited before join_wait_sem was installed */
    else
        ret = mini_os_semaphore_take(wait_sem, timeout_tick);

    irq = mini_os_thread_lock_enter();
    terminated = thread->is_terminated;
    retval = thread->exit_retval;
    if (ret == MINI_OS_OK || terminated)
    {
#if MINI_OS_SMP
        if (MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE)
        {
            mini_os_uint32_t core = (mini_os_uint32_t)thread->core_id;

            mini_os_thread_lock_exit(irq);
            mini_os_thread_wait_off_cpu(thread, core, MINI_OS_FALSE);
            irq = mini_os_thread_lock_enter();
        }
#endif
        thread->is_joining = MINI_OS_FALSE;
        thread->is_detach = MINI_OS_TRUE;
    }
    else
    {
        thread->is_joining = MINI_OS_FALSE;
        thread->is_detach = was_detach;
    }
    mini_os_thread_lock_exit(irq);

    if (ret != MINI_OS_OK && !terminated)
        return ret;

#if MINI_OS_THREAD_DETACH
    /* Free semaphore created here eagerly instead of deferring to idle. */
    if (owned_sem != MINI_OS_FALSE)
    {
        irq = mini_os_thread_lock_enter();
        if (thread->join_wait_sem == wait_sem)
            thread->join_wait_sem = MINI_OS_NULL;
        mini_os_thread_lock_exit(irq);
        (void)mini_os_semaphore_delete(wait_sem);
    }
#endif

    if (thread_return != MINI_OS_NULL)
        *thread_return = retval;
    return MINI_OS_OK;
}
#endif /* MINI_OS_THREAD_DETACH */

mini_os_err_t mini_os_thread_yield(void)
{
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_THREAD_YIELD, 0u, 0u, 0u, 0u);
#endif
    return mini_os_schedule_yield();
}

mini_os_err_t mini_os_thread_delay_tick(mini_os_uint32_t ticks)
{
    if (ticks == 0)
        return MINI_OS_OK;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_THREAD_DELAY_TICK, ticks, 0u, 0u, 0u);
#endif
    mini_os_schedule_delay(ticks);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_delay_ms(mini_os_uint32_t ms)
{
    if (ms == 0)
        return MINI_OS_OK;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_THREAD_DELAY_MS, ms, 0u, 0u, 0u);
#endif
    mini_os_schedule_delay(MINI_OS_MS_TO_TICK(ms));
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_delay_tick_until(mini_os_uint32_t ticks)
{
    mini_os_uint32_t remain;

    if (mini_os_thread_get_current() == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    remain = mini_os_tick_until(ticks);
    if (remain == 0u)
        return MINI_OS_OK;
    mini_os_schedule_delay(remain);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_set_name(mini_os_thread_t* thread, const char* name)
{
    mini_os_irq_t irq;

    if (!thread)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_thread_lock_enter();
    mini_os_set_name(thread->thread_name, name, MINI_OS_THREADS_NAME_LEN);
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_name(mini_os_thread_t* thread, char* name, mini_os_uint32_t* name_len)
{
    mini_os_uint32_t cap;
    mini_os_uint32_t max_chars;
    mini_os_uint32_t len = 0u;
    mini_os_irq_t    irq;

    if (!thread || !name || !name_len || *name_len == 0u)
        return MINI_OS_ERR_INVAL;

    cap = *name_len - 1u;
    max_chars = (mini_os_uint32_t)(MINI_OS_THREADS_NAME_LEN - 1);
    if (cap > max_chars)
        cap = max_chars;

    irq = mini_os_thread_lock_enter();
    while (len < cap && thread->thread_name[len] != '\0')
    {
        name[len] = thread->thread_name[len];
        len++;
    }
    mini_os_thread_lock_exit(irq);
    name[len] = '\0';
    *name_len = len;
    return MINI_OS_OK;
}

#if MINI_OS_SMP
typedef struct mini_os_remote_preempt
{
    mini_os_uint32_t core_id;
    mini_os_bool_t   needed;
} mini_os_remote_preempt_t;

/* Must be captured after relinking under sched lock so core_id and local IRQ state match. */
MINI_OS_STATIC_INLINE mini_os_remote_preempt_t mini_os_thread_remote_preempt_capture(const mini_os_thread_t* thread, mini_os_bool_t relink, mini_os_thread_state_t state)
{
    mini_os_remote_preempt_t info;

    info.core_id = (mini_os_uint32_t)thread->core_id;
    info.needed = (mini_os_bool_t)(relink != MINI_OS_FALSE && (state == MINI_OS_THREAD_STATE_READY || state == MINI_OS_THREAD_STATE_RUNNING) && info.core_id != mini_os_cpu_id());
    return info;
}

/* Trigger remote IPI preemption once scheduler locks are released; never yields locally here. */
MINI_OS_STATIC_INLINE void mini_os_thread_remote_preempt_flush(mini_os_remote_preempt_t info)
{
    if (info.needed != MINI_OS_FALSE)
        mini_os_schedule_preempt_core(info.core_id);
}
#else
typedef mini_os_uint8_t mini_os_remote_preempt_t;

MINI_OS_STATIC_INLINE mini_os_remote_preempt_t mini_os_thread_remote_preempt_capture(const mini_os_thread_t* thread, mini_os_bool_t relink, mini_os_thread_state_t state)
{
    (void)thread;
    (void)relink;
    (void)state;
    return 0u;
}

MINI_OS_STATIC_INLINE void mini_os_thread_remote_preempt_flush(mini_os_remote_preempt_t info)
{
    (void)info;
}
#endif /* MINI_OS_SMP */

/* Re-link runnable thread when effective priority and/or inherited deadline changes
 * (transient SUSPENDED under IRQ lock because remove() preserves state and add() rejects
 * READY/RUNNING). Yields only to remote cores so local mutex unlock can hand off first. */
static mini_os_err_t mini_os_thread_sched_attrs_apply(mini_os_thread_t* thread, mini_os_bool_t set_prio, mini_os_uint8_t priority, mini_os_bool_t set_dl, mini_os_tick_t deadline)
{
    mini_os_thread_state_t   state;
    mini_os_bool_t           need_prio;
    mini_os_bool_t           need_dl = MINI_OS_FALSE;
    mini_os_bool_t           relink;
    mini_os_irq_t            irq;
    mini_os_remote_preempt_t remote;

    if (!thread || (set_prio != MINI_OS_FALSE && priority >= MINI_OS_PRIORITY))
        return MINI_OS_ERR_INVAL;

#if !(MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE)
    (void)set_dl;
    (void)deadline;
#endif

    irq = mini_os_sched_lock_enter_all();
    need_prio = (mini_os_bool_t)(set_prio != MINI_OS_FALSE && priority != thread->priority);
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    need_dl = (mini_os_bool_t)(set_dl != MINI_OS_FALSE && deadline != thread->dl_deadline_inherit);
#endif
    if (need_prio == MINI_OS_FALSE && need_dl == MINI_OS_FALSE)
    {
        mini_os_sched_lock_exit_all(irq);
        return MINI_OS_OK;
    }

    state = thread->state;
    relink = need_prio;
#if MINI_OS_THREAD_DEADLINE
    if (need_dl != MINI_OS_FALSE && (thread->sched_policy != MINI_OS_SCHED_NORMAL || thread->dl_deadline_inherit != 0 || deadline != 0))
        relink = MINI_OS_TRUE;
#elif MINI_OS_THREAD_EDF
    if (need_dl != MINI_OS_FALSE && thread->sched_policy == MINI_OS_SCHED_EDF)
        relink = MINI_OS_TRUE;
#endif

    if (relink != MINI_OS_FALSE && (state == MINI_OS_THREAD_STATE_READY || state == MINI_OS_THREAD_STATE_RUNNING))
    {
        (void)mini_os_remove_thread_from_ready_running_list(thread);
        if (need_prio != MINI_OS_FALSE)
            thread->priority = priority;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        if (need_dl != MINI_OS_FALSE)
            thread->dl_deadline_inherit = deadline;
#endif
        thread->state = MINI_OS_THREAD_STATE_SUSPENDED;
        (void)mini_os_add_thread_to_ready_running_list(thread);
        if (state == MINI_OS_THREAD_STATE_RUNNING)
            thread->state = MINI_OS_THREAD_STATE_RUNNING;
    }
    else
    {
        if (need_prio != MINI_OS_FALSE)
            thread->priority = priority;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        if (need_dl != MINI_OS_FALSE)
            thread->dl_deadline_inherit = deadline;
#endif
    }
    remote = mini_os_thread_remote_preempt_capture(thread, relink, state);
    mini_os_sched_lock_exit_all(irq);
    mini_os_thread_remote_preempt_flush(remote);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_priority_apply(mini_os_thread_t* thread, mini_os_uint8_t priority)
{
    return mini_os_thread_sched_attrs_apply(thread, MINI_OS_TRUE, priority, MINI_OS_FALSE, 0);
}

#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
mini_os_err_t mini_os_thread_deadline_apply(mini_os_thread_t* thread, mini_os_tick_t deadline)
{
    return mini_os_thread_sched_attrs_apply(thread, MINI_OS_FALSE, 0u, MINI_OS_TRUE, deadline);
}

mini_os_err_t mini_os_thread_pi_apply(mini_os_thread_t* thread, mini_os_uint8_t priority, mini_os_tick_t deadline)
{
    return mini_os_thread_sched_attrs_apply(thread, MINI_OS_TRUE, priority, MINI_OS_TRUE, deadline);
}
#endif /* MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE */

mini_os_err_t mini_os_thread_set_priority(mini_os_thread_t* thread, mini_os_uint8_t priority)
{
    mini_os_err_t err;
    mini_os_irq_t irq;

    if (!thread || priority >= MINI_OS_PRIORITY)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    thread->base_priority = priority;
    mini_os_thread_lock_exit(irq);

    /* Re-derive effective priority across held mutexes and propagate through any waited mutex. */
    err = mini_os_mutex_priority_recompute(thread);
    if (err == MINI_OS_OK)
        mini_os_thread_reschedule_if_preempted();
    return err;
}

mini_os_err_t mini_os_thread_get_priority(mini_os_thread_t* thread, mini_os_uint8_t* priority)
{
    if (!thread || !priority)
        return MINI_OS_ERR_INVAL;
    *priority = thread->priority;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_set_affinity(mini_os_thread_t* thread, mini_os_uint32_t cpu_mask)
{
    mini_os_uint32_t valid_mask = cpu_mask & MINI_OS_CPU_AFFINITY_ALL;
    mini_os_bool_t   kick_yield = MINI_OS_FALSE;
    mini_os_bool_t   kick_self = MINI_OS_FALSE;
    mini_os_uint32_t old_core = 0u;
    mini_os_irq_t    irq;

    if (thread == MINI_OS_NULL || valid_mask == 0u)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    if ((valid_mask & (1u << thread->core_id)) == 0u)
    {
        mini_os_irq_t    sched_irq = mini_os_sched_lock_enter_all();
        mini_os_uint32_t new_core = mini_os_schedule_pick_core(valid_mask,
#if MINI_OS_THREAD_DEADLINE
                                                                (mini_os_bool_t)(thread->sched_policy == MINI_OS_SCHED_DEADLINE), thread->dl_run_time, (mini_os_tick_t)thread->dl_period
#else
                                                                MINI_OS_FALSE, 0, 0
#endif
        );

        if ((thread->state == MINI_OS_THREAD_STATE_READY && thread->on_cpu == MINI_OS_FALSE) ||
            (thread->state != MINI_OS_THREAD_STATE_RUNNING && thread->on_cpu == MINI_OS_FALSE && thread->wheel_slot >= (mini_os_uint8_t)MINI_OS_TICK_WHEEL))
        {
            mini_os_err_t err = mini_os_schedule_migrate_locked(thread, new_core, MINI_OS_FALSE);

            if (err != MINI_OS_OK)
            {
                mini_os_sched_lock_exit_all(sched_irq);
                mini_os_thread_lock_exit(irq);
                return err;
            }
            thread->cpu_affinity = valid_mask;
#if MINI_OS_SMP
            if (thread->state == MINI_OS_THREAD_STATE_READY)
                mini_os_schedule_preempt_core(new_core);
#endif
            mini_os_sched_lock_exit_all(sched_irq);
            mini_os_thread_lock_exit(irq);
            return MINI_OS_OK;
        }
        old_core = (mini_os_uint32_t)thread->core_id;
        kick_self = (mini_os_bool_t)(thread == mini_os_current_thread);
        kick_yield = (mini_os_bool_t)(thread->state == MINI_OS_THREAD_STATE_RUNNING || thread->on_cpu != MINI_OS_FALSE);
        thread->cpu_affinity = valid_mask;
        mini_os_sched_lock_exit_all(sched_irq);
        mini_os_thread_lock_exit(irq);
#if MINI_OS_SMP
        if (kick_yield != MINI_OS_FALSE)
        {
            if (kick_self != MINI_OS_FALSE)
                (void)mini_os_schedule_yield();
            else
                mini_os_thread_wait_off_cpu(thread, old_core, MINI_OS_TRUE);
        }
#else
        (void)kick_yield;
        (void)kick_self;
        (void)old_core;
#endif
        return MINI_OS_OK;
    }
    thread->cpu_affinity = valid_mask;
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_affinity(mini_os_thread_t* thread, mini_os_uint32_t* cpu_mask)
{
    mini_os_irq_t irq;

    if (thread == MINI_OS_NULL || cpu_mask == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    *cpu_mask = thread->cpu_affinity;
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_state(mini_os_thread_t* thread, mini_os_thread_state_t* state)
{
    if (!thread || !state)
        return MINI_OS_ERR_INVAL;
    *state = thread->state;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_set_user_data(mini_os_thread_t* thread, mini_os_user_data_t user_data)
{
    if (!thread)
        return MINI_OS_ERR_INVAL;
    thread->user_data = user_data;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_user_data(mini_os_thread_t* thread, mini_os_user_data_t* user_data)
{
    if (!thread || !user_data)
        return MINI_OS_ERR_INVAL;
    *user_data = thread->user_data;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_set_cleanup(mini_os_thread_t* thread, void (*cleanup)(void*), void* arg)
{
    mini_os_irq_t irq;

    if (!thread)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_thread_lock_enter();
    thread->thread_cleanup = cleanup;
    thread->thread_cleanup_arg = (cleanup != MINI_OS_NULL) ? arg : MINI_OS_NULL;
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

#if MINI_OS_THREAD_DEADLINE
static mini_os_err_t mini_os_deadline_thread_start(mini_os_thread_t* thread, mini_os_tick_t runtime, mini_os_tick_t period, mini_os_uint32_t valid_mask)
{
    mini_os_irq_t irq = mini_os_thread_lock_enter();
    mini_os_irq_t sched_irq = mini_os_sched_lock_enter_all();

    thread->cpu_affinity = valid_mask;
    thread->core_id = (mini_os_uint8_t)mini_os_schedule_pick_core(valid_mask, MINI_OS_TRUE, runtime, period);
    if (mini_os_dl_bandwidth_reserve_core((mini_os_uint32_t)thread->core_id, runtime, period) != MINI_OS_OK)
    {
        mini_os_sched_lock_exit_all(sched_irq);
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_BUSY;
    }
    mini_os_thread_registry_add(thread);
    if (mini_os_add_thread_to_ready_running_list(thread) != MINI_OS_OK)
    {
        mini_os_thread_registry_remove(thread);
        mini_os_dl_bandwidth_release_core((mini_os_uint32_t)thread->core_id, runtime, period);
        mini_os_sched_lock_exit_all(sched_irq);
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    mini_os_dl_all_list_add(thread);
    mini_os_sched_lock_exit_all(sched_irq);
    mini_os_thread_lock_exit(irq);

    mini_os_schedule_preempt_core((mini_os_uint32_t)thread->core_id);
    if ((mini_os_uint32_t)thread->core_id == mini_os_cpu_id() && !mini_os_port_in_isr())
        mini_os_barrier();
    return MINI_OS_OK;
}

mini_os_thread_t* mini_os_deadline_thread_create_affinity(const char* name, mini_os_uint32_t stack_size, mini_os_tick_t deadline, mini_os_tick_t period, mini_os_tick_t runtime, void (*entry)(void*), void* const parameter,
                                                          mini_os_uint32_t cpu_mask)
{
    mini_os_thread_t* thread;
    mini_os_uint32_t* stack;
    mini_os_size_t    aligned;
    mini_os_uint32_t  valid_mask = cpu_mask & MINI_OS_CPU_AFFINITY_ALL;

    if (stack_size == 0 || !entry || valid_mask == 0u)
        return MINI_OS_NULL;
    if (mini_os_dl_params_valid(runtime, deadline, period) == MINI_OS_FALSE)
        return MINI_OS_NULL;
    if (mini_os_thread_alloc_pair(stack_size, MINI_OS_FALSE, &aligned, &thread, &stack) == MINI_OS_FALSE)
        return MINI_OS_NULL;

    if (mini_os_thread_init(thread, name, aligned, MINI_OS_DL_THREAD_PRIORITY, entry, parameter, stack) != MINI_OS_OK ||
        mini_os_deadline_thread_init(thread, runtime, deadline, period) != MINI_OS_OK)
    {
        mini_os_free(stack);
        mini_os_free(thread);
        return MINI_OS_NULL;
    }
    thread->is_heap_owned = MINI_OS_TRUE;
    if (mini_os_deadline_thread_start(thread, runtime, period, valid_mask) != MINI_OS_OK)
    {
        mini_os_free(stack);
        mini_os_free(thread);
        return MINI_OS_NULL;
    }
    return thread;
}

mini_os_thread_t* mini_os_deadline_thread_create(const char* name, mini_os_uint32_t stack_size, mini_os_tick_t deadline, mini_os_tick_t period, mini_os_tick_t runtime, void (*entry)(void*), void* const parameter)
{
    return mini_os_deadline_thread_create_affinity(name, stack_size, deadline, period, runtime, entry, parameter, MINI_OS_CPU_AFFINITY_ALL);
}

mini_os_thread_t* mini_os_deadline_thread_create_affinity_static(const char* name, mini_os_uint32_t stack_size, mini_os_tick_t deadline, mini_os_tick_t period, mini_os_tick_t runtime, void (*entry)(void*), void* const parameter,
                                                                 mini_os_uint32_t* stack_buffer, mini_os_thread_t* task_buffer, mini_os_uint32_t cpu_mask)
{
    mini_os_uint32_t valid_mask = cpu_mask & MINI_OS_CPU_AFFINITY_ALL;

    if (stack_size == 0 || !entry || !stack_buffer || !task_buffer || valid_mask == 0u)
        return MINI_OS_NULL;
    if (mini_os_dl_params_valid(runtime, deadline, period) == MINI_OS_FALSE)
        return MINI_OS_NULL;
    stack_size &= ~(mini_os_uint32_t)(MINI_OS_STACK_ALIGN_SIZE - 1u);
    if (mini_os_thread_init(task_buffer, name, stack_size, MINI_OS_DL_THREAD_PRIORITY, entry, parameter, stack_buffer) != MINI_OS_OK ||
        mini_os_deadline_thread_init(task_buffer, runtime, deadline, period) != MINI_OS_OK ||
        mini_os_deadline_thread_start(task_buffer, runtime, period, valid_mask) != MINI_OS_OK)
        return MINI_OS_NULL;
    return task_buffer;
}

mini_os_thread_t* mini_os_deadline_thread_create_static(const char* name, mini_os_uint32_t stack_size, mini_os_tick_t deadline, mini_os_tick_t period, mini_os_tick_t runtime, void (*entry)(void*), void* const parameter,
                                                        mini_os_uint32_t* stack_buffer, mini_os_thread_t* task_buffer)
{
    return mini_os_deadline_thread_create_affinity_static(name, stack_size, deadline, period, runtime, entry, parameter, stack_buffer, task_buffer, MINI_OS_CPU_AFFINITY_ALL);
}
#endif /* MINI_OS_THREAD_DEADLINE */

#if MINI_OS_THREAD_EDF
mini_os_err_t mini_os_thread_set_deadline(mini_os_thread_t* thread, mini_os_tick_t deadline)
{
    mini_os_thread_state_t   state;
    mini_os_irq_t            irq;
    mini_os_bool_t           relink;
    mini_os_tick_t           now = 0;

    mini_os_irq_t            sched_irq;
    mini_os_remote_preempt_t remote;

    if (thread == MINI_OS_NULL
#if MINI_OS_THREAD_DEADLINE
        || thread->sched_policy == MINI_OS_SCHED_DEADLINE
#endif
    )
        return MINI_OS_ERR_INVAL;

    irq = mini_os_thread_lock_enter();
    sched_irq = mini_os_sched_lock_enter_all();
    state = thread->state;
    relink = (state == MINI_OS_THREAD_STATE_READY || state == MINI_OS_THREAD_STATE_RUNNING) ? MINI_OS_TRUE : MINI_OS_FALSE;

    if (relink == MINI_OS_TRUE)
        (void)mini_os_remove_thread_from_ready_running_list(thread);

    if (deadline == 0)
    {
        thread->sched_policy = MINI_OS_SCHED_NORMAL;
        thread->dl_deadline_time = 0;
    }
    else
    {
        (void)mini_os_get_tick(&now);
        thread->sched_policy = MINI_OS_SCHED_EDF;
        thread->dl_deadline_time = now + deadline;
    }

    if (relink == MINI_OS_TRUE)
    {
        thread->state = MINI_OS_THREAD_STATE_SUSPENDED;
        (void)mini_os_add_thread_to_ready_running_list(thread);
        if (state == MINI_OS_THREAD_STATE_RUNNING)
            thread->state = MINI_OS_THREAD_STATE_RUNNING;
    }
    remote = mini_os_thread_remote_preempt_capture(thread, relink, state);
    mini_os_sched_lock_exit_all(sched_irq);
    mini_os_thread_lock_exit(irq);

    /* Propagate updated own deadline across held/waited mutexes. */
    (void)mini_os_mutex_priority_recompute(thread);
    mini_os_thread_remote_preempt_flush(remote);
    mini_os_thread_reschedule_if_preempted();
    return MINI_OS_OK;
}
#endif /* MINI_OS_THREAD_EDF */

#if MINI_OS_THREAD_DEADLINE
mini_os_err_t mini_os_thread_get_dl_miss_count(mini_os_thread_t* thread, mini_os_uint32_t* count)
{
    if (thread == MINI_OS_NULL || count == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *count = thread->dl_miss_count;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_dl_finish_count(mini_os_thread_t* thread, mini_os_uint32_t* count)
{
    if (thread == MINI_OS_NULL || count == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *count = thread->dl_finish_count;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_dl_throttle_count(mini_os_thread_t* thread, mini_os_uint32_t* count)
{
    if (thread == MINI_OS_NULL || count == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *count = thread->dl_throttle_count;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_deadline_thread_set_bandwidth(mini_os_thread_t* thread, mini_os_tick_t runtime, mini_os_tick_t period)
{
    mini_os_irq_t irq;
    mini_os_irq_t sched_irq;

    if (thread == MINI_OS_NULL || thread->sched_policy != MINI_OS_SCHED_DEADLINE)
        return MINI_OS_ERR_INVAL;
    if (runtime < 0 || period < 0)
        return MINI_OS_ERR_INVAL;

    if (runtime == 0)
        runtime = thread->dl_run_time;
    if (period == 0)
        period = thread->dl_period;
    if (runtime <= 0 || period <= 0 || runtime > period)
        return MINI_OS_ERR_INVAL;
    if (runtime == thread->dl_run_time && period == thread->dl_period)
        return MINI_OS_OK;

    irq = mini_os_thread_lock_enter();
    sched_irq = mini_os_sched_lock_enter_all();
    if (thread->state != MINI_OS_THREAD_STATE_BLOCKED && thread->state != MINI_OS_THREAD_STATE_SUSPENDED)
    {
        mini_os_sched_lock_exit_all(sched_irq);
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_BUSY;
    }

    /* Swap admission reservation atomically on owning core, rolling back to old ticket if cap is exceeded. */
    mini_os_dl_bandwidth_release_core((mini_os_uint32_t)thread->core_id, thread->dl_run_time, thread->dl_period);
    if (mini_os_dl_bandwidth_reserve_core((mini_os_uint32_t)thread->core_id, runtime, period) != MINI_OS_OK)
    {
        (void)mini_os_dl_bandwidth_reserve_core((mini_os_uint32_t)thread->core_id, thread->dl_run_time, thread->dl_period);
        mini_os_sched_lock_exit_all(sched_irq);
        mini_os_thread_lock_exit(irq);
        return MINI_OS_ERR_BUSY;
    }

    thread->dl_run_time = runtime;
    thread->dl_period = period;
    if (thread->dl_budget > runtime)
        thread->dl_budget = runtime;
    mini_os_sched_lock_exit_all(sched_irq);
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}
#endif /* MINI_OS_THREAD_DEADLINE */
#if MINI_OS_FIND_BY_NAME
mini_os_thread_t* mini_os_thread_find_by_name(const char* name)
{
    mini_os_thread_t* found = MINI_OS_NULL;
    mini_os_irq_t     irq;

    if (!name)
        return MINI_OS_NULL;
    irq = mini_os_thread_lock_enter();
    if (g_threads_list.next != MINI_OS_NULL)
    {
        for (mini_os_list_t* node = g_threads_list.next; node != &g_threads_list; node = node->next)
        {
            mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, g_list_node);
            if (thread->state != MINI_OS_THREAD_STATE_TERMINATED && thread->state != MINI_OS_THREAD_STATE_INVALID && MINI_OS_STRCMP(thread->thread_name, name) == 0)
            {
                found = thread;
                break;
            }
        }
    }
    mini_os_thread_lock_exit(irq);
    return found;
}
#endif
#if MINI_OS_TIME_SLICE
mini_os_err_t mini_os_thread_set_timeslice(mini_os_thread_t* thread, mini_os_tick_t tick)
{
    mini_os_irq_t irq;

    if (thread == MINI_OS_NULL || tick < 0)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_thread_lock_enter();
    for (;;)
    {
        mini_os_uint32_t core = (mini_os_uint32_t)thread->core_id;
        mini_os_irq_t    s_irq = mini_os_sched_lock_enter_core(core);

        if ((mini_os_uint32_t)thread->core_id == core)
        {
            thread->init_tick_num = tick;
            thread->remain_tick = tick;
            mini_os_sched_lock_exit_core(core, s_irq);
            break;
        }
        mini_os_sched_lock_exit_core(core, s_irq);
    }
    mini_os_thread_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_thread_get_timeslice(mini_os_thread_t* thread, mini_os_tick_t* tick)
{
    if (thread == MINI_OS_NULL || tick == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *tick = thread->init_tick_num;
    return MINI_OS_OK;
}
#endif

#if MINI_OS_STACK_OVERFLOW_CHECK
void mini_os_thread_stacks_check(void)
{
    mini_os_uint32_t c;
    mini_os_irq_t    irq;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        mini_os_irq_t    sched_irq = mini_os_sched_lock_enter_core(c);
        mini_os_uint32_t bmp = g_cpu_sched[c].priority;

        while (bmp != 0u)
        {
            mini_os_uint32_t p = (mini_os_uint32_t)MINI_OS_CTZ(bmp);
            mini_os_list_t*  node;

            bmp &= (bmp - 1u);
            for (node = g_cpu_sched[c].ready_running_list[p].next; node != &g_cpu_sched[c].ready_running_list[p]; node = node->next)
            {
                mini_os_thread_t* t = mini_os_container_of(node, mini_os_thread_t, list_node);

                if (t->stack_addr != MINI_OS_NULL && *(volatile mini_os_uint32_t*)t->stack_addr != MINI_OS_STACK_MAGIC)
                {
                    mini_os_sched_lock_exit_core(c, sched_irq);
                    mini_os_smp_panic_halt();
                }
            }
        }
#if MINI_OS_THREAD_DEADLINE
        {
            mini_os_list_t* node;

            for (node = g_cpu_sched[c].dl_all_list.next; node != &g_cpu_sched[c].dl_all_list; node = node->next)
            {
                mini_os_thread_t* t = mini_os_container_of(node, mini_os_thread_t, dl_all_node);

                if (t->stack_addr != MINI_OS_NULL && *(volatile mini_os_uint32_t*)t->stack_addr != MINI_OS_STACK_MAGIC)
                {
                    mini_os_sched_lock_exit_core(c, sched_irq);
                    mini_os_smp_panic_halt();
                }
            }
        }
#endif
        mini_os_sched_lock_exit_core(c, sched_irq);
    }
#if MINI_OS_FIND_BY_NAME
    irq = mini_os_thread_lock_enter();
    if (g_threads_list.next != MINI_OS_NULL)
    {
        mini_os_list_t* node;

        for (node = g_threads_list.next; node != &g_threads_list; node = node->next)
        {
            mini_os_thread_t* t = mini_os_container_of(node, mini_os_thread_t, g_list_node);

            if (t->state != MINI_OS_THREAD_STATE_TERMINATED && t->state != MINI_OS_THREAD_STATE_INVALID &&
                t->stack_addr != MINI_OS_NULL && *(volatile mini_os_uint32_t*)t->stack_addr != MINI_OS_STACK_MAGIC)
            {
                mini_os_thread_lock_exit(irq);
                mini_os_smp_panic_halt();
            }
        }
    }
    mini_os_thread_lock_exit(irq);
#else
    (void)irq;
#endif
}
#endif /* MINI_OS_STACK_OVERFLOW_CHECK */

MINI_OS_WEAK mini_os_err_t mini_os_thread_idle_hook(idle_hook_t hook, void* param)
{
    while (1)
    {
        mini_os_thread_defunct_execute();
#if MINI_OS_STACK_OVERFLOW_CHECK
        mini_os_stack_overflow_check();
#endif
        if (hook != MINI_OS_NULL)
            hook(param);
#if MINI_OS_SMP
        if (mini_os_schedule_idle_pull() != MINI_OS_FALSE)
        {
            (void)mini_os_schedule_yield();
            continue;
        }
#endif
#if MINI_OS_TICKLESS_IDLE
        mini_os_tickless_idle_sleep();
#else
        mini_os_wfi();
#endif
    }
    return MINI_OS_OK;
}

MINI_OS_WEAK void mini_os_thread_idle_entry(void* param) { mini_os_thread_idle_hook(MINI_OS_NULL, param); }

MINI_OS_WEAK void mini_os_thread_idle_create(void)
{
    mini_os_uint32_t c;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
        s_idle_threads[c] = mini_os_thread_create_affinity(MINI_OS_IDLE_THREAD_NAME, MINI_OS_DEFAULT_IDLE_STACK_SIZE, MINI_OS_PRIORITY - 1, mini_os_thread_idle_entry, MINI_OS_NULL, (1u << c));
}

#if MINI_OS_MEM_TRACE
mini_os_size_t mini_os_mem_trace_owner_get(void)
{
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return 0u;
    return (mini_os_size_t)mini_os_current_thread;
}

mini_os_uint32_t mini_os_mem_trace_tick_get(void)
{
    mini_os_tick_t t = 0u;

    (void)mini_os_get_tick(&t);
    return (mini_os_uint32_t)t;
}

mini_os_uint32_t mini_os_mem_trace_core_get(void) { return mini_os_port_core_id(); }
#endif

/**
 * @file schedule.c
 * @author H-000-H
 * @brief Scheduler, CBS/GRUB deadline accounting, thread time wheel, and sync-wait implementation
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <schedule.h>

#include "minierr.h"
#include <list.h>
#include <mini_config.h>
#if MINI_OS_MPU
#include <mpu.h>
#endif
#include <port.h>
#include <redef.h>
#include <semaphore.h>
#include <thread.h>
#include <timer.h>

mini_os_uint32_t g_priority = 0u;
mini_os_list_t   g_ready_running_list[MINI_OS_PRIORITY];

extern mini_os_thread_t* mini_os_current_thread;

static mini_os_uint8_t s_current_priority = 0;

mini_os_uint32_t g_global_tick = 0;
#if MINI_OS_LONG_TIME
mini_os_uint32_t g_global_tick_overflow = 0;
#endif

MINI_OS_ASSERT(MINI_OS_PRIORITY >= 2 && MINI_OS_PRIORITY <= 32, "MINI_OS_PRIORITY must be in [2, 32] (single 32-bit ready bitmap)");
#if MINI_OS_TICK_WHEEL_OPT
MINI_OS_ASSERT(MINI_OS_TICK_WHEEL == 31u, "MINI_OS_TICK_WHEEL_OPT requires 31-slot Mersenne prime wheel");

static mini_os_list_t   s_wheel[MINI_OS_TICK_WHEEL];
static mini_os_uint32_t s_wheel_min_expire[MINI_OS_TICK_WHEEL];
static mini_os_uint32_t s_wheel_bitmap = 0u;
static mini_os_uint32_t s_wheel_nearest_expire = 0u;
static mini_os_bool_t   s_wheel_nearest_valid = MINI_OS_FALSE;
static mini_os_bool_t   s_wheel_nearest_dirty = MINI_OS_FALSE;
#else
MINI_OS_ASSERT((MINI_OS_TICK_WHEEL & MINI_OS_TICK_WHEEL_MASK) == 0, "MINI_OS_TICK_WHEEL must be a power of 2");

static mini_os_list_t s_wheel[MINI_OS_TICK_WHEEL];
#endif

#if MINI_OS_THREAD_DEADLINE
/* Runnable DL + deadline-promoted threads in global EDF order (not tracked in g_priority). */
static mini_os_list_t s_dl_ready_list;
/* Every live SCHED_DEADLINE task (ready or blocked) so SysTick catches deadlines missed while sleeping. */
static mini_os_list_t s_dl_all_list;

/* True for real DL tasks and mutex holders promoted via dl_deadline_inherit != 0 (so DL waiters
 * are not preempted by later-deadline DL tasks; promoted holders have dl_period == 0 and bypass CBS).
 * Caller holds IRQ lock. */
MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_dl_scheduled(const mini_os_thread_t* thread) { return (mini_os_bool_t)(thread->sched_policy == MINI_OS_SCHED_DEADLINE || thread->dl_deadline_inherit != 0); }
#endif /* MINI_OS_THREAD_DEADLINE */

static mini_os_uint32_t s_current_slot = 0;

#if MINI_OS_THREAD_DEADLINE
#define MINI_OS_DL_BW_SCALE (1u << 20)
#define MINI_OS_DL_BW_MAX ((mini_os_uint64_t)(95u) * MINI_OS_DL_BW_SCALE / 100u)

/* Admitted DL bandwidth sum (changes only on create/teardown/set_bandwidth). */
static mini_os_uint64_t s_dl_this_bw = 0u;
/* Contending DL bandwidth sum in s_dl_ready_list; (s_dl_this_bw - s_dl_running_bw) is GRUB-reclaimable. */
static mini_os_uint64_t s_dl_running_bw = 0u;

/* Task bandwidth (runtime / period) in 1/2^20 CPU units. */
static mini_os_uint64_t mini_os_dl_bw_of(mini_os_tick_t runtime, mini_os_tick_t period) { return ((mini_os_uint64_t)runtime * (mini_os_uint64_t)MINI_OS_DL_BW_SCALE) / (mini_os_uint64_t)period; }

mini_os_err_t mini_os_dl_bandwidth_reserve(mini_os_tick_t runtime, mini_os_tick_t period)
{
    mini_os_uint64_t add = mini_os_dl_bw_of(runtime, period);

    if (s_dl_this_bw + add > (mini_os_uint64_t)MINI_OS_DL_BW_MAX)
        return MINI_OS_ERR_BUSY;
    s_dl_this_bw += add;
    return MINI_OS_OK;
}

void mini_os_dl_bandwidth_release(mini_os_tick_t runtime, mini_os_tick_t period)
{
    mini_os_uint64_t sub = mini_os_dl_bw_of(runtime, period);

    s_dl_this_bw = (s_dl_this_bw >= sub) ? (s_dl_this_bw - sub) : 0u;
}

static mini_os_dl_miss_hook_t s_dl_miss_hook = MINI_OS_NULL;
static void*                  s_dl_miss_param = MINI_OS_NULL;

mini_os_err_t mini_os_dl_miss_hook_set(mini_os_dl_miss_hook_t hook, void* param)
{
    s_dl_miss_hook = hook;
    s_dl_miss_param = param;
    return MINI_OS_OK;
}

/* Count deadline miss and invoke hook before advancing dl_deadline_time. */
static void mini_os_dl_report_miss(mini_os_thread_t* thread)
{
    thread->dl_miss_count++;
    if (s_dl_miss_hook != MINI_OS_NULL)
        s_dl_miss_hook(thread, thread->dl_deadline_time, s_dl_miss_param);
}

static mini_os_dl_finish_hook_t s_dl_finish_hook = MINI_OS_NULL;
static void*                    s_dl_finish_param = MINI_OS_NULL;

mini_os_err_t mini_os_dl_finish_hook_set(mini_os_dl_finish_hook_t hook, void* param)
{
    s_dl_finish_hook = hook;
    s_dl_finish_param = param;
    return MINI_OS_OK;
}

/* Count completed job and invoke hook in thread context. */
static void mini_os_dl_report_finish(mini_os_thread_t* thread)
{
    thread->dl_finish_count++;
    if (s_dl_finish_hook != MINI_OS_NULL)
        s_dl_finish_hook(thread, thread->dl_deadline_time, s_dl_finish_param);
}

static void mini_os_dl_new_job(mini_os_thread_t* thread, mini_os_uint32_t now);
static void mini_os_dl_list_insert(mini_os_thread_t* thread);
#endif /* MINI_OS_THREAD_DEADLINE */

mini_os_err_t mini_os_schedule_init(void)
{
    mini_os_uint32_t i;

    g_priority = 0;
    for (i = 0; i < (mini_os_uint32_t)MINI_OS_PRIORITY; i++)
        mini_os_list_init(&g_ready_running_list[i]);
    for (i = 0; i < (mini_os_uint32_t)MINI_OS_TICK_WHEEL; i++)
    {
        mini_os_list_init(&s_wheel[i]);
#if MINI_OS_TICK_WHEEL_OPT
        s_wheel_min_expire[i] = 0u;
#endif
    }
#if MINI_OS_TICK_WHEEL_OPT
    s_wheel_bitmap = 0u;
    s_wheel_nearest_expire = 0u;
    s_wheel_nearest_valid = MINI_OS_FALSE;
    s_wheel_nearest_dirty = MINI_OS_FALSE;
#endif
#if MINI_OS_THREAD_DEADLINE
    mini_os_list_init(&s_dl_ready_list);
    mini_os_list_init(&s_dl_all_list);
    s_dl_this_bw = 0u;
    s_dl_running_bw = 0u;
#endif
    s_current_slot = 0;
    return MINI_OS_OK;
}

/* Leave CONTROL.SPSEL untouched: PSP holds MINI_OS_NONE_THREAD_TO_RESTORE (0), so
 * switching SPSEL before PendSV entry would stack onto 0xFFFFFFE0; PendSV's EXC_RETURN
 * switches Thread mode onto PSP once the first thread's SP is loaded. */
mini_os_err_t mini_os_schedule_start(void)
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
    MINI_OS_PENDSV_IRQ = lowest_prio;  /* lowest priority: never preempts user IRQs */
    MINI_OS_SYSTICK_IRQ = second_prio; /* one step above PendSV (still masked by critical sections) */
    mini_os_psp_set(MINI_OS_NONE_THREAD_TO_RESTORE);
    mini_os_yield_trigger();
    mini_os_irq_enable();
    return MINI_OS_OK;
}

/* Select next runnable thread and publish in mini_os_current_thread (called from PendSV). */
mini_os_err_t mini_os_schedule_switch(void)
{
    mini_os_list_t*   next_node;
    mini_os_thread_t* next_thread;

    if (mini_os_current_thread != MINI_OS_NULL)
    {
#if MINI_OS_STACK_OVERFLOW_CHECK
        if (mini_os_current_thread->stack_addr != MINI_OS_NULL &&
            (*(volatile mini_os_uint32_t*)mini_os_current_thread->stack_addr != MINI_OS_STACK_MAGIC ||
             (mini_os_uint8_t*)mini_os_current_thread->sp < (mini_os_uint8_t*)mini_os_current_thread->stack_addr + sizeof(mini_os_uint32_t)))
        {
            for (;;)
            {
            }
        }
#endif
        if (mini_os_current_thread->state == MINI_OS_THREAD_STATE_RUNNING)
            mini_os_current_thread->state = MINI_OS_THREAD_STATE_READY;
    }

#if MINI_OS_THREAD_DEADLINE
    if (mini_os_list_is_empty(&s_dl_ready_list) == MINI_OS_FALSE)
    {
        next_node = s_dl_ready_list.next;
    }
    else
#endif
    {
        mini_os_uint8_t old_priority = s_current_priority;
        mini_os_uint8_t next_priority = mini_os_get_highest_priority();

        if (next_priority >= (mini_os_uint8_t)MINI_OS_PRIORITY)
            return MINI_OS_ERR_NODEV;
        s_current_priority = next_priority;

        next_node = g_ready_running_list[next_priority].next;

#if MINI_OS_THREAD_EDF
        /* EDF heads never round-robin; only NORMAL peers rotate. */
        if (mini_os_container_of(next_node, mini_os_thread_t, list_node)->sched_policy == MINI_OS_SCHED_NORMAL)
#endif
        {
            /* Verify current->priority == next_priority because mutex PI can re-link
             * the running thread into another bucket without updating s_current_priority. */
            if (mini_os_current_thread != MINI_OS_NULL && next_priority == old_priority && mini_os_current_thread->priority == next_priority && mini_os_current_thread->state == MINI_OS_THREAD_STATE_READY && mini_os_current_thread->list_node.next != &mini_os_current_thread->list_node)
            {
                next_node = mini_os_current_thread->list_node.next;
                if (next_node == &g_ready_running_list[next_priority])
                    next_node = next_node->next; /* wrap past sentinel */
            }
        }
    }

    next_thread = mini_os_container_of(next_node, mini_os_thread_t, list_node);
#if MINI_OS_TIME_SLICE
    if (next_thread != mini_os_current_thread && next_thread->init_tick_num > 0 && next_thread->remain_tick == 0)
        next_thread->remain_tick = next_thread->init_tick_num;
#endif
    next_thread->state = MINI_OS_THREAD_STATE_RUNNING;
    mini_os_current_thread = next_thread;
#if MINI_OS_MPU
    mini_os_mpu_switch_thread(next_thread);
#endif
    return MINI_OS_OK;
}

mini_os_err_t mini_os_schedule_yield(void)
{
    mini_os_irq_t irq_level = mini_os_irq_save();
    mini_os_yield_trigger();
    mini_os_irq_restore(irq_level);
    mini_os_barrier();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_schedule_yield_isr(void)
{
    mini_os_irq_t irq_level = mini_os_irq_save();

    if (mini_os_current_thread != MINI_OS_NULL)
    {
        mini_os_bool_t preempt = MINI_OS_FALSE;

#if MINI_OS_THREAD_DEADLINE
        if (mini_os_list_is_empty(&s_dl_ready_list) == MINI_OS_FALSE)
        {
            if (s_dl_ready_list.next != &mini_os_current_thread->list_node)
                preempt = MINI_OS_TRUE;
        }
        else
#endif
        {
            mini_os_uint8_t highest = mini_os_get_highest_priority();

            if (highest < mini_os_current_thread->priority)
                preempt = MINI_OS_TRUE;
#if MINI_OS_THREAD_EDF
            else if (highest == mini_os_current_thread->priority && highest < (mini_os_uint8_t)MINI_OS_PRIORITY)
            {
                /* Same-priority EDF head has an earlier deadline than the running thread. */
                mini_os_list_t* head = g_ready_running_list[highest].next;

                if (head != &g_ready_running_list[highest] && head != &mini_os_current_thread->list_node && mini_os_container_of(head, mini_os_thread_t, list_node)->sched_policy == MINI_OS_SCHED_EDF)
                    preempt = MINI_OS_TRUE;
            }
#endif
        }
        if (preempt == MINI_OS_TRUE)
            mini_os_yield_trigger();
    }
    mini_os_irq_restore(irq_level);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_schedule_preempt(void)
{
    (void)mini_os_schedule_yield_isr();
    mini_os_barrier();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_add_thread_to_ready_running_list(mini_os_thread_t* thread)
{
    if (!thread || thread->state == MINI_OS_THREAD_STATE_READY || thread->state == MINI_OS_THREAD_STATE_RUNNING || thread->priority >= MINI_OS_PRIORITY)
        return MINI_OS_ERR_INVAL;
    mini_os_irq_t irq_level = mini_os_irq_save();
    thread->state = MINI_OS_THREAD_STATE_READY;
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
        mini_os_dl_list_insert(thread);
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
            s_dl_running_bw += mini_os_dl_bw_of(thread->dl_run_time, (mini_os_tick_t)thread->dl_period);
    }
    else
#endif /* MINI_OS_THREAD_DEADLINE */
#if MINI_OS_THREAD_EDF
        if (thread->sched_policy == MINI_OS_SCHED_EDF)
    {
        /* Queue EDF threads by effective deadline ahead of all NORMAL peers (FIFO on ties). */
        mini_os_list_t* head = &g_ready_running_list[thread->priority];
        mini_os_list_t* node;

        for (node = head->next; node != head; node = node->next)
        {
            mini_os_thread_t* ready = mini_os_container_of(node, mini_os_thread_t, list_node);

            if (ready->sched_policy == MINI_OS_SCHED_NORMAL)
                break;
            if (mini_os_deadline_before(mini_os_thread_effective_deadline(thread), mini_os_thread_effective_deadline(ready)) == MINI_OS_TRUE)
                break;
        }
        (void)mini_os_list_add(node, node->prev, &thread->list_node);
        g_priority |= (1u << thread->priority);
    }
    else
#endif /* MINI_OS_THREAD_EDF */
    {
        (void)mini_os_list_tail(&thread->list_node, &g_ready_running_list[thread->priority]);
        g_priority |= (1u << thread->priority);
    }
    mini_os_irq_restore(irq_level);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_remove_thread_from_ready_running_list(mini_os_thread_t* thread)
{
    if (!thread || (thread->state != MINI_OS_THREAD_STATE_READY && thread->state != MINI_OS_THREAD_STATE_RUNNING) || thread->priority >= MINI_OS_PRIORITY)
        return MINI_OS_ERR_INVAL;

    mini_os_irq_t irq_level = mini_os_irq_save();

    mini_os_list_remove(&thread->list_node);

#if MINI_OS_THREAD_DEADLINE
    if (mini_os_dl_scheduled(thread) != MINI_OS_FALSE)
    {
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE)
        {
            mini_os_uint64_t bw = mini_os_dl_bw_of(thread->dl_run_time, (mini_os_tick_t)thread->dl_period);

            s_dl_running_bw = (s_dl_running_bw >= bw) ? (s_dl_running_bw - bw) : 0u;
        }
        mini_os_irq_restore(irq_level);
        return MINI_OS_OK;
    }
#endif
    if (mini_os_list_is_empty(&g_ready_running_list[thread->priority]))
        g_priority &= ~(1u << thread->priority);

    mini_os_irq_restore(irq_level);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_wheel_remove(mini_os_thread_t* thread)
{
    if (!thread || thread->state != MINI_OS_THREAD_STATE_BLOCKED)
        return MINI_OS_ERR_INVAL;

    mini_os_irq_t irq_level = mini_os_irq_save();

#if MINI_OS_TICK_WHEEL_OPT
    mini_os_uint32_t s = thread->wheel_slot;

    mini_os_list_remove(&thread->list_node);
    if (s < (mini_os_uint32_t)MINI_OS_TICK_WHEEL)
    {
        if (mini_os_list_is_empty(&s_wheel[s]))
        {
            s_wheel_bitmap &= ~(1u << s);
            if (s_wheel_bitmap == 0u)
            {
                s_wheel_nearest_valid = MINI_OS_FALSE;
                s_wheel_nearest_dirty = MINI_OS_FALSE;
            }
            else if (s_wheel_nearest_valid != MINI_OS_FALSE && thread->expire_tick == s_wheel_nearest_expire)
            {
                s_wheel_nearest_dirty = MINI_OS_TRUE;
            }
        }
        else
        {
            s_wheel_min_expire[s] = mini_os_container_of(s_wheel[s].next, mini_os_thread_t, list_node)->expire_tick;
            if (s_wheel_nearest_valid != MINI_OS_FALSE && thread->expire_tick == s_wheel_nearest_expire)
                s_wheel_nearest_dirty = MINI_OS_TRUE;
        }
    }
    thread->expire_tick = 0u;
    thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
#else
    mini_os_list_remove(&thread->list_node);
    thread->round = 0;
    thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
#endif

    mini_os_irq_restore(irq_level);
    return MINI_OS_OK;
}

#if MINI_OS_THREAD_DEADLINE
/* Insert into s_dl_ready_list by effective deadline (FIFO on ties). Caller holds IRQ lock. */
static void mini_os_dl_list_insert(mini_os_thread_t* thread)
{
    mini_os_list_t* node;

    for (node = s_dl_ready_list.next; node != &s_dl_ready_list; node = node->next)
    {
        mini_os_thread_t* ready = mini_os_container_of(node, mini_os_thread_t, list_node);
        if (mini_os_deadline_before(mini_os_thread_effective_deadline(thread), mini_os_thread_effective_deadline(ready)) == MINI_OS_TRUE)
            break;
    }
    (void)mini_os_list_add(node, node->prev, &thread->list_node);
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
    mini_os_irq_t irq = mini_os_irq_save();

    mini_os_list_tail(&thread->dl_all_node, &s_dl_all_list);
    mini_os_irq_restore(irq);
}

void mini_os_dl_all_list_remove(mini_os_thread_t* thread)
{
    mini_os_irq_t irq = mini_os_irq_save();

    mini_os_list_remove(&thread->dl_all_node);
    mini_os_irq_restore(irq);
}

/* Sweep s_dl_all_list for expired own deadlines: report misses even for blocked tasks
 * (non-deferrable CBS) and re-sort only runnable ones in s_dl_ready_list. Caller holds IRQ lock. */
static void mini_os_dl_replenish_due(void)
{
    mini_os_uint32_t now = g_global_tick;
    mini_os_list_t*  node;
    mini_os_list_t*  next;

    for (node = s_dl_all_list.next; node != &s_dl_all_list; node = next)
    {
        mini_os_thread_t* thread  = mini_os_container_of(node, mini_os_thread_t, dl_all_node);
        mini_os_bool_t    on_ready;

        next = node->next;
        if (thread->sched_policy != MINI_OS_SCHED_DEADLINE)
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
            mini_os_dl_list_insert(thread);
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
static void mini_os_dl_tick_decrement(mini_os_thread_t* current)
{
    mini_os_uint64_t delta;

    if (s_dl_this_bw == 0u)
        return;
    if (current == MINI_OS_NULL || current->sched_policy != MINI_OS_SCHED_DEADLINE || current->dl_throttled == MINI_OS_TRUE)
        return;

    delta = (s_dl_running_bw * (mini_os_uint64_t)MINI_OS_DL_BW_SCALE) / s_dl_this_bw;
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
    mini_os_uint32_t  remain;
    mini_os_bool_t    late;
    mini_os_irq_t     irq;

    if (current == MINI_OS_NULL || current->sched_policy != MINI_OS_SCHED_DEADLINE)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_irq_save();
    late = (mini_os_tick_until((mini_os_tick_t)current->dl_deadline_time) == 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
    current->dl_job_done = MINI_OS_TRUE;
    mini_os_irq_restore(irq);

    mini_os_dl_report_finish(current);
    if (late == MINI_OS_TRUE)
    {
        irq = mini_os_irq_save();
        mini_os_dl_report_miss(current);
        mini_os_irq_restore(irq);
    }

    irq = mini_os_irq_save();
    remain = mini_os_tick_until((mini_os_tick_t)current->dl_deadline_time);
    if (remain == 0u)
        remain = 1u;
    mini_os_remove_thread_from_ready_running_list(current);
    mini_os_wheel_insert(current, remain);
    mini_os_irq_restore(irq);
    (void)mini_os_schedule_yield();
    return MINI_OS_OK;
}
#endif /* MINI_OS_THREAD_DEADLINE */

#if MINI_OS_TICK_WHEEL_OPT
/* Wake all due threads in one sorted prime-wheel slot (early-exits on first future node). Caller holds IRQ lock. */
static void mini_os_wheel_process_slot(mini_os_uint32_t slot, mini_os_uint32_t now)
{
    mini_os_list_t*   head;
    mini_os_thread_t* thread;

    if ((s_wheel_bitmap & (1u << slot)) == 0u)
        return;
    if ((mini_os_int32_t)(s_wheel_min_expire[slot] - now) > 0)
        return;

    head = &s_wheel[slot];
    while (mini_os_list_is_empty(head) == MINI_OS_FALSE)
    {
        thread = mini_os_container_of(head->next, mini_os_thread_t, list_node);
        if ((mini_os_int32_t)(thread->expire_tick - now) > 0)
        {
            s_wheel_min_expire[slot] = thread->expire_tick;
            break;
        }

        mini_os_list_remove(&thread->list_node);
        thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
        if (s_wheel_nearest_valid != MINI_OS_FALSE && thread->expire_tick == s_wheel_nearest_expire)
            s_wheel_nearest_dirty = MINI_OS_TRUE;
        thread->expire_tick = 0u;

        if (mini_os_list_is_empty(head))
        {
            s_wheel_bitmap &= ~(1u << slot);
            if (s_wheel_bitmap == 0u)
            {
                s_wheel_nearest_valid = MINI_OS_FALSE;
                s_wheel_nearest_dirty = MINI_OS_FALSE;
            }
        }
        else
        {
            s_wheel_min_expire[slot] = mini_os_container_of(head->next, mini_os_thread_t, list_node)->expire_tick;
        }

#if MINI_OS_THREAD_DEADLINE
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE && thread->dl_throttled == MINI_OS_TRUE)
        {
            if (thread->dl_job_done == MINI_OS_FALSE)
                mini_os_dl_report_miss(thread);
            mini_os_dl_new_job(thread, now);
        }
#endif
        if (thread->wait_list != MINI_OS_NULL)
        {
            mini_os_sync_wake_thread(thread, MINI_OS_FALSE);
        }
        else
        {
            mini_os_add_thread_to_ready_running_list(thread);
        }
    }
}

static void mini_os_tick_decrement(void)
{
    s_current_slot = (s_current_slot + 1u == (mini_os_uint32_t)MINI_OS_TICK_WHEEL) ? 0u : (s_current_slot + 1u);
    mini_os_wheel_process_slot(s_current_slot, g_global_tick);
}

/* Return ticks until earliest thread wakeup in s_wheel (MINI_OS_UINT32_MAX if empty). Caller holds IRQ lock. */
static mini_os_uint32_t mini_os_wheel_next_expire_delta_locked(mini_os_uint32_t now)
{
    if (s_wheel_bitmap == 0u)
        return MINI_OS_UINT32_MAX;

    if (s_wheel_nearest_valid == MINI_OS_FALSE || s_wheel_nearest_dirty != MINI_OS_FALSE)
    {
        mini_os_uint32_t bm = s_wheel_bitmap;
        mini_os_uint32_t best = 0u;
        mini_os_bool_t   first = MINI_OS_TRUE;

        while (bm != 0u)
        {
            mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);
            mini_os_uint32_t smin = s_wheel_min_expire[s];

            bm &= (bm - 1u);
            if (first != MINI_OS_FALSE || (mini_os_int32_t)(smin - best) < 0)
            {
                best = smin;
                first = MINI_OS_FALSE;
            }
        }
        s_wheel_nearest_expire = best;
        s_wheel_nearest_valid = MINI_OS_TRUE;
        s_wheel_nearest_dirty = MINI_OS_FALSE;
    }

    if ((mini_os_int32_t)(s_wheel_nearest_expire - now) <= 0)
        return 0u;
    return s_wheel_nearest_expire - now;
}
#else
/* Advance thread time wheel one slot and wake expired delays/throttles/sync timeouts. Caller holds IRQ lock. */
static void mini_os_tick_decrement(void)
{
    mini_os_list_t *  node, *next;
    mini_os_thread_t* thread;
    s_current_slot = (s_current_slot + 1) & MINI_OS_TICK_WHEEL_MASK;

    for (node = s_wheel[s_current_slot].next; node != &s_wheel[s_current_slot]; node = next)
    {
        next = node->next;
        thread = mini_os_container_of(node, mini_os_thread_t, list_node);
        if (thread->round > 0)
        {
            thread->round--;
            continue;
        }

        mini_os_list_remove(&thread->list_node);
        thread->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
#if MINI_OS_THREAD_DEADLINE
        if (thread->sched_policy == MINI_OS_SCHED_DEADLINE && thread->dl_throttled == MINI_OS_TRUE)
        {
            if (thread->dl_job_done == MINI_OS_FALSE)
                mini_os_dl_report_miss(thread);
            mini_os_dl_new_job(thread, g_global_tick);
        }
#endif
        if (thread->wait_list != MINI_OS_NULL)
        {
            mini_os_sync_wake_thread(thread, MINI_OS_FALSE);
        }
        else
        {
            mini_os_add_thread_to_ready_running_list(thread);
        }
    }
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

mini_os_err_t mini_os_wheel_insert(mini_os_thread_t* thread, mini_os_uint32_t ticks)
{
#if MINI_OS_TICK_WHEEL_OPT
    mini_os_uint32_t slot;
    mini_os_uint32_t expire;
    mini_os_list_t*  head;

    if (thread == MINI_OS_NULL || ticks == 0u)
        return MINI_OS_ERR_INVAL;

    slot = mini_os_wheel_mod31(s_current_slot + ticks);
    expire = g_global_tick + ticks;

    thread->expire_tick = expire;
    thread->wheel_slot = (mini_os_uint8_t)slot;
    thread->state = MINI_OS_THREAD_STATE_BLOCKED;

    head = &s_wheel[slot];
    if (mini_os_list_is_empty(head))
    {
        (void)mini_os_list_tail(&thread->list_node, head);
        s_wheel_min_expire[slot] = expire;
        s_wheel_bitmap |= (1u << slot);
    }
    else if ((mini_os_int32_t)(expire - s_wheel_min_expire[slot]) < 0)
    {
        (void)mini_os_list_head(&thread->list_node, head);
        s_wheel_min_expire[slot] = expire;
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

            if ((mini_os_uint32_t)(expire - s_wheel_min_expire[slot]) <= (mini_os_uint32_t)(tail->expire_tick - expire))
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

    if (s_wheel_nearest_valid == MINI_OS_FALSE)
    {
        s_wheel_nearest_expire = expire;
        s_wheel_nearest_valid = MINI_OS_TRUE;
        s_wheel_nearest_dirty = MINI_OS_FALSE;
    }
    else if (s_wheel_nearest_dirty == MINI_OS_FALSE && (mini_os_int32_t)(expire - s_wheel_nearest_expire) < 0)
    {
        s_wheel_nearest_expire = expire;
    }
    return MINI_OS_OK;
#else
    mini_os_uint32_t slot, round;

    if (thread == MINI_OS_NULL || ticks == 0u)
        return MINI_OS_ERR_INVAL;

    slot = (s_current_slot + ticks) & MINI_OS_TICK_WHEEL_MASK;
    round = (ticks - 1u) >> (MINI_OS_CTZ(MINI_OS_TICK_WHEEL));

    thread->round = round;
    thread->wheel_slot = (mini_os_uint8_t)slot;
    thread->state = MINI_OS_THREAD_STATE_BLOCKED;
    mini_os_list_tail(&thread->list_node, &s_wheel[slot]);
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
    mini_os_uint32_t remain;

    if (thread == MINI_OS_NULL || thread->wheel_slot >= MINI_OS_TICK_WHEEL)
        return 0u;
    remain = ((mini_os_uint32_t)thread->wheel_slot - s_current_slot) & MINI_OS_TICK_WHEEL_MASK;
    if (remain == 0u)
        remain = MINI_OS_TICK_WHEEL; /* zero slot distance = full revolution (matches ticks - 1 round formula) */
    return remain + thread->round * MINI_OS_TICK_WHEEL;
#endif
}

void mini_os_schedule_delay(mini_os_uint32_t ticks)
{
    mini_os_irq_t irq_level;

    if (mini_os_current_thread == MINI_OS_NULL || ticks == 0u)
        return;
    irq_level = mini_os_irq_save();

    mini_os_remove_thread_from_ready_running_list(mini_os_current_thread);
    mini_os_wheel_insert(mini_os_current_thread, ticks);

    mini_os_irq_restore(irq_level);
    mini_os_schedule_yield();
}

mini_os_err_t mini_os_sync_wait_park_ex(mini_os_list_t* wait_list, mini_os_uint32_t wait_mask, mini_os_tick_t timeout_tick, mini_os_irq_t irq_level, mini_os_obj_t* wait_obj, void* wait_storage, void* wait_aux_free, mini_os_size_t wait_size,
                                        mini_os_bool_t* out_ref_held)
{
    mini_os_thread_t* current;
    mini_os_bool_t    status;
    mini_os_bool_t    held;
    mini_os_irq_t     irq;

    if (wait_list == MINI_OS_NULL || timeout_tick == 0 || mini_os_current_thread == MINI_OS_NULL)
    {
        mini_os_irq_restore(irq_level);
        return MINI_OS_ERR_INVAL;
    }

    /* Park inside caller's critical section via wait_node (and list_node for finite wheel timeout). */
    current = mini_os_current_thread;
    (void)mini_os_remove_thread_from_ready_running_list(current);
    current->state = MINI_OS_THREAD_STATE_BLOCKED;
    current->wait_list = wait_list;
#if MINI_OS_EVENT
    current->wait_mask = wait_mask;
#endif
    current->wait_status = MINI_OS_SYNC_WAKE_TIMEOUT;
    mini_os_sync_wait_ref_push_ex(current, wait_obj, wait_storage, wait_aux_free, wait_size);
    mini_os_list_tail(&current->wait_node, wait_list);
    if (timeout_tick != (mini_os_tick_t)-1)
    {
        (void)mini_os_wheel_insert(current, (mini_os_uint32_t)timeout_tick);
    }
    mini_os_irq_restore(irq_level);
    (void)mini_os_schedule_yield();

    irq = mini_os_irq_save();
    status = current->wait_status;
    current->wait_status = MINI_OS_SYNC_WAKE_OK;
    held = mini_os_sync_wait_ref_pop(current);
    mini_os_irq_restore(irq);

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
    mini_os_list_remove(&thread->wait_node);
    thread->wait_list = MINI_OS_NULL;
    thread->wait_status = succeeded;
    if (thread->wheel_slot < MINI_OS_TICK_WHEEL)
    {
        (void)mini_os_wheel_remove(thread);
    }
    (void)mini_os_add_thread_to_ready_running_list(thread);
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

#if MINI_OS_TIME_SLICE
/* Charge running NORMAL thread's quantum; refill and yield on expiry. Caller holds IRQ lock. */
static void mini_os_tick_slice_decrement(void)
{
    mini_os_thread_t* current_thread = mini_os_current_thread;

    if (current_thread == MINI_OS_NULL || current_thread->init_tick_num == 0)
        return;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    if (current_thread->sched_policy != MINI_OS_SCHED_NORMAL)
        return;
#endif
    if (current_thread->remain_tick > 0)
        current_thread->remain_tick--;
    if (current_thread->remain_tick == 0)
    {
        current_thread->remain_tick = current_thread->init_tick_num;
        mini_os_schedule_yield();
    }
}
#endif

void mini_os_systick_handler(void)
{
    mini_os_irq_t irq_level = mini_os_irq_save();
#if MINI_OS_TICK_WHEEL_OPT
    g_global_tick++;
#if MINI_OS_LONG_TIME
    if (g_global_tick == 0u)
        g_global_tick_overflow++;
#endif
    mini_os_tick_decrement();
#if MINI_OS_TIME_SLICE
    mini_os_tick_slice_decrement();
#endif
#else
    mini_os_tick_decrement();
#if MINI_OS_TIME_SLICE
    mini_os_tick_slice_decrement();
#endif
    g_global_tick++;
#if MINI_OS_LONG_TIME
    if (g_global_tick == 0u)
        g_global_tick_overflow++;
#endif
#endif /* MINI_OS_TICK_WHEEL_OPT */
#if MINI_OS_THREAD_DEADLINE
    /* Replenish due periods after g_global_tick advances so DL helpers see updated now. */
    mini_os_dl_replenish_due();
    mini_os_dl_tick_decrement(mini_os_current_thread);
#endif
#if MINI_OS_TIMER
    mini_os_timer_tick();
#endif
    mini_os_irq_restore(irq_level);

    (void)mini_os_schedule_yield_isr();
}

#if MINI_OS_TICK_WHEEL_OPT
mini_os_uint32_t mini_os_tickless_next_delta(void)
{
    mini_os_irq_t    irq = mini_os_irq_save();
    mini_os_uint32_t delta = mini_os_wheel_next_expire_delta_locked(g_global_tick);

#if MINI_OS_TIMER
    mini_os_uint32_t t_delta = mini_os_timer_next_expire_delta();

    if (t_delta < delta)
        delta = t_delta;
#endif
    mini_os_irq_restore(irq);
    return delta;
}

void mini_os_tickless_step(mini_os_uint32_t elapsed_ticks)
{
    mini_os_irq_t    irq;
    mini_os_uint32_t prev;
    mini_os_uint32_t bm;

    if (elapsed_ticks == 0u)
        return;

    irq = mini_os_irq_save();
    prev = g_global_tick;
    g_global_tick += elapsed_ticks;
#if MINI_OS_LONG_TIME
    if (g_global_tick < prev)
        g_global_tick_overflow++;
#else
    (void)prev;
#endif
    s_current_slot = mini_os_wheel_mod31(s_current_slot + elapsed_ticks);

    /* Fast sweep: inspect only non-empty slots whose cached min_expire <= now (<= 31 checks,
     * handles early external wakeup, exact multi-revolution jump, and hardware oversleep alike). */
    bm = s_wheel_bitmap;
    while (bm != 0u)
    {
        mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);

        bm &= (bm - 1u);
        if ((mini_os_int32_t)(s_wheel_min_expire[s] - g_global_tick) <= 0)
            mini_os_wheel_process_slot(s, g_global_tick);
    }

#if MINI_OS_THREAD_DEADLINE
    mini_os_dl_replenish_due();
#endif
#if MINI_OS_TIMER
    mini_os_timer_tick_advance(elapsed_ticks);
#endif
    mini_os_irq_restore(irq);

    (void)mini_os_schedule_yield_isr();
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

#if MINI_OS_LONG_TIME
mini_os_err_t mini_os_get_tick_long_time(mini_os_uint32_t* tick, mini_os_uint32_t* overflow)
{
    mini_os_irq_t irq;

    if (tick == MINI_OS_NULL || overflow == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_irq_save();
    *tick = g_global_tick;
    *overflow = g_global_tick_overflow;
    mini_os_irq_restore(irq);
    return MINI_OS_OK;
}
#endif

mini_os_err_t mini_os_get_tick(mini_os_tick_t* tick)
{
    if (tick == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *tick = (mini_os_tick_t)g_global_tick;
    return MINI_OS_OK;
}

mini_os_uint32_t mini_os_tick_until(mini_os_uint32_t deadline)
{
    mini_os_uint32_t now = g_global_tick;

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

    MINI_OS_SYSTICK_RELOAD = reload - 1u;
    MINI_OS_SYSTICK_VAL = 0u;
    MINI_OS_SYSTICK_CTRL = MINI_OS_SYSTICK_CTRL_CLKSOURCE | MINI_OS_SYSTICK_CTRL_TICKINT | MINI_OS_SYSTICK_CTRL_ENABLE;
}

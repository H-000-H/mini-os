/**
 * @file workqueue.c
 * @author H-000-H
 * @brief Per-core lock-free MPSC bottom-half workqueue (CAS state machine + LIFO-to-FIFO harvest + CLZ)
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <workqueue.h>

#if MINI_OS_WORKQUEUE

#include "minierr.h"
#include <mini_config.h>
#include <port.h>
#include <redef.h>
#include <schedule.h>
#include <semaphore.h>
#include <thread.h>

enum
{
    MINI_OS_WQ_STATE_IDLE = 0u,
    MINI_OS_WQ_STATE_PENDING = 1u,
    MINI_OS_WQ_STATE_EXECUTING = 2u,
    MINI_OS_WQ_STATE_RERUN = 3u,
};

typedef struct
{
    mini_os_atomic_uint32_t prio_bitmap;
    mini_os_work_t*         ic_head[MINI_OS_WORKQUEUE_PRIO_LEVELS];
    mini_os_work_t*         fifo_head[MINI_OS_WORKQUEUE_PRIO_LEVELS];
    mini_os_work_t*         fifo_tail[MINI_OS_WORKQUEUE_PRIO_LEVELS];
    mini_os_semaphore_t     sem;
    mini_os_thread_t*       worker;
    mini_os_atomic_uint8_t  draining;
    mini_os_atomic_uint8_t  missed_wake;
} mini_os_wq_ctrl_t;

static mini_os_wq_ctrl_t      s_wq[MINI_OS_CPU_NUM];
static mini_os_atomic_uint8_t s_wq_inited = 0u;
static mini_os_atomic_uint8_t s_wq_started = 0u;

static mini_os_bool_t mini_os_wq_bitmap_set_cas(mini_os_atomic_uint32_t* bmp, mini_os_uint32_t bit)
{
    mini_os_uint32_t old = MINI_OS_ATOMIC_LOAD(bmp, MINI_OS_RELAXED);

    for (;;)
    {
        if ((old & bit) != 0u)
            return MINI_OS_TRUE;
        if (MINI_OS_ATOMIC_CAS(bmp, &old, old | bit, MINI_OS_SEQ_CST, MINI_OS_RELAXED))
            return MINI_OS_FALSE;
    }
}

static void mini_os_wq_bitmap_clear_cas(mini_os_atomic_uint32_t* bmp, mini_os_uint32_t bit)
{
    mini_os_uint32_t old = MINI_OS_ATOMIC_LOAD(bmp, MINI_OS_RELAXED);

    while ((old & bit) != 0u)
    {
        if (MINI_OS_ATOMIC_CAS(bmp, &old, old & ~bit, MINI_OS_SEQ_CST, MINI_OS_RELAXED))
            break;
    }
}

static void mini_os_wq_fifo_append_one(mini_os_wq_ctrl_t* wq, mini_os_uint32_t prio, mini_os_work_t* node)
{
    node->next = MINI_OS_NULL;
    if (wq->fifo_head[prio] == MINI_OS_NULL)
    {
        wq->fifo_head[prio] = node;
        wq->fifo_tail[prio] = node;
    }
    else
    {
        wq->fifo_tail[prio]->next = node;
        wq->fifo_tail[prio] = node;
    }
}

/* Atomically steal lock-free LIFO stack ic_head[prio] and reverse it to restore strict FIFO order. */
static void mini_os_wq_harvest_incoming(mini_os_wq_ctrl_t* wq, mini_os_uint32_t prio)
{
    mini_os_work_t* raw = MINI_OS_ATOMIC_EXCHANGE(&wq->ic_head[prio], (mini_os_work_t*)MINI_OS_NULL, MINI_OS_ACQ_REL);
    mini_os_work_t* rev_head = MINI_OS_NULL;
    mini_os_work_t* rev_tail = raw;

    if (raw == MINI_OS_NULL)
        return;

    while (raw != MINI_OS_NULL)
    {
        mini_os_work_t* next = raw->next;

        raw->next = rev_head;
        rev_head = raw;
        raw = next;
    }

    if (wq->fifo_head[prio] == MINI_OS_NULL)
    {
        wq->fifo_head[prio] = rev_head;
        wq->fifo_tail[prio] = rev_tail;
    }
    else
    {
        wq->fifo_tail[prio]->next = rev_head;
        wq->fifo_tail[prio] = rev_tail;
    }
}

/* Pop a single work item from the highest non-empty bucket so higher arrivals preempt next turn. */
static mini_os_work_t* mini_os_wq_pop_highest_fifo(mini_os_wq_ctrl_t* wq)
{
    for (;;)
    {
        mini_os_uint32_t bmp = MINI_OS_ATOMIC_LOAD(&wq->prio_bitmap, MINI_OS_ACQUIRE);
        mini_os_uint32_t prio;
        mini_os_uint32_t bit;
        mini_os_work_t*  node;

        if (bmp == 0u)
            return MINI_OS_NULL;

        prio = 31u - (mini_os_uint32_t)MINI_OS_CLZ(bmp);
        bit = 1u << prio;

        if (wq->fifo_head[prio] == MINI_OS_NULL)
        {
            mini_os_wq_bitmap_clear_cas(&wq->prio_bitmap, bit);
            mini_os_wq_harvest_incoming(wq, prio);
            if (wq->fifo_head[prio] == MINI_OS_NULL)
                continue;
        }
        else
        {
            mini_os_wq_harvest_incoming(wq, prio);
        }

        node = wq->fifo_head[prio];
        wq->fifo_head[prio] = node->next;
        if (wq->fifo_head[prio] == MINI_OS_NULL)
        {
            wq->fifo_tail[prio] = MINI_OS_NULL;
            mini_os_wq_bitmap_clear_cas(&wq->prio_bitmap, bit);
            mini_os_wq_harvest_incoming(wq, prio);
            if (wq->fifo_head[prio] != MINI_OS_NULL)
                (void)mini_os_wq_bitmap_set_cas(&wq->prio_bitmap, bit);
        }
        else
        {
            (void)mini_os_wq_bitmap_set_cas(&wq->prio_bitmap, bit);
        }

        node->next = MINI_OS_NULL;
        return node;
    }
}

static void mini_os_wq_drain_core(mini_os_uint32_t core_id, mini_os_bool_t is_worker)
{
    mini_os_wq_ctrl_t* wq;

    if (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u || mini_os_port_in_isr() != MINI_OS_FALSE || core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return;

    wq = &s_wq[core_id];
    /* Guard single-consumer fifo_head/tail: 0 = idle, 1 = worker draining, 2 = poll draining. */
    for (;;)
    {
        mini_os_uint8_t my_mode = (is_worker != MINI_OS_FALSE) ? 1u : 2u;
        mini_os_uint8_t expected = 0u;

        if (!MINI_OS_ATOMIC_CAS(&wq->draining, &expected, my_mode, MINI_OS_ACQ_REL, MINI_OS_ACQUIRE))
        {
            if (is_worker != MINI_OS_FALSE)
            {
                /* Publish missed_wake BEFORE re-testing draining under SEQ_CST so
                 * a concurrent poll() drainer cannot exit without waking/looping on our behalf. */
                MINI_OS_ATOMIC_STORE(&wq->missed_wake, 1u, MINI_OS_SEQ_CST);
                expected = 0u;
                if (MINI_OS_ATOMIC_LOAD(&wq->draining, MINI_OS_SEQ_CST) == 0u &&
                    MINI_OS_ATOMIC_CAS(&wq->draining, &expected, my_mode, MINI_OS_ACQ_REL, MINI_OS_RELAXED))
                    goto claimed;
            }
            return;
        }
    claimed:
        for (;;)
        {
            mini_os_work_t*   node = mini_os_wq_pop_highest_fifo(wq);
            mini_os_work_fn_t fn;
            mini_os_uint8_t   expected;

            if (node == MINI_OS_NULL)
                break;

            MINI_OS_ATOMIC_STORE(&node->state, (mini_os_uint8_t)MINI_OS_WQ_STATE_EXECUTING, MINI_OS_RELEASE);

            fn = MINI_OS_ATOMIC_LOAD(&node->tok.fn, MINI_OS_ACQUIRE);
            if (fn != MINI_OS_NULL)
                fn(node->arg);

            expected = (mini_os_uint8_t)MINI_OS_WQ_STATE_EXECUTING;
            if (!MINI_OS_ATOMIC_CAS(&node->state, &expected, (mini_os_uint8_t)MINI_OS_WQ_STATE_IDLE, MINI_OS_ACQ_REL, MINI_OS_ACQUIRE))
            {
                /* Resubmitted during callback (RERUN): harvest arrived peers first, then re-append tail. */
                mini_os_uint32_t prio = (node->prio < (mini_os_uint8_t)MINI_OS_WORKQUEUE_PRIO_LEVELS) ? (mini_os_uint32_t)node->prio : (mini_os_uint32_t)MINI_OS_WORK_PRIO_HIGHEST;

                MINI_OS_ATOMIC_STORE(&node->state, (mini_os_uint8_t)MINI_OS_WQ_STATE_PENDING, MINI_OS_RELEASE);
                mini_os_wq_harvest_incoming(wq, prio);
                mini_os_wq_fifo_append_one(wq, prio, node);
                (void)mini_os_wq_bitmap_set_cas(&wq->prio_bitmap, 1u << prio);
            }
        }

        (void)MINI_OS_ATOMIC_EXCHANGE(&wq->draining, 0u, MINI_OS_SEQ_CST);
        if (MINI_OS_ATOMIC_LOAD(&wq->prio_bitmap, MINI_OS_SEQ_CST) == 0u &&
            MINI_OS_ATOMIC_EXCHANGE(&wq->missed_wake, 0u, MINI_OS_SEQ_CST) == 0u)
            return;
    }
}

static void mini_os_wq_worker_entry(void* arg)
{
    mini_os_uint32_t   core_id = (mini_os_uint32_t)(mini_os_size_t)arg;
    mini_os_wq_ctrl_t* wq = &s_wq[core_id];

    for (;;)
    {
        if (mini_os_semaphore_take(&wq->sem, MINI_OS_WAIT_FOREVER) != MINI_OS_OK)
            continue;
        mini_os_wq_drain_core(core_id, MINI_OS_TRUE);
    }
}

void mini_os_workqueue_init(void)
{
    mini_os_uint32_t c;
    mini_os_uint32_t idx;

    if (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) != 0u)
        return;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        mini_os_wq_ctrl_t* wq = &s_wq[c];

        MINI_OS_ATOMIC_STORE(&wq->prio_bitmap, 0u, MINI_OS_RELAXED);
        MINI_OS_ATOMIC_STORE(&wq->draining, 0u, MINI_OS_RELAXED);
        MINI_OS_ATOMIC_STORE(&wq->missed_wake, 0u, MINI_OS_RELAXED);
        for (idx = 0u; idx < (mini_os_uint32_t)MINI_OS_WORKQUEUE_PRIO_LEVELS; idx++)
        {
            wq->ic_head[idx] = MINI_OS_NULL;
            wq->fifo_head[idx] = MINI_OS_NULL;
            wq->fifo_tail[idx] = MINI_OS_NULL;
        }
        wq->worker = MINI_OS_NULL;
        if (mini_os_binary_semaphore_create_static(MINI_OS_NULL, &wq->sem) == MINI_OS_NULL)
            return;
    }
    MINI_OS_ATOMIC_STORE(&s_wq_started, 0u, MINI_OS_RELAXED);
    MINI_OS_ATOMIC_STORE(&s_wq_inited, 1u, MINI_OS_RELEASE);
}

mini_os_err_t mini_os_workqueue_start(void)
{
    mini_os_uint32_t c;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u)
    {
        mini_os_workqueue_init();
        if (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u)
            return MINI_OS_ERR_NOMEM;
    }
    if (MINI_OS_ATOMIC_LOAD(&s_wq_started, MINI_OS_ACQUIRE) != 0u)
        return MINI_OS_OK;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        s_wq[c].worker = mini_os_thread_create_affinity("work_queue", (mini_os_uint32_t)MINI_OS_WORKQUEUE_TASK_STACK_SIZE, (mini_os_uint8_t)MINI_OS_WORKQUEUE_TASK_PRIORITY, mini_os_wq_worker_entry, (void*)(mini_os_size_t)c, (1u << c));
        if (s_wq[c].worker == MINI_OS_NULL)
            return MINI_OS_ERR_NOMEM;
    }
    MINI_OS_ATOMIC_STORE(&s_wq_started, 1u, MINI_OS_RELEASE);
    return MINI_OS_OK;
}

mini_os_bool_t mini_os_workqueue_inited(void) { return (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE; }

mini_os_work_handle_t mini_os_work_bind_core(mini_os_work_t* work, mini_os_work_fn_t fn, void* arg, mini_os_uint8_t prio, mini_os_uint8_t core_id)
{
    if (work == MINI_OS_NULL || fn == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u && mini_os_port_in_isr() == MINI_OS_FALSE)
        mini_os_workqueue_init();

    work->arg = arg;
    work->next = MINI_OS_NULL;
    work->prio = (prio < (mini_os_uint8_t)MINI_OS_WORKQUEUE_PRIO_LEVELS) ? prio : (mini_os_uint8_t)MINI_OS_WORK_PRIO_HIGHEST;
    work->core_id = (core_id < (mini_os_uint8_t)MINI_OS_CPU_NUM) ? core_id : MINI_OS_WORK_CORE_ANY;
    MINI_OS_ATOMIC_STORE(&work->state, (mini_os_uint8_t)MINI_OS_WQ_STATE_IDLE, MINI_OS_RELAXED);
    MINI_OS_ATOMIC_STORE(&work->tok.fn, fn, MINI_OS_RELEASE);
    return &work->tok;
}

mini_os_work_handle_t mini_os_work_bind(mini_os_work_t* work, mini_os_work_fn_t fn, void* arg, mini_os_uint8_t prio)
{
    return mini_os_work_bind_core(work, fn, arg, prio, MINI_OS_WORK_CORE_ANY);
}

mini_os_err_t mini_os_work_submit_core(mini_os_work_handle_t handle, mini_os_uint8_t core_id)
{
    mini_os_work_t*    node;
    mini_os_work_t*    old_head;
    mini_os_uint32_t   target;
    mini_os_wq_ctrl_t* wq;
    mini_os_uint32_t   prio;
    mini_os_uint8_t    st;

    if (handle == MINI_OS_NULL || MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u)
        return MINI_OS_ERR_INVAL;

    node = mini_os_container_of(handle, mini_os_work_t, tok);
    if (MINI_OS_ATOMIC_LOAD(&node->tok.fn, MINI_OS_ACQUIRE) == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    /* Lock-free CAS state machine: IDLE -> PENDING claims queueing right; EXECUTING -> RERUN coalesces. */
    st = MINI_OS_ATOMIC_LOAD(&node->state, MINI_OS_ACQUIRE);
    for (;;)
    {
        if (st == (mini_os_uint8_t)MINI_OS_WQ_STATE_PENDING || st == (mini_os_uint8_t)MINI_OS_WQ_STATE_RERUN)
            return MINI_OS_OK;
        if (st == (mini_os_uint8_t)MINI_OS_WQ_STATE_EXECUTING)
        {
            if (MINI_OS_ATOMIC_CAS(&node->state, &st, (mini_os_uint8_t)MINI_OS_WQ_STATE_RERUN, MINI_OS_ACQ_REL, MINI_OS_ACQUIRE))
                return MINI_OS_OK;
            continue;
        }
        if (MINI_OS_ATOMIC_CAS(&node->state, &st, (mini_os_uint8_t)MINI_OS_WQ_STATE_PENDING, MINI_OS_ACQ_REL, MINI_OS_ACQUIRE))
            break;
    }

    target = (core_id < (mini_os_uint8_t)MINI_OS_CPU_NUM) ? (mini_os_uint32_t)core_id : mini_os_cpu_id();
    wq = &s_wq[target];
    prio = (node->prio < (mini_os_uint8_t)MINI_OS_WORKQUEUE_PRIO_LEVELS) ? (mini_os_uint32_t)node->prio : (mini_os_uint32_t)MINI_OS_WORK_PRIO_HIGHEST;

    old_head = MINI_OS_ATOMIC_LOAD(&wq->ic_head[prio], MINI_OS_RELAXED);
    do
    {
        node->next = old_head;
    } while (!MINI_OS_ATOMIC_CAS(&wq->ic_head[prio], &old_head, node, MINI_OS_RELEASE, MINI_OS_RELAXED));

    {
        mini_os_bool_t already_set = mini_os_wq_bitmap_set_cas(&wq->prio_bitmap, 1u << prio);
        mini_os_bool_t need_wake;

        if (already_set != MINI_OS_FALSE)
            mini_os_barrier();
        /* Skip redundant binary semaphore signal when target core's worker is actively draining (draining == 1). */
        need_wake = (mini_os_bool_t)(MINI_OS_ATOMIC_LOAD(&wq->draining, MINI_OS_SEQ_CST) != 1u);

        if (mini_os_port_in_isr() != MINI_OS_FALSE)
        {
            if (need_wake != MINI_OS_FALSE)
                (void)mini_os_semaphore_give_isr(&wq->sem);
            if (target == mini_os_cpu_id())
                (void)mini_os_schedule_yield_isr();
        }
        else if (need_wake != MINI_OS_FALSE)
        {
            if (target == mini_os_cpu_id())
            {
                (void)mini_os_semaphore_give(&wq->sem);
            }
            else
            {
                /* Wake remote worker via semaphore_give_isr (triggers remote preemption IPI) without blocking locally. */
                (void)mini_os_semaphore_give_isr(&wq->sem);
            }
        }
    }
    return MINI_OS_OK;
}

mini_os_err_t mini_os_work_submit(mini_os_work_handle_t handle)
{
    mini_os_work_t* node;

    if (handle == MINI_OS_NULL || MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u)
        return MINI_OS_ERR_INVAL;
    node = mini_os_container_of(handle, mini_os_work_t, tok);
    return mini_os_work_submit_core(handle, node->core_id);
}

void mini_os_workqueue_poll(void) { mini_os_wq_drain_core(mini_os_cpu_id(), MINI_OS_FALSE); }

void mini_os_workqueue_wake_isr(void)
{
    mini_os_uint32_t core_id = mini_os_cpu_id();

    if (MINI_OS_ATOMIC_LOAD(&s_wq_inited, MINI_OS_ACQUIRE) == 0u)
        return;
    (void)mini_os_semaphore_give_isr(&s_wq[core_id].sem);
    (void)mini_os_schedule_yield_isr();
}

#endif /* MINI_OS_WORKQUEUE */

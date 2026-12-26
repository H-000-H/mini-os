/**
 * @file mutex.c
 * @author H-000-H
 * @brief Mutex implementation with transitive priority and deadline inheritance
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <mutex.h>

#include "critical_internal.h"
#include "minierr.h"
#include <list.h>
#include <memory.h>
#include <mini_config.h>
#include <obj.h>
#if MINI_OS_MPU
#include <mpu.h>
#endif
#if MINI_OS_PERMISSION
#include <permission.h>
#include <port.h>
#endif
#include <redef.h>
#include <schedule.h>
#include <semaphore.h>
#include <thread.h>

/* Effective deadline folded into inheritance before parking (0 if disabled/none). */
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
#define MINI_OS_MUTEX_DEADLINE_OF(thread) mini_os_thread_effective_deadline(thread)
#else
#define MINI_OS_MUTEX_DEADLINE_OF(thread) ((mini_os_tick_t)0)
#endif

#if MINI_OS_FIND_BY_NAME
static mini_os_list_t g_mutex_list;

/* Initialize global registry before main so static constructors can register mutexes. */
MINI_OS_CONSTRUCTOR(MINI_OS_MUTEX_REGISTRY_CONSTRUCTOR) void mini_os_mutex_registry_init(void) { mini_os_list_init(&g_mutex_list); }
#endif

/* Scan parked waiters of mutex once to extract both highest priority and earliest deadline.
 * Caller holds mutex lock. */
static void mini_os_mutex_scan_waiters(mini_os_mutex_t* mutex, mini_os_uint8_t* out_highest, mini_os_tick_t* out_earliest_dl)
{
    mini_os_list_t* node;
    mini_os_uint8_t highest = MINI_OS_PRIORITY;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    mini_os_tick_t  earliest = 0;
#else
    (void)out_earliest_dl;
#endif
    mini_os_irq_t   irq = mini_os_wait_lock_enter(&mutex->semaphore.obj);

    for (node = mutex->semaphore.wait_list.next; node != &mutex->semaphore.wait_list; node = node->next)
    {
        mini_os_thread_t* waiter = mini_os_container_of(node, mini_os_thread_t, wait_node);

        if (waiter->priority < highest)
            highest = waiter->priority;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        {
            mini_os_tick_t deadline = mini_os_thread_effective_deadline(waiter);

            if (deadline != 0 && (earliest == 0 || mini_os_deadline_before(deadline, earliest) != MINI_OS_FALSE))
                earliest = deadline;
        }
#endif
    }
    mini_os_wait_lock_exit(&mutex->semaphore.obj, irq);
    *out_highest = highest;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    *out_earliest_dl = earliest;
#endif
}

/* Compute effective priority and inherited deadline across thread->base_priority and all held mutexes
 * in a single pass. Caller holds mutex lock. */
static void mini_os_mutex_required_state(mini_os_thread_t* thread, mini_os_uint8_t* out_prio, mini_os_tick_t* out_dl)
{
    mini_os_list_t* node;
    mini_os_uint8_t required = thread->base_priority;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    mini_os_tick_t  required_dl = 0;
#else
    (void)out_dl;
#endif

    for (node = thread->hold_list.next; node != &thread->hold_list; node = node->next)
    {
        mini_os_mutex_t* held = mini_os_container_of(node, mini_os_mutex_t, hold_node);
        mini_os_uint8_t  waiter_prio;
        mini_os_tick_t   waiter_dl = 0;

        mini_os_mutex_scan_waiters(held, &waiter_prio, &waiter_dl);
        if (waiter_prio < required)
            required = waiter_prio;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        if (waiter_dl != 0 && (required_dl == 0 || mini_os_deadline_before(waiter_dl, required_dl) != MINI_OS_FALSE))
            required_dl = waiter_dl;
#endif
    }
    *out_prio = required;
#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
    *out_dl = required_dl;
#endif
}

/* Recompute priority/deadline of thread (folding in extra/extra_deadline for a taker
 * not yet on wait_list) and propagate up wait_mutex up to MINI_OS_MUTEX_PI_CHAIN_MAX.
 * Caller holds mutex lock. */
static void mini_os_mutex_propagate(mini_os_thread_t* thread, mini_os_uint8_t extra, mini_os_tick_t extra_deadline, mini_os_uint32_t depth, mini_os_bool_t force_first)
{
#if !(MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE)
    (void)extra_deadline;
#endif
    while (thread != MINI_OS_NULL && depth < MINI_OS_MUTEX_PI_CHAIN_MAX)
    {
        mini_os_uint8_t  required;
        mini_os_tick_t   required_deadline = 0;
        mini_os_bool_t   changed = MINI_OS_FALSE;
        mini_os_mutex_t* waited;

        mini_os_mutex_required_state(thread, &required, &required_deadline);
        if (extra < required)
            required = extra;

#if MINI_OS_THREAD_EDF || MINI_OS_THREAD_DEADLINE
        if (extra_deadline != 0 && (required_deadline == 0 || mini_os_deadline_before(extra_deadline, required_deadline) != MINI_OS_FALSE))
            required_deadline = extra_deadline;
        if (required != thread->priority || required_deadline != thread->dl_deadline_inherit)
        {
            (void)mini_os_thread_pi_apply(thread, required, required_deadline);
            changed = MINI_OS_TRUE;
        }
        extra_deadline = required_deadline;
#else
        if (required != thread->priority)
        {
            (void)mini_os_thread_priority_apply(thread, required);
            changed = MINI_OS_TRUE;
        }
#endif

        if (changed == MINI_OS_FALSE && force_first == MINI_OS_FALSE)
            return;
        force_first = MINI_OS_FALSE;

        waited = thread->wait_mutex;
        if (waited == MINI_OS_NULL)
            return;
        {
            mini_os_irq_t  sem_irq = mini_os_wait_lock_enter(&waited->semaphore.obj);
            mini_os_bool_t still_parked = (mini_os_bool_t)(thread->wait_list == &waited->semaphore.wait_list);

            if (still_parked != MINI_OS_FALSE)
            {
                mini_os_list_remove(&thread->wait_node);
                mini_os_sync_wait_insert_ranked(&waited->semaphore.wait_list, thread);
            }
            mini_os_wait_lock_exit(&waited->semaphore.obj, sem_irq);
            if (still_parked == MINI_OS_FALSE)
                return;
        }
        thread = waited->owner;
        extra = required;
        depth++;
    }
}

/* Abort all parked waiters on destroy/owner-death with MINI_OS_ERR_TIMEOUT; clear wait_mutex
 * first (and settle static semaphore refs; deferring outer mutex obj ref count so no two
 * Level 3 wait_locks are ever nested). Caller holds mutex_lock and wait_lock(&mutex->semaphore.obj). */
static mini_os_bool_t mini_os_mutex_kill_waiters(mini_os_mutex_t* mutex, mini_os_bool_t detach_static, mini_os_uint16_t* out_detached_outer)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;

    for (node = mutex->semaphore.wait_list.next; node != &mutex->semaphore.wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
        thread->wait_mutex = MINI_OS_NULL;
        if (detach_static != MINI_OS_FALSE)
        {
            mini_os_sync_wait_ref_detach(thread, &mutex->semaphore.obj);
            if (out_detached_outer != MINI_OS_NULL)
            {
                mini_os_uint8_t i;

                for (i = 0u; i < thread->wait_ref_depth; i++)
                {
                    if (thread->wait_refs[i].obj == &mutex->obj)
                    {
                        thread->wait_refs[i].obj = MINI_OS_NULL;
                        (*out_detached_outer)++;
                    }
                }
            }
        }
        mini_os_sync_wake_thread(thread, MINI_OS_SYNC_WAKE_TIMEOUT);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

/* Initialize mutex descriptor; embedded semaphore uses static-storage flags since only
 * the outer mutex reclaims descriptor memory. */
static mini_os_err_t mini_os_mutex_init(mini_os_mutex_t* mutex, const char* name, mini_os_bool_t is_recursive, mini_os_bool_t heap_owned)
{
    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    mini_os_set_name(mutex->semaphore.name, name, MINI_OS_SEMAPHORE_NAME_LEN);
    mutex->semaphore.count = 1u;
    mutex->semaphore.max_count = 1u;
    mini_os_obj_init(&mutex->semaphore.obj, MINI_OS_FALSE);
    mini_os_obj_set_magic(&mutex->semaphore.obj, MINI_OS_OBJ_MAGIC_SEM);
    mini_os_list_init(&mutex->semaphore.wait_list);
    mutex->owner = MINI_OS_NULL;
    mutex->depth = 0u;
    mutex->is_recursive = is_recursive;
    mini_os_list_init(&mutex->hold_node);
    mini_os_obj_init(&mutex->obj, heap_owned);
    mini_os_obj_set_magic(&mutex->obj, MINI_OS_OBJ_MAGIC_MUTEX);

#if MINI_OS_FIND_BY_NAME
    {
        mini_os_irq_t irq = mini_os_registry_lock_enter();

        mini_os_list_init(&mutex->g_list_node);
        mini_os_list_tail(&mutex->g_list_node, &g_mutex_list);
        mini_os_registry_lock_exit(irq);
    }
#endif
    return MINI_OS_OK;
}

static mini_os_mutex_t* mini_os_mutex_alloc_init(const char* name, mini_os_bool_t is_recursive)
{
    mini_os_mutex_t* mutex = (mini_os_mutex_t*)mini_os_malloc(sizeof(mini_os_mutex_t));

    if (mutex == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (mini_os_mutex_init(mutex, name, is_recursive, MINI_OS_TRUE) != MINI_OS_OK)
    {
        (void)mini_os_free(mutex);
        return MINI_OS_NULL;
    }
    return mutex;
}

mini_os_mutex_t* mini_os_mutex_create(const char* name) { return mini_os_mutex_alloc_init(name, MINI_OS_FALSE); }

mini_os_mutex_t* mini_os_mutex_recursive_create(const char* name) { return mini_os_mutex_alloc_init(name, MINI_OS_TRUE); }

mini_os_mutex_t* mini_os_mutex_create_static(mini_os_mutex_t* mutex, const char* name)
{
    if (mutex == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (mini_os_mutex_init(mutex, name, MINI_OS_FALSE, MINI_OS_FALSE) != MINI_OS_OK)
        return MINI_OS_NULL;
    return mutex;
}

mini_os_mutex_t* mini_os_mutex_recursive_create_static(const char* name, mini_os_mutex_t* mutex)
{
    if (mutex == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (mini_os_mutex_init(mutex, name, MINI_OS_TRUE, MINI_OS_FALSE) != MINI_OS_OK)
        return MINI_OS_NULL;
    return mutex;
}

mini_os_err_t mini_os_mutex_lock(mini_os_mutex_t* mutex, mini_os_tick_t timeout_tick)
{
    mini_os_thread_t* current;
    mini_os_mutex_t*  parked_on;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_err_t     ret;
    mini_os_irq_t     irq;

    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_MUTEX_LOCK, (mini_os_uint32_t)(mini_os_size_t)mutex, (mini_os_uint32_t)timeout_tick, 0u, 0u);
#endif
    ret = mini_os_obj_acquire(&mutex->obj);
    if (ret != MINI_OS_OK)
        return ret;
#if MINI_OS_PERMISSION
    /* Reject unauthorized callers upfront before priority/deadline inheritance can run. */
    ret = mini_os_permission_check_current(&mutex->obj, MINI_OS_PERM_RW);
    if (ret != MINI_OS_OK)
    {
        mini_os_obj_release(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
        return ret;
    }
#endif

    irq = mini_os_mutex_lock_enter();
    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
    {
        mini_os_mutex_lock_exit(irq);
        ret = MINI_OS_ERR_INVAL;
    }
    else if (mini_os_obj_is_destroyed(&mutex->obj) != MINI_OS_FALSE)
    {
        mini_os_mutex_lock_exit(irq);
        ret = MINI_OS_ERR_DEAD;
    }
    else
    {
        mini_os_irq_t sem_irq = mini_os_wait_lock_enter(&mutex->semaphore.obj);

        if (mutex->semaphore.count > 0u)
        {
            mutex->semaphore.count--;
            mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
            mutex->owner = current;
            mutex->depth = 1u;
            mini_os_list_tail(&mutex->hold_node, &current->hold_list);
            mini_os_mutex_lock_exit(irq);
            ret = MINI_OS_OK;
        }
        else
        {
            mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
            if (mutex->owner == current)
            {
                if (mutex->is_recursive == MINI_OS_FALSE || mutex->depth == MINI_OS_UINT8_MAX)
                {
                    mini_os_mutex_lock_exit(irq);
                    ret = MINI_OS_ERR_BUSY;
                }
                else
                {
                    mutex->depth++;
                    mini_os_mutex_lock_exit(irq);
                    ret = MINI_OS_OK;
                }
            }
            else if (timeout_tick == 0)
            {
                mini_os_mutex_lock_exit(irq);
                ret = MINI_OS_ERR_AGAIN;
            }
            else
            {
                current->wait_mutex = mutex;
                if (mutex->owner != MINI_OS_NULL)
                {
                    /* Pass our priority/deadline via extra since we are not on wait_list yet. */
                    mini_os_mutex_propagate(mutex->owner, current->priority, MINI_OS_MUTEX_DEADLINE_OF(current), 0u, MINI_OS_FALSE);
                }
                /* Track outer mutex ref on TCB so thread deletion while parked inside semaphore_take() drops it. */
                mini_os_sync_wait_ref_push(current, &mutex->obj, mutex, sizeof(mini_os_mutex_t));
                mini_os_mutex_lock_exit(irq);

                ret = mini_os_semaphore_take(&mutex->semaphore, timeout_tick);

                irq = mini_os_mutex_lock_enter();
                ref_held = mini_os_sync_wait_ref_pop(current);
                parked_on = current->wait_mutex;
                current->wait_mutex = MINI_OS_NULL;
                if (ret == MINI_OS_OK)
                {
                    mutex->owner = current;
                    mutex->depth = 1u;
                    mini_os_list_tail(&mutex->hold_node, &current->hold_list);
                    /* Inherit requirements from any waiters still queued behind us. */
                    mini_os_mutex_propagate(current, MINI_OS_PRIORITY, 0, 0u, MINI_OS_FALSE);
                }
                else if (ref_held != MINI_OS_FALSE && ret == MINI_OS_ERR_TIMEOUT && parked_on == mutex && mutex->owner != MINI_OS_NULL)
                {
                    /* Drop our boost; parked_on is NULL if kill-delete or suspend already detached us. */
                    mini_os_mutex_propagate(mutex->owner, MINI_OS_PRIORITY, 0, 0u, MINI_OS_FALSE);
                }
                mini_os_mutex_lock_exit(irq);
#if MINI_OS_PERMISSION
                if (ref_held != MINI_OS_FALSE && ret == MINI_OS_ERR_TIMEOUT && mini_os_permission_check_current(&mutex->obj, MINI_OS_PERM_RW) != MINI_OS_OK)
                    ret = MINI_OS_ERR_PERM;
#endif
            }
        }
    }
    if (ref_held != MINI_OS_FALSE)
        mini_os_obj_release(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
    return ret;
}

mini_os_err_t mini_os_mutex_unlock(mini_os_mutex_t* mutex)
{
    mini_os_thread_t* current;
    mini_os_err_t     ret;
    mini_os_irq_t     irq;

    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_MUTEX_UNLOCK, (mini_os_uint32_t)(mini_os_size_t)mutex, 0u, 0u, 0u);
#endif
    ret = mini_os_obj_acquire(&mutex->obj);
    if (ret != MINI_OS_OK)
        return ret;
#if MINI_OS_PERMISSION
    if (mutex->obj.permission != MINI_OS_NULL && mini_os_port_in_isr() != MINI_OS_FALSE)
    {
        mini_os_obj_release(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
        return MINI_OS_ERR_ISR;
    }
#endif

    irq = mini_os_mutex_lock_enter();
    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL || mutex->owner != current)
    {
        mini_os_mutex_lock_exit(irq);
#if MINI_OS_PERMISSION
        ret = (mini_os_permission_check_current(&mutex->obj, MINI_OS_PERM_RW) != MINI_OS_OK) ? MINI_OS_ERR_PERM : MINI_OS_ERR_INVAL;
#else
        ret = MINI_OS_ERR_INVAL;
#endif
        mini_os_obj_release(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
        return ret;
    }
    mutex->depth--;
    if (mutex->depth > 0u)
    {
        mini_os_mutex_lock_exit(irq);
        mini_os_obj_release(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
        return MINI_OS_OK;
    }
    /* Drop this mutex's PI/DI boost under mutex lock before semaphore_give() wakes a waiter and yields. */
    mini_os_list_remove(&mutex->hold_node);
    mutex->owner = MINI_OS_NULL;
    mini_os_mutex_propagate(current, MINI_OS_PRIORITY, 0, 0u, MINI_OS_FALSE);
    mini_os_mutex_lock_exit(irq);

    ret = mini_os_semaphore_give(&mutex->semaphore);
    mini_os_obj_release(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
    return ret;
}

mini_os_err_t mini_os_mutex_lock_isr(mini_os_mutex_t* mutex)
{
    mini_os_thread_t* current;
    mini_os_irq_t     irq;
    mini_os_irq_t     sem_irq;

    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_isr(&mutex->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif

    irq = mini_os_mutex_lock_enter();
    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
    {
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    sem_irq = mini_os_wait_lock_enter(&mutex->semaphore.obj);
    if (mutex->semaphore.count > 0u)
    {
        mutex->semaphore.count--;
        mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
        mutex->owner = current;
        mutex->depth = 1u;
        mini_os_list_tail(&mutex->hold_node, &current->hold_list);
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_OK;
    }
    mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
    if (mutex->owner == current)
    {
        if (mutex->is_recursive == MINI_OS_FALSE || mutex->depth == MINI_OS_UINT8_MAX)
        {
            mini_os_mutex_lock_exit(irq);
            return MINI_OS_ERR_BUSY;
        }
        mutex->depth++;
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_OK;
    }
    mini_os_mutex_lock_exit(irq);
    return MINI_OS_ERR_AGAIN;
}

mini_os_err_t mini_os_mutex_unlock_isr(mini_os_mutex_t* mutex)
{
    mini_os_thread_t* current;
    mini_os_irq_t     irq;

    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_isr(&mutex->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif

    irq = mini_os_mutex_lock_enter();
    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL || mutex->owner != current)
    {
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    mutex->depth--;
    if (mutex->depth > 0u)
    {
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_OK;
    }
    mini_os_list_remove(&mutex->hold_node);
    mutex->owner = MINI_OS_NULL;
    mini_os_mutex_propagate(current, MINI_OS_PRIORITY, 0, 0u, MINI_OS_FALSE);
    mini_os_mutex_lock_exit(irq);

    /* Wake only; caller invokes mini_os_schedule_yield_isr() before ISR exit. */
    return mini_os_semaphore_give_isr(&mutex->semaphore);
}

mini_os_err_t mini_os_mutex_enable_kill(mini_os_mutex_t* mutex)
{
    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    /* Waiters block inside mini_os_semaphore_take(), so report kill as MINI_OS_ERR_TIMEOUT. */
    return mini_os_obj_enable_kill_checked(&mutex->obj, MINI_OS_TRUE, MINI_OS_TRUE);
}

mini_os_err_t mini_os_mutex_priority_recompute(mini_os_thread_t* thread)
{
    mini_os_irq_t irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_mutex_lock_enter();
    mini_os_mutex_propagate(thread, MINI_OS_PRIORITY, 0, 0u, MINI_OS_TRUE);
    mini_os_mutex_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_bool_t mini_os_mutex_kill_held(mini_os_thread_t* thread)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;
    mini_os_irq_t   irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_FALSE;

    irq = mini_os_mutex_lock_enter();
    for (node = thread->hold_list.next; node != &thread->hold_list; node = next)
    {
        mini_os_mutex_t* mutex = mini_os_container_of(node, mini_os_mutex_t, hold_node);
        mini_os_irq_t    sem_irq;

        next = node->next;
        /* Fail waiters and republish unit rather than handing over potentially inconsistent state. */
        sem_irq = mini_os_wait_lock_enter(&mutex->semaphore.obj);
        if (mini_os_mutex_kill_waiters(mutex, MINI_OS_FALSE, MINI_OS_NULL) != MINI_OS_FALSE)
            woken = MINI_OS_TRUE;
        mutex->semaphore.count = mutex->semaphore.max_count;
        mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
        mini_os_list_remove(&mutex->hold_node);
        mutex->owner = MINI_OS_NULL;
        mutex->depth = 0u;
    }
    mini_os_mutex_lock_exit(irq);
    return woken;
}

/* Shared heap/static teardown; refuses in-flight calls, in-flight units, or active ownership/waiters
 * unless kill is armed. Reclaimed when the last reference drops. */
static mini_os_err_t mini_os_mutex_delete_common(mini_os_mutex_t* mutex, mini_os_bool_t is_static)
{
    mini_os_bool_t   woken = MINI_OS_FALSE;
    mini_os_bool_t   kill_enabled;
    mini_os_bool_t   reject = MINI_OS_FALSE;
    mini_os_uint16_t detached_outer = 0u;
    mini_os_err_t    err;
    mini_os_irq_t    obj_irq;
    mini_os_irq_t    sem_irq;
    mini_os_irq_t    irq;

    if (mutex == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_obj_delete_preflight(&mutex->obj, is_static, MINI_OS_TRUE);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_mutex_lock_enter();
    obj_irq = mini_os_wait_lock_enter(&mutex->obj);
    kill_enabled = mini_os_obj_is_kill_enabled(&mutex->obj);
    if (mini_os_obj_user_count(&mutex->obj) > 1u && kill_enabled == MINI_OS_FALSE)
        reject = MINI_OS_TRUE;
    mini_os_wait_lock_exit(&mutex->obj, obj_irq);
    if (reject != MINI_OS_FALSE)
    {
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_ERR_REJECT;
    }

    sem_irq = mini_os_wait_lock_enter(&mutex->semaphore.obj);
    if (mutex->semaphore.count == 0u && mutex->owner == MINI_OS_NULL && mini_os_list_is_empty(&mutex->semaphore.wait_list))
    {
        /* Unit in flight: handed to a woken taker that has not claimed ownership yet. */
        mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_ERR_REJECT;
    }
    if (!mini_os_list_is_empty(&mutex->semaphore.wait_list) || mutex->owner != MINI_OS_NULL)
    {
        mini_os_thread_t* owner;

        if (kill_enabled == MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
            mini_os_mutex_lock_exit(irq);
            return MINI_OS_ERR_REJECT;
        }
        woken = mini_os_mutex_kill_waiters(mutex, is_static, &detached_outer);
        mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
        owner = mutex->owner;
        mini_os_list_remove(&mutex->hold_node);
        mutex->owner = MINI_OS_NULL;
        mutex->depth = 0u;
        if (owner != MINI_OS_NULL)
        {
            mini_os_mutex_propagate(owner, MINI_OS_PRIORITY, 0, 0u, MINI_OS_FALSE);
        }
    }
    else
    {
        mini_os_wait_lock_exit(&mutex->semaphore.obj, sem_irq);
    }

    obj_irq = mini_os_wait_lock_enter(&mutex->obj);
    if (mini_os_obj_is_kill_enabled(&mutex->obj) == MINI_OS_FALSE && mini_os_obj_user_count(&mutex->obj) > 1u)
    {
        mini_os_wait_lock_exit(&mutex->obj, obj_irq);
        mini_os_mutex_lock_exit(irq);
        return MINI_OS_ERR_REJECT;
    }
    while (detached_outer > 0u && mutex->obj.obj_ref > 0u)
    {
        mutex->obj.obj_ref = (mini_os_uint8_t)(mutex->obj.obj_ref - 1u);
        detached_outer--;
    }
#if MINI_OS_FIND_BY_NAME
    {
        mini_os_irq_t reg_irq = mini_os_registry_lock_enter();

        mini_os_list_remove(&mutex->g_list_node);
        mini_os_registry_lock_exit(reg_irq);
    }
#endif
    (void)mini_os_obj_request_destroy(&mutex->obj, mutex, sizeof(mini_os_mutex_t));
    mini_os_wait_lock_exit(&mutex->obj, obj_irq);
    mini_os_mutex_lock_exit(irq);

    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_mutex_delete(mini_os_mutex_t* mutex) { return mini_os_mutex_delete_common(mutex, MINI_OS_FALSE); }

mini_os_err_t mini_os_mutex_delete_static(mini_os_mutex_t* mutex) { return mini_os_mutex_delete_common(mutex, MINI_OS_TRUE); }

#if MINI_OS_FIND_BY_NAME
mini_os_mutex_t* mini_os_mutex_find_by_name(const char* name)
{
    mini_os_mutex_t* found = MINI_OS_NULL;
    mini_os_list_t*  node;
    mini_os_irq_t    irq;

    if (name == MINI_OS_NULL)
        return MINI_OS_NULL;
    irq = mini_os_registry_lock_enter();
    if (g_mutex_list.next != MINI_OS_NULL)
    {
        for (node = g_mutex_list.next; node != &g_mutex_list; node = node->next)
        {
            mini_os_mutex_t* mutex = mini_os_container_of(node, mini_os_mutex_t, g_list_node);

            if (MINI_OS_STRCMP(mutex->semaphore.name, name) == 0)
            {
                found = mutex;
                break;
            }
        }
    }
    mini_os_registry_lock_exit(irq);
    return found;
}
#endif

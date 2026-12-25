/**
 * @file queue.c
 * @author H-000-H
 * @brief Fixed-size FIFO message queue implementation
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <queue.h>

#include "critical_internal.h"
#include "minierr.h"
#include <memory.h>
#include <obj.h>
#if MINI_OS_MPU
#include <mpu.h>
#endif
#if MINI_OS_PERMISSION
#include <permission.h>
#endif
#include <redef.h>
#include <schedule.h>

/* Return byte address of slot idx in the contiguous message pool. */
static mini_os_uint8_t* mini_os_queue_slot_at(mini_os_queue_t* queue, mini_os_uint8_t idx) { return (mini_os_uint8_t*)queue->msg_base + (mini_os_size_t)idx * queue->msg_size; }

/* Initialize queue descriptor over msg_base. */
static mini_os_err_t mini_os_queue_init(mini_os_queue_t* queue, const char* name, mini_os_uint16_t msg_size, mini_os_uint8_t depth, void* msg_base, mini_os_bool_t heap_owned)
{
    mini_os_set_name(queue->name, name, MINI_OS_QUEUE_NAME_LEN);
    queue->msg_size = msg_size;
    queue->max_depth = depth;
    queue->depth = 0;
    queue->write_idx = 0;
    queue->read_idx = 0;
    mini_os_obj_init(&queue->obj, heap_owned);
    queue->msg_base = msg_base;
    mini_os_list_init(&queue->send_list);
    mini_os_list_init(&queue->receive_list);
    return MINI_OS_OK;
}

/* Wake the oldest blocked sender or receiver. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_queue_wake_one(mini_os_list_t* wait_list)
{
    mini_os_thread_t* thread;

    if (mini_os_list_is_empty(wait_list))
        return MINI_OS_FALSE;
    thread = mini_os_container_of(wait_list->next, mini_os_thread_t, wait_node);
    mini_os_sync_wake_thread(thread, MINI_OS_TRUE);
    return MINI_OS_TRUE;
}

/* Wake all waiters on wait_list with wake_code, settling static refs upfront. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_queue_kill_list(mini_os_queue_t* queue, mini_os_bool_t is_static, mini_os_bool_t wake_code, mini_os_list_t* wait_list)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;

    for (node = wait_list->next; node != wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
        if (is_static != MINI_OS_FALSE)
            mini_os_sync_wait_ref_detach(thread, &queue->obj);
        mini_os_sync_wake_thread(thread, wake_code);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

/* Drain both send and receive wait lists on destroy. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_queue_kill_waiters(mini_os_queue_t* queue, mini_os_bool_t is_static)
{
    mini_os_bool_t killed = MINI_OS_FALSE;
    mini_os_bool_t wake_code = (mini_os_obj_kill_error(&queue->obj) == MINI_OS_ERR_DEAD) ? MINI_OS_SYNC_WAKE_DEAD : MINI_OS_SYNC_WAKE_TIMEOUT;

    if (mini_os_queue_kill_list(queue, is_static, wake_code, &queue->send_list) != MINI_OS_FALSE)
        killed = MINI_OS_TRUE;
    if (mini_os_queue_kill_list(queue, is_static, wake_code, &queue->receive_list) != MINI_OS_FALSE)
        killed = MINI_OS_TRUE;
    return killed;
}

/* Drop one reference; when the last in-flight user of a destroyed heap queue exits,
 * obj_release_ex frees msg_base and descriptor atomically under one critical section. */
static void mini_os_queue_release(mini_os_queue_t* queue)
{
    mini_os_obj_release_ex(&queue->obj, queue, queue->msg_base, sizeof(mini_os_queue_t));
}

mini_os_queue_t* mini_os_queue_create(const char* name, mini_os_uint16_t msg_size, mini_os_uint8_t depth)
{
    mini_os_queue_t* queue;
    void*            pool;

    if (msg_size == 0 || depth == 0)
        return MINI_OS_NULL;

    queue = (mini_os_queue_t*)mini_os_malloc(sizeof(mini_os_queue_t));
    if (queue == MINI_OS_NULL)
        return MINI_OS_NULL;

    pool = mini_os_malloc((mini_os_size_t)depth * msg_size);
    if (pool == MINI_OS_NULL)
    {
        mini_os_free(queue);
        return MINI_OS_NULL;
    }

    mini_os_queue_init(queue, name, msg_size, depth, pool, MINI_OS_TRUE);
    return queue;
}

mini_os_queue_t* mini_os_queue_create_static(const char* name, mini_os_uint16_t msg_size, mini_os_uint8_t depth, mini_os_queue_t* queue_buffer, void* msg_buffer, mini_os_size_t buffer_size)
{
    if (msg_size == 0 || depth == 0 || queue_buffer == MINI_OS_NULL || msg_buffer == MINI_OS_NULL || buffer_size < (mini_os_size_t)depth * msg_size)
        return MINI_OS_NULL;

    mini_os_queue_init(queue_buffer, name, msg_size, depth, msg_buffer, MINI_OS_FALSE);
    return queue_buffer;
}

/* Shared heap/static teardown. Sole user frees heap msg_base immediately; if calls
 * remain in flight (kill armed), mini_os_queue_release() frees both when the last exits. */
static mini_os_err_t mini_os_queue_delete_common(mini_os_queue_t* queue, mini_os_bool_t is_static)
{
    mini_os_irq_t  irq;
    mini_os_bool_t killed = MINI_OS_FALSE;

    if (queue == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_obj_is_static(&queue->obj) != is_static)
        return MINI_OS_ERR_NOTSUPP;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_admin(&queue->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif

    irq = mini_os_wait_lock_enter(&queue->obj);
    if (mini_os_obj_user_count(&queue->obj) > 1u)
    {
        if (mini_os_obj_is_kill_enabled(&queue->obj) == MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            return MINI_OS_ERR_REJECT;
        }
        killed = mini_os_queue_kill_waiters(queue, is_static);
    }
    if (mini_os_obj_user_count(&queue->obj) == 1u && is_static == MINI_OS_FALSE && queue->msg_base != MINI_OS_NULL)
    {
        void* msg_base = queue->msg_base;

        queue->msg_base = MINI_OS_NULL;
        (void)mini_os_free(msg_base);
    }
    (void)mini_os_obj_request_destroy(&queue->obj, queue, sizeof(mini_os_queue_t));
    mini_os_wait_lock_exit(&queue->obj, irq);

    if (killed != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_queue_delete(mini_os_queue_t* queue) { return mini_os_queue_delete_common(queue, MINI_OS_FALSE); }

mini_os_err_t mini_os_queue_delete_static(mini_os_queue_t* queue) { return mini_os_queue_delete_common(queue, MINI_OS_TRUE); }

mini_os_err_t mini_os_queue_enable_kill(mini_os_queue_t* queue)
{
    if (queue == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_admin(&queue->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif
    mini_os_obj_enable_kill(&queue->obj);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_queue_send(mini_os_queue_t* queue, const void* msg, mini_os_tick_t timeout_tick)
{
    mini_os_bool_t   woken;
    mini_os_bool_t   ref_held = MINI_OS_TRUE;
    mini_os_err_t    err;
    mini_os_uint32_t deadline = 0;

    if (queue == MINI_OS_NULL || msg == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_QUEUE_SEND, (mini_os_uint32_t)(mini_os_size_t)queue, (mini_os_uint32_t)(mini_os_size_t)msg, (mini_os_uint32_t)timeout_tick, 0u);
#endif
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&queue->obj, MINI_OS_PERM_WRITE);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&queue->obj);
    if (err != MINI_OS_OK)
        return err;
    if (timeout_tick > 0 && timeout_tick != MINI_OS_WAIT_FOREVER)
    {
        mini_os_tick_t now = 0;

        (void)mini_os_get_tick(&now);
        deadline = (mini_os_uint32_t)now + (mini_os_uint32_t)timeout_tick;
    }

    for (;;)
    {
        mini_os_irq_t irq = mini_os_wait_lock_enter(&queue->obj);

        if (mini_os_obj_is_destroyed(&queue->obj) != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            err = MINI_OS_ERR_DEAD;
            break;
        }
        if (queue->depth < queue->max_depth)
        {
            MINI_OS_MEMCPY(mini_os_queue_slot_at(queue, queue->write_idx), msg, queue->msg_size);
            queue->write_idx++;
            if (queue->write_idx >= queue->max_depth)
                queue->write_idx = 0;
            queue->depth++;
            woken = mini_os_queue_wake_one(&queue->receive_list);
            mini_os_wait_lock_exit(&queue->obj, irq);
            if (woken)
                (void)mini_os_schedule_preempt();
            err = MINI_OS_OK;
            break;
        }

        if (timeout_tick == 0)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            err = MINI_OS_ERR_AGAIN;
            break;
        }
        if (mini_os_thread_get_current() == MINI_OS_NULL)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            err = MINI_OS_ERR_INVAL;
            break;
        }
        /* Park atomically under IRQ lock; recompute remaining ticks on retry to keep
         * total timeout exact if another sender claimed the freed slot first. */
        {
            void*          aux = (mini_os_obj_is_heap_owned(&queue->obj) != MINI_OS_FALSE) ? queue->msg_base : MINI_OS_NULL;
            mini_os_tick_t wait_ticks = timeout_tick;

            if (timeout_tick != MINI_OS_WAIT_FOREVER)
            {
                mini_os_uint32_t remain = mini_os_tick_until(deadline);

                if (remain == 0u)
                {
                    mini_os_wait_lock_exit(&queue->obj, irq);
                    err = MINI_OS_ERR_TIMEOUT;
                    break;
                }
                wait_ticks = (mini_os_tick_t)remain;
            }
            err = mini_os_sync_wait_park_ex(&queue->send_list, 0u, wait_ticks, irq, &queue->obj, queue, aux, sizeof(mini_os_queue_t), &ref_held);
#if MINI_OS_PERMISSION
            if (ref_held != MINI_OS_FALSE && mini_os_permission_check_current(&queue->obj, MINI_OS_PERM_WRITE) != MINI_OS_OK)
            {
                err = MINI_OS_ERR_PERM;
                break;
            }
#endif
            if (err != MINI_OS_OK)
                break;
        }
    }
    if (ref_held != MINI_OS_FALSE)
        mini_os_queue_release(queue);
    return err;
}

mini_os_err_t mini_os_queue_receive(mini_os_queue_t* queue, void* msg, mini_os_tick_t timeout_tick)
{
    mini_os_bool_t   woken;
    mini_os_bool_t   ref_held = MINI_OS_TRUE;
    mini_os_err_t    err;
    mini_os_uint32_t deadline = 0;

    if (queue == MINI_OS_NULL || msg == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_QUEUE_RECEIVE, (mini_os_uint32_t)(mini_os_size_t)queue, (mini_os_uint32_t)(mini_os_size_t)msg, (mini_os_uint32_t)timeout_tick, 0u);
#endif
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&queue->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&queue->obj);
    if (err != MINI_OS_OK)
        return err;
    if (timeout_tick > 0 && timeout_tick != MINI_OS_WAIT_FOREVER)
    {
        mini_os_tick_t now = 0;

        (void)mini_os_get_tick(&now);
        deadline = (mini_os_uint32_t)now + (mini_os_uint32_t)timeout_tick;
    }

    for (;;)
    {
        mini_os_irq_t irq = mini_os_wait_lock_enter(&queue->obj);

        if (mini_os_obj_is_destroyed(&queue->obj) != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            err = MINI_OS_ERR_DEAD;
            break;
        }
        if (queue->depth > 0)
        {
            MINI_OS_MEMCPY(msg, mini_os_queue_slot_at(queue, queue->read_idx), queue->msg_size);
            queue->read_idx++;
            if (queue->read_idx >= queue->max_depth)
                queue->read_idx = 0;
            queue->depth--;
            woken = mini_os_queue_wake_one(&queue->send_list);
            mini_os_wait_lock_exit(&queue->obj, irq);
            if (woken)
                (void)mini_os_schedule_preempt();
            err = MINI_OS_OK;
            break;
        }

        if (timeout_tick == 0)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            err = MINI_OS_ERR_AGAIN;
            break;
        }
        if (mini_os_thread_get_current() == MINI_OS_NULL)
        {
            mini_os_wait_lock_exit(&queue->obj, irq);
            err = MINI_OS_ERR_INVAL;
            break;
        }
        /* Park atomically under IRQ lock; recompute remaining ticks on retry to keep
         * total timeout exact if another receiver consumed the message first. */
        {
            void*          aux = (mini_os_obj_is_heap_owned(&queue->obj) != MINI_OS_FALSE) ? queue->msg_base : MINI_OS_NULL;
            mini_os_tick_t wait_ticks = timeout_tick;

            if (timeout_tick != MINI_OS_WAIT_FOREVER)
            {
                mini_os_uint32_t remain = mini_os_tick_until(deadline);

                if (remain == 0u)
                {
                    mini_os_wait_lock_exit(&queue->obj, irq);
                    err = MINI_OS_ERR_TIMEOUT;
                    break;
                }
                wait_ticks = (mini_os_tick_t)remain;
            }
            err = mini_os_sync_wait_park_ex(&queue->receive_list, 0u, wait_ticks, irq, &queue->obj, queue, aux, sizeof(mini_os_queue_t), &ref_held);
#if MINI_OS_PERMISSION
            if (ref_held != MINI_OS_FALSE && mini_os_permission_check_current(&queue->obj, MINI_OS_PERM_READ) != MINI_OS_OK)
            {
                err = MINI_OS_ERR_PERM;
                break;
            }
#endif
            if (err != MINI_OS_OK)
                break;
        }
    }
    if (ref_held != MINI_OS_FALSE)
        mini_os_queue_release(queue);
    return err;
}

mini_os_err_t mini_os_queue_send_isr(mini_os_queue_t* queue, const void* msg)
{
    mini_os_irq_t irq;

    if (queue == MINI_OS_NULL || msg == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_isr(&queue->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif

    irq = mini_os_wait_lock_enter(&queue->obj);
    if (queue->depth >= queue->max_depth)
    {
        mini_os_wait_lock_exit(&queue->obj, irq);
        return MINI_OS_ERR_AGAIN;
    }
    MINI_OS_MEMCPY(mini_os_queue_slot_at(queue, queue->write_idx), msg, queue->msg_size);
    queue->write_idx++;
    if (queue->write_idx >= queue->max_depth)
        queue->write_idx = 0;
    queue->depth++;
    (void)mini_os_queue_wake_one(&queue->receive_list);
    mini_os_wait_lock_exit(&queue->obj, irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_queue_receive_isr(mini_os_queue_t* queue, void* msg)
{
    mini_os_irq_t irq;

    if (queue == MINI_OS_NULL || msg == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_isr(&queue->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif

    irq = mini_os_wait_lock_enter(&queue->obj);
    if (queue->depth == 0)
    {
        mini_os_wait_lock_exit(&queue->obj, irq);
        return MINI_OS_ERR_AGAIN;
    }
    MINI_OS_MEMCPY(msg, mini_os_queue_slot_at(queue, queue->read_idx), queue->msg_size);
    queue->read_idx++;
    if (queue->read_idx >= queue->max_depth)
        queue->read_idx = 0;
    queue->depth--;
    (void)mini_os_queue_wake_one(&queue->send_list);
    mini_os_wait_lock_exit(&queue->obj, irq);
    return MINI_OS_OK;
}

mini_os_bool_t mini_os_queue_is_empty(mini_os_queue_t* queue)
{
    if (queue == MINI_OS_NULL)
        return MINI_OS_FALSE;
    return (queue->depth == 0) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

mini_os_bool_t mini_os_queue_is_full(mini_os_queue_t* queue)
{
    if (queue == MINI_OS_NULL)
        return MINI_OS_FALSE;
    return (queue->depth == queue->max_depth) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

mini_os_uint8_t mini_os_queue_get_depth(mini_os_queue_t* queue)
{
    if (queue == MINI_OS_NULL)
        return 0;
    return queue->depth;
}

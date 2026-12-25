/**
 * @file topic.c
 * @author H-000-H
 * @brief One-to-many publish-subscribe state mailbox implementation.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include "critical_internal.h"
#include "minierr.h"
#include <memory.h>
#include <mini_config.h>
#if MINI_OS_MPU
#include <mpu.h>
#endif
#include <mutex.h>
#include <obj.h>
#include <permission.h>
#include <port.h>
#include <redef.h>
#include <schedule.h>
#include <thread.h>
#include <topic.h>

#if MINI_OS_PERMISSION

static void mini_os_topic_release(mini_os_topic_t* topic) { mini_os_obj_release_ex(&topic->obj, topic, topic->data_base, sizeof(mini_os_topic_t)); }

/* Lock topic->lock while tracking outer topic ref on TCB in case caller is deleted while blocked. */
static mini_os_err_t mini_os_topic_lock_enter(mini_os_topic_t* topic, mini_os_tick_t timeout_tick, mini_os_bool_t* out_ref_held)
{
    mini_os_thread_t* current;
    void*             aux;
    mini_os_err_t     err;
    mini_os_irq_t     irq;

    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
        return MINI_OS_OK; /* Pre-scheduler boot initialization runs single-threaded */

    aux = (mini_os_obj_is_heap_owned(&topic->obj) != MINI_OS_FALSE) ? topic->data_base : MINI_OS_NULL;
    irq = mini_os_wait_lock_enter(&topic->obj);
    mini_os_sync_wait_ref_push_ex(current, &topic->obj, topic, aux, sizeof(mini_os_topic_t));
    mini_os_wait_lock_exit(&topic->obj, irq);

    err = mini_os_mutex_lock(&topic->lock, timeout_tick);

    irq = mini_os_wait_lock_enter(&topic->obj);
    *out_ref_held = mini_os_sync_wait_ref_pop(current);
    mini_os_wait_lock_exit(&topic->obj, irq);
    return err;
}

static void mini_os_topic_lock_leave(mini_os_topic_t* topic)
{
    if (mini_os_thread_get_current() != MINI_OS_NULL)
        (void)mini_os_mutex_unlock(&topic->lock);
}

/* Re-sign topic->data_base via global verify hook (caller holds topic->lock, IRQs enabled). */
static mini_os_err_t mini_os_topic_sign_locked(mini_os_topic_t* topic)
{
    mini_os_bool_t active = MINI_OS_FALSE;
    mini_os_err_t  err;

    if (topic->verify_mode != (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE)
    {
        topic->digest_valid = MINI_OS_FALSE;
        return MINI_OS_OK;
    }
    err = mini_os_permission_compute_digest_internal(topic->data_base, topic->msg_size, topic->digest, &active);
    if (err != MINI_OS_OK)
        return err;
    topic->digest_valid = active;
    return MINI_OS_OK;
}

/* Verify topic->data_base against saved digest (caller holds topic->lock, IRQs enabled). */
static mini_os_err_t mini_os_topic_verify_locked(mini_os_topic_t* topic)
{
    mini_os_uint8_t tmp_digest[MINI_OS_PERMISSION_DIGEST_SIZE];
    mini_os_bool_t  active = MINI_OS_FALSE;
    mini_os_err_t   err;

    if (topic->corrupted != MINI_OS_FALSE)
        return MINI_OS_ERR_CORRUPT;
    if (topic->verify_mode != (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE || topic->digest_valid == MINI_OS_FALSE)
        return MINI_OS_OK;

    err = mini_os_permission_compute_digest_internal(topic->data_base, topic->msg_size, tmp_digest, &active);
    if (err != MINI_OS_OK || (active != MINI_OS_FALSE && mini_os_permission_digest_equal_internal(tmp_digest, topic->digest) == MINI_OS_FALSE))
    {
        topic->corrupted = MINI_OS_TRUE;
        return MINI_OS_ERR_CORRUPT;
    }
    return MINI_OS_OK;
}

static mini_os_uint32_t mini_os_topic_next_seq(mini_os_uint32_t seq)
{
    seq++;
    if (seq == 0u)
        seq = 1u;
    return seq;
}

static mini_os_err_t mini_os_topic_init(mini_os_topic_t* topic, const char* name, mini_os_size_t msg_size, mini_os_verify_mode_t verify_mode, void* data_base, mini_os_bool_t heap_owned)
{
    mini_os_set_name(topic->name, name, MINI_OS_TOPIC_NAME_LEN);
    (void)mini_os_mutex_create_static(&topic->lock, MINI_OS_NULL);
    (void)mini_os_mutex_enable_kill(&topic->lock);
    mini_os_list_init(&topic->wait_list);
    topic->data_base = data_base;
    topic->msg_size = msg_size;
    topic->seq = 0u;
    topic->public_cursor = 0u;
    MINI_OS_MEMSET(topic->digest, 0, sizeof(topic->digest));
    mini_os_obj_init(&topic->obj, heap_owned);
    topic->verify_mode = (mini_os_uint8_t)verify_mode;
    topic->digest_valid = MINI_OS_FALSE;
    topic->corrupted = MINI_OS_FALSE;
    topic->has_data = MINI_OS_FALSE;
    (void)mini_os_topic_sign_locked(topic);
    return MINI_OS_OK;
}

mini_os_topic_t* mini_os_topic_create(const char* name, mini_os_size_t msg_size, mini_os_verify_mode_t verify_mode)
{
    mini_os_topic_t* topic;
    void*            data_buf;

    if (msg_size == 0u || (verify_mode != MINI_OS_VERIFY_NONE && verify_mode != MINI_OS_VERIFY_ENABLE))
        return MINI_OS_NULL;

    topic = (mini_os_topic_t*)mini_os_malloc(sizeof(mini_os_topic_t));
    if (topic == MINI_OS_NULL)
        return MINI_OS_NULL;

    data_buf = mini_os_calloc(1u, msg_size);
    if (data_buf == MINI_OS_NULL)
    {
        (void)mini_os_free(topic);
        return MINI_OS_NULL;
    }

    if (mini_os_topic_init(topic, name, msg_size, verify_mode, data_buf, MINI_OS_TRUE) != MINI_OS_OK)
    {
        (void)mini_os_free(data_buf);
        (void)mini_os_free(topic);
        return MINI_OS_NULL;
    }
    return topic;
}

mini_os_topic_t* mini_os_topic_create_static(const char* name, mini_os_size_t msg_size, mini_os_verify_mode_t verify_mode, mini_os_topic_t* topic_buffer, void* data_buffer, mini_os_size_t buffer_size)
{
    if (msg_size == 0u || topic_buffer == MINI_OS_NULL || data_buffer == MINI_OS_NULL || buffer_size < msg_size)
        return MINI_OS_NULL;
    if (verify_mode != MINI_OS_VERIFY_NONE && verify_mode != MINI_OS_VERIFY_ENABLE)
        return MINI_OS_NULL;

    if (mini_os_topic_init(topic_buffer, name, msg_size, verify_mode, data_buffer, MINI_OS_FALSE) != MINI_OS_OK)
        return MINI_OS_NULL;
    return topic_buffer;
}

/* Wake all parked subscribers on destroy. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_topic_kill_waiters(mini_os_topic_t* topic, mini_os_bool_t is_static)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;
    mini_os_bool_t  wake_code = (mini_os_obj_kill_error(&topic->obj) == MINI_OS_ERR_DEAD) ? MINI_OS_SYNC_WAKE_DEAD : MINI_OS_SYNC_WAKE_TIMEOUT;

    for (node = topic->wait_list.next; node != &topic->wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
        if (is_static != MINI_OS_FALSE)
            mini_os_sync_wait_ref_detach(thread, &topic->obj);
        mini_os_sync_wake_thread(thread, wake_code);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

static mini_os_err_t mini_os_topic_delete_common(mini_os_topic_t* topic, mini_os_bool_t is_static)
{
    mini_os_bool_t killed = MINI_OS_FALSE;
    mini_os_err_t  perm_err;
    mini_os_irq_t  irq;

    if (topic == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_obj_is_static(&topic->obj) != is_static)
        return MINI_OS_ERR_NOTSUPP;
    perm_err = mini_os_permission_check_admin(&topic->obj);
    if (perm_err != MINI_OS_OK)
        return perm_err;

    irq = mini_os_wait_lock_enter(&topic->obj);
    if (mini_os_obj_user_count(&topic->obj) > 1u && mini_os_obj_is_kill_enabled(&topic->obj) == MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(&topic->obj, irq);
        return MINI_OS_ERR_REJECT;
    }
    if (mini_os_obj_is_kill_enabled(&topic->obj) != MINI_OS_FALSE)
    {
        if (mini_os_obj_user_count(&topic->obj) > 1u)
            killed = mini_os_topic_kill_waiters(topic, is_static);
        mini_os_wait_lock_exit(&topic->obj, irq);
        (void)mini_os_mutex_delete_static(&topic->lock);
        irq = mini_os_wait_lock_enter(&topic->obj);
    }
    if (mini_os_obj_user_count(&topic->obj) == 1u && is_static == MINI_OS_FALSE && topic->data_base != MINI_OS_NULL)
    {
        void* data_base = topic->data_base;

        topic->data_base = MINI_OS_NULL;
        (void)mini_os_free(data_base);
    }
    (void)mini_os_obj_request_destroy(&topic->obj, topic, sizeof(mini_os_topic_t));
    mini_os_wait_lock_exit(&topic->obj, irq);

    if (killed != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_topic_delete(mini_os_topic_t* topic) { return mini_os_topic_delete_common(topic, MINI_OS_FALSE); }

mini_os_err_t mini_os_topic_delete_static(mini_os_topic_t* topic) { return mini_os_topic_delete_common(topic, MINI_OS_TRUE); }

mini_os_err_t mini_os_topic_enable_kill(mini_os_topic_t* topic)
{
    mini_os_err_t perm_err;

    if (topic == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    perm_err = mini_os_permission_check_admin(&topic->obj);
    if (perm_err != MINI_OS_OK)
        return perm_err;
    mini_os_obj_enable_kill(&topic->obj);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_topic_publish(mini_os_topic_t* topic, const void* data)
{
    mini_os_bool_t ref_held = MINI_OS_TRUE;
    mini_os_bool_t woken = MINI_OS_FALSE;
    mini_os_err_t  err;
    mini_os_irq_t  irq;

    if (topic == MINI_OS_NULL || data == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_TOPIC_PUBLISH, (mini_os_uint32_t)(mini_os_size_t)topic, (mini_os_uint32_t)(mini_os_size_t)data, 0u, 0u);
#endif
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    err = mini_os_permission_check_current(&topic->obj, MINI_OS_PERM_WRITE);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&topic->obj);
    if (err != MINI_OS_OK)
        return err;

    mini_os_permission_bind_region_internal(&topic->obj, topic->data_base, topic->msg_size);

    err = mini_os_topic_lock_enter(topic, MINI_OS_WAIT_FOREVER, &ref_held);
    if (err != MINI_OS_OK)
    {
        if (ref_held != MINI_OS_FALSE)
            mini_os_topic_release(topic);
        return (mini_os_obj_is_destroyed(&topic->obj) != MINI_OS_FALSE) ? MINI_OS_ERR_DEAD : err;
    }

    err = mini_os_topic_verify_locked(topic);
    if (err == MINI_OS_OK)
    {
        mini_os_port_mpu_window_open(topic->data_base, topic->msg_size, MINI_OS_PERM_RW);
        MINI_OS_MEMCPY(topic->data_base, data, topic->msg_size);
        mini_os_port_mpu_window_close(topic->data_base, topic->msg_size);
        err = mini_os_topic_sign_locked(topic);
        if (err == MINI_OS_OK)
        {
            irq = mini_os_wait_lock_enter(&topic->obj);
            topic->seq = mini_os_topic_next_seq(topic->seq);
            topic->has_data = MINI_OS_TRUE;
            mini_os_wait_lock_exit(&topic->obj, irq);
        }
    }
    mini_os_topic_lock_leave(topic);

    if (err == MINI_OS_OK)
    {
        irq = mini_os_wait_lock_enter(&topic->obj);
        woken = mini_os_sync_wake_all(&topic->wait_list, MINI_OS_SYNC_WAKE_OK);
        mini_os_wait_lock_exit(&topic->obj, irq);
    }

    if (ref_held != MINI_OS_FALSE)
        mini_os_topic_release(topic);
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return err;
}

mini_os_err_t mini_os_topic_publish_isr(mini_os_topic_t* topic, const void* data)
{
    mini_os_err_t  err;
    mini_os_irq_t  mutex_irq;
    mini_os_irq_t  sem_irq;
    mini_os_irq_t  irq;
    mini_os_bool_t lock_busy;

    if (topic == MINI_OS_NULL || data == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_permission_check_isr(&topic->obj);
    if (err != MINI_OS_OK)
        return err;
    if (topic->verify_mode == (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE)
        return MINI_OS_ERR_NOTSUPP;

    err = mini_os_obj_acquire(&topic->obj);
    if (err != MINI_OS_OK)
        return err;

    mutex_irq = mini_os_mutex_lock_enter();
    sem_irq = mini_os_wait_lock_enter(&topic->lock.semaphore.obj);
    lock_busy = (mini_os_bool_t)(topic->lock.owner != MINI_OS_NULL || topic->lock.semaphore.count == 0u);
    mini_os_wait_lock_exit(&topic->lock.semaphore.obj, sem_irq);

    if (lock_busy != MINI_OS_FALSE)
    {
        mini_os_mutex_lock_exit(mutex_irq);
        mini_os_topic_release(topic);
        return MINI_OS_ERR_BUSY;
    }

    irq = mini_os_wait_lock_enter(&topic->obj);
    if (topic->corrupted != MINI_OS_FALSE)
    {
        err = MINI_OS_ERR_CORRUPT;
    }
    else
    {
        MINI_OS_MEMCPY(topic->data_base, data, topic->msg_size);
        topic->seq = mini_os_topic_next_seq(topic->seq);
        topic->has_data = MINI_OS_TRUE;
        (void)mini_os_sync_wake_all(&topic->wait_list, MINI_OS_SYNC_WAKE_OK);
        err = MINI_OS_OK;
    }
    mini_os_wait_lock_exit(&topic->obj, irq);
    mini_os_mutex_lock_exit(mutex_irq);

    mini_os_topic_release(topic);
    return err;
}

static mini_os_err_t mini_os_topic_read_common(mini_os_topic_t* topic, void* out_data, mini_os_uint32_t* external_cursor, mini_os_tick_t timeout_tick)
{
    mini_os_thread_t* current;
    mini_os_uint32_t  deadline = 0u;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_err_t     err;

    if (topic == MINI_OS_NULL || out_data == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (external_cursor == MINI_OS_NULL && mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_TOPIC_READ, (mini_os_uint32_t)(mini_os_size_t)topic, (mini_os_uint32_t)(mini_os_size_t)out_data, (mini_os_uint32_t)timeout_tick, 0u);
#endif
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    err = mini_os_permission_check_current(&topic->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&topic->obj);
    if (err != MINI_OS_OK)
        return err;

    current = mini_os_thread_get_current();
    if (timeout_tick > 0 && timeout_tick != MINI_OS_WAIT_FOREVER)
    {
        mini_os_tick_t now = 0;

        (void)mini_os_get_tick(&now);
        deadline = (mini_os_uint32_t)now + (mini_os_uint32_t)timeout_tick;
    }

    for (;;)
    {
        mini_os_uint32_t acl_cursor = 0u;
        mini_os_uint32_t target_cursor;
        mini_os_uint32_t seen_seq;
        mini_os_bool_t   seen_has_data;
        mini_os_bool_t   tracked = MINI_OS_FALSE;
        mini_os_tick_t   lock_wait = timeout_tick;
        mini_os_irq_t    irq;

        err = mini_os_permission_cursor_get_internal(&topic->obj, current, MINI_OS_PERM_READ, &acl_cursor, &tracked);
        if (err != MINI_OS_OK)
            break;

        if (timeout_tick > 0 && timeout_tick != MINI_OS_WAIT_FOREVER)
        {
            mini_os_uint32_t remain = mini_os_tick_until(deadline);

            if (remain == 0u)
            {
                err = MINI_OS_ERR_TIMEOUT;
                break;
            }
            lock_wait = (mini_os_tick_t)remain;
        }

        err = mini_os_topic_lock_enter(topic, lock_wait, &ref_held);
        if (err != MINI_OS_OK)
        {
            if (mini_os_obj_is_destroyed(&topic->obj) != MINI_OS_FALSE)
                err = MINI_OS_ERR_DEAD;
            break;
        }

        err = mini_os_topic_verify_locked(topic);
        if (err != MINI_OS_OK)
        {
            mini_os_topic_lock_leave(topic);
            break;
        }

        if (external_cursor != MINI_OS_NULL)
            target_cursor = *external_cursor;
        else if (tracked != MINI_OS_FALSE)
            target_cursor = acl_cursor;
        else
            target_cursor = topic->public_cursor;

        if (topic->has_data != MINI_OS_FALSE && target_cursor != topic->seq)
        {
            mini_os_port_mpu_window_open(topic->data_base, topic->msg_size, MINI_OS_PERM_READ);
            MINI_OS_MEMCPY(out_data, topic->data_base, topic->msg_size);
            mini_os_port_mpu_window_close(topic->data_base, topic->msg_size);

            if (external_cursor != MINI_OS_NULL)
                *external_cursor = topic->seq;
            else if (tracked != MINI_OS_FALSE)
                mini_os_permission_cursor_set_internal(&topic->obj, current, topic->seq);
            else
                topic->public_cursor = topic->seq;

            mini_os_topic_lock_leave(topic);
            err = MINI_OS_OK;
            break;
        }

        seen_seq = topic->seq;
        seen_has_data = topic->has_data;
        mini_os_topic_lock_leave(topic);

        if (timeout_tick == 0)
        {
            err = MINI_OS_ERR_AGAIN;
            break;
        }
        if (current == MINI_OS_NULL)
        {
            err = MINI_OS_ERR_INVAL;
            break;
        }

        irq = mini_os_wait_lock_enter(&topic->obj);
        if (mini_os_obj_is_destroyed(&topic->obj) != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&topic->obj, irq);
            err = MINI_OS_ERR_DEAD;
            break;
        }
        /* Re-test under wait_lock so a publish between unlock and lock acquire is never missed. */
        if (topic->seq != seen_seq || topic->has_data != seen_has_data || topic->corrupted != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&topic->obj, irq);
            continue;
        }
        {
            void*          aux = (mini_os_obj_is_heap_owned(&topic->obj) != MINI_OS_FALSE) ? topic->data_base : MINI_OS_NULL;
            mini_os_tick_t wait_ticks = timeout_tick;

            if (timeout_tick != MINI_OS_WAIT_FOREVER)
            {
                mini_os_uint32_t remain = mini_os_tick_until(deadline);

                if (remain == 0u)
                {
                    mini_os_wait_lock_exit(&topic->obj, irq);
                    err = MINI_OS_ERR_TIMEOUT;
                    break;
                }
                wait_ticks = (mini_os_tick_t)remain;
            }
            err = mini_os_sync_wait_park_ex(&topic->wait_list, 0u, wait_ticks, irq, &topic->obj, topic, aux, sizeof(mini_os_topic_t), &ref_held);
            if (ref_held != MINI_OS_FALSE && mini_os_permission_check_current(&topic->obj, MINI_OS_PERM_READ) != MINI_OS_OK)
            {
                err = MINI_OS_ERR_PERM;
                break;
            }
            if (err != MINI_OS_OK)
                break;
        }
    }

    if (ref_held != MINI_OS_FALSE)
        mini_os_topic_release(topic);
    return err;
}

mini_os_err_t mini_os_topic_read(mini_os_topic_t* topic, void* out_data, mini_os_tick_t timeout_tick) { return mini_os_topic_read_common(topic, out_data, MINI_OS_NULL, timeout_tick); }

mini_os_err_t mini_os_topic_read_cursor(mini_os_topic_t* topic, void* out_data, mini_os_uint32_t* io_cursor, mini_os_tick_t timeout_tick)
{
    if (io_cursor == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    return mini_os_topic_read_common(topic, out_data, io_cursor, timeout_tick);
}

mini_os_err_t mini_os_topic_peek(mini_os_topic_t* topic, void* out_data)
{
    mini_os_bool_t ref_held = MINI_OS_TRUE;
    mini_os_err_t  err;

    if (topic == MINI_OS_NULL || out_data == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_TOPIC_PEEK, (mini_os_uint32_t)(mini_os_size_t)topic, (mini_os_uint32_t)(mini_os_size_t)out_data, 0u, 0u);
#endif
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    err = mini_os_permission_check_current(&topic->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&topic->obj);
    if (err != MINI_OS_OK)
        return err;

    err = mini_os_topic_lock_enter(topic, MINI_OS_WAIT_FOREVER, &ref_held);
    if (err != MINI_OS_OK)
    {
        if (ref_held != MINI_OS_FALSE)
            mini_os_topic_release(topic);
        return err;
    }

    err = mini_os_topic_verify_locked(topic);
    if (err == MINI_OS_OK)
    {
        if (topic->has_data == MINI_OS_FALSE)
        {
            err = MINI_OS_ERR_AGAIN;
        }
        else
        {
            mini_os_port_mpu_window_open(topic->data_base, topic->msg_size, MINI_OS_PERM_READ);
            MINI_OS_MEMCPY(out_data, topic->data_base, topic->msg_size);
            mini_os_port_mpu_window_close(topic->data_base, topic->msg_size);
        }
    }
    mini_os_topic_lock_leave(topic);

    if (ref_held != MINI_OS_FALSE)
        mini_os_topic_release(topic);
    return err;
}

mini_os_err_t mini_os_topic_recover(mini_os_topic_t* topic, const void* clean_data)
{
    mini_os_bool_t ref_held = MINI_OS_TRUE;
    mini_os_bool_t woken = MINI_OS_FALSE;
    mini_os_err_t  err;
    mini_os_irq_t  irq;

    if (topic == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    err = mini_os_permission_check_admin(&topic->obj);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&topic->obj);
    if (err != MINI_OS_OK)
        return err;

    err = mini_os_topic_lock_enter(topic, MINI_OS_WAIT_FOREVER, &ref_held);
    if (err != MINI_OS_OK)
    {
        if (ref_held != MINI_OS_FALSE)
            mini_os_topic_release(topic);
        return err;
    }

    if (clean_data != MINI_OS_NULL)
        MINI_OS_MEMCPY(topic->data_base, clean_data, topic->msg_size);
    else
        MINI_OS_MEMSET(topic->data_base, 0, topic->msg_size);

    err = mini_os_topic_sign_locked(topic);
    if (err == MINI_OS_OK)
    {
        irq = mini_os_wait_lock_enter(&topic->obj);
        topic->corrupted = MINI_OS_FALSE;
        if (clean_data != MINI_OS_NULL)
        {
            topic->seq = mini_os_topic_next_seq(topic->seq);
            topic->has_data = MINI_OS_TRUE;
        }
        else
        {
            topic->has_data = MINI_OS_FALSE;
        }
        mini_os_wait_lock_exit(&topic->obj, irq);
    }
    mini_os_topic_lock_leave(topic);

    if (err == MINI_OS_OK && clean_data != MINI_OS_NULL)
    {
        irq = mini_os_wait_lock_enter(&topic->obj);
        woken = mini_os_sync_wake_all(&topic->wait_list, MINI_OS_SYNC_WAKE_OK);
        mini_os_wait_lock_exit(&topic->obj, irq);
    }

    if (ref_held != MINI_OS_FALSE)
        mini_os_topic_release(topic);
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return err;
}

mini_os_err_t mini_os_topic_get_seq(const mini_os_topic_t* topic, mini_os_uint32_t* out_seq)
{
    mini_os_err_t err;
    mini_os_irq_t irq;

    if (topic == MINI_OS_NULL || out_seq == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_permission_check_current(&topic->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_wait_lock_enter(&topic->obj);
    *out_seq = topic->seq;
    mini_os_wait_lock_exit(&topic->obj, irq);
    return MINI_OS_OK;
}

#endif /* MINI_OS_PERMISSION */

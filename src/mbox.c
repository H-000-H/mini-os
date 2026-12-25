/**
 * @file mbox.c
 * @author H-000-H
 * @brief Zero-copy ownership-transfer mailbox implementation.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include "critical_internal.h"
#include "minierr.h"
#include <mbox.h>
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

#if MINI_OS_PERMISSION

static void mini_os_mbox_obj_release(mini_os_mbox_t* mbox) { mini_os_obj_release_ex(&mbox->obj, mbox, mbox->buf_base, sizeof(mini_os_mbox_t)); }

static mini_os_err_t mini_os_mbox_lock_enter(mini_os_mbox_t* mbox, mini_os_tick_t timeout_tick, mini_os_bool_t* out_ref_held)
{
    mini_os_thread_t* current = mini_os_thread_get_current();
    void*             aux;
    mini_os_err_t     err;
    mini_os_irq_t     irq;

    if (current == MINI_OS_NULL)
        return MINI_OS_OK;

    aux = (mini_os_obj_is_heap_owned(&mbox->obj) != MINI_OS_FALSE) ? mbox->buf_base : MINI_OS_NULL;
    irq = mini_os_wait_lock_enter(&mbox->obj);
    mini_os_sync_wait_ref_push_ex(current, &mbox->obj, mbox, aux, sizeof(mini_os_mbox_t));
    mini_os_wait_lock_exit(&mbox->obj, irq);

    err = mini_os_mutex_lock(&mbox->lock, timeout_tick);

    irq = mini_os_wait_lock_enter(&mbox->obj);
    *out_ref_held = mini_os_sync_wait_ref_pop(current);
    mini_os_wait_lock_exit(&mbox->obj, irq);
    return err;
}

static void mini_os_mbox_lock_leave(mini_os_mbox_t* mbox)
{
    if (mini_os_thread_get_current() != MINI_OS_NULL)
        (void)mini_os_mutex_unlock(&mbox->lock);
}

/* Sign entire guarded buffer (caller holds mbox->lock, IRQs enabled). */
static mini_os_err_t mini_os_mbox_sign_locked(mini_os_mbox_t* mbox)
{
    mini_os_bool_t active = MINI_OS_FALSE;
    mini_os_err_t  err;

    if (mbox->verify_mode != (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE)
    {
        mbox->digest_valid = MINI_OS_FALSE;
        return MINI_OS_OK;
    }
    err = mini_os_permission_compute_digest_internal(mbox->buf_base, mbox->buf_size, mbox->digest, &active);
    if (err != MINI_OS_OK)
        return err;
    mbox->digest_valid = active;
    return MINI_OS_OK;
}

/* Verify buffer against saved digest; latches STATE_CORRUPT on mismatch (caller holds mbox->lock). */
static mini_os_err_t mini_os_mbox_verify_locked(mini_os_mbox_t* mbox)
{
    mini_os_uint8_t tmp_digest[MINI_OS_PERMISSION_DIGEST_SIZE];
    mini_os_bool_t  active = MINI_OS_FALSE;
    mini_os_err_t   err;

    if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT)
        return MINI_OS_ERR_CORRUPT;
    if (mbox->verify_mode != (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE || mbox->digest_valid == MINI_OS_FALSE)
        return MINI_OS_OK;

    err = mini_os_permission_compute_digest_internal(mbox->buf_base, mbox->buf_size, tmp_digest, &active);
    if (err != MINI_OS_OK || (active != MINI_OS_FALSE && mini_os_permission_digest_equal_internal(tmp_digest, mbox->digest) == MINI_OS_FALSE))
    {
        mini_os_irq_t irq = mini_os_wait_lock_enter(&mbox->obj);

        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT;
        mbox->holder_thread = MINI_OS_NULL;
        mbox->holder_uid = 0u;
        mbox->target_thread = MINI_OS_NULL;
        mbox->target_uid = 0u;
        mini_os_wait_lock_exit(&mbox->obj, irq);
        return MINI_OS_ERR_CORRUPT;
    }
    return MINI_OS_OK;
}

/* If the active holder exited, was deleted, or fault-terminated without releasing,
 * recover the mailbox cleanly so it does not stay permanently wedged. Caller holds mbox->lock. */
static void mini_os_mbox_reclaim_dead_holder_locked(mini_os_mbox_t* mbox)
{
    mini_os_thread_t* holder;
    mini_os_uint8_t   st;
    mini_os_bool_t    alive;
    mini_os_irq_t     irq;

    irq = mini_os_wait_lock_enter(&mbox->obj);
    st = mbox->state;
    holder = mbox->holder_thread;
    alive = (holder != MINI_OS_NULL && holder->state != MINI_OS_THREAD_STATE_TERMINATED && holder->state != MINI_OS_THREAD_STATE_INVALID && holder->thread_uid == mbox->holder_uid) ? MINI_OS_TRUE : MINI_OS_FALSE;
    if ((st != (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING && st != (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED) || alive != MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(&mbox->obj, irq);
        return;
    }
    mbox->holder_thread = MINI_OS_NULL;
    mbox->holder_uid = 0u;
    mbox->payload_len = 0u;
    mini_os_wait_lock_exit(&mbox->obj, irq);

    if (st == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED && mini_os_mbox_verify_locked(mbox) == MINI_OS_OK)
    {
        irq = mini_os_wait_lock_enter(&mbox->obj);
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE;
        mini_os_wait_lock_exit(&mbox->obj, irq);
    }
    else
    {
        irq = mini_os_wait_lock_enter(&mbox->obj);
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT;
        mini_os_wait_lock_exit(&mbox->obj, irq);
    }
}

/* Wake oldest waiter on wait_list. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_mbox_wake_one(mini_os_list_t* wait_list)
{
    mini_os_thread_t* thread;

    if (mini_os_list_is_empty(wait_list))
        return MINI_OS_FALSE;
    thread = mini_os_container_of(wait_list->next, mini_os_thread_t, wait_node);
    mini_os_sync_wake_thread(thread, MINI_OS_SYNC_WAKE_OK);
    return MINI_OS_TRUE;
}

/* Wake directed target receiver if parked, or wake all if broadcast/corrupt. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_mbox_wake_receivers(mini_os_mbox_t* mbox, mini_os_thread_t* target, mini_os_uint32_t target_uid)
{
    mini_os_list_t* node;

    if (target == MINI_OS_NULL)
        return mini_os_mbox_wake_one(&mbox->recv_wait_list);

    for (node = mbox->recv_wait_list.next; node != &mbox->recv_wait_list; node = node->next)
    {
        mini_os_thread_t* waiter = mini_os_container_of(node, mini_os_thread_t, wait_node);

        if (waiter == target && waiter->thread_uid == target_uid)
        {
            mini_os_sync_wake_thread(waiter, MINI_OS_SYNC_WAKE_OK);
            return MINI_OS_TRUE;
        }
    }
    return MINI_OS_FALSE;
}

static mini_os_size_t mini_os_mbox_region_size(const mini_os_mbox_t* mbox)
{
#if MINI_OS_MPU
    return mini_os_mpu_align_size(mbox->buf_size);
#else
    return mbox->buf_size;
#endif
}

static mini_os_err_t mini_os_mbox_init(mini_os_mbox_t* mbox, const char* name, mini_os_size_t buf_size, mini_os_verify_mode_t verify_mode, void* buf_base, mini_os_bool_t heap_owned)
{
#if MINI_OS_MPU
    if (mini_os_port_mpu_validate(buf_base, mini_os_mpu_align_size(buf_size)) != MINI_OS_OK)
        return MINI_OS_ERR_INVAL;
#endif

    mini_os_set_name(mbox->name, name, MINI_OS_MBOX_NAME_LEN);
    (void)mini_os_mutex_create_static(&mbox->lock, MINI_OS_NULL);
    (void)mini_os_mutex_enable_kill(&mbox->lock);
    mini_os_list_init(&mbox->send_wait_list);
    mini_os_list_init(&mbox->recv_wait_list);
    mbox->buf_base = buf_base;
    mbox->buf_size = buf_size;
    mbox->payload_len = 0u;
    mbox->holder_thread = MINI_OS_NULL;
    mbox->holder_uid = 0u;
    mbox->target_thread = MINI_OS_NULL;
    mbox->target_uid = 0u;
    MINI_OS_MEMSET(mbox->digest, 0, sizeof(mbox->digest));
    mini_os_obj_init(&mbox->obj, heap_owned);
    mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE;
    mbox->verify_mode = (mini_os_uint8_t)verify_mode;
    mbox->digest_valid = MINI_OS_FALSE;
    (void)mini_os_mbox_sign_locked(mbox);
    return MINI_OS_OK;
}

mini_os_mbox_t* mini_os_mbox_create(const char* name, mini_os_size_t buf_size, mini_os_verify_mode_t verify_mode)
{
    mini_os_mbox_t* mbox;
    void*           data_buf;

    if (buf_size == 0u || (verify_mode != MINI_OS_VERIFY_NONE && verify_mode != MINI_OS_VERIFY_ENABLE))
        return MINI_OS_NULL;

    mbox = (mini_os_mbox_t*)mini_os_malloc(sizeof(mini_os_mbox_t));
    if (mbox == MINI_OS_NULL)
        return MINI_OS_NULL;

#if MINI_OS_MPU
    {
        mini_os_size_t mpu_sz = mini_os_mpu_align_size(buf_size);

        data_buf = mini_os_malloc_aligned(mpu_sz, mpu_sz);
        if (data_buf != MINI_OS_NULL)
            MINI_OS_MEMSET(data_buf, 0, mpu_sz);
    }
#else
    data_buf = mini_os_calloc(1u, buf_size);
#endif
    if (data_buf == MINI_OS_NULL)
    {
        (void)mini_os_free(mbox);
        return MINI_OS_NULL;
    }

    if (mini_os_mbox_init(mbox, name, buf_size, verify_mode, data_buf, MINI_OS_TRUE) != MINI_OS_OK)
    {
        (void)mini_os_free(data_buf);
        (void)mini_os_free(mbox);
        return MINI_OS_NULL;
    }
    return mbox;
}

mini_os_mbox_t* mini_os_mbox_create_static(const char* name, mini_os_size_t buf_size, mini_os_verify_mode_t verify_mode, mini_os_mbox_t* mbox_buffer, void* data_buffer, mini_os_size_t buffer_size)
{
    if (buf_size == 0u || mbox_buffer == MINI_OS_NULL || data_buffer == MINI_OS_NULL || buffer_size < buf_size)
        return MINI_OS_NULL;
    if (verify_mode != MINI_OS_VERIFY_NONE && verify_mode != MINI_OS_VERIFY_ENABLE)
        return MINI_OS_NULL;

    if (mini_os_mbox_init(mbox_buffer, name, buf_size, verify_mode, data_buffer, MINI_OS_FALSE) != MINI_OS_OK)
        return MINI_OS_NULL;
    return mbox_buffer;
}

static mini_os_bool_t mini_os_mbox_kill_list(mini_os_mbox_t* mbox, mini_os_bool_t is_static, mini_os_bool_t wake_code, mini_os_list_t* wait_list)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;

    for (node = wait_list->next; node != wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
        if (is_static != MINI_OS_FALSE)
            mini_os_sync_wait_ref_detach(thread, &mbox->obj);
        mini_os_sync_wake_thread(thread, wake_code);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

static mini_os_err_t mini_os_mbox_delete_common(mini_os_mbox_t* mbox, mini_os_bool_t is_static)
{
    mini_os_bool_t killed = MINI_OS_FALSE;
    mini_os_bool_t active_holder;
    mini_os_err_t  perm_err;
    mini_os_irq_t  irq;

    if (mbox == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_obj_is_static(&mbox->obj) != is_static)
        return MINI_OS_ERR_NOTSUPP;
    perm_err = mini_os_permission_check_admin(&mbox->obj);
    if (perm_err != MINI_OS_OK)
        return perm_err;

    irq = mini_os_wait_lock_enter(&mbox->obj);
    if ((mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING || mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED) &&
        (mbox->holder_thread == MINI_OS_NULL || mbox->holder_thread->state == MINI_OS_THREAD_STATE_TERMINATED || mbox->holder_thread->state == MINI_OS_THREAD_STATE_INVALID || mbox->holder_thread->thread_uid != mbox->holder_uid))
    {
        mbox->holder_thread = MINI_OS_NULL;
        mbox->holder_uid = 0u;
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE;
    }
    active_holder = (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING || mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED) ? MINI_OS_TRUE : MINI_OS_FALSE;
    if ((mini_os_obj_user_count(&mbox->obj) > 1u || active_holder != MINI_OS_FALSE) && mini_os_obj_is_kill_enabled(&mbox->obj) == MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(&mbox->obj, irq);
        return MINI_OS_ERR_REJECT;
    }
    mbox->holder_thread = MINI_OS_NULL;
    mbox->holder_uid = 0u;
    if (mini_os_obj_is_kill_enabled(&mbox->obj) != MINI_OS_FALSE)
    {
        if (mini_os_obj_user_count(&mbox->obj) > 1u)
        {
            mini_os_bool_t wake_code = (mini_os_obj_kill_error(&mbox->obj) == MINI_OS_ERR_DEAD) ? MINI_OS_SYNC_WAKE_DEAD : MINI_OS_SYNC_WAKE_TIMEOUT;

            if (mini_os_mbox_kill_list(mbox, is_static, wake_code, &mbox->send_wait_list) != MINI_OS_FALSE)
                killed = MINI_OS_TRUE;
            if (mini_os_mbox_kill_list(mbox, is_static, wake_code, &mbox->recv_wait_list) != MINI_OS_FALSE)
                killed = MINI_OS_TRUE;
        }
        mini_os_wait_lock_exit(&mbox->obj, irq);
        (void)mini_os_mutex_delete_static(&mbox->lock);
        irq = mini_os_wait_lock_enter(&mbox->obj);
    }
    if (mini_os_obj_user_count(&mbox->obj) == 1u && is_static == MINI_OS_FALSE && mbox->buf_base != MINI_OS_NULL)
    {
        void* buf_base = mbox->buf_base;

        mbox->buf_base = MINI_OS_NULL;
        (void)mini_os_free(buf_base);
    }
    (void)mini_os_obj_request_destroy(&mbox->obj, mbox, sizeof(mini_os_mbox_t));
    mini_os_wait_lock_exit(&mbox->obj, irq);

    if (killed != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_mbox_delete(mini_os_mbox_t* mbox) { return mini_os_mbox_delete_common(mbox, MINI_OS_FALSE); }

mini_os_err_t mini_os_mbox_delete_static(mini_os_mbox_t* mbox) { return mini_os_mbox_delete_common(mbox, MINI_OS_TRUE); }

mini_os_err_t mini_os_mbox_enable_kill(mini_os_mbox_t* mbox)
{
    mini_os_err_t perm_err;

    if (mbox == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    perm_err = mini_os_permission_check_admin(&mbox->obj);
    if (perm_err != MINI_OS_OK)
        return perm_err;
    mini_os_obj_enable_kill(&mbox->obj);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_mbox_acquire_send(mini_os_mbox_t* mbox, void** out_buf, mini_os_tick_t timeout_tick)
{
    mini_os_thread_t* current;
    mini_os_uint32_t  deadline = 0u;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_err_t     err;

    if (mbox == MINI_OS_NULL || out_buf == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_MBOX_ACQUIRE_SEND, (mini_os_uint32_t)(mini_os_size_t)mbox, (mini_os_uint32_t)(mini_os_size_t)out_buf, (mini_os_uint32_t)timeout_tick, 0u);
#endif
    *out_buf = MINI_OS_NULL;
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    err = mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_WRITE);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&mbox->obj);
    if (err != MINI_OS_OK)
        return err;

    mini_os_permission_bind_region_internal(&mbox->obj, mbox->buf_base, mbox->buf_size);

    if (timeout_tick > 0 && timeout_tick != MINI_OS_WAIT_FOREVER)
    {
        mini_os_tick_t now = 0;

        (void)mini_os_get_tick(&now);
        deadline = (mini_os_uint32_t)now + (mini_os_uint32_t)timeout_tick;
    }

    for (;;)
    {
        mini_os_tick_t lock_wait = timeout_tick;
        mini_os_irq_t  irq;

        err = mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_WRITE);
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

        err = mini_os_mbox_lock_enter(mbox, lock_wait, &ref_held);
        if (err != MINI_OS_OK)
        {
            if (mini_os_obj_is_destroyed(&mbox->obj) != MINI_OS_FALSE)
                err = MINI_OS_ERR_DEAD;
            break;
        }

        mini_os_mbox_reclaim_dead_holder_locked(mbox);

        if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT)
        {
            mini_os_mbox_lock_leave(mbox);
            err = MINI_OS_ERR_CORRUPT;
            break;
        }

        if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE)
        {
            err = mini_os_mbox_verify_locked(mbox);
            if (err != MINI_OS_OK)
            {
                mini_os_mbox_lock_leave(mbox);
                irq = mini_os_wait_lock_enter(&mbox->obj);
                if (mini_os_sync_wake_all(&mbox->send_wait_list, MINI_OS_SYNC_WAKE_OK) != MINI_OS_FALSE || mini_os_sync_wake_all(&mbox->recv_wait_list, MINI_OS_SYNC_WAKE_OK) != MINI_OS_FALSE)
                {
                    mini_os_wait_lock_exit(&mbox->obj, irq);
                    (void)mini_os_schedule_preempt();
                }
                else
                {
                    mini_os_wait_lock_exit(&mbox->obj, irq);
                }
                break;
            }

            irq = mini_os_wait_lock_enter(&mbox->obj);
            mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING;
            mbox->holder_thread = current;
            mbox->holder_uid = current->thread_uid;
            mbox->payload_len = 0u;
            mini_os_wait_lock_exit(&mbox->obj, irq);

            mini_os_port_mpu_window_open(mbox->buf_base, mini_os_mbox_region_size(mbox), MINI_OS_PERM_RW);
            *out_buf = mbox->buf_base;
            mini_os_mbox_lock_leave(mbox);
            err = MINI_OS_OK;
            break;
        }

        mini_os_mbox_lock_leave(mbox);

        if (timeout_tick == 0)
        {
            err = MINI_OS_ERR_AGAIN;
            break;
        }

        irq = mini_os_wait_lock_enter(&mbox->obj);
        if (mini_os_obj_is_destroyed(&mbox->obj) != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&mbox->obj, irq);
            err = MINI_OS_ERR_DEAD;
            break;
        }
        if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE || mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT)
        {
            mini_os_wait_lock_exit(&mbox->obj, irq);
            continue;
        }
        {
            void*          aux = (mini_os_obj_is_heap_owned(&mbox->obj) != MINI_OS_FALSE) ? mbox->buf_base : MINI_OS_NULL;
            mini_os_tick_t wait_ticks = timeout_tick;

            if (timeout_tick != MINI_OS_WAIT_FOREVER)
            {
                mini_os_uint32_t remain = mini_os_tick_until(deadline);

                if (remain == 0u)
                {
                    mini_os_wait_lock_exit(&mbox->obj, irq);
                    err = MINI_OS_ERR_TIMEOUT;
                    break;
                }
                wait_ticks = (mini_os_tick_t)remain;
            }
            err = mini_os_sync_wait_park_ex(&mbox->send_wait_list, 0u, wait_ticks, irq, &mbox->obj, mbox, aux, sizeof(mini_os_mbox_t), &ref_held);
            if (ref_held != MINI_OS_FALSE && mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_WRITE) != MINI_OS_OK)
            {
                err = MINI_OS_ERR_PERM;
                break;
            }
            if (err != MINI_OS_OK)
                break;
        }
    }

    if (ref_held != MINI_OS_FALSE)
        mini_os_mbox_obj_release(mbox);
    return err;
}

mini_os_err_t mini_os_mbox_post(mini_os_mbox_t* mbox, mini_os_size_t payload_len, mini_os_thread_t* target_thread)
{
    mini_os_thread_t* current;
    mini_os_uint32_t  target_uid = 0u;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_bool_t    woken = MINI_OS_FALSE;
    mini_os_bool_t    revoked = MINI_OS_FALSE;
    mini_os_err_t     err;
    mini_os_irq_t     irq;

    if (mbox == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_MBOX_POST, (mini_os_uint32_t)(mini_os_size_t)mbox, (mini_os_uint32_t)payload_len, (mini_os_uint32_t)(mini_os_size_t)target_thread, 0u);
#endif
    if (payload_len > mbox->buf_size)
        return MINI_OS_ERR_INVAL;
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    if (target_thread != MINI_OS_NULL)
    {
        if (target_thread->state == MINI_OS_THREAD_STATE_INVALID || target_thread->state == MINI_OS_THREAD_STATE_TERMINATED)
            return MINI_OS_ERR_INVAL;
        if (mini_os_permission_check(&mbox->obj, target_thread, MINI_OS_PERM_READ) != MINI_OS_OK)
            return MINI_OS_ERR_PERM;
        target_uid = target_thread->thread_uid;
    }

    err = mini_os_obj_acquire(&mbox->obj);
    if (err != MINI_OS_OK)
        return err;

    err = mini_os_mbox_lock_enter(mbox, MINI_OS_WAIT_FOREVER, &ref_held);
    if (err != MINI_OS_OK)
    {
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        return (mini_os_obj_is_destroyed(&mbox->obj) != MINI_OS_FALSE) ? MINI_OS_ERR_DEAD : err;
    }

    if (mbox->state != (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING || mbox->holder_thread != current || mbox->holder_uid != current->thread_uid)
    {
        mini_os_mbox_lock_leave(mbox);
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        return MINI_OS_ERR_PERM;
    }

    if (mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_WRITE) != MINI_OS_OK)
        revoked = MINI_OS_TRUE;

    mini_os_port_mpu_window_close(mbox->buf_base, mini_os_mbox_region_size(mbox));

    if (revoked != MINI_OS_FALSE)
    {
        /* Caller was revoked while filling: scrub draft, re-sign FREE buffer, and wake next sender. */
        MINI_OS_MEMSET(mbox->buf_base, 0, mbox->buf_size);
        (void)mini_os_mbox_sign_locked(mbox);
        irq = mini_os_wait_lock_enter(&mbox->obj);
        mbox->holder_thread = MINI_OS_NULL;
        mbox->holder_uid = 0u;
        mbox->payload_len = 0u;
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE;
        woken = mini_os_mbox_wake_one(&mbox->send_wait_list);
        mini_os_wait_lock_exit(&mbox->obj, irq);
        mini_os_mbox_lock_leave(mbox);
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        if (woken != MINI_OS_FALSE)
            (void)mini_os_schedule_preempt();
        return MINI_OS_ERR_PERM;
    }

    err = mini_os_mbox_sign_locked(mbox);
    irq = mini_os_wait_lock_enter(&mbox->obj);
    mbox->holder_thread = MINI_OS_NULL;
    mbox->holder_uid = 0u;
    if (err == MINI_OS_OK)
    {
        mbox->payload_len = payload_len;
        mbox->target_thread = target_thread;
        mbox->target_uid = target_uid;
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_PENDING;
        woken = mini_os_mbox_wake_receivers(mbox, target_thread, target_uid);
    }
    else
    {
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT;
    }
    mini_os_wait_lock_exit(&mbox->obj, irq);

    mini_os_mbox_lock_leave(mbox);
    if (ref_held != MINI_OS_FALSE)
        mini_os_mbox_obj_release(mbox);
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return err;
}

mini_os_err_t mini_os_mbox_claim(mini_os_mbox_t* mbox, const void** out_buf, mini_os_size_t* out_len, mini_os_tick_t timeout_tick)
{
    mini_os_thread_t* current;
    mini_os_uint32_t  deadline = 0u;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_err_t     err;

    if (mbox == MINI_OS_NULL || out_buf == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_MBOX_CLAIM, (mini_os_uint32_t)(mini_os_size_t)mbox, (mini_os_uint32_t)(mini_os_size_t)out_buf, (mini_os_uint32_t)(mini_os_size_t)out_len, (mini_os_uint32_t)timeout_tick);
#endif
    *out_buf = MINI_OS_NULL;
    if (out_len != MINI_OS_NULL)
        *out_len = 0u;
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    err = mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&mbox->obj);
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
        mini_os_tick_t lock_wait = timeout_tick;
        mini_os_bool_t match_target;
        mini_os_irq_t  irq;

        err = mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_READ);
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

        err = mini_os_mbox_lock_enter(mbox, lock_wait, &ref_held);
        if (err != MINI_OS_OK)
        {
            if (mini_os_obj_is_destroyed(&mbox->obj) != MINI_OS_FALSE)
                err = MINI_OS_ERR_DEAD;
            break;
        }

        mini_os_mbox_reclaim_dead_holder_locked(mbox);

        if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT)
        {
            mini_os_mbox_lock_leave(mbox);
            err = MINI_OS_ERR_CORRUPT;
            break;
        }

        match_target = (mbox->target_thread == MINI_OS_NULL || (mbox->target_thread == current && mbox->target_uid == current->thread_uid)) ? MINI_OS_TRUE : MINI_OS_FALSE;
        if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_PENDING && match_target != MINI_OS_FALSE)
        {
            err = mini_os_mbox_verify_locked(mbox);
            if (err != MINI_OS_OK)
            {
                mini_os_mbox_lock_leave(mbox);
                irq = mini_os_wait_lock_enter(&mbox->obj);
                if (mini_os_sync_wake_all(&mbox->send_wait_list, MINI_OS_SYNC_WAKE_OK) != MINI_OS_FALSE || mini_os_sync_wake_all(&mbox->recv_wait_list, MINI_OS_SYNC_WAKE_OK) != MINI_OS_FALSE)
                {
                    mini_os_wait_lock_exit(&mbox->obj, irq);
                    (void)mini_os_schedule_preempt();
                }
                else
                {
                    mini_os_wait_lock_exit(&mbox->obj, irq);
                }
                break;
            }

            irq = mini_os_wait_lock_enter(&mbox->obj);
            mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED;
            mbox->holder_thread = current;
            mbox->holder_uid = current->thread_uid;
            mbox->target_thread = MINI_OS_NULL;
            mbox->target_uid = 0u;
            mini_os_wait_lock_exit(&mbox->obj, irq);

            mini_os_port_mpu_window_open(mbox->buf_base, mini_os_mbox_region_size(mbox), MINI_OS_PERM_READ);
            *out_buf = mbox->buf_base;
            if (out_len != MINI_OS_NULL)
                *out_len = mbox->payload_len;
            mini_os_mbox_lock_leave(mbox);
            err = MINI_OS_OK;
            break;
        }

        mini_os_mbox_lock_leave(mbox);

        if (timeout_tick == 0)
        {
            err = MINI_OS_ERR_AGAIN;
            break;
        }

        irq = mini_os_wait_lock_enter(&mbox->obj);
        if (mini_os_obj_is_destroyed(&mbox->obj) != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&mbox->obj, irq);
            err = MINI_OS_ERR_DEAD;
            break;
        }
        match_target = (mbox->target_thread == MINI_OS_NULL || (mbox->target_thread == current && mbox->target_uid == current->thread_uid)) ? MINI_OS_TRUE : MINI_OS_FALSE;
        if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT || (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_PENDING && match_target != MINI_OS_FALSE))
        {
            mini_os_wait_lock_exit(&mbox->obj, irq);
            continue;
        }
        {
            void*          aux = (mini_os_obj_is_heap_owned(&mbox->obj) != MINI_OS_FALSE) ? mbox->buf_base : MINI_OS_NULL;
            mini_os_tick_t wait_ticks = timeout_tick;

            if (timeout_tick != MINI_OS_WAIT_FOREVER)
            {
                mini_os_uint32_t remain = mini_os_tick_until(deadline);

                if (remain == 0u)
                {
                    mini_os_wait_lock_exit(&mbox->obj, irq);
                    err = MINI_OS_ERR_TIMEOUT;
                    break;
                }
                wait_ticks = (mini_os_tick_t)remain;
            }
            err = mini_os_sync_wait_park_ex(&mbox->recv_wait_list, 0u, wait_ticks, irq, &mbox->obj, mbox, aux, sizeof(mini_os_mbox_t), &ref_held);
            if (ref_held != MINI_OS_FALSE && mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_READ) != MINI_OS_OK)
            {
                err = MINI_OS_ERR_PERM;
                break;
            }
            if (err != MINI_OS_OK)
                break;
        }
    }

    if (ref_held != MINI_OS_FALSE)
        mini_os_mbox_obj_release(mbox);
    return err;
}

mini_os_err_t mini_os_mbox_release(mini_os_mbox_t* mbox)
{
    mini_os_thread_t* current;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_bool_t    woken = MINI_OS_FALSE;
    mini_os_uint8_t   prior_state;
    mini_os_err_t     err = MINI_OS_OK;
    mini_os_irq_t     irq;

    if (mbox == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_MBOX_RELEASE, (mini_os_uint32_t)(mini_os_size_t)mbox, 0u, 0u, 0u);
#endif
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    err = mini_os_obj_acquire(&mbox->obj);
    if (err != MINI_OS_OK)
        return err;

    err = mini_os_mbox_lock_enter(mbox, MINI_OS_WAIT_FOREVER, &ref_held);
    if (err != MINI_OS_OK)
    {
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        return (mini_os_obj_is_destroyed(&mbox->obj) != MINI_OS_FALSE) ? MINI_OS_ERR_DEAD : err;
    }

    prior_state = mbox->state;
    if ((prior_state != (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED && prior_state != (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING) || mbox->holder_thread != current || mbox->holder_uid != current->thread_uid)
    {
        mini_os_mbox_lock_leave(mbox);
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        return MINI_OS_ERR_PERM;
    }

    mini_os_port_mpu_window_close(mbox->buf_base, mini_os_mbox_region_size(mbox));

    if (prior_state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED)
    {
        /* Detect if a read-only receiver cast away const and mutated the claimed buffer. */
        err = mini_os_mbox_verify_locked(mbox);
    }
    else
    {
        /* Aborted sender draft: re-sign buffer so FREE baseline digest stays valid. */
        err = mini_os_mbox_sign_locked(mbox);
    }

    irq = mini_os_wait_lock_enter(&mbox->obj);
    mbox->holder_thread = MINI_OS_NULL;
    mbox->holder_uid = 0u;
    mbox->payload_len = 0u;
    if (err == MINI_OS_OK)
    {
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE;
        woken = mini_os_mbox_wake_one(&mbox->send_wait_list);
    }
    else
    {
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_CORRUPT;
        if (mini_os_sync_wake_all(&mbox->send_wait_list, MINI_OS_SYNC_WAKE_OK) != MINI_OS_FALSE)
            woken = MINI_OS_TRUE;
        if (mini_os_sync_wake_all(&mbox->recv_wait_list, MINI_OS_SYNC_WAKE_OK) != MINI_OS_FALSE)
            woken = MINI_OS_TRUE;
    }
    mini_os_wait_lock_exit(&mbox->obj, irq);

    mini_os_mbox_lock_leave(mbox);
    if (ref_held != MINI_OS_FALSE)
        mini_os_mbox_obj_release(mbox);
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return err;
}

mini_os_err_t mini_os_mbox_recover(mini_os_mbox_t* mbox)
{
    mini_os_bool_t ref_held = MINI_OS_TRUE;
    mini_os_bool_t woken = MINI_OS_FALSE;
    mini_os_err_t  err;
    mini_os_irq_t  irq;

    if (mbox == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    err = mini_os_permission_check_admin(&mbox->obj);
    if (err != MINI_OS_OK)
        return err;
    err = mini_os_obj_acquire(&mbox->obj);
    if (err != MINI_OS_OK)
        return err;

    err = mini_os_mbox_lock_enter(mbox, MINI_OS_WAIT_FOREVER, &ref_held);
    if (err != MINI_OS_OK)
    {
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        return err;
    }

    if (mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_FILLING || mbox->state == (mini_os_uint8_t)MINI_OS_MBOX_STATE_CLAIMED)
    {
        mini_os_mbox_lock_leave(mbox);
        if (ref_held != MINI_OS_FALSE)
            mini_os_mbox_obj_release(mbox);
        return MINI_OS_ERR_BUSY;
    }

    MINI_OS_MEMSET(mbox->buf_base, 0, mbox->buf_size);
    err = mini_os_mbox_sign_locked(mbox);
    if (err == MINI_OS_OK)
    {
        irq = mini_os_wait_lock_enter(&mbox->obj);
        mbox->holder_thread = MINI_OS_NULL;
        mbox->holder_uid = 0u;
        mbox->target_thread = MINI_OS_NULL;
        mbox->target_uid = 0u;
        mbox->payload_len = 0u;
        mbox->state = (mini_os_uint8_t)MINI_OS_MBOX_STATE_FREE;
        woken = mini_os_mbox_wake_one(&mbox->send_wait_list);
        mini_os_wait_lock_exit(&mbox->obj, irq);
    }
    mini_os_mbox_lock_leave(mbox);

    if (ref_held != MINI_OS_FALSE)
        mini_os_mbox_obj_release(mbox);
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return err;
}

mini_os_err_t mini_os_mbox_get_state(const mini_os_mbox_t* mbox, mini_os_mbox_state_t* out_state)
{
    mini_os_err_t err;
    mini_os_irq_t irq;

    if (mbox == MINI_OS_NULL || out_state == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK && mini_os_permission_check_current(&mbox->obj, MINI_OS_PERM_WRITE) != MINI_OS_OK && mini_os_permission_check_admin(&mbox->obj) != MINI_OS_OK)
        return err;

    irq = mini_os_wait_lock_enter(&mbox->obj);
    *out_state = (mini_os_mbox_state_t)mbox->state;
    mini_os_wait_lock_exit(&mbox->obj, irq);
    return MINI_OS_OK;
}

#endif /* MINI_OS_PERMISSION */

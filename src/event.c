/**
 * @file event.c
 * @author H-000-H
 * @brief Bitmap event object implementation
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include "critical_internal.h"
#include "minierr.h"
#include <event.h>
#include <list.h>
#include <obj.h>
#if MINI_OS_MPU
#include <mpu.h>
#endif
#if MINI_OS_PERMISSION
#include <permission.h>
#endif
#include <redef.h>
#include <schedule.h>
#include <thread.h>

#if MINI_OS_EVENT

static mini_os_err_t mini_os_event_init(mini_os_event_t* event, mini_os_uint32_t bits, mini_os_event_type_t type, mini_os_bool_t heap_owned)
{
    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    event->event = bits;
    event->registered_bits = 0u;
    mini_os_list_init(&event->wait_list);
    mini_os_obj_init(&event->obj, heap_owned);
    event->type = (mini_os_uint8_t)type;
    event->is_auto_clear = MINI_OS_TRUE;
    return MINI_OS_OK;
}

mini_os_event_t* mini_os_event_create(mini_os_uint32_t bits, mini_os_event_type_t type)
{
    mini_os_event_t* event = (mini_os_event_t*)mini_os_malloc(sizeof(mini_os_event_t));

    if (event == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (mini_os_event_init(event, bits, type, MINI_OS_TRUE) != MINI_OS_OK)
    {
        (void)mini_os_free(event);
        return MINI_OS_NULL;
    }
    return event;
}

mini_os_event_t* mini_os_event_create_static(mini_os_event_t* event, mini_os_uint32_t bits, mini_os_event_type_t type)
{
    if (mini_os_event_init(event, bits, type, MINI_OS_FALSE) != MINI_OS_OK)
        return MINI_OS_NULL;
    return event;
}

/* Recompute the record bitmap from the masks of the threads still parked. Caller holds IRQ lock. */
static void mini_os_event_rebuild_registered(mini_os_event_t* event)
{
    mini_os_uint32_t bits = 0u;
    mini_os_list_t*  node;

    for (node = event->wait_list.next; node != &event->wait_list; node = node->next)
        bits |= mini_os_container_of(node, mini_os_thread_t, wait_node)->wait_mask;
    event->registered_bits = bits;
}

/* Drain parked waiters on destroy; clear wait_mask and settle static refs upfront. Caller holds IRQ lock. */
static mini_os_bool_t mini_os_event_kill_waiters(mini_os_event_t* event, mini_os_bool_t is_static)
{
    mini_os_list_t* node;
    mini_os_list_t* next;
    mini_os_bool_t  woken = MINI_OS_FALSE;
    mini_os_bool_t  wake_code = (mini_os_obj_kill_error(&event->obj) == MINI_OS_ERR_DEAD) ? MINI_OS_SYNC_WAKE_DEAD : MINI_OS_SYNC_WAKE_TIMEOUT;

    for (node = event->wait_list.next; node != &event->wait_list; node = next)
    {
        mini_os_thread_t* thread = mini_os_container_of(node, mini_os_thread_t, wait_node);

        next = node->next;
        thread->wait_mask = 0u;
        if (is_static != MINI_OS_FALSE)
            mini_os_sync_wait_ref_detach(thread, &event->obj);
        mini_os_sync_wake_thread(thread, wake_code);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

/* Shared heap/static teardown. Refuses in-flight users or parked waiters unless kill is armed. */
static mini_os_err_t mini_os_event_delete_common(mini_os_event_t* event, mini_os_bool_t is_static)
{
    mini_os_irq_t  irq;
    mini_os_bool_t killed = MINI_OS_FALSE;

    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_obj_is_static(&event->obj) != is_static)
        return MINI_OS_ERR_NOTSUPP;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_admin(&event->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif

    irq = mini_os_wait_lock_enter(&event->obj);
    if (mini_os_obj_user_count(&event->obj) > 1u)
    {
        if (mini_os_obj_is_kill_enabled(&event->obj) == MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&event->obj, irq);
            return MINI_OS_ERR_REJECT;
        }
        killed = mini_os_event_kill_waiters(event, is_static);
    }
    event->registered_bits = 0u;
    (void)mini_os_obj_request_destroy(&event->obj, event, sizeof(mini_os_event_t));
    mini_os_wait_lock_exit(&event->obj, irq);

    if (killed != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_event_delete(mini_os_event_t* event) { return mini_os_event_delete_common(event, MINI_OS_FALSE); }

mini_os_err_t mini_os_event_delete_static(mini_os_event_t* event) { return mini_os_event_delete_common(event, MINI_OS_TRUE); }

mini_os_err_t mini_os_event_enable_kill(mini_os_event_t* event)
{
    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    {
        mini_os_err_t perm_err = mini_os_permission_check_admin(&event->obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#endif
    mini_os_obj_enable_kill(&event->obj);
    return MINI_OS_OK;
}

/* Test whether current bits satisfy mask under WHOLE or OR mode. */
static mini_os_bool_t mini_os_event_satisfied(const mini_os_event_t* event, mini_os_uint32_t mask)
{
    if (event->type == (mini_os_uint8_t)MINI_OS_EVENT_WHOLE_TYPE)
        return ((event->event & mask) == mask) ? MINI_OS_TRUE : MINI_OS_FALSE;
    return ((event->event & mask) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

/* Wake every waiter whose mask is satisfied. Bits are not cleared here; each woken waiter
 * re-checks and consumes in wait(), re-parking if a peer consumed them first. The record
 * bitmap lets an unmatched producer skip the scan in O(1). Caller holds IRQ lock. */
static mini_os_bool_t mini_os_event_wake_satisfied(mini_os_event_t* event)
{
    mini_os_list_t*   node;
    mini_os_list_t*   next;
    mini_os_thread_t* thread;
    mini_os_bool_t    woken = MINI_OS_FALSE;

    if ((event->event & event->registered_bits) == 0u)
        return MINI_OS_FALSE;

    for (node = event->wait_list.next; node != &event->wait_list; node = next)
    {
        next = node->next;
        thread = mini_os_container_of(node, mini_os_thread_t, wait_node);
        if (mini_os_event_satisfied(event, thread->wait_mask) == MINI_OS_FALSE)
            continue;
        mini_os_sync_wake_thread(thread, MINI_OS_TRUE);
        woken = MINI_OS_TRUE;
    }
    return woken;
}

/* Apply bits and wake satisfied waiters atomically under IRQ lock. */
static mini_os_bool_t mini_os_event_apply(mini_os_event_t* event, mini_os_uint32_t bits)
{
    mini_os_irq_t  irq;
    mini_os_bool_t woken;

    irq = mini_os_wait_lock_enter(&event->obj);
    if (event->type == (mini_os_uint8_t)MINI_OS_EVENT_WHOLE_TYPE)
        event->event = bits;
    else
        event->event |= bits;
    woken = mini_os_event_wake_satisfied(event);
    mini_os_wait_lock_exit(&event->obj, irq);
    return woken;
}

mini_os_err_t mini_os_event_set(mini_os_event_t* event, mini_os_uint32_t bits)
{
    mini_os_err_t  err;
    mini_os_bool_t woken;

    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_EVENT_SET, (mini_os_uint32_t)(mini_os_size_t)event, bits, 0u, 0u);
#endif
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&event->obj, MINI_OS_PERM_WRITE);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&event->obj);
    if (err != MINI_OS_OK)
        return err;

    woken = mini_os_event_apply(event, bits);
    mini_os_obj_release(&event->obj, event, sizeof(mini_os_event_t));
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_event_set_isr(mini_os_event_t* event, mini_os_uint32_t bits)
{
    mini_os_err_t err;

    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_isr(&event->obj);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&event->obj);
    if (err != MINI_OS_OK)
        return err;

    (void)mini_os_event_apply(event, bits);
    mini_os_obj_release(&event->obj, event, sizeof(mini_os_event_t));
    return MINI_OS_OK;
}

mini_os_err_t mini_os_event_set_all(mini_os_event_t* event) { return mini_os_event_set(event, 0xFFFFFFFFu); }

mini_os_err_t mini_os_event_get(mini_os_event_t* event, mini_os_uint32_t* bits)
{
    mini_os_err_t err;
    mini_os_irq_t irq;

    if (event == MINI_OS_NULL || bits == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&event->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&event->obj);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_wait_lock_enter(&event->obj);
    *bits = event->event;
    mini_os_wait_lock_exit(&event->obj, irq);
    mini_os_obj_release(&event->obj, event, sizeof(mini_os_event_t));
    return MINI_OS_OK;
}

mini_os_err_t mini_os_event_clear(mini_os_event_t* event, mini_os_uint32_t bits)
{
    mini_os_err_t err;
    mini_os_irq_t irq;

    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&event->obj, MINI_OS_PERM_WRITE);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&event->obj);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_wait_lock_enter(&event->obj);
    event->event &= ~bits;
    mini_os_wait_lock_exit(&event->obj, irq);
    mini_os_obj_release(&event->obj, event, sizeof(mini_os_event_t));
    return MINI_OS_OK;
}

mini_os_err_t mini_os_event_set_auto_clear(mini_os_event_t* event, mini_os_bool_t is_auto_clear)
{
    mini_os_err_t err;
    mini_os_irq_t irq;

    if (event == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&event->obj, MINI_OS_PERM_WRITE);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&event->obj);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_wait_lock_enter(&event->obj);
    event->is_auto_clear = is_auto_clear;
    mini_os_wait_lock_exit(&event->obj, irq);
    mini_os_obj_release(&event->obj, event, sizeof(mini_os_event_t));
    return MINI_OS_OK;
}

mini_os_err_t mini_os_event_wait(mini_os_event_t* event, mini_os_uint32_t mask, mini_os_tick_t timeout_tick, mini_os_uint32_t* out_bits)
{
    mini_os_uint32_t  deadline = 0;
    mini_os_thread_t* self;
    mini_os_bool_t    parked = MINI_OS_FALSE;
    mini_os_bool_t    ref_held = MINI_OS_TRUE;
    mini_os_err_t     err;

    if (event == MINI_OS_NULL || out_bits == MINI_OS_NULL || mask == 0u)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_MPU
    if (mini_os_mpu_is_unprivileged_thread() != MINI_OS_FALSE)
        return mini_os_syscall(MINI_OS_SYS_EVENT_WAIT, (mini_os_uint32_t)(mini_os_size_t)event, mask, (mini_os_uint32_t)timeout_tick, (mini_os_uint32_t)(mini_os_size_t)out_bits);
#endif
#if MINI_OS_PERMISSION
    err = mini_os_permission_check_current(&event->obj, MINI_OS_PERM_READ);
    if (err != MINI_OS_OK)
        return err;
#endif
    err = mini_os_obj_acquire(&event->obj);
    if (err != MINI_OS_OK)
        return err;
    self = mini_os_thread_get_current();
    if (timeout_tick > 0 && timeout_tick != (mini_os_tick_t)-1)
    {
        mini_os_tick_t now = 0;

        (void)mini_os_get_tick(&now);
        deadline = (mini_os_uint32_t)now + (mini_os_uint32_t)timeout_tick;
    }

    for (;;)
    {
        mini_os_irq_t irq = mini_os_wait_lock_enter(&event->obj);

        if (mini_os_event_satisfied(event, mask) != MINI_OS_FALSE)
        {
            /* Consume every matching bit as one snapshot; bits outside mask stay latched.
             * Bit 0 remains the highest priority for the caller's CTZ scan of out_bits. */
            mini_os_uint32_t ready = event->event & mask;

            *out_bits = ready;
            if (event->is_auto_clear != MINI_OS_FALSE)
                event->event &= ~ready;
            mini_os_wait_lock_exit(&event->obj, irq);
            err = MINI_OS_OK;
            break;
        }
        if (mini_os_obj_is_destroyed(&event->obj) != MINI_OS_FALSE)
        {
            mini_os_wait_lock_exit(&event->obj, irq);
            err = MINI_OS_ERR_DEAD;
            break;
        }
        if (timeout_tick == 0)
        {
            mini_os_wait_lock_exit(&event->obj, irq);
            err = MINI_OS_ERR_AGAIN;
            break;
        }
        if (self == MINI_OS_NULL)
        {
            mini_os_wait_lock_exit(&event->obj, irq);
            err = MINI_OS_ERR_INVAL;
            break;
        }
        /* Fold this taker's mask into the record bitmap right before parking, inside the same
         * critical section, so producers can never observe a parked taker without its mask.
         * Park atomically under IRQ lock; recompute remaining ticks on retry to keep the
         * overall deadline exact when another waiter consumed the bits first. */
        event->registered_bits |= mask;
        parked = MINI_OS_TRUE;
        {
            mini_os_tick_t wait_ticks = timeout_tick;

            if (timeout_tick != (mini_os_tick_t)-1)
            {
                mini_os_uint32_t remain = mini_os_tick_until(deadline);

                if (remain == 0u)
                {
                    mini_os_wait_lock_exit(&event->obj, irq);
                    err = MINI_OS_ERR_TIMEOUT;
                    break;
                }
                wait_ticks = (mini_os_tick_t)remain;
            }
            err = mini_os_sync_wait_park_ex(&event->wait_list, mask, wait_ticks, irq, &event->obj, event, MINI_OS_NULL, sizeof(mini_os_event_t), &ref_held);
#if MINI_OS_PERMISSION
            if (ref_held != MINI_OS_FALSE && mini_os_permission_check_current(&event->obj, MINI_OS_PERM_READ) != MINI_OS_OK)
            {
                err = MINI_OS_ERR_PERM;
                break;
            }
#endif
            if (err != MINI_OS_OK)
                break;
        }
    }

    if (ref_held == MINI_OS_FALSE)
    {
        if (self != MINI_OS_NULL)
            self->wait_mask = 0u;
        return err;
    }
    if (parked != MINI_OS_FALSE)
    {
        mini_os_irq_t irq = mini_os_wait_lock_enter(&event->obj);

        self->wait_mask = 0u;
        if (err != MINI_OS_ERR_DEAD && mini_os_obj_is_destroyed(&event->obj) == MINI_OS_FALSE)
            mini_os_event_rebuild_registered(event);
        mini_os_wait_lock_exit(&event->obj, irq);
    }
    mini_os_obj_release(&event->obj, event, sizeof(mini_os_event_t));
    return err;
}

#endif /* MINI_OS_EVENT */

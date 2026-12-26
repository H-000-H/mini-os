/**
 * @file permission.c
 * @author H-000-H
 * @brief Object whitelist permission layer and global payload verification hook implementation.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include "critical_internal.h"
#include "minierr.h"
#include <memory.h>
#include <mini_config.h>
#include <mutex.h>
#include <obj.h>
#include <permission.h>
#include <port.h>
#include <redef.h>
#include <schedule.h>
#include <thread.h>

#if MINI_OS_PERMISSION

MINI_OS_ASSERT(MINI_OS_PERMISSION_DIGEST_SIZE >= 4u, "MINI_OS_PERMISSION_DIGEST_SIZE must be >= 4 bytes");

static mini_os_permission_verify_hook_t s_verify_hook = MINI_OS_NULL;
static void*                            s_verify_context = MINI_OS_NULL;

/* True if thread TCB is live and matches the recorded generation UID. */
static mini_os_bool_t mini_os_permission_entry_alive(const mini_os_permission_entry_t* entry)
{
    const mini_os_thread_t* thread = entry->thread;

    if (thread == MINI_OS_NULL)
        return MINI_OS_FALSE;
    if (thread->state == MINI_OS_THREAD_STATE_INVALID || thread->state == MINI_OS_THREAD_STATE_TERMINATED)
        return MINI_OS_FALSE;
    return (thread->thread_uid == entry->thread_uid) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

/* Verify caller is the permission owner (or pre-scheduler boot context when boot-created). Caller holds IRQ lock. */
static mini_os_err_t mini_os_permission_verify_owner_locked(const mini_os_permission_t* perm)
{
    mini_os_thread_t* current = mini_os_thread_get_current();

    if (current == MINI_OS_NULL)
        return (perm->owner_thread == MINI_OS_NULL) ? MINI_OS_OK : MINI_OS_ERR_PERM;
    if (perm->owner_thread == current && perm->owner_uid == current->thread_uid)
        return MINI_OS_OK;
    return MINI_OS_ERR_PERM;
}

/* Safely wake @p target if still blocked on @p obj, honoring Level 1 -> Level 2 -> Level 3 -> Level 4
 * and acquiring @p target->wait_lock rather than @p obj's wait-lock stripe (which differs for mutexes). */
static mini_os_bool_t mini_os_permission_evict_waiter_safe(const mini_os_obj_t* obj, mini_os_thread_t* target)
{
    mini_os_bool_t woken = MINI_OS_FALSE;
    mini_os_irq_t  t_irq;

    if (obj == MINI_OS_NULL || target == MINI_OS_NULL)
        return MINI_OS_FALSE;

    t_irq = mini_os_thread_lock_enter();
    for (;;)
    {
        mini_os_uint8_t     i;
        mini_os_bool_t      has_ref = MINI_OS_FALSE;
        mini_os_smp_lock_t* wlock;
        mini_os_irq_t       m_irq;
        mini_os_irq_t       w_irq;
        mini_os_mutex_t*    waited = MINI_OS_NULL;

        if (target->state != MINI_OS_THREAD_STATE_BLOCKED)
            break;
        for (i = 0u; i < target->wait_ref_depth; i++)
        {
            if (target->wait_refs[i].obj == obj)
            {
                has_ref = MINI_OS_TRUE;
                break;
            }
        }
        if (has_ref == MINI_OS_FALSE)
            break;

        m_irq = mini_os_mutex_lock_enter();
#if MINI_OS_SMP
        wlock = (mini_os_smp_lock_t*)MINI_OS_ATOMIC_LOAD(&target->wait_lock, MINI_OS_ACQUIRE);
        w_irq = (wlock != MINI_OS_NULL) ? mini_os_lock_enter(wlock) : mini_os_irq_save();
        if (target->state != MINI_OS_THREAD_STATE_BLOCKED || target->wait_lock != wlock)
        {
            if (wlock != MINI_OS_NULL)
                mini_os_lock_exit(wlock, w_irq);
            else
                mini_os_irq_restore(w_irq);
            mini_os_mutex_lock_exit(m_irq);
            continue;
        }
#else
        wlock = MINI_OS_NULL;
        w_irq = mini_os_irq_save();
        (void)wlock;
#endif
        has_ref = MINI_OS_FALSE;
        for (i = 0u; i < target->wait_ref_depth; i++)
        {
            if (target->wait_refs[i].obj == obj)
            {
                has_ref = MINI_OS_TRUE;
                break;
            }
        }
        if (has_ref != MINI_OS_FALSE && target->wait_list != MINI_OS_NULL)
        {
            waited = target->wait_mutex;
            if (waited != MINI_OS_NULL && target->wait_list != &waited->semaphore.wait_list)
                waited = MINI_OS_NULL;
            mini_os_sync_wake_thread(target, MINI_OS_SYNC_WAKE_TIMEOUT);
            target->wait_mutex = MINI_OS_NULL;
            woken = MINI_OS_TRUE;
        }
        if (wlock != MINI_OS_NULL)
            mini_os_lock_exit(wlock, w_irq);
        else
            mini_os_irq_restore(w_irq);

        if (waited != MINI_OS_NULL && waited->owner != MINI_OS_NULL)
            (void)mini_os_mutex_priority_recompute(waited->owner);
        mini_os_mutex_lock_exit(m_irq);
        break;
    }
    mini_os_thread_lock_exit(t_irq);
    return woken;
}

/* Reclaim or zero detached permission storage. Caller holds IRQ lock. */
static void mini_os_permission_free_locked(mini_os_permission_t* perm)
{
    mini_os_uint8_t             flags = perm->flags;
    mini_os_permission_entry_t* entries = perm->entries;
    mini_os_uint8_t             max_entries = perm->max_entries;

    if ((flags & (mini_os_uint8_t)MINI_OS_PERM_FLAG_HEAP_ENTRIES) != 0u)
    {
        if (entries != MINI_OS_NULL)
            (void)mini_os_free(entries);
    }
    else if (entries != MINI_OS_NULL && max_entries > 0u)
    {
        MINI_OS_MEMSET(entries, 0, (mini_os_size_t)max_entries * sizeof(mini_os_permission_entry_t));
    }

    if ((flags & (mini_os_uint8_t)MINI_OS_PERM_FLAG_HEAP_DESC) != 0u)
        (void)mini_os_free(perm);
    else
        MINI_OS_MEMSET(perm, 0, sizeof(mini_os_permission_t));
}

/* Compact active region `[0 .. used_entries - 1]` by swap-removing slot `idx`. Caller holds wait_lock. */
static void mini_os_permission_swap_remove_at_locked(mini_os_permission_t* perm, mini_os_uint8_t idx)
{
    mini_os_uint8_t last = (mini_os_uint8_t)(perm->used_entries - 1u);

    if (idx != last)
        perm->entries[idx] = perm->entries[last];
    perm->entries[last].thread = MINI_OS_NULL;
    perm->entries[last].thread_uid = 0u;
    perm->entries[last].cursor = 0u;
    perm->entries[last].perm = 0u;
    perm->used_entries = last;
}

void mini_os_permission_detach_internal(struct mini_os_obj* obj)
{
    mini_os_permission_t* perm;
    mini_os_uint8_t       i;

    if (obj == MINI_OS_NULL || obj->permission == MINI_OS_NULL)
        return;

    perm = obj->permission;
    obj->permission = MINI_OS_NULL;
    if (perm->entries != MINI_OS_NULL)
    {
        for (i = 0u; i < perm->used_entries; i++)
            if (perm->entries[i].thread != MINI_OS_NULL)
                mini_os_port_mpu_revoke(perm->region_base, perm->region_size, perm->entries[i].thread);
    }
    mini_os_permission_free_locked(perm);
}

static void mini_os_permission_init_fields(mini_os_permission_t* perm, mini_os_permission_entry_t* entries, mini_os_uint8_t max_entries, mini_os_uint8_t flags)
{
    mini_os_thread_t* current = mini_os_thread_get_current();

    MINI_OS_MEMSET(entries, 0, (mini_os_size_t)max_entries * sizeof(mini_os_permission_entry_t));
    perm->owner_thread = current;
    perm->owner_uid = (current != MINI_OS_NULL) ? current->thread_uid : 0u;
    perm->entries = entries;
    perm->region_base = MINI_OS_NULL;
    perm->region_size = 0u;
    perm->max_entries = max_entries;
    perm->used_entries = 0u;
    perm->flags = flags;
}

static mini_os_err_t mini_os_permission_attach_locked(mini_os_obj_t* obj, mini_os_permission_t* perm, mini_os_permission_entry_t* entries, mini_os_uint8_t max_entries, mini_os_uint8_t flags)
{
    mini_os_irq_t irq = mini_os_wait_lock_enter(obj);

    if (mini_os_obj_is_destroyed(obj) != MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_REJECT;
    }
    if (obj->permission != MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_BUSY;
    }
    mini_os_permission_init_fields(perm, entries, max_entries, flags);
    obj->permission = perm;
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

static mini_os_err_t mini_os_permission_admin_enter(mini_os_obj_t* obj, mini_os_bool_t require_unsealed, mini_os_permission_t** out_perm, mini_os_irq_t* out_irq)
{
    mini_os_permission_t* perm;
    mini_os_irq_t         irq;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm == MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_INVAL;
    }
    if ((require_unsealed != MINI_OS_FALSE && (perm->flags & (mini_os_uint8_t)MINI_OS_PERM_FLAG_SEALED) != 0u) ||
        mini_os_permission_verify_owner_locked(perm) != MINI_OS_OK)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_PERM;
    }
    *out_perm = perm;
    *out_irq = irq;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_set_verify_hook(mini_os_permission_verify_hook_t hook, void* context)
{
    mini_os_irq_t irq;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;

    irq = mini_os_hook_lock_enter();
    s_verify_hook = hook;
    s_verify_context = (hook != MINI_OS_NULL) ? context : MINI_OS_NULL;
    mini_os_hook_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_enable(mini_os_obj_t* obj, mini_os_uint8_t max_entries)
{
    mini_os_permission_t*       perm;
    mini_os_permission_entry_t* entries;
    mini_os_err_t               err;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL || max_entries == 0u)
        return MINI_OS_ERR_INVAL;

    perm = (mini_os_permission_t*)mini_os_malloc(sizeof(mini_os_permission_t));
    if (perm == MINI_OS_NULL)
        return MINI_OS_ERR_NOMEM;

    entries = (mini_os_permission_entry_t*)mini_os_malloc((mini_os_size_t)max_entries * sizeof(mini_os_permission_entry_t));
    if (entries == MINI_OS_NULL)
    {
        (void)mini_os_free(perm);
        return MINI_OS_ERR_NOMEM;
    }

    err = mini_os_permission_attach_locked(obj, perm, entries, max_entries, (mini_os_uint8_t)(MINI_OS_PERM_FLAG_HEAP_DESC | MINI_OS_PERM_FLAG_HEAP_ENTRIES));
    if (err != MINI_OS_OK)
    {
        (void)mini_os_free(entries);
        (void)mini_os_free(perm);
    }
    return err;
}

mini_os_err_t mini_os_permission_enable_static(mini_os_obj_t* obj, mini_os_permission_t* perm_buffer, mini_os_permission_entry_t* entries_buffer, mini_os_uint8_t max_entries)
{
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL || perm_buffer == MINI_OS_NULL || entries_buffer == MINI_OS_NULL || max_entries == 0u)
        return MINI_OS_ERR_INVAL;

    return mini_os_permission_attach_locked(obj, perm_buffer, entries_buffer, max_entries, 0u);
}

mini_os_err_t mini_os_permission_disable(mini_os_obj_t* obj)
{
    mini_os_permission_t* perm;
    mini_os_irq_t         irq;
    mini_os_err_t         err = mini_os_permission_admin_enter(obj, MINI_OS_TRUE, &perm, &irq);

    if (err != MINI_OS_OK)
        return err;
    (void)perm;
    mini_os_permission_detach_internal(obj);
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

mini_os_bool_t mini_os_permission_is_enabled(const mini_os_obj_t* obj)
{
    mini_os_bool_t enabled;
    mini_os_irq_t  irq;

    if (obj == MINI_OS_NULL)
        return MINI_OS_FALSE;
    irq = mini_os_wait_lock_enter(obj);
    enabled = (obj->permission != MINI_OS_NULL) ? MINI_OS_TRUE : MINI_OS_FALSE;
    mini_os_wait_lock_exit(obj, irq);
    return enabled;
}

mini_os_bool_t mini_os_permission_is_sealed(const mini_os_obj_t* obj)
{
    mini_os_bool_t sealed = MINI_OS_FALSE;
    mini_os_irq_t  irq;

    if (obj == MINI_OS_NULL)
        return MINI_OS_FALSE;
    irq = mini_os_wait_lock_enter(obj);
    if (obj->permission != MINI_OS_NULL && (obj->permission->flags & (mini_os_uint8_t)MINI_OS_PERM_FLAG_SEALED) != 0u)
        sealed = MINI_OS_TRUE;
    mini_os_wait_lock_exit(obj, irq);
    return sealed;
}

mini_os_err_t mini_os_permission_set_owner(mini_os_obj_t* obj, mini_os_thread_t* new_owner)
{
    mini_os_permission_t* perm;
    mini_os_irq_t         irq;
    mini_os_err_t         err;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL || new_owner == MINI_OS_NULL || new_owner->state == MINI_OS_THREAD_STATE_INVALID || new_owner->state == MINI_OS_THREAD_STATE_TERMINATED)
        return MINI_OS_ERR_INVAL;

    err = mini_os_permission_admin_enter(obj, MINI_OS_TRUE, &perm, &irq);
    if (err != MINI_OS_OK)
        return err;
    perm->owner_thread = new_owner;
    perm->owner_uid = new_owner->thread_uid;
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_add(mini_os_obj_t* obj, mini_os_thread_t* thread, mini_os_uint8_t perm_flags)
{
    mini_os_permission_t* perm;
    mini_os_uint8_t       i;
    mini_os_irq_t         irq;
    mini_os_err_t         err;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL || thread == MINI_OS_NULL || perm_flags == 0u || (perm_flags & ~(mini_os_uint8_t)MINI_OS_PERM_RW) != 0u ||
        thread->state == MINI_OS_THREAD_STATE_INVALID || thread->state == MINI_OS_THREAD_STATE_TERMINATED)
        return MINI_OS_ERR_INVAL;

    err = mini_os_permission_admin_enter(obj, MINI_OS_TRUE, &perm, &irq);
    if (err != MINI_OS_OK)
        return err;

    for (i = 0u; i < perm->used_entries;)
    {
        mini_os_permission_entry_t* entry = &perm->entries[i];

        if (mini_os_permission_entry_alive(entry) == MINI_OS_FALSE)
        {
            /* Reclaim stale slot left behind by an exited/recreated thread via swap-remove. */
            mini_os_permission_swap_remove_at_locked(perm, i);
            continue;
        }
        if (entry->thread == thread && entry->thread_uid == thread->thread_uid)
        {
            entry->perm = perm_flags;
            mini_os_port_mpu_grant(perm->region_base, perm->region_size, thread, perm_flags);
            mini_os_wait_lock_exit(obj, irq);
            return MINI_OS_OK;
        }
        i++;
    }

    if (perm->used_entries >= perm->max_entries)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_NOSPC;
    }

    {
        mini_os_permission_entry_t* slot = &perm->entries[perm->used_entries];

        slot->thread = thread;
        slot->thread_uid = thread->thread_uid;
        slot->cursor = 0u;
        slot->perm = perm_flags;
        perm->used_entries++;
    }
    mini_os_port_mpu_grant(perm->region_base, perm->region_size, thread, perm_flags);
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_remove(mini_os_obj_t* obj, mini_os_thread_t* thread)
{
    mini_os_permission_t* perm;
    mini_os_bool_t        woken = MINI_OS_FALSE;
    mini_os_bool_t        found = MINI_OS_FALSE;
    mini_os_uint32_t      target_uid;
    mini_os_uint8_t       i;
    mini_os_irq_t         irq;
    mini_os_err_t         err;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL || thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    err = mini_os_permission_admin_enter(obj, MINI_OS_TRUE, &perm, &irq);
    if (err != MINI_OS_OK)
        return err;

    target_uid = thread->thread_uid;
    for (i = 0u; i < perm->used_entries; i++)
    {
        mini_os_permission_entry_t* entry = &perm->entries[i];

        if (entry->thread == thread && entry->thread_uid == target_uid)
        {
            mini_os_port_mpu_revoke(perm->region_base, perm->region_size, thread);
            mini_os_permission_swap_remove_at_locked(perm, i);
            found = MINI_OS_TRUE;
            break;
        }
    }
    mini_os_wait_lock_exit(obj, irq);

    if (found == MINI_OS_FALSE)
        return MINI_OS_ERR_NODEV;
    woken = mini_os_permission_evict_waiter_safe(obj, thread);
    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_clear(mini_os_obj_t* obj)
{
    enum
    {
        MINI_OS_PERM_EVICT_BATCH = 16u
    };
    mini_os_bool_t woken = MINI_OS_FALSE;

    if (mini_os_port_in_isr() != MINI_OS_FALSE)
        return MINI_OS_ERR_ISR;
    if (obj == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    for (;;)
    {
        mini_os_thread_t*     targets[MINI_OS_PERM_EVICT_BATCH];
        mini_os_permission_t* perm;
        mini_os_uint8_t       count = 0u;
        mini_os_bool_t        more;
        mini_os_irq_t         irq;
        mini_os_err_t         err = mini_os_permission_admin_enter(obj, MINI_OS_TRUE, &perm, &irq);
        mini_os_uint8_t       k;

        if (err != MINI_OS_OK)
            return err;
        while (perm->used_entries > 0u && count < (mini_os_uint8_t)MINI_OS_PERM_EVICT_BATCH)
        {
            mini_os_permission_entry_t* entry = &perm->entries[perm->used_entries - 1u];
            mini_os_thread_t*           target = entry->thread;

            if (target != MINI_OS_NULL)
            {
                mini_os_port_mpu_revoke(perm->region_base, perm->region_size, target);
                if (mini_os_permission_entry_alive(entry) != MINI_OS_FALSE)
                    targets[count++] = target;
            }
            entry->thread = MINI_OS_NULL;
            entry->thread_uid = 0u;
            entry->cursor = 0u;
            entry->perm = 0u;
            perm->used_entries--;
        }
        more = (perm->used_entries > 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
        mini_os_wait_lock_exit(obj, irq);

        for (k = 0u; k < count; k++)
        {
            if (mini_os_permission_evict_waiter_safe(obj, targets[k]) != MINI_OS_FALSE)
                woken = MINI_OS_TRUE;
        }
        if (more == MINI_OS_FALSE)
            break;
    }

    if (woken != MINI_OS_FALSE)
        (void)mini_os_schedule_preempt();
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_set_isr_allowed(mini_os_obj_t* obj, mini_os_bool_t allow)
{
    mini_os_permission_t* perm;
    mini_os_irq_t         irq;
    mini_os_err_t         err = mini_os_permission_admin_enter(obj, MINI_OS_TRUE, &perm, &irq);

    if (err != MINI_OS_OK)
        return err;
    if (allow != MINI_OS_FALSE)
        perm->flags |= (mini_os_uint8_t)MINI_OS_PERM_FLAG_ISR_ALLOWED;
    else
        perm->flags &= (mini_os_uint8_t)~MINI_OS_PERM_FLAG_ISR_ALLOWED;
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_permission_seal(mini_os_obj_t* obj)
{
    mini_os_permission_t* perm;
    mini_os_irq_t         irq;
    mini_os_err_t         err = mini_os_permission_admin_enter(obj, MINI_OS_FALSE, &perm, &irq);

    if (err != MINI_OS_OK)
        return err;
    perm->flags |= (mini_os_uint8_t)MINI_OS_PERM_FLAG_SEALED;
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

/* Lookup matching entry inside active `[0 .. used_entries - 1]` prefix under wait_lock. */
static mini_os_permission_entry_t* mini_os_permission_find_locked(const mini_os_permission_t* perm, const mini_os_thread_t* thread)
{
    mini_os_uint8_t i;

    if (perm == MINI_OS_NULL || perm->used_entries == 0u || thread == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (thread->state == MINI_OS_THREAD_STATE_INVALID || thread->state == MINI_OS_THREAD_STATE_TERMINATED)
        return MINI_OS_NULL;

    for (i = 0u; i < perm->used_entries; i++)
    {
        mini_os_permission_entry_t* entry = &perm->entries[i];

        if (entry->thread == thread && entry->thread_uid == thread->thread_uid)
            return entry;
    }
    return MINI_OS_NULL;
}

mini_os_err_t mini_os_permission_check(const mini_os_obj_t* obj, const mini_os_thread_t* thread, mini_os_uint8_t required_perm)
{
    const mini_os_permission_t*       perm;
    const mini_os_permission_entry_t* entry;
    mini_os_err_t                     err = MINI_OS_ERR_PERM;
    mini_os_irq_t                     irq;

    if (obj == MINI_OS_NULL || required_perm == 0u)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm == MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_OK;
    }
    if (thread == MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_INVAL;
    }
    entry = mini_os_permission_find_locked(perm, thread);
    if (entry != MINI_OS_NULL && (entry->perm & required_perm) == required_perm)
        err = MINI_OS_OK;
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

mini_os_err_t mini_os_permission_check_current(const mini_os_obj_t* obj, mini_os_uint8_t required_perm)
{
    const mini_os_permission_t*       perm;
    const mini_os_permission_entry_t* entry;
    mini_os_thread_t*                 current;
    mini_os_err_t                     err = MINI_OS_ERR_PERM;
    mini_os_irq_t                     irq;

    if (obj == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm == MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_OK;
    }
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_ISR;
    }
    current = mini_os_thread_get_current();
    if (current == MINI_OS_NULL)
    {
        err = (perm->owner_thread == MINI_OS_NULL) ? MINI_OS_OK : MINI_OS_ERR_PERM;
        mini_os_wait_lock_exit(obj, irq);
        return err;
    }
    entry = mini_os_permission_find_locked(perm, current);
    if (entry != MINI_OS_NULL && (entry->perm & required_perm) == required_perm)
        err = MINI_OS_OK;
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

mini_os_err_t mini_os_permission_check_isr(const mini_os_obj_t* obj)
{
    const mini_os_permission_t* perm;
    mini_os_err_t               err = MINI_OS_OK;
    mini_os_irq_t               irq;

    if (obj == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm != MINI_OS_NULL && (perm->flags & (mini_os_uint8_t)MINI_OS_PERM_FLAG_ISR_ALLOWED) == 0u)
        err = MINI_OS_ERR_PERM;
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

mini_os_err_t mini_os_permission_check_admin(const mini_os_obj_t* obj)
{
    const mini_os_permission_t* perm;
    mini_os_err_t               err;
    mini_os_irq_t               irq;

    if (obj == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm == MINI_OS_NULL)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_OK;
    }
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_ISR;
    }
    err = mini_os_permission_verify_owner_locked(perm);
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

void mini_os_permission_bind_region_internal(mini_os_obj_t* obj, const void* base, mini_os_size_t size)
{
    mini_os_irq_t irq;

    if (obj == MINI_OS_NULL)
        return;
    irq = mini_os_wait_lock_enter(obj);
    if (obj->permission != MINI_OS_NULL)
    {
        obj->permission->region_base = base;
        obj->permission->region_size = size;
    }
    mini_os_wait_lock_exit(obj, irq);
}

mini_os_err_t mini_os_permission_compute_digest_internal(const void* base, mini_os_size_t size, void* out_digest, mini_os_bool_t* out_active)
{
    mini_os_permission_verify_hook_t hook;
    void*                            context;
    mini_os_irq_t                    irq;

    if (base == MINI_OS_NULL || size == 0u || out_digest == MINI_OS_NULL || out_active == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_hook_lock_enter();
    hook = s_verify_hook;
    context = s_verify_context;
    mini_os_hook_lock_exit(irq);

    if (hook == MINI_OS_NULL)
    {
        *out_active = MINI_OS_FALSE;
        return MINI_OS_OK;
    }

    MINI_OS_MEMSET(out_digest, 0, MINI_OS_PERMISSION_DIGEST_SIZE);
    *out_active = MINI_OS_TRUE;
    /* Run hook with interrupts unmasked so multi-kilobyte hashes never stall IRQs. */
    return hook(base, size, out_digest, MINI_OS_PERMISSION_DIGEST_SIZE, context);
}

mini_os_bool_t mini_os_permission_digest_equal_internal(const void* first, const void* second)
{
    const mini_os_uint8_t* a = (const mini_os_uint8_t*)first;
    const mini_os_uint8_t* b = (const mini_os_uint8_t*)second;
    mini_os_uint8_t        diff = 0u;
    mini_os_size_t         i;

    for (i = 0u; i < MINI_OS_PERMISSION_DIGEST_SIZE; i++)
        diff |= (mini_os_uint8_t)(a[i] ^ b[i]);
    return (diff == 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

mini_os_err_t mini_os_permission_cursor_get_internal(const mini_os_obj_t* obj, const mini_os_thread_t* thread, mini_os_uint8_t required_perm, mini_os_uint32_t* out_cursor, mini_os_bool_t* out_tracked)
{
    const mini_os_permission_t*       perm;
    const mini_os_permission_entry_t* entry;
    mini_os_irq_t                     irq;

    if (obj == MINI_OS_NULL || out_cursor == MINI_OS_NULL || out_tracked == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm == MINI_OS_NULL)
    {
        *out_tracked = MINI_OS_FALSE;
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_OK;
    }
    if (mini_os_port_in_isr() != MINI_OS_FALSE)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_ISR;
    }
    if (thread == MINI_OS_NULL)
    {
        mini_os_err_t err = (perm->owner_thread == MINI_OS_NULL) ? MINI_OS_OK : MINI_OS_ERR_PERM;

        *out_tracked = MINI_OS_FALSE;
        mini_os_wait_lock_exit(obj, irq);
        return err;
    }
    entry = mini_os_permission_find_locked(perm, thread);
    if (entry == MINI_OS_NULL || (entry->perm & required_perm) != required_perm)
    {
        mini_os_wait_lock_exit(obj, irq);
        return MINI_OS_ERR_PERM;
    }
    *out_cursor = entry->cursor;
    *out_tracked = MINI_OS_TRUE;
    mini_os_wait_lock_exit(obj, irq);
    return MINI_OS_OK;
}

void mini_os_permission_cursor_set_internal(mini_os_obj_t* obj, const mini_os_thread_t* thread, mini_os_uint32_t cursor)
{
    mini_os_permission_t*       perm;
    mini_os_permission_entry_t* entry;
    mini_os_irq_t               irq;

    if (obj == MINI_OS_NULL || thread == MINI_OS_NULL)
        return;

    irq = mini_os_wait_lock_enter(obj);
    perm = obj->permission;
    if (perm != MINI_OS_NULL)
    {
        entry = mini_os_permission_find_locked(perm, thread);
        if (entry != MINI_OS_NULL)
            entry->cursor = cursor;
    }
    mini_os_wait_lock_exit(obj, irq);
}

/* Shared guarded-IPC mutex entry tracking outer object ref on the TCB across blocking lock. */
mini_os_err_t mini_os_guarded_lock_enter(struct mini_os_mutex* lock, mini_os_obj_t* obj, void* storage, void* aux_free, mini_os_size_t size, mini_os_tick_t timeout_tick, mini_os_bool_t* out_ref_held)
{
    mini_os_thread_t* current = mini_os_thread_get_current();
    mini_os_err_t     err;
    mini_os_irq_t     irq;

    if (current == MINI_OS_NULL)
        return MINI_OS_OK;

    irq = mini_os_wait_lock_enter(obj);
    mini_os_sync_wait_ref_push_ex(current, obj, storage, aux_free, size);
    mini_os_wait_lock_exit(obj, irq);

    err = mini_os_mutex_lock(lock, timeout_tick);

    irq = mini_os_wait_lock_enter(obj);
    *out_ref_held = mini_os_sync_wait_ref_pop(current);
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

void mini_os_guarded_lock_leave(struct mini_os_mutex* lock)
{
    if (mini_os_thread_get_current() != MINI_OS_NULL)
        (void)mini_os_mutex_unlock(lock);
}

mini_os_err_t mini_os_guarded_digest_sign(const void* base, mini_os_size_t size, mini_os_uint8_t verify_mode, void* digest, mini_os_bool_t* io_digest_valid)
{
    mini_os_bool_t active = MINI_OS_FALSE;
    mini_os_err_t  err;

    if (verify_mode != (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE)
    {
        *io_digest_valid = MINI_OS_FALSE;
        return MINI_OS_OK;
    }
    err = mini_os_permission_compute_digest_internal(base, size, digest, &active);
    if (err != MINI_OS_OK)
        return err;
    *io_digest_valid = active;
    return MINI_OS_OK;
}

mini_os_err_t mini_os_guarded_digest_verify(const void* base, mini_os_size_t size, mini_os_uint8_t verify_mode, mini_os_bool_t digest_valid, const void* saved_digest)
{
    mini_os_uint8_t tmp_digest[MINI_OS_PERMISSION_DIGEST_SIZE];
    mini_os_bool_t  active = MINI_OS_FALSE;
    mini_os_err_t   err;

    if (verify_mode != (mini_os_uint8_t)MINI_OS_VERIFY_ENABLE || digest_valid == MINI_OS_FALSE)
        return MINI_OS_OK;

    err = mini_os_permission_compute_digest_internal(base, size, tmp_digest, &active);
    if (err != MINI_OS_OK || (active != MINI_OS_FALSE && mini_os_permission_digest_equal_internal(tmp_digest, saved_digest) == MINI_OS_FALSE))
        return MINI_OS_ERR_CORRUPT;
    return MINI_OS_OK;
}

#endif /* MINI_OS_PERMISSION */

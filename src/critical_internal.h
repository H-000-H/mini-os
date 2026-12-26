/**
 * @file critical_internal.h
 * @author H-000-H
 * @brief Kernel-private hierarchical domain locks and locked object ref-count helpers.
 * @details Separated from public <critical.h> so application code only sees coarse
 *          critical sections and generic spinlocks, while kernel internals strictly
 *          acquire domain locks in downward Level 1 -> Level 5 order:
 *            Level 1: Thread lifecycle (`mini_os_thread_lock_enter/exit`)
 *            Level 2: Mutex PI graph (`mini_os_mutex_lock_enter/exit`)
 *            Level 3: Striped object waitlists & ACLs (`mini_os_wait_lock_enter/exit(obj)`)
 *            Level 4: Per-core schedulers (`mini_os_sched_lock_enter_core/exit_core`, or `enter_all` ascending 0..N-1)
 *            Level 5: Leaves (`timer`, `mpu`, `registry`, `hook`, and per-pool `memory->lock`)
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef CRITICAL_INTERNAL_H
#define CRITICAL_INTERNAL_H

#include <redef.h>
#include <obj.h>

#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_SMP
mini_os_irq_t       mini_os_thread_lock_enter(void);
void                mini_os_thread_lock_exit(mini_os_irq_t irq_level);

mini_os_irq_t       mini_os_mutex_lock_enter(void);
void                mini_os_mutex_lock_exit(mini_os_irq_t irq_level);
mini_os_smp_lock_t* mini_os_mutex_lock_handle(void);

mini_os_smp_lock_t* mini_os_wait_lock_of(const void* obj);
mini_os_irq_t       mini_os_wait_lock_enter(const void* obj);
void                mini_os_wait_lock_exit(const void* obj, mini_os_irq_t irq_level);

mini_os_irq_t       mini_os_sched_lock_enter_core(mini_os_uint32_t core_id);
void                mini_os_sched_lock_exit_core(mini_os_uint32_t core_id, mini_os_irq_t irq_level);
mini_os_irq_t       mini_os_sched_lock_enter_all(void);
void                mini_os_sched_lock_exit_all(mini_os_irq_t irq_level);

mini_os_irq_t       mini_os_timer_lock_enter(void);
void                mini_os_timer_lock_exit(mini_os_irq_t irq_level);

mini_os_irq_t       mini_os_mpu_lock_enter(void);
void                mini_os_mpu_lock_exit(mini_os_irq_t irq_level);

mini_os_irq_t       mini_os_registry_lock_enter(void);
void                mini_os_registry_lock_exit(mini_os_irq_t irq_level);

mini_os_irq_t       mini_os_hook_lock_enter(void);
void                mini_os_hook_lock_exit(mini_os_irq_t irq_level);
#else
MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_thread_lock_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_thread_lock_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_mutex_lock_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_mutex_lock_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }
MINI_OS_STATIC_INLINE mini_os_smp_lock_t* mini_os_mutex_lock_handle(void) { return MINI_OS_NULL; }

MINI_OS_STATIC_INLINE mini_os_smp_lock_t* mini_os_wait_lock_of(const void* obj)
{
    (void)obj;
    return MINI_OS_NULL;
}
MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_wait_lock_enter(const void* obj)
{
    (void)obj;
    return mini_os_irq_save();
}
MINI_OS_STATIC_INLINE void mini_os_wait_lock_exit(const void* obj, mini_os_irq_t irq_level)
{
    (void)obj;
    mini_os_irq_restore(irq_level);
}

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_sched_lock_enter_core(mini_os_uint32_t core_id)
{
    (void)core_id;
    return mini_os_irq_save();
}
MINI_OS_STATIC_INLINE void mini_os_sched_lock_exit_core(mini_os_uint32_t core_id, mini_os_irq_t irq_level)
{
    (void)core_id;
    mini_os_irq_restore(irq_level);
}
MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_sched_lock_enter_all(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_sched_lock_exit_all(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_timer_lock_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_timer_lock_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_mpu_lock_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_mpu_lock_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_registry_lock_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_registry_lock_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_hook_lock_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_hook_lock_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }
#endif /* MINI_OS_SMP */

#if MINI_OS_PERMISSION
struct mini_os_mutex;
mini_os_err_t mini_os_permission_check_admin(const mini_os_obj_t* obj);
mini_os_err_t mini_os_guarded_lock_enter(struct mini_os_mutex* lock, mini_os_obj_t* obj, void* storage, void* aux_free, mini_os_size_t size, mini_os_tick_t timeout_tick, mini_os_bool_t* out_ref_held);
void          mini_os_guarded_lock_leave(struct mini_os_mutex* lock);
mini_os_err_t mini_os_guarded_digest_sign(const void* base, mini_os_size_t size, mini_os_uint8_t verify_mode, void* digest, mini_os_bool_t* io_digest_valid);
mini_os_err_t mini_os_guarded_digest_verify(const void* base, mini_os_size_t size, mini_os_uint8_t verify_mode, mini_os_bool_t digest_valid, const void* saved_digest);
#endif

/** Allow destroy to wake parked waiters with MINI_OS_ERR_DEAD. */
MINI_OS_STATIC_INLINE void mini_os_obj_enable_kill(mini_os_obj_t* obj)
{
    mini_os_irq_t irq = mini_os_wait_lock_enter(obj);

    obj->obj_flags |= (mini_os_uint8_t)MINI_OS_OBJ_FLAG_KILL;
    mini_os_wait_lock_exit(obj, irq);
}

/** Allow destroy to wake parked waiters with MINI_OS_ERR_TIMEOUT. */
MINI_OS_STATIC_INLINE void mini_os_obj_enable_kill_reports_timeout(mini_os_obj_t* obj)
{
    mini_os_irq_t irq = mini_os_wait_lock_enter(obj);

    obj->obj_flags |= (mini_os_uint8_t)(MINI_OS_OBJ_FLAG_KILL | MINI_OS_OBJ_FLAG_TIMEOUT);
    mini_os_wait_lock_exit(obj, irq);
}

/** Validate admin permission (optional) and enable kill-on-destroy for a non-NULL object. */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_obj_enable_kill_checked(mini_os_obj_t* obj, mini_os_bool_t check_perm, mini_os_bool_t report_timeout)
{
#if MINI_OS_PERMISSION
    if (check_perm != MINI_OS_FALSE)
    {
        mini_os_err_t perm_err = mini_os_permission_check_admin(obj);

        if (perm_err != MINI_OS_OK)
            return perm_err;
    }
#else
    (void)check_perm;
#endif
    if (report_timeout != MINI_OS_FALSE)
        mini_os_obj_enable_kill_reports_timeout(obj);
    else
        mini_os_obj_enable_kill(obj);
    return MINI_OS_OK;
}

/** Validate heap/static storage polarity and optional admin permission before teardown. */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_obj_delete_preflight(mini_os_obj_t* obj, mini_os_bool_t is_static, mini_os_bool_t check_perm)
{
    if (mini_os_obj_is_static(obj) != is_static)
        return MINI_OS_ERR_NOTSUPP;
#if MINI_OS_PERMISSION
    if (check_perm != MINI_OS_FALSE)
        return mini_os_permission_check_admin(obj);
#else
    (void)check_perm;
#endif
    return MINI_OS_OK;
}

/** Acquire an in-flight reference; returns MINI_OS_ERR_REJECT once destroy is requested. */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_obj_acquire(mini_os_obj_t* obj)
{
    mini_os_irq_t irq = mini_os_wait_lock_enter(obj);
    mini_os_err_t err = MINI_OS_OK;

    if (mini_os_obj_is_destroyed(obj) != MINI_OS_FALSE)
        err = MINI_OS_ERR_REJECT;
    else
        obj->obj_ref = (mini_os_uint8_t)(obj->obj_ref + 1u);
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

/** Drop an in-flight reference and reclaim storage (plus optional heap aux buffer) if destroy is pending and ref hits 0. */
MINI_OS_STATIC_INLINE void mini_os_obj_release_ex(mini_os_obj_t* obj, void* storage, void* aux_free, mini_os_size_t size)
{
    mini_os_irq_t  irq = mini_os_wait_lock_enter(obj);
    mini_os_bool_t reclaim = MINI_OS_FALSE;

    if (obj->obj_ref > 0u)
        obj->obj_ref = (mini_os_uint8_t)(obj->obj_ref - 1u);
    if (obj->obj_ref == 0u && mini_os_obj_is_destroyed(obj) != MINI_OS_FALSE)
        reclaim = MINI_OS_TRUE;
    if (reclaim != MINI_OS_FALSE)
        mini_os_obj_free_storage_ex(obj, storage, aux_free, size);
    mini_os_wait_lock_exit(obj, irq);
}

MINI_OS_STATIC_INLINE void mini_os_obj_release(mini_os_obj_t* obj, void* storage, mini_os_size_t size)
{
    mini_os_obj_release_ex(obj, storage, MINI_OS_NULL, size);
}

/**
 * @brief Mark object destroyed and drop the creator reference.
 * @return MINI_OS_OK if reclaimed immediately; MINI_OS_ERR_REJECT if in-flight
 *         users remain (the last mini_os_obj_release() will reclaim storage).
 */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_obj_request_destroy(mini_os_obj_t* obj, void* storage, mini_os_size_t size)
{
    mini_os_irq_t irq = mini_os_wait_lock_enter(obj);
    mini_os_err_t err = MINI_OS_OK;

    obj->obj_flags |= (mini_os_uint8_t)MINI_OS_OBJ_FLAG_DESTROY;
    if (obj->obj_ref > 0u)
        obj->obj_ref = (mini_os_uint8_t)(obj->obj_ref - 1u);
    if (obj->obj_ref > 0u)
        err = MINI_OS_ERR_REJECT;
    else
        mini_os_obj_free_storage(obj, storage, size);
    mini_os_wait_lock_exit(obj, irq);
    return err;
}

#if defined(__cplusplus)
}
#endif
#endif /* CRITICAL_INTERNAL_H */

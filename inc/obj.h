/**
 * @file obj.h
 * @author H-000-H
 * @brief Shared kernel-object header for reference counting and deferred destruction.
 * @details Embedded in every sync-primitive descriptor so heap/static ownership,
 *          in-flight reference tracking, and deferred reclamation share one path.
 *          obj_ref is 1 (creator) + 1 per active API call, mutated only with IRQs masked.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MINI_OS_OBJ_H
#define MINI_OS_OBJ_H
#include "minierr.h"
#include "memory.h"
#include "mini_config.h"
#include "redef.h"
#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_PERMISSION
struct mini_os_obj;
struct mini_os_permission;
void mini_os_permission_detach_internal(struct mini_os_obj* obj);
#endif

#define MINI_OS_OBJ_FLAG_HEAP_OWNED 0x01u /**< descriptor allocated from kernel heap */
#define MINI_OS_OBJ_FLAG_DESTROY 0x02u    /**< destroy requested; new acquires are rejected */
#define MINI_OS_OBJ_FLAG_KILL 0x04u       /**< destroy wakes parked waiters instead of failing */
#define MINI_OS_OBJ_FLAG_TIMEOUT 0x08u    /**< killed waiters report TIMEOUT instead of DEAD */

#define MINI_OS_OBJ_MAGIC_SEM 0x4D53454Du   /**< 'MSEM' */
#define MINI_OS_OBJ_MAGIC_MUTEX 0x4D4D5458u /**< 'MMTX' */
#define MINI_OS_OBJ_MAGIC_QUEUE 0x4D515545u /**< 'MQUE' */
#define MINI_OS_OBJ_MAGIC_EVENT 0x4D455654u /**< 'MEVT' */
#define MINI_OS_OBJ_MAGIC_TOPIC 0x4D544F50u /**< 'MTOP' */
#define MINI_OS_OBJ_MAGIC_MBOX 0x4D4D4258u  /**< 'MMBX' */
#define MINI_OS_OBJ_MAGIC_TIMER 0x4D544D52u /**< 'MTMR' */

typedef struct mini_os_obj
{
    mini_os_uint8_t obj_ref;   /**< 1 (creator) + in-flight API calls */
    mini_os_uint8_t obj_flags; /**< MINI_OS_OBJ_FLAG_* bitmask */
#if MINI_OS_MPU
    mini_os_uint32_t obj_magic; /**< Per-type handle magic verified in syscall gate */
#endif
#if MINI_OS_PERMISSION
    struct mini_os_permission* permission; /**< Optional whitelist permission descriptor (NULL = unrestricted) */
#endif
} mini_os_obj_t;

/**
 * @brief Parked-thread object reference saved on the TCB.
 * @note Allows thread deletion during a blocking sync call to drop the acquired
 *       reference (and reclaim the object if last) instead of leaking it.
 */
typedef struct mini_os_wait_ref
{
    mini_os_obj_t* obj;
    void*          storage;
    void*          aux_free;
    mini_os_size_t size;
} mini_os_wait_ref_t;

/** Initialize header with creator reference (obj_ref = 1). */
MINI_OS_STATIC_INLINE void mini_os_obj_init(mini_os_obj_t* obj, mini_os_bool_t heap_owned)
{
    obj->obj_ref = 1u;
    obj->obj_flags = (heap_owned != MINI_OS_FALSE) ? (mini_os_uint8_t)MINI_OS_OBJ_FLAG_HEAP_OWNED : (mini_os_uint8_t)0u;
#if MINI_OS_MPU
    obj->obj_magic = 0u;
#endif
#if MINI_OS_PERMISSION
    obj->permission = MINI_OS_NULL;
#endif
}

MINI_OS_STATIC_INLINE void mini_os_obj_set_magic(mini_os_obj_t* obj, mini_os_uint32_t magic)
{
#if MINI_OS_MPU
    obj->obj_magic = magic;
#else
    (void)obj;
    (void)magic;
#endif
}

MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_obj_is_heap_owned(const mini_os_obj_t* obj) { return ((obj->obj_flags & (mini_os_uint8_t)MINI_OS_OBJ_FLAG_HEAP_OWNED) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE; }

/** True for caller-supplied storage; checked by delete/delete_static to reject mismatches. */
MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_obj_is_static(const mini_os_obj_t* obj) { return (mini_os_obj_is_heap_owned(obj) == MINI_OS_FALSE) ? MINI_OS_TRUE : MINI_OS_FALSE; }

MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_obj_is_destroyed(const mini_os_obj_t* obj) { return ((obj->obj_flags & (mini_os_uint8_t)MINI_OS_OBJ_FLAG_DESTROY) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE; }

MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_obj_is_kill_enabled(const mini_os_obj_t* obj) { return ((obj->obj_flags & (mini_os_uint8_t)MINI_OS_OBJ_FLAG_KILL) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE; }

MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_obj_kill_reports_timeout(const mini_os_obj_t* obj) { return ((obj->obj_flags & (mini_os_uint8_t)MINI_OS_OBJ_FLAG_TIMEOUT) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE; }

/** Error code returned to waiters woken by a kill-armed destroy. */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_obj_kill_error(const mini_os_obj_t* obj) { return (mini_os_obj_kill_reports_timeout(obj) != MINI_OS_FALSE) ? MINI_OS_ERR_TIMEOUT : MINI_OS_ERR_DEAD; }

/** Current reference count (must be read with IRQs masked). */
MINI_OS_STATIC_INLINE mini_os_uint8_t mini_os_obj_user_count(const mini_os_obj_t* obj) { return obj->obj_ref; }

/** Reclaim descriptor storage (caller must hold IRQ lock; zeroes static storage). */
MINI_OS_STATIC_INLINE void mini_os_obj_free_storage_ex(mini_os_obj_t* obj, void* storage, void* aux_free, mini_os_size_t size)
{
#if MINI_OS_PERMISSION
    if (obj->permission != MINI_OS_NULL)
        mini_os_permission_detach_internal(obj);
#endif
    if (mini_os_obj_is_heap_owned(obj) != MINI_OS_FALSE)
    {
        if (aux_free != MINI_OS_NULL)
            (void)mini_os_free(aux_free);
        (void)mini_os_free(storage);
    }
    else
    {
        MINI_OS_MEMSET(storage, 0, size);
    }
}

MINI_OS_STATIC_INLINE void mini_os_obj_free_storage(mini_os_obj_t* obj, void* storage, mini_os_size_t size)
{
    mini_os_obj_free_storage_ex(obj, storage, MINI_OS_NULL, size);
}

#if defined(__cplusplus)
}
#endif
#endif /* MINI_OS_OBJ_H */

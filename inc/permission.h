/**
 * @file permission.h
 * @author H-000-H
 * @brief Object whitelist permission layer and global payload integrity hook.
 * @details Attaches an optional per-object thread whitelist (`mini_os_permission_t`)
 *          to `mini_os_obj_t`. When unattached (`obj->permission == MINI_OS_NULL`),
 *          existing primitives run with zero access restriction. Once enabled
 *          (dynamically or statically), access defaults to deny-all except for
 *          threads explicitly granted matching `MINI_OS_PERM_*` flags (verified
 *          against both TCB address and monotonic `thread_uid`).
 *          Also hosts the single global payload verification callback used by
 *          `topic` and `mbox` IPC primitives.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MINI_OS_PERMISSION_H
#define MINI_OS_PERMISSION_H

#include "minierr.h"
#include <mini_config.h>
#include <obj.h>
#include <port.h>
#include <redef.h>
#include <thread.h>

#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_PERMISSION

/** @name Thread access permission bits */
/** @{ */
#define MINI_OS_PERM_NONE 0x00u                                  /**< No access */
#define MINI_OS_PERM_READ 0x01u                                  /**< Read / take / receive / wait / claim */
#define MINI_OS_PERM_WRITE 0x02u                                 /**< Write / give / send / set / publish / post */
#define MINI_OS_PERM_RW (MINI_OS_PERM_READ | MINI_OS_PERM_WRITE) /**< Full read-write / mutex lock-unlock */
/** @} */

/** @name Internal permission descriptor flags */
/** @{ */
#define MINI_OS_PERM_FLAG_HEAP_DESC 0x01u    /**< Descriptor allocated from heap */
#define MINI_OS_PERM_FLAG_HEAP_ENTRIES 0x02u /**< Entries array allocated from heap */
#define MINI_OS_PERM_FLAG_SEALED 0x04u       /**< Whitelist permanently locked against mutation */
#define MINI_OS_PERM_FLAG_ISR_ALLOWED 0x08u  /**< Explicit opt-in for *_isr operations */
/** @} */

/**
 * @brief Payload integrity check mode for memory-backed IPC (`topic` and `mbox`).
 */
typedef enum mini_os_verify_mode
{
    MINI_OS_VERIFY_NONE = 0,   /**< Access control only; skip digest verification */
    MINI_OS_VERIFY_ENABLE = 1, /**< Sign and verify payload via global verify hook */
} mini_os_verify_mode_t;

/**
 * @brief Global payload digest computation hook.
 * @param[in] base Start address of payload buffer.
 * @param[in] size Payload length in bytes.
 * @param[out] out_digest Zero-initialized buffer of @p digest_cap bytes to store digest.
 * @param[in] digest_cap Capacity of @p out_digest in bytes (`MINI_OS_PERMISSION_DIGEST_SIZE`).
 * @param[in] context Opaque user pointer registered with `mini_os_permission_set_verify_hook()`.
 * @return MINI_OS_OK on success, or negative error code on failure.
 * @note Always invoked in thread context with interrupts enabled.
 */
typedef mini_os_err_t (*mini_os_permission_verify_hook_t)(const void* base, mini_os_size_t size, void* out_digest, mini_os_size_t digest_cap, void* context);

/** @brief Single whitelist slot binding a live thread identity to permissions and a sequence cursor. */
typedef struct mini_os_permission_entry
{
    mini_os_thread_t* thread;     /**< Authorized thread TCB (MINI_OS_NULL = free slot) */
    mini_os_uint32_t  thread_uid; /**< Thread generation UID captured on grant */
    mini_os_uint32_t  cursor;     /**< Per-subscriber sequence cursor (used by topic IPC) */
    mini_os_uint8_t   perm;       /**< Granted MINI_OS_PERM_* bitmask */
} mini_os_permission_entry_t;

/** @brief Per-object permission control block attached to `mini_os_obj_t::permission`. */
typedef struct mini_os_permission
{
    mini_os_thread_t*           owner_thread; /**< Creator/admin thread (MINI_OS_NULL if boot-created) */
    mini_os_uint32_t            owner_uid;    /**< Owner thread generation UID (0 if boot-created) */
    mini_os_permission_entry_t* entries;      /**< Whitelist slot table of max_entries elements */
    const void*                 region_base;  /**< Optional guarded memory base for MPU hooks */
    mini_os_size_t              region_size;  /**< Optional guarded memory size in bytes */
    mini_os_uint8_t             max_entries;  /**< Capacity of entries[] */
    mini_os_uint8_t             used_entries; /**< Active non-empty entries */
    mini_os_uint8_t             flags;        /**< MINI_OS_PERM_FLAG_* bitmask */
} mini_os_permission_t;

/**
 * @brief Register or clear the single global payload verification callback.
 * @param[in] hook Digest callback, or MINI_OS_NULL to clear.
 * @param[in] context Opaque user pointer forwarded to @p hook.
 * @return MINI_OS_OK, or MINI_OS_ERR_ISR if called from ISR context.
 */
mini_os_err_t mini_os_permission_set_verify_hook(mini_os_permission_verify_hook_t hook, void* context);

/**
 * @brief Allocate and attach a dynamic whitelist to @p obj (immediately enters default-deny mode).
 * @param[in,out] obj Target kernel object header (e.g. `&queue->obj`, `&topic->obj`).
 * @param[in] max_entries Whitelist slot capacity (> 0).
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_BUSY (already enabled), or MINI_OS_ERR_NOMEM.
 */
mini_os_err_t mini_os_permission_enable(mini_os_obj_t* obj, mini_os_uint8_t max_entries);

/**
 * @brief Attach a whitelist over caller-provided static storage (zero heap allocation).
 * @param[in,out] obj Target kernel object header.
 * @param[out] perm_buffer Caller-provided permission descriptor storage.
 * @param[out] entries_buffer Caller-provided array of at least @p max_entries entries.
 * @param[in] max_entries Whitelist slot capacity (> 0).
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, or MINI_OS_ERR_BUSY (already enabled).
 */
mini_os_err_t mini_os_permission_enable_static(mini_os_obj_t* obj, mini_os_permission_t* perm_buffer, mini_os_permission_entry_t* entries_buffer, mini_os_uint8_t max_entries);

/**
 * @brief Detach and reclaim/clear the whitelist on @p obj, restoring unrestricted access.
 * @param[in,out] obj Target kernel object header.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, or MINI_OS_ERR_PERM (not owner or sealed).
 */
mini_os_err_t mini_os_permission_disable(mini_os_obj_t* obj);

/** @brief Return MINI_OS_TRUE if whitelist enforcement is active on @p obj. */
mini_os_bool_t mini_os_permission_is_enabled(const mini_os_obj_t* obj);

/** @brief Return MINI_OS_TRUE if @p obj has an active and sealed whitelist. */
mini_os_bool_t mini_os_permission_is_sealed(const mini_os_obj_t* obj);

/**
 * @brief Transfer whitelist admin ownership to @p new_owner (owner or pre-scheduler boot only).
 * @param[in,out] obj Target kernel object header.
 * @param[in] new_owner Live thread to become admin owner.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, or MINI_OS_ERR_PERM (not owner or sealed).
 */
mini_os_err_t mini_os_permission_set_owner(mini_os_obj_t* obj, mini_os_thread_t* new_owner);

/**
 * @brief Add a thread to @p obj's whitelist or update its granted permissions.
 * @param[in,out] obj Target kernel object header (must have permission enabled).
 * @param[in] thread Target live thread.
 * @param[in] perm Non-zero bitmask of `MINI_OS_PERM_READ` / `MINI_OS_PERM_WRITE`.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM (not owner or sealed), or MINI_OS_ERR_NOSPC.
 */
mini_os_err_t mini_os_permission_add(mini_os_obj_t* obj, mini_os_thread_t* thread, mini_os_uint8_t perm);

/**
 * @brief Dynamically remove @p thread from @p obj's whitelist (evicts @p thread if parked on @p obj).
 * @param[in,out] obj Target kernel object header.
 * @param[in] thread Thread to revoke.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM (not owner or sealed), or MINI_OS_ERR_NODEV (not found).
 */
mini_os_err_t mini_os_permission_remove(mini_os_obj_t* obj, mini_os_thread_t* thread);

/**
 * @brief Remove all entries from @p obj's whitelist (evicts threads currently parked on @p obj).
 * @param[in,out] obj Target kernel object header.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, or MINI_OS_ERR_PERM (not owner or sealed).
 */
mini_os_err_t mini_os_permission_clear(mini_os_obj_t* obj);

/**
 * @brief Enable or disable `*_isr` access on a permission-guarded object.
 * @param[in,out] obj Target kernel object header.
 * @param[in] allow MINI_OS_TRUE to permit `*_isr` APIs, MINI_OS_FALSE to reject them.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, or MINI_OS_ERR_PERM (not owner or sealed).
 */
mini_os_err_t mini_os_permission_set_isr_allowed(mini_os_obj_t* obj, mini_os_bool_t allow);

/**
 * @brief Permanently lock @p obj's whitelist against any future modifications or disabling.
 * @param[in,out] obj Target kernel object header.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, or MINI_OS_ERR_PERM (not owner).
 */
mini_os_err_t mini_os_permission_seal(mini_os_obj_t* obj);

/**
 * @brief Test whether @p thread currently holds @p required_perm on @p obj.
 * @return MINI_OS_OK if unrestricted or authorized, MINI_OS_ERR_INVAL on bad args, else MINI_OS_ERR_PERM.
 */
mini_os_err_t mini_os_permission_check(const mini_os_obj_t* obj, const mini_os_thread_t* thread, mini_os_uint8_t required_perm);

/**
 * @brief Test whether the currently executing thread context holds @p required_perm on @p obj.
 * @return MINI_OS_OK, MINI_OS_ERR_ISR (called from ISR while guarded), or MINI_OS_ERR_PERM.
 */
mini_os_err_t mini_os_permission_check_current(const mini_os_obj_t* obj, mini_os_uint8_t required_perm);

/**
 * @brief Test whether ISR operations are permitted on @p obj.
 * @return MINI_OS_OK if unrestricted or `ISR_ALLOWED` is set, else MINI_OS_ERR_PERM.
 */
mini_os_err_t mini_os_permission_check_isr(const mini_os_obj_t* obj);

/**
 * @brief Test whether the current context is allowed to administer/destroy @p obj.
 * @return MINI_OS_OK if unrestricted or caller is owner, MINI_OS_ERR_ISR in ISR, else MINI_OS_ERR_PERM.
 */
mini_os_err_t mini_os_permission_check_admin(const mini_os_obj_t* obj);

/* Kernel-internal helpers for memory-backed IPC (topic / mbox). */
void           mini_os_permission_bind_region_internal(mini_os_obj_t* obj, const void* base, mini_os_size_t size);
mini_os_err_t  mini_os_permission_compute_digest_internal(const void* base, mini_os_size_t size, void* out_digest, mini_os_bool_t* out_active);
mini_os_bool_t mini_os_permission_digest_equal_internal(const void* first, const void* second);
mini_os_err_t  mini_os_permission_cursor_get_internal(const mini_os_obj_t* obj, const mini_os_thread_t* thread, mini_os_uint8_t required_perm, mini_os_uint32_t* out_cursor, mini_os_bool_t* out_tracked);
void           mini_os_permission_cursor_set_internal(mini_os_obj_t* obj, const mini_os_thread_t* thread, mini_os_uint32_t cursor);

#endif /* MINI_OS_PERMISSION */

#if defined(__cplusplus)
}
#endif
#endif /* MINI_OS_PERMISSION_H */

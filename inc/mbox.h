/**
 * @file mbox.h
 * @author H-000-H
 * @brief Zero-copy ownership-transfer mailbox IPC (`mini_os_mbox_t`).
 * @details Transfers exclusive ownership of a single guarded payload buffer across
 *          threads (`FREE -> FILLING -> PENDING -> CLAIMED -> FREE`) with zero
 *          `memcpy` on the data path:
 *          1. Sender calls `mini_os_mbox_acquire_send()` to obtain exclusive write
 *             ownership of `buf_base`.
 *          2. Sender fills data in-place and calls `mini_os_mbox_post()`, which
 *             immediately revokes sender ownership, seals the buffer with the global
 *             integrity verify hook (if enabled), and wakes a waiting receiver.
 *          3. Receiver calls `mini_os_mbox_claim()`, which verifies payload integrity
 *             and transfers read-only ownership of `buf_base` to the receiver.
 *          4. Receiver calls `mini_os_mbox_release()` when done (also verifying that a
 *             read-only receiver did not mutate the buffer through a cast), returning
 *             the buffer to `FREE` and waking the next waiting sender.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MINI_OS_MBOX_H
#define MINI_OS_MBOX_H

#include "minierr.h"
#include <list.h>
#include <mini_config.h>
#include <mutex.h>
#include <obj.h>
#include <permission.h>
#include <redef.h>
#include <thread.h>

#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_PERMISSION

typedef enum mini_os_mbox_state
{
    MINI_OS_MBOX_STATE_FREE = 0,    /**< Idle; available for acquire_send() */
    MINI_OS_MBOX_STATE_FILLING = 1, /**< Exclusively owned by sender filling payload */
    MINI_OS_MBOX_STATE_PENDING = 2, /**< Posted in transit; awaiting receiver claim() */
    MINI_OS_MBOX_STATE_CLAIMED = 3, /**< Exclusively owned by receiver reading payload */
    MINI_OS_MBOX_STATE_CORRUPT = 4, /**< Tamper detected; locked until recover() */
} mini_os_mbox_state_t;

typedef struct mini_os_mbox mini_os_mbox_t;

/** @brief Zero-copy ownership-transfer mailbox descriptor. */
struct mini_os_mbox
{
    char              name[MINI_OS_MBOX_NAME_LEN];            /**< NUL-terminated object name */
    mini_os_mutex_t   lock;                                   /**< Protects state transitions and digest checks */
    mini_os_list_t    send_wait_list;                         /**< Senders blocked awaiting FREE state */
    mini_os_list_t    recv_wait_list;                         /**< Receivers blocked awaiting PENDING parcel */
    void*             buf_base;                               /**< Guarded zero-copy payload buffer */
    mini_os_size_t    buf_size;                               /**< Capacity of buf_base in bytes (> 0) */
    mini_os_size_t    payload_len;                            /**< Valid bytes posted in current parcel (<= buf_size) */
    mini_os_thread_t* holder_thread;                          /**< Active owner in FILLING or CLAIMED state */
    mini_os_uint32_t  holder_uid;                             /**< Active owner thread_uid */
    mini_os_thread_t* target_thread;                          /**< Optional directed receiver (NULL = any authorized reader) */
    mini_os_uint32_t  target_uid;                             /**< Directed receiver thread_uid */
    mini_os_uint8_t   digest[MINI_OS_PERMISSION_DIGEST_SIZE]; /**< Sealed payload digest */
    mini_os_obj_t     obj;                                    /**< Object lifecycle, ref-count, and optional permission whitelist */
    mini_os_uint8_t   state;                                  /**< mini_os_mbox_state_t */
    mini_os_uint8_t   verify_mode;                            /**< mini_os_verify_mode_t (NONE or ENABLE) */
    mini_os_bool_t    digest_valid;                           /**< MINI_OS_TRUE once digest holds a valid hook output */
};

/**
 * @brief Allocate a heap-backed zero-copy ownership mailbox.
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] buf_size Zero-copy buffer capacity in bytes (> 0).
 * @param[in] verify_mode MINI_OS_VERIFY_NONE or MINI_OS_VERIFY_ENABLE.
 * @return Mailbox handle, or MINI_OS_NULL on invalid arguments or allocation failure.
 */
mini_os_mbox_t* mini_os_mbox_create(const char* name, mini_os_size_t buf_size, mini_os_verify_mode_t verify_mode);

/**
 * @brief Initialize a zero-copy mailbox over caller-provided descriptor and payload storage.
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] buf_size Zero-copy buffer capacity in bytes (> 0).
 * @param[in] verify_mode MINI_OS_VERIFY_NONE or MINI_OS_VERIFY_ENABLE.
 * @param[out] mbox_buffer Caller-provided descriptor storage.
 * @param[out] data_buffer Caller-provided payload buffer (>= @p buf_size bytes).
 * @param[in] buffer_size Capacity of @p data_buffer in bytes.
 * @return @p mbox_buffer on success, or MINI_OS_NULL on invalid arguments.
 */
mini_os_mbox_t* mini_os_mbox_create_static(const char* name, mini_os_size_t buf_size, mini_os_verify_mode_t verify_mode, mini_os_mbox_t* mbox_buffer, void* data_buffer, mini_os_size_t buffer_size);

/**
 * @brief Delete a heap-allocated mailbox (refuses if actively held in FILLING/CLAIMED unless kill is armed).
 */
mini_os_err_t mini_os_mbox_delete(mini_os_mbox_t* mbox);

/**
 * @brief Delete a static mailbox (clears descriptor, leaves caller's data_buffer intact).
 */
mini_os_err_t mini_os_mbox_delete_static(mini_os_mbox_t* mbox);

/**
 * @brief Allow delete to abort parked senders/receivers with MINI_OS_ERR_DEAD.
 */
mini_os_err_t mini_os_mbox_enable_kill(mini_os_mbox_t* mbox);

/**
 * @brief Acquire exclusive write ownership of the mailbox buffer (`FREE -> FILLING`).
 * @param[in,out] mbox Target mailbox (requires MINI_OS_PERM_WRITE when permission is enabled).
 * @param[out] out_buf Receives writable payload pointer (`MINI_OS_NULL` on failure).
 * @param[in] timeout_tick 0 (non-blocking), MINI_OS_WAIT_FOREVER, or max ticks to block.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM,
 *         MINI_OS_ERR_AGAIN, MINI_OS_ERR_TIMEOUT, MINI_OS_ERR_CORRUPT, or MINI_OS_ERR_DEAD.
 */
mini_os_err_t mini_os_mbox_acquire_send(mini_os_mbox_t* mbox, void** out_buf, mini_os_tick_t timeout_tick);

/**
 * @brief Seal and post the filled buffer (`FILLING -> PENDING`), immediately revoking sender ownership.
 * @param[in,out] mbox Target mailbox (caller must be active FILLING owner).
 * @param[in] payload_len Valid bytes written into buffer (`<= mbox->buf_size`).
 * @param[in] target_thread Optional specific receiver thread (`MINI_OS_NULL` allows any authorized reader).
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM, or MINI_OS_ERR_CORRUPT.
 */
mini_os_err_t mini_os_mbox_post(mini_os_mbox_t* mbox, mini_os_size_t payload_len, mini_os_thread_t* target_thread);

/**
 * @brief Claim read-only ownership of a posted parcel (`PENDING -> CLAIMED`).
 * @param[in,out] mbox Target mailbox (requires MINI_OS_PERM_READ when permission is enabled).
 * @param[out] out_buf Receives read-only payload pointer (`MINI_OS_NULL` on failure).
 * @param[out] out_len Optional; receives posted `payload_len` (may be `MINI_OS_NULL`).
 * @param[in] timeout_tick 0 (non-blocking), MINI_OS_WAIT_FOREVER, or max ticks to block.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM,
 *         MINI_OS_ERR_AGAIN, MINI_OS_ERR_TIMEOUT, MINI_OS_ERR_CORRUPT, or MINI_OS_ERR_DEAD.
 */
mini_os_err_t mini_os_mbox_claim(mini_os_mbox_t* mbox, const void** out_buf, mini_os_size_t* out_len, mini_os_tick_t timeout_tick);

/**
 * @brief Release current receiver ownership (`CLAIMED -> FREE`) or abort a sender draft (`FILLING -> FREE`).
 * @param[in,out] mbox Target mailbox (caller must be active holder).
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM (not holder), or
 *         MINI_OS_ERR_CORRUPT (receiver illegally modified read-only buffer while CLAIMED).
 */
mini_os_err_t mini_os_mbox_release(mini_os_mbox_t* mbox);

/**
 * @brief Admin recovery from `MINI_OS_MBOX_STATE_CORRUPT`: clear buffer, re-sign, and restore `FREE` state.
 */
mini_os_err_t mini_os_mbox_recover(mini_os_mbox_t* mbox);

/** @brief Query current mailbox ownership state. */
mini_os_err_t mini_os_mbox_get_state(const mini_os_mbox_t* mbox, mini_os_mbox_state_t* out_state);

#endif /* MINI_OS_PERMISSION */

#if defined(__cplusplus)
}
#endif
#endif /* MINI_OS_MBOX_H */

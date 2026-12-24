/**
 * @file topic.h
 * @author H-000-H
 * @brief One-to-many publish-subscribe state mailbox IPC (`mini_os_topic_t`).
 * @details Stores the latest published snapshot of a fixed-size state structure and
 *          broadcasts updates to all waiting subscribers without consuming the payload.
 *          Integrates seamlessly with `mini_os_permission_*`: when a whitelist is enabled
 *          on `&topic->obj`, each authorized subscriber tracks its own independent
 *          sequence cursor (`mini_os_permission_entry_t::cursor`), while optionally
 *          signing/verifying payload integrity via the global verify hook.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MINI_OS_TOPIC_H
#define MINI_OS_TOPIC_H

#include "minierr.h"
#include <list.h>
#include <mini_config.h>
#include <mutex.h>
#include <obj.h>
#include <permission.h>
#include <redef.h>

#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_PERMISSION

typedef struct mini_os_topic mini_os_topic_t;

/** @brief Publish-subscribe state topic descriptor. */
struct mini_os_topic
{
    char             name[MINI_OS_TOPIC_NAME_LEN];           /**< NUL-terminated object name */
    mini_os_mutex_t  lock;                                   /**< Protects payload and digest in thread context (with PI/DI) */
    mini_os_list_t   wait_list;                              /**< Subscribers blocked awaiting a newer sequence number */
    void*            data_base;                              /**< Latest published state buffer (msg_size bytes) */
    mini_os_size_t   msg_size;                               /**< Payload size in bytes (> 0) */
    mini_os_uint32_t seq;                                    /**< Monotonic publish sequence counter (0 = never published) */
    mini_os_uint32_t public_cursor;                          /**< Shared cursor used by mini_os_topic_read() when unrestricted */
    mini_os_uint8_t  digest[MINI_OS_PERMISSION_DIGEST_SIZE]; /**< Last signed payload digest */
    mini_os_obj_t    obj;                                    /**< Object lifecycle, ref-count, and optional permission whitelist */
    mini_os_uint8_t  verify_mode;                            /**< mini_os_verify_mode_t (NONE or ENABLE) */
    mini_os_bool_t   digest_valid;                           /**< MINI_OS_TRUE once digest holds a valid hook output */
    mini_os_bool_t   corrupted;                              /**< MINI_OS_TRUE once tamper check fails (locked until recover) */
    mini_os_bool_t   has_data;                               /**< MINI_OS_TRUE after at least one publish */
};

/**
 * @brief Allocate a heap-backed publish-subscribe topic.
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] msg_size State payload size in bytes (> 0).
 * @param[in] verify_mode MINI_OS_VERIFY_NONE or MINI_OS_VERIFY_ENABLE.
 * @return Topic handle, or MINI_OS_NULL on invalid arguments or allocation failure.
 */
mini_os_topic_t* mini_os_topic_create(const char* name, mini_os_size_t msg_size, mini_os_verify_mode_t verify_mode);

/**
 * @brief Initialize a topic over caller-provided descriptor and payload storage.
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] msg_size State payload size in bytes (> 0).
 * @param[in] verify_mode MINI_OS_VERIFY_NONE or MINI_OS_VERIFY_ENABLE.
 * @param[out] topic_buffer Caller-provided descriptor storage.
 * @param[out] data_buffer Caller-provided payload storage (>= @p msg_size bytes).
 * @param[in] buffer_size Capacity of @p data_buffer in bytes.
 * @return @p topic_buffer on success, or MINI_OS_NULL on invalid arguments.
 */
mini_os_topic_t* mini_os_topic_create_static(const char* name, mini_os_size_t msg_size, mini_os_verify_mode_t verify_mode, mini_os_topic_t* topic_buffer, void* data_buffer, mini_os_size_t buffer_size);

/**
 * @brief Delete a heap-allocated topic.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_NOTSUPP (static), MINI_OS_ERR_PERM, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_topic_delete(mini_os_topic_t* topic);

/**
 * @brief Delete a static topic (clears descriptor, leaves caller's data_buffer intact).
 * @return Same status codes as mini_os_topic_delete() (MINI_OS_ERR_NOTSUPP if heap-allocated).
 */
mini_os_err_t mini_os_topic_delete_static(mini_os_topic_t* topic);

/**
 * @brief Allow delete to abort parked subscribers with MINI_OS_ERR_DEAD.
 */
mini_os_err_t mini_os_topic_enable_kill(mini_os_topic_t* topic);

/**
 * @brief Publish a new state snapshot, update integrity digest, and wake all waiting subscribers.
 * @param[in,out] topic Target topic (requires MINI_OS_PERM_WRITE when permission is enabled).
 * @param[in] data Source buffer of `topic->msg_size` bytes.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_ISR, MINI_OS_ERR_PERM, MINI_OS_ERR_CORRUPT, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_topic_publish(mini_os_topic_t* topic, const void* data);

/**
 * @brief Non-blocking publish from ISR context (only supported when `verify_mode == MINI_OS_VERIFY_NONE`).
 * @note Requires `mini_os_permission_set_isr_allowed(&topic->obj, MINI_OS_TRUE)` when permission is enabled.
 *       Call `mini_os_schedule_yield_isr()` before exiting the ISR.
 */
mini_os_err_t mini_os_topic_publish_isr(mini_os_topic_t* topic, const void* data);

/**
 * @brief Wait for and copy the next unread state snapshot for the calling subscriber.
 * @details When permission is enabled on `&topic->obj`, each whitelisted subscriber uses its
 *          own independent cursor so multiple subscribers never consume each other's updates.
 * @param[in,out] topic Target topic (requires MINI_OS_PERM_READ when permission is enabled).
 * @param[out] out_data Destination buffer of `topic->msg_size` bytes.
 * @param[in] timeout_tick 0 (non-blocking), MINI_OS_WAIT_FOREVER, or max ticks to block.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_AGAIN, MINI_OS_ERR_TIMEOUT,
 *         MINI_OS_ERR_PERM, MINI_OS_ERR_CORRUPT, MINI_OS_ERR_DEAD, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_topic_read(mini_os_topic_t* topic, void* out_data, mini_os_tick_t timeout_tick);

/**
 * @brief Wait for and copy a state snapshot newer than caller-supplied `*io_cursor`, updating `*io_cursor`.
 */
mini_os_err_t mini_os_topic_read_cursor(mini_os_topic_t* topic, void* out_data, mini_os_uint32_t* io_cursor, mini_os_tick_t timeout_tick);

/**
 * @brief Non-blocking copy of the latest published snapshot without advancing any subscriber cursor.
 * @return MINI_OS_OK, MINI_OS_ERR_AGAIN (nothing published yet), MINI_OS_ERR_PERM, or MINI_OS_ERR_CORRUPT.
 */
mini_os_err_t mini_os_topic_peek(mini_os_topic_t* topic, void* out_data);

/**
 * @brief Admin recovery from `MINI_OS_ERR_CORRUPT`: overwrite buffer with @p clean_data (or zero if NULL) and re-sign.
 * @param[in,out] topic Target topic (requires admin/owner authority when permission is enabled).
 * @param[in] clean_data Optional clean state buffer of `topic->msg_size` bytes (NULL zeroes and resets has_data).
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_PERM, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_topic_recover(mini_os_topic_t* topic, const void* clean_data);

/** @brief Read current publish sequence number (`0` before first publish). */
mini_os_err_t mini_os_topic_get_seq(const mini_os_topic_t* topic, mini_os_uint32_t* out_seq);

#endif /* MINI_OS_PERMISSION */

#if defined(__cplusplus)
}
#endif
#endif /* MINI_OS_TOPIC_H */

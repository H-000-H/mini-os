/**
 * @file event.h
 * @author H-000-H
 * @brief Bitmap event object (OR/WHOLE match modes, snapshot consumption, priority-ordered delivery)
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef EVENT_H
#define EVENT_H
#if defined(__cplusplus)
extern "C"
{
#endif
#include <list.h>
#include <memory.h>
#include <mini_config.h>
#include <obj.h>
#include <redef.h>
#include <thread.h>

#if MINI_OS_EVENT

typedef enum mini_os_event_type
{
    MINI_OS_EVENT_WHOLE_TYPE = 0,
    MINI_OS_EVENT_OR_TYPE,
} mini_os_event_type_t;
typedef struct mini_os_event mini_os_event_t;

/**
 * @brief Event object descriptor (per-waiter mask is stored in TCB wait_mask).
 * @details Two bitmaps with separate writers:
 *          - event: trigger/state bitmap. Written by set()/set_isr()/set_all() (and the give
 *            aliases), by clear(), and by wait() when auto-clear is enabled.
 *          - registered_bits: record bitmap, cache of the union of the masks of all parked
 *            takers. Written only by wait() (set before parking, rebuilt on return).
 *          A successful wait consumes every matching bit at once, so a multi-bit set arrives
 *          as a single snapshot. Bit 0 is the highest priority: scan the returned set with
 *          MINI_OS_CTZ to handle events in order.
 * @note With auto-clear disabled the object degrades to a plain state flag word: bits are
 *       retained and repeated waits on the same mask keep succeeding.
 */
struct mini_os_event
{
    mini_os_uint32_t event;           /**< Active 32-bit trigger/state bitmap */
    mini_os_uint32_t registered_bits; /**< Record bitmap: union of parked taker masks */
    mini_os_uint16_t bit_refs[32];    /**< Per-bit waiter reference counts for O(1) wakeup filtering */
    mini_os_list_t   wait_list;       /**< Threads blocked in wait() */
    mini_os_obj_t    obj;             /**< Object lifecycle and reference count */
    mini_os_uint8_t  type;            /**< Match mode value (mini_os_event_type_t) */
    mini_os_bool_t   is_auto_clear;   /**< MINI_OS_TRUE to consume matched bits on a successful wait */
};

/**
 * @brief Allocate and initialize an event object (auto-clear enabled by default).
 * @param[in] bits Initial bitmap.
 * @param[in] type Match mode (MINI_OS_EVENT_WHOLE_TYPE or MINI_OS_EVENT_OR_TYPE).
 * @return Event handle, or MINI_OS_NULL on allocation failure.
 */
mini_os_event_t* mini_os_event_create(mini_os_uint32_t bits, mini_os_event_type_t type);

/**
 * @brief Initialize an event object over caller-provided storage (auto-clear enabled).
 * @param[out] event Caller-provided descriptor storage.
 * @param[in] bits Initial bitmap.
 * @param[in] type Match mode (MINI_OS_EVENT_WHOLE_TYPE or MINI_OS_EVENT_OR_TYPE).
 * @return @p event on success, or MINI_OS_NULL if NULL.
 */
mini_os_event_t* mini_os_event_create_static(mini_os_event_t* event, mini_os_uint32_t bits, mini_os_event_type_t type);

/**
 * @brief Delete a heap-allocated event object.
 * @param[in] event Target event object.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_NOTSUPP (static storage), or
 *         MINI_OS_ERR_REJECT (in-flight calls without kill enabled).
 * @note Reclaimed when the last in-flight call exits. With kill enabled, parked
 *       waiters wake with MINI_OS_ERR_DEAD and clear their wait_mask.
 */
mini_os_err_t mini_os_event_delete(mini_os_event_t* event);

/**
 * @brief Delete a static event object (clears descriptor, never frees).
 * @param[in] event Target event object.
 * @return Same status codes as mini_os_event_delete() (MINI_OS_ERR_NOTSUPP if heap-allocated).
 */
mini_os_err_t mini_os_event_delete_static(mini_os_event_t* event);

/**
 * @brief Allow delete to abort parked waiters with MINI_OS_ERR_DEAD.
 * @param[in,out] event Target event object.
 * @return MINI_OS_OK or MINI_OS_ERR_INVAL.
 */
mini_os_err_t mini_os_event_enable_kill(mini_os_event_t* event);

/**
 * @brief Update the bitmap (WHOLE replaces, OR sets bits) and wake satisfied waiters.
 * @param[in,out] event Target event object.
 * @param[in] bits Bitmap to apply.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_event_set(mini_os_event_t* event, mini_os_uint32_t bits);

/**
 * @brief Update the bitmap from ISR context.
 * @param[in,out] event Target event object.
 * @param[in] bits Bitmap to apply.
 * @return Same status codes as mini_os_event_set().
 * @note Defers context switch; call mini_os_schedule_yield_isr() before exiting the ISR.
 */
mini_os_err_t mini_os_event_set_isr(mini_os_event_t* event, mini_os_uint32_t bits);

/**
 * @brief Apply every bit in the 32-bit event space.
 * @param[in,out] event Target event object.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_event_set_all(mini_os_event_t* event);

/**
 * @brief Read the current bitmap.
 * @param[in] event Target event object.
 * @param[out] bits Receives the current bitmap.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_event_get(mini_os_event_t* event, mini_os_uint32_t* bits);

/**
 * @brief Clear specified bits.
 * @param[in,out] event Target event object.
 * @param[in] bits Bitmask to clear.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_event_clear(mini_os_event_t* event, mini_os_uint32_t bits);

/**
 * @brief Enable or disable automatic consumption of matched bits on a successful wait.
 * @param[in,out] event Target event object.
 * @param[in] is_auto_clear MINI_OS_TRUE to consume matched bits, MINI_OS_FALSE to retain them.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_REJECT.
 */
mini_os_err_t mini_os_event_set_auto_clear(mini_os_event_t* event, mini_os_bool_t is_auto_clear);

/**
 * @brief Wait for bits matching @p mask and consume them.
 * @param[in,out] event Target event object.
 * @param[in] mask Non-zero bitmask to wait for (all bits in WHOLE mode, any bit in OR mode).
 * @param[in] timeout_tick 0 (non-blocking), MINI_OS_WAIT_FOREVER, or max ticks to block.
 * @param[out] out_bits Receives the matched bits (event & mask); never zero on success.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, MINI_OS_ERR_AGAIN (unmatched and timeout 0),
 *         MINI_OS_ERR_TIMEOUT, MINI_OS_ERR_DEAD (deleted while parked), or
 *         MINI_OS_ERR_REJECT (already destroyed).
 * @note One call consumes every matching bit, so a multi-bit set is delivered as one
 *       snapshot; bits outside @p mask stay latched. Scan @p out_bits with MINI_OS_CTZ to
 *       handle the events in priority order (bit 0 highest). While parked, the caller's
 *       mask is published in mini_os_thread::wait_mask and folded into registered_bits.
 */
mini_os_err_t mini_os_event_wait(mini_os_event_t* event, mini_os_uint32_t mask, mini_os_tick_t timeout_tick, mini_os_uint32_t* out_bits);

/* --- Notification-style aliases -------------------------------------------------------
 * Thin wrappers for producers/consumers that think in give/take terms. They target OR-mode
 * objects; on a WHOLE object give() replaces the whole bitmap instead of OR-ing bits. */

/** @brief Trigger bits (non-zero) from task context; alias of mini_os_event_set(). */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_event_give(mini_os_event_t* event, mini_os_uint32_t bits) { return (bits == 0u) ? MINI_OS_ERR_INVAL : mini_os_event_set(event, bits); }

/** @brief Trigger bits (non-zero) from ISR context; alias of mini_os_event_set_isr(). */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_event_give_isr(mini_os_event_t* event, mini_os_uint32_t bits) { return (bits == 0u) ? MINI_OS_ERR_INVAL : mini_os_event_set_isr(event, bits); }

/** @brief Trigger every bit; alias of mini_os_event_set_all(). */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_event_give_all(mini_os_event_t* event) { return mini_os_event_set_all(event); }

/** @brief Consume matching bits; alias of mini_os_event_wait(). */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_event_take(mini_os_event_t* event, mini_os_uint32_t mask, mini_os_tick_t timeout_tick, mini_os_uint32_t* out_bits) { return mini_os_event_wait(event, mask, timeout_tick, out_bits); }

/** @brief Consume every pending bit regardless of mask; alias of mini_os_event_wait() with an all-ones mask. */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_event_take_all(mini_os_event_t* event, mini_os_tick_t timeout_tick, mini_os_uint32_t* out_bits) { return mini_os_event_wait(event, 0xFFFFFFFFu, timeout_tick, out_bits); }

/** @brief Non-blocking consume; alias of mini_os_event_wait() with timeout 0. */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_event_try_take(mini_os_event_t* event, mini_os_uint32_t mask, mini_os_uint32_t* out_bits) { return mini_os_event_wait(event, mask, 0, out_bits); }

#endif /* MINI_OS_EVENT */

#if defined(__cplusplus)
}
#endif

#endif

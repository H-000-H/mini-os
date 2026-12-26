/**
 * @file timer.h
 * @author H-000-H
 * @brief Hardware-tick and software-thread timer API
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIMER_H
#define TIMER_H
#include <list.h>
#include <mini_config.h>
#include <obj.h>
#include <redef.h>
#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_TIMER

typedef void (*mini_os_timer_callback)(void* param);
typedef struct mini_os_timer mini_os_timer_t;
#define MINI_OS_TIMER_FLAG_ONE_SHOT 0x00
#define MINI_OS_TIMER_FLAG_PERIODIC 0x01

#define MINI_OS_TIMER_FLAG_HARD 0x00
#define MINI_OS_TIMER_FLAG_SOFT 0x02

#define MINI_OS_TIMER_FLAG_ACTIVE 0x04
#define MINI_OS_TIMER_FLAG_INACTIVE 0x00

#if MINI_OS_TICK_WHEEL_OPT
#define MINI_OS_TIMER_FLAG_SCATTER 0x08  /**< Auto-scatter initial phase across 1..x ticks */
#define MINI_OS_TIMER_FLAG_DEFER 0x10    /**< Deterministic ISR: defer +1 slot if target bucket exceeds threshold */
#define MINI_OS_TIMER_FLAG_COALESCE 0x20 /**< Tickless power save: snap expiry to nearest existing due point in window */
#endif
#define MINI_OS_TIMER_FLAG_DISPATCH 0x40 /**< Internal: callback currently executing outside timer lock */
#define MINI_OS_TIMER_FLAG_DEAD 0x80     /**< Internal: delete requested; reclaim after dispatch finishes */

/** @brief Timer descriptor. */
typedef struct mini_os_timer
{
    mini_os_list_t         list_node;                            /**< Node in wheel slot or soft-pending queue */
    char                   timer_name[MINI_OS_THREADS_NAME_LEN]; /**< NUL-terminated object name */
    mini_os_timer_callback callback;                             /**< Expiration callback */
    void*                  arg;                                  /**< Opaque argument passed to callback */
    mini_os_tick_t         trigger_tick;                         /**< Period in OS ticks (> 0) */
#if MINI_OS_TICK_WHEEL_OPT
    mini_os_tick_t         init_tick;                            /**< Initial first-shot delay in OS ticks (> 0) */
    mini_os_uint32_t       expire_tick;                          /**< Absolute expiration tick (wrap-safe two's-complement) */
    mini_os_uint16_t       slack_tick;                           /**< Max defer slots (DEFER) or coalescing tolerance ticks (COALESCE) */
    mini_os_uint8_t        wheel_slot;                           /**< Wheel slot index while armed; MINI_OS_TICK_WHEEL if unlinked */
#else
    mini_os_uint32_t       round;                                /**< Remaining wheel revolutions before expiry */
#endif
    mini_os_uint8_t        flag;                                 /**< Bit 0: PERIODIC, bit 1: SOFT, bit 2: ACTIVE, bits 3..5: opt policies */
    mini_os_obj_t          obj;                                  /**< Storage ownership (ref stays 1; never parks callers) */
#if MINI_OS_FIND_BY_NAME
    mini_os_list_t list_name_node; /**< Node in global name registry */
#endif
} mini_os_timer_t;

/**
 * @brief Allocate and initialize a timer (created stopped).
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] cb Expiration callback (non-NULL).
 * @param[in] arg Opaque argument passed to @p cb.
 * @param[in] trigger_tick Period in ticks (> 0).
 * @param[in] trigger_num MINI_OS_TIMER_FLAG_ONE_SHOT or MINI_OS_TIMER_FLAG_PERIODIC.
 * @param[in] trigger_mode MINI_OS_TIMER_FLAG_HARD or MINI_OS_TIMER_FLAG_SOFT.
 * @return Timer handle, or MINI_OS_NULL on invalid arguments or allocation failure.
 * @note HARD callbacks execute in SysTick ISR context and must not block; SOFT callbacks
 *       execute on the timer service thread and may block.
 */
mini_os_timer_t* mini_os_timer_create(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t trigger_tick, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode);

/**
 * @brief Initialize a timer over caller-provided storage (created stopped).
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] cb Expiration callback (non-NULL).
 * @param[in] arg Opaque argument passed to @p cb.
 * @param[in] trigger_tick Period in ticks (> 0).
 * @param[in] trigger_num MINI_OS_TIMER_FLAG_ONE_SHOT or MINI_OS_TIMER_FLAG_PERIODIC.
 * @param[in] trigger_mode MINI_OS_TIMER_FLAG_HARD or MINI_OS_TIMER_FLAG_SOFT.
 * @param[out] timer Caller-provided descriptor storage.
 * @return @p timer on success, or MINI_OS_NULL on invalid arguments.
 * @note See mini_os_timer_create() for HARD vs SOFT callback context rules.
 */
mini_os_timer_t* mini_os_timer_create_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t trigger_tick, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode, mini_os_timer_t* timer);

/**
 * @brief Stop and free a heap-allocated timer.
 * @param[in] timer Target timer.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_NOTSUPP (static storage).
 */
mini_os_err_t mini_os_timer_delete(mini_os_timer_t* timer);

/**
 * @brief Stop and clear a static timer (never frees caller storage).
 * @param[in] timer Target static timer.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_NOTSUPP (heap-allocated).
 */
mini_os_err_t mini_os_timer_delete_static(mini_os_timer_t* timer);

/**
 * @brief Start or restart a timer for its full period from now.
 * @param[in] timer Target timer.
 * @return MINI_OS_OK or MINI_OS_ERR_INVAL.
 * @note First start of a SOFT timer lazily spawns the timer service thread (call from
 *       thread or pre-scheduler main context).
 */
mini_os_err_t mini_os_timer_start(mini_os_timer_t* timer);

/**
 * @brief Stop a timer without destroying its descriptor.
 * @param[in] timer Target timer.
 * @return MINI_OS_OK or MINI_OS_ERR_INVAL.
 */
mini_os_err_t mini_os_timer_stop(mini_os_timer_t* timer);

/**
 * @brief Update a timer's period (immediately re-arms if currently active).
 * @param[in] timer Target timer.
 * @param[in] trigger_tick New period in ticks (> 0).
 * @return MINI_OS_OK or MINI_OS_ERR_INVAL.
 */
mini_os_err_t mini_os_timer_set_trigger_tick(mini_os_timer_t* timer, mini_os_tick_t trigger_tick);

/**
 * @brief Update a timer's callback and argument.
 * @param[in] timer Target timer.
 * @param[in] cb New callback (non-NULL).
 * @param[in] arg Opaque argument passed to @p cb.
 * @return MINI_OS_OK or MINI_OS_ERR_INVAL.
 */
mini_os_err_t mini_os_timer_set_callback(mini_os_timer_t* timer, mini_os_timer_callback cb, void* arg);

/**
 * @brief Advance the timer wheel by one tick and dispatch expired timers (SysTick ISR internal).
 * @note HARD callbacks run inline in ISR context; SOFT timers are queued for the service thread.
 */
void mini_os_timer_tick(void);

#if MINI_OS_TICK_WHEEL_OPT
/**
 * @brief Allocate and initialize a phase-separated timer (distinct init_delay and period, optional 1..scatter_max phase scatter).
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] cb Expiration callback (non-NULL).
 * @param[in] arg Opaque argument passed to @p cb.
 * @param[in] init_delay First-shot delay in ticks (0 uses @p period).
 * @param[in] period Periodic reload interval in ticks (> 0).
 * @param[in] scatter_max If > 0, scatters initial delay across [1 .. min(scatter_max, init_delay)] ticks to break boot-time harmonic alignment.
 * @param[in] trigger_num MINI_OS_TIMER_FLAG_ONE_SHOT or MINI_OS_TIMER_FLAG_PERIODIC.
 * @param[in] trigger_mode MINI_OS_TIMER_FLAG_HARD or MINI_OS_TIMER_FLAG_SOFT.
 * @return Timer handle, or MINI_OS_NULL on invalid arguments or allocation failure.
 */
mini_os_timer_t* mini_os_timer_create_phased(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode);

/** @brief Static-storage counterpart to mini_os_timer_create_phased(). */
mini_os_timer_t* mini_os_timer_create_phased_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode,
                                                    mini_os_timer_t* timer);

/**
 * @brief Policy Branch 1 (Deterministic ISR Latency): create a timer that shifts +1 slot (up to max_defer_slots) when its target bucket exceeds MINI_OS_TIMER_DEFER_THRESHOLD.
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] cb Expiration callback (non-NULL).
 * @param[in] arg Opaque argument passed to @p cb.
 * @param[in] init_delay First-shot delay in ticks (0 uses @p period).
 * @param[in] period Periodic reload interval in ticks (> 0).
 * @param[in] scatter_max Optional startup phase-scatter cap in ticks (0 disables scatter).
 * @param[in] max_defer_slots Max slots (>= 1; 0 defaults to 1) to defer forward when target slot is congested.
 * @param[in] trigger_num MINI_OS_TIMER_FLAG_ONE_SHOT or MINI_OS_TIMER_FLAG_PERIODIC.
 * @param[in] trigger_mode MINI_OS_TIMER_FLAG_HARD or MINI_OS_TIMER_FLAG_SOFT.
 * @return Timer handle, or MINI_OS_NULL on invalid arguments or allocation failure.
 */
mini_os_timer_t* mini_os_timer_create_defer(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint16_t max_defer_slots, mini_os_uint8_t trigger_num,
                                            mini_os_uint8_t trigger_mode);

/** @brief Static-storage counterpart to mini_os_timer_create_defer(). */
mini_os_timer_t* mini_os_timer_create_defer_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint16_t max_defer_slots,
                                                   mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode, mini_os_timer_t* timer);

/**
 * @brief Policy Branch 2 (Ultra-Low-Power Tickless): create a SOFT coalescing timer that snaps its expiration to the nearest existing expiry within [expire, expire + coalesce_window] to reduce MCU wakeups.
 * @param[in] name Object name (MINI_OS_NULL for unnamed).
 * @param[in] cb Expiration callback (non-NULL).
 * @param[in] arg Opaque argument passed to @p cb.
 * @param[in] init_delay First-shot delay in ticks (0 uses @p period).
 * @param[in] period Periodic reload interval in ticks (> 0).
 * @param[in] coalesce_window Maximum upward slack in ticks (> 0) allowed when snapping to an existing scheduled wakeup.
 * @param[in] trigger_num MINI_OS_TIMER_FLAG_ONE_SHOT or MINI_OS_TIMER_FLAG_PERIODIC.
 * @return Timer handle, or MINI_OS_NULL on invalid arguments or allocation failure.
 */
mini_os_timer_t* mini_os_timer_create_coalesce(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t coalesce_window, mini_os_uint8_t trigger_num);

/** @brief Static-storage counterpart to mini_os_timer_create_coalesce(). */
mini_os_timer_t* mini_os_timer_create_coalesce_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t coalesce_window, mini_os_uint8_t trigger_num, mini_os_timer_t* timer);

/**
 * @brief Query ticks remaining until the earliest active timer expires (Tickless Idle support).
 * @return Ticks until nearest timer expiration (0 if due now, MINI_OS_UINT32_MAX if no active timers).
 * @note O(1) when nearest_expire cache is clean; O(popcount(slot_bitmap)) <= 31 lazy rebuild when dirty.
 */
mini_os_uint32_t mini_os_timer_next_expire_delta(void);

/**
 * @brief Advance the timer wheel by @p elapsed_ticks across arbitrary revolutions and dispatch due timers (Tickless wakeup).
 * @param[in] elapsed_ticks Ticks elapsed during low-power sleep.
 */
void mini_os_timer_tick_advance(mini_os_uint32_t elapsed_ticks);
#endif /* MINI_OS_TICK_WHEEL_OPT */

#endif /* MINI_OS_TIMER */

#if defined(__cplusplus)
}
#endif
#endif

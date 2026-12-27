/**
 * @file schedule.h
 * @author H-000-H
 * @brief Kernel scheduler, time wheel, and sync-wait API
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef SCHEDULE_H
#define SCHEDULE_H
#include "minierr.h"
#ifdef __cplusplus
extern "C"
{
#endif
#include <ipi.h>
#include <list.h>
#include <mini_config.h>
#include <port.h>
#include <redef.h>
#include <thread.h>

/** @brief Convert ticks to milliseconds (integer math) */
#define MINI_OS_TICK_TO_MS(ticks) (((mini_os_uint32_t)(ticks) * 1000u) / MINI_OS_DEFAULT_SYSTICK)

/** @brief Convert milliseconds to ticks (integer math) */
#define MINI_OS_MS_TO_TICK(ms) (((mini_os_uint32_t)(ms) * MINI_OS_DEFAULT_SYSTICK) / 1000u)

typedef struct mini_os_cpu_sched mini_os_cpu_sched_t;
/**
 * @brief Per-core private scheduler state (ready queues, time wheel, DL lists)
 */
struct mini_os_cpu_sched
{
    mini_os_uint32_t priority;                             /**< Ready/running bitmap (bit i = priority i non-empty; 0 = highest) */
    mini_os_list_t   ready_running_list[MINI_OS_PRIORITY]; /**< Per-priority ready/running queue heads (running thread stays linked) */
    mini_os_uint32_t runnable_count;                       /**< Number of non-idle READY/RUNNING threads on this core */
    mini_os_uint8_t  current_priority;                     /**< Active priority on this core */
    mini_os_list_t   wheel[MINI_OS_TICK_WHEEL];            /**< Per-core thread time wheel */
#if MINI_OS_TICK_WHEEL_OPT
    mini_os_uint32_t wheel_min_expire[MINI_OS_TICK_WHEEL];
    mini_os_uint32_t wheel_bitmap;
    mini_os_uint32_t wheel_nearest_expire;
    mini_os_bool_t   wheel_nearest_valid;
    mini_os_bool_t   wheel_nearest_dirty;
#endif
#if MINI_OS_THREAD_DEADLINE
    mini_os_list_t   dl_ready_list;                        /**< Runnable DL + promoted threads in EDF order */
    mini_os_list_t   dl_all_list;                          /**< Live DL tasks assigned to this core */
    mini_os_uint64_t dl_this_bw;                           /**< Admitted DL bandwidth sum on this core */
    mini_os_uint64_t dl_running_bw;                        /**< Contending DL bandwidth sum on this core */
#endif
};

extern mini_os_cpu_sched_t g_cpu_sched[MINI_OS_CPU_NUM];
extern mini_os_thread_t*   mini_os_current_threads[MINI_OS_CPU_NUM];

MINI_OS_STATIC_INLINE mini_os_uint32_t mini_os_cpu_id(void)
{
#if MINI_OS_SMP
    mini_os_uint32_t id = mini_os_port_core_id();
    return (id < (mini_os_uint32_t)MINI_OS_CPU_NUM) ? id : 0u;
#else
    return 0u;
#endif
}

MINI_OS_STATIC_INLINE mini_os_cpu_sched_t* mini_os_cpu_sched_current(void) { return &g_cpu_sched[mini_os_cpu_id()]; }

MINI_OS_STATIC_INLINE mini_os_cpu_sched_t* mini_os_cpu_sched_of(const mini_os_thread_t* thread)
{
#if MINI_OS_SMP
    mini_os_uint32_t id = (thread != MINI_OS_NULL) ? (mini_os_uint32_t)thread->core_id : 0u;
    return &g_cpu_sched[(id < (mini_os_uint32_t)MINI_OS_CPU_NUM) ? id : 0u];
#else
    (void)thread;
    return &g_cpu_sched[0];
#endif
}

#define mini_os_current_thread (mini_os_current_threads[mini_os_cpu_id()])

typedef struct mini_os_schedule mini_os_schedule_t;
/**
 * @brief Kernel scheduler state
 */
struct mini_os_schedule
{
    mini_os_tick_t  init_tick;        /**< Initial quantum ticks */
    mini_os_tick_t  remain_tick;      /**< Remaining quantum ticks */
    mini_os_uint8_t init_priority;    /**< Initial priority */
    mini_os_uint8_t current_priority; /**< Active priority */
};

/**
 * @brief Initialize ready queues, time wheel, and DL accounting
 * @return MINI_OS_OK
 * @note Must be called before creating or starting any thread.
 */
mini_os_err_t mini_os_schedule_init(void);

/**
 * @brief Configure exception priorities and trigger the first context switch
 * @return MINI_OS_OK
 */
mini_os_err_t mini_os_schedule_start(void);

/**
 * @brief Configure local exception priorities and start scheduling on a secondary core
 * @return MINI_OS_OK, or MINI_OS_ERR_INVAL if invoked on core 0 or out-of-range core ID
 */
mini_os_err_t mini_os_schedule_start_secondary(void);

/** @brief Return bitmask of CPU cores currently online in the SMP scheduler. */
mini_os_uint32_t mini_os_smp_online_mask(void);

/** @brief Return MINI_OS_TRUE when @p core_id has come online in the scheduler. */
mini_os_bool_t mini_os_smp_is_core_online(mini_os_uint32_t core_id);

/** @brief Broadcast `MINI_OS_IPI_OP_HALT` to other online cores and freeze the local core in WFI. */
void mini_os_smp_panic_halt(void);

/**
 * @brief Attempt to pull one runnable thread from another busy core onto current core (called by Idle)
 * @return MINI_OS_TRUE if a thread was pulled and current core should yield
 */
mini_os_bool_t mini_os_schedule_idle_pull(void);

/**
 * @brief Check if @p core_id needs preemption and trigger PendSV (local) or IPI (remote)
 * @param[in] core_id Target core index
 */
void mini_os_schedule_preempt_core(mini_os_uint32_t core_id);

/**
 * @brief Select the least-loaded core allowed by @p cpu_mask for newly created threads
 * @param[in] cpu_mask Allowed core bitmask
 * @param[in] is_dl    MINI_OS_TRUE when picking for a SCHED_DEADLINE thread
 * @param[in] runtime  DL runtime in ticks (used when @p is_dl is true)
 * @param[in] period   DL period in ticks (used when @p is_dl is true)
 * @return Selected core index
 */
mini_os_uint32_t mini_os_schedule_pick_core(mini_os_uint32_t cpu_mask, mini_os_bool_t is_dl, mini_os_tick_t runtime, mini_os_tick_t period);

/**
 * @brief Move an off-CPU thread to @p dst_core while holding the kernel critical section
 * @param[in] thread         Target thread
 * @param[in] dst_core       Destination core index
 * @param[in] stamp_cooldown Record migration timestamp for anti-pingpong cooldown
 * @return MINI_OS_OK on success, MINI_OS_ERR_BUSY if running or DL cap exceeded, MINI_OS_ERR_INVAL on bad args
 */
mini_os_err_t mini_os_schedule_migrate_locked(mini_os_thread_t* thread, mini_os_uint32_t dst_core, mini_os_bool_t stamp_cooldown);

mini_os_err_t mini_os_schedule_switch_core(mini_os_uint32_t core);
mini_os_err_t mini_os_schedule_switch(void);

/**
 * @brief Trigger an immediate context switch from thread context
 * @return MINI_OS_OK
 * @note Kernel internal; applications should call mini_os_thread_yield().
 */
mini_os_err_t mini_os_schedule_yield(void);

/**
 * @brief Pend a context switch on ISR exit if a higher-ranked thread is ready
 * @return MINI_OS_OK
 * @note Call once at the end of ISRs that wake threads via *_isr APIs. Never blocks
 *       in ISR; under BASEPRI, caller ISR priority must be >= MINI_OS_IRQ_MAX_SYSCALL_PRIORITY.
 */
mini_os_err_t mini_os_schedule_yield_isr(void);

/**
 * @brief Trigger a synchronous context switch from thread context only if a higher-ranked thread is ready
 * @return MINI_OS_OK
 * @note Used after waking waiters so signaling a lower/equal-priority waiter never rotates same-priority peers.
 */
mini_os_err_t mini_os_schedule_preempt(void);

/**
 * @brief Block the current thread in the time wheel for ticks (> 0)
 * @param[in] ticks Delay in ticks (0 or non-thread context returns immediately)
 */
void mini_os_schedule_delay(mini_os_uint32_t ticks);

/**
 * @brief Insert a non-runnable thread into its appropriate ready queue and mark READY
 * @param[in] thread Thread to ready
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL on NULL/already-runnable thread or invalid priority
 */
mini_os_err_t mini_os_add_thread_to_ready_running_list(mini_os_thread_t* thread);

/**
 * @brief Unlink a READY/RUNNING thread from its ready queue
 * @param[in] thread Thread to unlink
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL on NULL/non-runnable thread or invalid priority
 * @note Leaves thread->state unchanged so the caller can set the target state.
 */
mini_os_err_t mini_os_remove_thread_from_ready_running_list(mini_os_thread_t* thread);

/**
 * @brief Unlink a BLOCKED thread from the time wheel
 * @param[in] thread Thread to unlink (must be MINI_OS_THREAD_STATE_BLOCKED)
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL on NULL or non-BLOCKED thread
 * @note Leaves thread->state as BLOCKED for the caller to transition.
 */
mini_os_err_t mini_os_wheel_remove(mini_os_thread_t* thread);

/**
 * @brief Park an unlinked thread in the time wheel and mark BLOCKED
 * @param[in] thread Thread to park
 * @param[in] ticks Delay in ticks (> 0)
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL on NULL thread or 0 ticks
 * @note Caller must hold the IRQ lock.
 */
mini_os_err_t mini_os_wheel_insert(mini_os_thread_t* thread, mini_os_uint32_t ticks);

/**
 * @brief Query remaining ticks for a thread parked in the time wheel
 * @param[in] thread Thread to query
 * @return Remaining ticks, or 0 if not parked in the wheel
 */
mini_os_uint32_t mini_os_wheel_remain(mini_os_thread_t* thread);

/** Wake status codes stored in mini_os_thread_t::wait_status */
#define MINI_OS_SYNC_WAKE_OK ((mini_os_bool_t)1)
#define MINI_OS_SYNC_WAKE_TIMEOUT ((mini_os_bool_t)0)
#define MINI_OS_SYNC_WAKE_DEAD ((mini_os_bool_t) - 1)

/**
 * @brief Atomically park the running thread on a sync wait list (and optional wheel timeout)
 * @param[in] wait_list Sync-object wait list
 * @param[in] wait_mask Expected event bits (0 for non-event objects)
 * @param[in] timeout_tick MINI_OS_WAIT_FOREVER ((mini_os_tick_t)-1) or finite tick timeout (> 0)
 * @param[in] irq_level Saved IRQ state from caller's condition check (consumed/restored here)
 * @param[in] wait_obj Acquired sync object tracked for cleanup if thread is deleted while parked
 * @param[in] wait_storage Backing storage passed to mini_os_obj_release() on forced drop
 * @param[in] wait_size Descriptor size passed to mini_os_obj_release() on forced drop
 * @return MINI_OS_OK if woken by event, MINI_OS_ERR_TIMEOUT on timeout/cancel, MINI_OS_ERR_DEAD on kill, MINI_OS_ERR_INVAL on bad args
 * @note Thread context only. Caller still releases wait_obj normally after this function returns.
 */
mini_os_err_t mini_os_sync_wait_park(mini_os_list_t* wait_list, mini_os_uint32_t wait_mask, mini_os_tick_t timeout_tick, mini_os_irq_t irq_level, mini_os_obj_t* wait_obj, void* wait_storage, mini_os_size_t wait_size);

/** @brief Extended sync_wait_park tracking optional auxiliary heap buffer and reporting whether caller still holds wait_obj reference. */
mini_os_err_t mini_os_sync_wait_park_ex(mini_os_list_t* wait_list, mini_os_uint32_t wait_mask, mini_os_tick_t timeout_tick, mini_os_irq_t irq_level, mini_os_obj_t* wait_obj, void* wait_storage, void* wait_aux_free, mini_os_size_t wait_size,
                                        mini_os_bool_t* out_ref_held);

/**
 * @brief Insert a waiter into a mutex wait list ordered by DL deadline, priority, and EDF (FIFO on ties)
 * @param[in,out] wait_list Target wait list
 * @param[in,out] waiter    Waiter thread (wait_node must be unlinked)
 * @note Caller must hold the target object's wait lock (Level 3).
 */
void mini_os_sync_wait_insert_ranked(mini_os_list_t* wait_list, mini_os_thread_t* waiter);

/**
 * @brief Record an acquired sync-object reference on a TCB about to park
 * @param[in,out] thread Parking thread
 * @param[in] obj Object acquired via mini_os_obj_acquire()
 * @param[in] storage Descriptor storage for reclamation
 * @param[in] size Descriptor size in bytes
 * @note Caller must hold the IRQ lock.
 */
void mini_os_sync_wait_ref_push(mini_os_thread_t* thread, mini_os_obj_t* obj, void* storage, mini_os_size_t size);
void mini_os_sync_wait_ref_push_ex(mini_os_thread_t* thread, mini_os_obj_t* obj, void* storage, void* aux_free, mini_os_size_t size);

/**
 * @brief Pop the most recent in-flight sync-object reference after unparking
 * @param[in,out] thread Unparked thread
 * @return MINI_OS_TRUE if caller still holds the reference; MINI_OS_FALSE if already settled by suspend/delete_static
 * @note Caller must hold the IRQ lock; does not call mini_os_obj_release().
 */
mini_os_bool_t mini_os_sync_wait_ref_pop(mini_os_thread_t* thread);

/** @brief Settle a specific parked object's reference synchronously during static object kill-destroy (caller holds IRQ lock). */
void mini_os_sync_wait_ref_detach(mini_os_thread_t* thread, mini_os_obj_t* obj);

/** @brief Release all in-flight sync-object references of a thread whose wait is canceled by suspend, keeping stack slots aligned (caller holds IRQ lock). */
void mini_os_sync_wait_ref_suspend_release(mini_os_thread_t* thread);

/**
 * @brief Release all recorded in-flight sync-object references of a thread being deleted
 * @param[in,out] thread Thread undergoing deletion
 * @note Caller must hold the IRQ lock.
 */
void mini_os_sync_wait_ref_drop_all(mini_os_thread_t* thread);

/**
 * @brief Unpark one thread from its sync wait list (and time wheel if timed) into ready state
 * @param[in,out] thread Parked thread
 * @param[in] succeeded MINI_OS_TRUE -> park returns MINI_OS_OK; MINI_OS_FALSE -> MINI_OS_ERR_TIMEOUT
 * @note Caller must hold the IRQ lock.
 */
void mini_os_sync_wake_thread(mini_os_thread_t* thread, mini_os_bool_t succeeded);

/**
 * @brief Wake the oldest thread parked on a sync wait list
 * @param[in] wait_list Wait list to inspect
 * @return MINI_OS_TRUE if a waiter was woken
 * @note Caller must hold the object's wait lock.
 */
mini_os_bool_t mini_os_sync_wake_one(mini_os_list_t* wait_list);

/**
 * @brief Wake every thread parked on a sync wait list
 * @param[in] wait_list Wait list to drain
 * @param[in] succeeded Wake status stored on each thread
 * @return MINI_OS_TRUE if at least one thread was woken
 * @note Caller must hold the IRQ lock.
 */
mini_os_bool_t mini_os_sync_wake_all(mini_os_list_t* wait_list, mini_os_bool_t succeeded);

/**
 * @brief Drain and wake every waiter on kill-enabled destroy, detaching static wait refs upfront
 * @note Caller must hold the object's wait lock.
 */
mini_os_bool_t mini_os_sync_kill_wait_list(mini_os_obj_t* obj, mini_os_list_t* wait_list, mini_os_bool_t detach_static, mini_os_bool_t wake_code);

/** @brief Return highest ready priority on @p cpu (lowest bit index), or MINI_OS_PRIORITY if none */
MINI_OS_STATIC_INLINE mini_os_uint8_t mini_os_cpu_highest_priority(const mini_os_cpu_sched_t* cpu)
{
    mini_os_uint32_t group = cpu->priority;

    if (group == 0u)
        return (mini_os_uint8_t)MINI_OS_PRIORITY;
    return (mini_os_uint8_t)MINI_OS_CTZ(group);
}

/** @brief Return highest ready priority on current core (lowest bit index), or MINI_OS_PRIORITY if none */
MINI_OS_STATIC_INLINE mini_os_uint8_t mini_os_get_highest_priority(void)
{
    return mini_os_cpu_highest_priority(mini_os_cpu_sched_current());
}

#if MINI_OS_LONG_TIME
/**
 * @brief Read the 64-bit OS tick count (low 32-bit tick + wrap count)
 * @param[out] tick Low 32 bits of global tick
 * @param[out] overflow Number of 32-bit wrap-arounds
 * @return MINI_OS_OK
 */
mini_os_err_t mini_os_get_tick_long_time(mini_os_uint32_t* tick, mini_os_uint32_t* overflow);
#endif

/**
 * @brief Read the current 32-bit OS tick count
 * @param[out] tick Receives current global tick
 * @return MINI_OS_OK
 */
mini_os_err_t mini_os_get_tick(mini_os_tick_t* tick);

/**
 * @brief Compute ticks remaining until an absolute deadline (wrap-safe)
 * @param[in] deadline Target absolute tick
 * @return Remaining ticks, or 0 if deadline has arrived or passed
 */
mini_os_uint32_t mini_os_tick_until(mini_os_uint32_t deadline);

/** @brief Capture an absolute timeout deadline when timeout_tick is finite and positive. */
MINI_OS_STATIC_INLINE mini_os_uint32_t mini_os_deadline_start(mini_os_tick_t timeout_tick)
{
    mini_os_tick_t now = 0;

    if (timeout_tick <= 0 || timeout_tick == MINI_OS_WAIT_FOREVER)
        return 0u;
    (void)mini_os_get_tick(&now);
    return (mini_os_uint32_t)now + (mini_os_uint32_t)timeout_tick;
}

/** @brief Compute remaining wait ticks toward deadline; returns MINI_OS_FALSE once expired. */
MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_deadline_remain(mini_os_tick_t timeout_tick, mini_os_uint32_t deadline, mini_os_tick_t* out_wait)
{
    if (timeout_tick > 0 && timeout_tick != MINI_OS_WAIT_FOREVER)
    {
        mini_os_uint32_t remain = mini_os_tick_until(deadline);

        if (remain == 0u)
            return MINI_OS_FALSE;
        *out_wait = (mini_os_tick_t)remain;
        return MINI_OS_TRUE;
    }
    *out_wait = timeout_tick;
    return MINI_OS_TRUE;
}

#if MINI_OS_TICK_WHEEL_OPT
/**
 * @brief Fast modulo-31 helper for the 31-slot Mersenne prime (2^5 - 1) time wheel
 * @param[in] x Unsigned 32-bit tick or slot offset
 * @return x % 31u
 * @note Uses O(1) subtraction for x < 62, pure shift-and-add Mersenne bit-folding on Cortex-M0
 *       (avoiding 60-cycle software __aeabi_uidivmod), and reciprocal UMULL on M3/M4/M7.
 */
MINI_OS_STATIC_INLINE mini_os_uint32_t mini_os_wheel_mod31(mini_os_uint32_t x)
{
    if (x < 62u)
        return (x >= 31u) ? (x - 31u) : x;
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    x = (x >> 15) + (x & 0x7FFFu);
    x = (x >> 10) + (x & 0x3FFu);
    x = (x >> 5) + (x & 0x1Fu);
    x = (x >> 5) + (x & 0x1Fu);
    return (x >= 31u) ? (x - 31u) : x;
#else
    return x % 31u;
#endif
}

/**
 * @brief Query ticks until the earliest scheduled kernel wakeup (thread wheel + timer wheel)
 * @return Ticks until nearest expiration (0 if already due, MINI_OS_UINT32_MAX if no timed events)
 * @note Designed for Tickless Idle entry before disabling periodic SysTick and arming LPTIM/RTC.
 *       Uses nearest_expire cache with O(popcount(bitmap)) <= 31 lazy rebuild.
 */
mini_os_uint32_t mini_os_tickless_next_delta(void);

/**
 * @brief Advance kernel time by elapsed_ticks after a Tickless low-power sleep and dispatch due events
 * @param[in] elapsed_ticks Ticks elapsed in hardware low-power timer (handles early, exact, or overslept wakeups)
 */
void mini_os_tickless_step(mini_os_uint32_t elapsed_ticks);

/** @brief Result returned by a board low-power sleep entry hook/callback. */
typedef enum
{
    MINI_OS_LP_SLEEP_FALLBACK = 0, /**< Board hook did not enter deep sleep; run built-in SysTick Tickless WFI */
    MINI_OS_LP_SLEEP_HANDLED  = 1, /**< Board hook slept cleanly and wrote *out_elapsed_ticks */
    MINI_OS_LP_SLEEP_ABORT    = 2  /**< Board vetoed tick suppression; fall back to normal WFI */
} mini_os_lp_sleep_result_t;

/** @brief Optional runtime board low-power sleep hooks (overrides weak defaults when non-NULL). */
typedef struct mini_os_lp_ops
{
    mini_os_lp_sleep_result_t (*enter)(mini_os_uint32_t expected_ticks, mini_os_uint32_t* out_elapsed_ticks, void* param);
    void (*exit)(mini_os_uint32_t elapsed_ticks, void* param);
    void* param;
} mini_os_lp_ops_t;

/** @brief Cumulative counters for single-core Tickless Idle low-power operation. */
typedef struct mini_os_lp_stats
{
    mini_os_uint32_t tickless_entries;  /**< Built-in SysTick Tickless sleeps entered */
    mini_os_uint32_t custom_entries;    /**< Board deep-sleep handler invocations (MINI_OS_LP_SLEEP_HANDLED) */
    mini_os_uint32_t wfi_fallbacks;     /**< Plain WFI loops (wake lock held, abort, or delta < MIN_TICKS) */
    mini_os_uint32_t early_wakeups;     /**< SysTick Tickless sleeps woken early by external/peripheral IRQ */
    mini_os_uint32_t total_slept_ticks; /**< Total kernel ticks compensated via Tickless sleep */
} mini_os_lp_stats_t;

#if MINI_OS_TICKLESS_IDLE
/** @brief Register or clear runtime board low-power sleep callbacks (`MINI_OS_NULL` resets). */
mini_os_err_t mini_os_lp_set_ops(const mini_os_lp_ops_t* ops);

/**
 * @brief Weak board hook invoked before built-in SysTick Tickless sleep (runs with `PRIMASK = 1`).
 * @param[in]  expected_ticks    Ticks until earliest scheduled wakeup (`MINI_OS_UINT32_MAX` if none)
 * @param[out] out_elapsed_ticks Elapsed ticks measured by board timer when returning `MINI_OS_LP_SLEEP_HANDLED`
 * @return Sleep disposition (`FALLBACK`, `HANDLED`, or `ABORT`)
 */
mini_os_lp_sleep_result_t mini_os_lp_enter_sleep(mini_os_uint32_t expected_ticks, mini_os_uint32_t* out_elapsed_ticks);

/**
 * @brief Weak board hook invoked on wakeup after kernel time compensation (`PRIMASK = 1`).
 * @param[in] elapsed_ticks Kernel ticks advanced during this sleep cycle
 */
void mini_os_lp_exit_sleep(mini_os_uint32_t elapsed_ticks);

/** @brief Increment atomic wake-lock count to inhibit Tickless sleep while peripherals/DMA are active (ISR-safe). */
mini_os_err_t mini_os_lp_wake_lock(void);

/** @brief Decrement atomic wake-lock count (ISR-safe). Returns MINI_OS_ERR_INVAL if count is already 0. */
mini_os_err_t mini_os_lp_wake_unlock(void);

/** @brief Return current active wake-lock reference count. */
mini_os_uint32_t mini_os_lp_wake_lock_count(void);

/** @brief Copy cumulative Tickless Idle statistics into @p out_stats. */
mini_os_err_t mini_os_lp_get_stats(mini_os_lp_stats_t* out_stats);

/** @brief Reset cumulative Tickless Idle counters to zero. */
mini_os_err_t mini_os_lp_reset_stats(void);

/** @brief Kernel idle hook entry: perform single-core Tickless low-power sleep cleanly. */
void mini_os_tickless_idle_sleep(void);
#else
MINI_OS_STATIC_INLINE mini_os_err_t    mini_os_lp_wake_lock(void) { return MINI_OS_OK; }
MINI_OS_STATIC_INLINE mini_os_err_t    mini_os_lp_wake_unlock(void) { return MINI_OS_OK; }
MINI_OS_STATIC_INLINE mini_os_uint32_t mini_os_lp_wake_lock_count(void) { return 0u; }
#endif /* MINI_OS_TICKLESS_IDLE */
#endif /* MINI_OS_TICK_WHEEL_OPT */

#if MINI_OS_THREAD_DEADLINE
/**
 * @brief Reserve CBS bandwidth (runtime / period) against the global DL admission cap
 * @param[in] runtime Budget per period in ticks (> 0)
 * @param[in] period Period in ticks (> 0)
 * @return MINI_OS_OK if admitted, MINI_OS_ERR_BUSY if cap (95%) would be exceeded
 */
mini_os_err_t mini_os_dl_bandwidth_reserve(mini_os_tick_t runtime, mini_os_tick_t period);
mini_os_err_t mini_os_dl_bandwidth_reserve_core(mini_os_uint32_t core_id, mini_os_tick_t runtime, mini_os_tick_t period);

/** @brief Register/unregister a DL task in s_dl_all_list for periodic boundary sweeps */
void mini_os_dl_all_list_add(mini_os_thread_t* thread);
void mini_os_dl_all_list_remove(mini_os_thread_t* thread);

/**
 * @brief Release CBS bandwidth previously reserved by mini_os_dl_bandwidth_reserve()
 * @param[in] runtime Admitted budget in ticks
 * @param[in] period Admitted period in ticks
 */
void mini_os_dl_bandwidth_release(mini_os_tick_t runtime, mini_os_tick_t period);
void mini_os_dl_bandwidth_release_core(mini_os_uint32_t core_id, mini_os_tick_t runtime, mini_os_tick_t period);

/**
 * @brief Callback invoked when a DL job misses its deadline
 * @note Runs in SysTick ISR with interrupts masked (or in mini_os_deadline_job_finish() on late finish);
 *       must be non-blocking.
 */
typedef void (*mini_os_dl_miss_hook_t)(mini_os_thread_t* thread, mini_os_tick_t missed_deadline, void* param);

/**
 * @brief Register or clear the global DL deadline-miss callback
 * @param[in] hook Callback, or MINI_OS_NULL to clear
 * @param[in] param Opaque argument passed to hook
 * @return MINI_OS_OK
 */
mini_os_err_t mini_os_dl_miss_hook_set(mini_os_dl_miss_hook_t hook, void* param);

/**
 * @brief Callback invoked from mini_os_deadline_job_finish() in thread context
 */
typedef void (*mini_os_dl_finish_hook_t)(mini_os_thread_t* thread, mini_os_tick_t deadline, void* param);

/**
 * @brief Register or clear the global DL job-finish callback
 * @param[in] hook Callback, or MINI_OS_NULL to clear
 * @param[in] param Opaque argument passed to hook
 * @return MINI_OS_OK
 */
mini_os_err_t mini_os_dl_finish_hook_set(mini_os_dl_finish_hook_t hook, void* param);
#endif /* MINI_OS_THREAD_DEADLINE */

/**
 * @brief Configure and start the SysTick timer (weak override point)
 * @param[in] ticks_per_ms Reload scaling (0 uses 1000 / MINI_OS_DEFAULT_SYSTICK)
 */
void mini_os_systick_init(mini_os_uint32_t ticks_per_ms);

/**
 * @brief SysTick vector handler
 */
void mini_os_systick_handler(void);

#ifdef __cplusplus
}
#endif
#endif

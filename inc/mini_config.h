/**
 * @file mini_config.h
 * @author H-000-H
 * @brief Kernel configuration header (definitions only).
 * @details Every option resolves in three tiers:
 *  1. CONFIG_<NAME>  - Kconfig output (<config.h>)
 *  2. MINI_OS_<NAME> - external build override (-D or parent project)
 *  3. Built-in default
 * @note Feature switches are always defined as 1 or 0; test them with #if, never #ifdef.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MINI_CONFIG_H
#define MINI_CONFIG_H

/* Pull in mini-tree's <config.h> when present (detected via <compiler_compat.h>,
 * which is intentionally omitted here to avoid macro conflicts). */
#if __has_include(<config.h>) && __has_include(<compiler_compat.h>)
#include <config.h>
#endif

/* 1 = nullptr / (void*)0; 0 = integer 0 (default when Kconfig selects OS_MINI_OS). */
#ifdef CONFIG_MINI_OS_NULL_TO_STANDARD
#define MINI_OS_NULL_TO_STANDARD CONFIG_MINI_OS_NULL_TO_STANDARD
#elif defined(KCONFIG_CONFIG_H) && defined(CONFIG_OS_MINI_OS)
#define MINI_OS_NULL_TO_STANDARD 0
#elif defined(MINI_OS_NULL_TO_STANDARD)
/* external override */
#else
#define MINI_OS_NULL_TO_STANDARD 1
#endif

/* Maximum object name lengths (bytes, including terminating NUL). */
#if defined(CONFIG_MINI_OS_THREADS_NAME_LEN)
#define MINI_OS_THREADS_NAME_LEN CONFIG_MINI_OS_THREADS_NAME_LEN
#elif defined(CONFIG_THREADS_NAME_LEN)
#define MINI_OS_THREADS_NAME_LEN CONFIG_THREADS_NAME_LEN
#elif defined(MINI_OS_THREADS_NAME_LEN)
/* external override */
#else
#define MINI_OS_THREADS_NAME_LEN 32
#endif

#if defined(CONFIG_MINI_OS_QUEUE_NAME_LEN)
#define MINI_OS_QUEUE_NAME_LEN CONFIG_MINI_OS_QUEUE_NAME_LEN
#elif defined(CONFIG_QUEUE_NAME_LEN)
#define MINI_OS_QUEUE_NAME_LEN CONFIG_QUEUE_NAME_LEN
#elif defined(MINI_OS_QUEUE_NAME_LEN)
/* external override */
#else
#define MINI_OS_QUEUE_NAME_LEN 32
#endif

#if defined(CONFIG_MINI_OS_SEMAPHORE_NAME_LEN)
#define MINI_OS_SEMAPHORE_NAME_LEN CONFIG_MINI_OS_SEMAPHORE_NAME_LEN
#elif defined(CONFIG_SEMAPHORE_NAME_LEN)
#define MINI_OS_SEMAPHORE_NAME_LEN CONFIG_SEMAPHORE_NAME_LEN
#elif defined(MINI_OS_SEMAPHORE_NAME_LEN)
/* external override */
#else
#define MINI_OS_SEMAPHORE_NAME_LEN 32
#endif

#define MINI_OS_IDLE_THREAD_NAME "idle_thread"

/* Constructor priorities (0..100 reserved by GCC/Clang; hardware probes run before kernel init). */
#define MINI_OS_FPU_ENABLE_CONSTRUCTOR 101     /**< runs first before any FP instruction */
#define MINI_OS_CPU_PROBE_CONSTRUCTOR 102      /**< fails fast on core mismatch */
#define MINI_OS_STACK_SENTINEL_CONSTRUCTOR 103 /**< plants sentinel before threads init */
#define MINI_OS_IDLE_THREAD_CONSTRUCTOR 105
#define MINI_OS_FIND_BY_NAME_CONSTRUCTOR 110
#define MINI_OS_SEMAPHORE_REGISTRY_CONSTRUCTOR 111
#define MINI_OS_MUTEX_REGISTRY_CONSTRUCTOR 112
#define MINI_OS_TIMER_DESTRUCTOR 113           /**< timer module init constructor priority */

/**
 * @brief Soft-timer service thread configuration.
 * @note Runs at MINI_OS_PRIORITY - 2 (one step above idle so priority-based lookups
 *       never hit the idle loop, yet still below application work) and spawns lazily
 *       on the first SOFT timer start once the scheduler is running.
 *       Stack size must be >= MINI_OS_THREAD_MIN_STACK_SIZE and 8-byte aligned.
 */
#define MINI_OS_TIMER_THREAD_NAME "timer_thread"
#ifdef CONFIG_MINI_OS_TIMER_THREAD_PRIORITY
#define MINI_OS_TIMER_THREAD_PRIORITY CONFIG_MINI_OS_TIMER_THREAD_PRIORITY
#elif defined(MINI_OS_TIMER_THREAD_PRIORITY)
/* external override */
#else
#define MINI_OS_TIMER_THREAD_PRIORITY (MINI_OS_PRIORITY - 2)
#endif
#ifdef CONFIG_MINI_OS_TIMER_THREAD_STACK_SIZE
#define MINI_OS_TIMER_THREAD_STACK_SIZE CONFIG_MINI_OS_TIMER_THREAD_STACK_SIZE
#elif defined(MINI_OS_TIMER_THREAD_STACK_SIZE)
/* external override */
#else
#define MINI_OS_TIMER_THREAD_STACK_SIZE 512
#endif

/* Software timer module (0 = disabled: omits timer API and SysTick timer hook). */
#ifdef CONFIG_MINI_OS_TIMER
#define MINI_OS_TIMER CONFIG_MINI_OS_TIMER
#elif defined(MINI_OS_TIMER)
/* external override */
#else
#define MINI_OS_TIMER 0
#endif

/* MSP + per-thread PSP stack-overflow check: plants MINI_OS_STACK_MAGIC at
 * __mini_os_heap_end (the heap/MSP boundary) and at the lowest word of every
 * thread stack, verifying them on context switch and every idle-loop pass. */
#ifdef CONFIG_MINI_OS_STACK_OVERFLOW_CHECK
#define MINI_OS_STACK_OVERFLOW_CHECK CONFIG_MINI_OS_STACK_OVERFLOW_CHECK
#elif defined(MINI_OS_STACK_OVERFLOW_CHECK)
/* external override */
#else
#define MINI_OS_STACK_OVERFLOW_CHECK 0
#endif

#ifdef CONFIG_MINI_OS_STACK_MAGIC
#define MINI_OS_STACK_MAGIC CONFIG_MINI_OS_STACK_MAGIC
#elif defined(MINI_OS_STACK_MAGIC)
/* external override */
#else
#define MINI_OS_STACK_MAGIC 0x060815u
#endif

#if defined(CONFIG_MINI_OS_SLAB_CHECK_SIZE)
#define MINI_OS_SLAB_CHECK_SIZE CONFIG_MINI_OS_SLAB_CHECK_SIZE
#elif defined(CONFIG_MINI_EXECUTION_SLAB_CHECK_SIZE)
#define MINI_OS_SLAB_CHECK_SIZE CONFIG_MINI_EXECUTION_SLAB_CHECK_SIZE
#elif defined(MINI_OS_SLAB_CHECK_SIZE)
/* external override */
#else
#define MINI_OS_SLAB_CHECK_SIZE 0 /**< 0 = disabled */
#endif

/* On-demand heap/pool/slab physical-chain integrity verification & tail canary (`0` = compiled out). */
#ifdef CONFIG_MINI_OS_MEM_DEBUG
#define MINI_OS_MEM_DEBUG CONFIG_MINI_OS_MEM_DEBUG
#elif defined(MINI_OS_MEM_DEBUG)
/* external override */
#else
#define MINI_OS_MEM_DEBUG 0
#endif

#ifdef CONFIG_MINI_OS_MEM_DEBUG_TAIL
#define MINI_OS_MEM_DEBUG_TAIL CONFIG_MINI_OS_MEM_DEBUG_TAIL
#elif defined(MINI_OS_MEM_DEBUG_TAIL)
/* external override */
#else
#define MINI_OS_MEM_DEBUG_TAIL MINI_OS_MEM_DEBUG
#endif

/* Allocation caller-trace & leak tracking table (`0` = zero .bss/.text overhead). */
#ifdef CONFIG_MINI_OS_MEM_TRACE
#define MINI_OS_MEM_TRACE CONFIG_MINI_OS_MEM_TRACE
#elif defined(MINI_OS_MEM_TRACE)
/* external override */
#else
#define MINI_OS_MEM_TRACE 0
#endif

#ifdef CONFIG_MINI_OS_MEM_TRACE_CAP
#define MINI_OS_MEM_TRACE_CAP CONFIG_MINI_OS_MEM_TRACE_CAP
#elif defined(MINI_OS_MEM_TRACE_CAP)
/* external override */
#else
#define MINI_OS_MEM_TRACE_CAP 128u
#endif

#ifdef CONFIG_MINI_OS_MEM_TRACE_DEPTH
#define MINI_OS_MEM_TRACE_DEPTH CONFIG_MINI_OS_MEM_TRACE_DEPTH
#elif defined(MINI_OS_MEM_TRACE_DEPTH)
/* external override */
#else
#define MINI_OS_MEM_TRACE_DEPTH 4u
#endif

#ifdef CONFIG_MINI_OS_MEM_TRACE_FLASH_SIZE
#define MINI_OS_MEM_TRACE_FLASH_SIZE CONFIG_MINI_OS_MEM_TRACE_FLASH_SIZE
#elif defined(MINI_OS_MEM_TRACE_FLASH_SIZE)
/* external override */
#else
#define MINI_OS_MEM_TRACE_FLASH_SIZE 0u /**< Optional code span from MINI_OS_MPU_FLASH_BASE for Thumb BL/BLX verify */
#endif

/* Priority levels (multiple of 8, <= 32; 0 = highest, MINI_OS_PRIORITY - 1 = idle). */
#ifdef CONFIG_MINI_OS_PRIORITY
#define MINI_OS_PRIORITY CONFIG_MINI_OS_PRIORITY
#elif defined(MINI_OS_PRIORITY)
/* external override */
#else
#define MINI_OS_PRIORITY 32
#endif

#ifdef CONFIG_MINI_OS_THREAD_MIN_STACK_SIZE
#define MINI_OS_THREAD_MIN_STACK_SIZE CONFIG_MINI_OS_THREAD_MIN_STACK_SIZE
#elif defined(MINI_OS_THREAD_MIN_STACK_SIZE)
/* external override */
#else
#define MINI_OS_THREAD_MIN_STACK_SIZE 256
#endif

/**
 * @brief Enable thread detach/join support (adds corpse-tracking fields to every TCB).
 * @note Controls detach and join together: join pins the terminated TCB until its
 *       return value is collected; detached threads are reaped immediately by idle.
 */
#ifdef CONFIG_MINI_OS_THREAD_DETACH
#define MINI_OS_THREAD_DETACH CONFIG_MINI_OS_THREAD_DETACH
#elif defined(MINI_OS_THREAD_DETACH)
/* external override */
#else
#define MINI_OS_THREAD_DETACH 0
#endif

/* Number of 32-bit ready-bitmap words. */
#ifdef CONFIG_MINI_OS_PRIORITY
#define MINI_OS_PRIORITY_NUM (CONFIG_MINI_OS_PRIORITY / 32)
#elif defined(MINI_OS_PRIORITY_NUM)
/* external override */
#else
#define MINI_OS_PRIORITY_NUM (MINI_OS_PRIORITY / 32)
#endif

/* Sub-groups per priority (time-slice granularity). */
#ifdef CONFIG_MINI_OS_SAME_PRIORITY
#define MINI_OS_SAME_PRIORITY CONFIG_MINI_OS_SAME_PRIORITY
#elif defined(MINI_OS_SAME_PRIORITY)
/* external override */
#else
#define MINI_OS_SAME_PRIORITY (MINI_OS_PRIORITY / 8)
#endif

/* Numeric architecture IDs used by preprocessor #if checks (including port.S). */
#define MINI_OS_ARCH_M0 0
#define MINI_OS_ARCH_M3 1
#define MINI_OS_ARCH_M4 2
#define MINI_OS_ARCH_M7 3

#ifdef CONFIG_ARCH
#define MINI_OS_ARCH CONFIG_ARCH
#elif defined(MINI_OS_ARCH)
/* external override */
#else
#define MINI_OS_ARCH MINI_OS_ARCH_M4
#endif

/* Per-core constants derived from MINI_OS_ARCH (shared with port.S). */
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
#define MINI_OS_NVIC_PRIO_BITS 2
#define MINI_OS_ARCH_HAS_FPU 0
#elif MINI_OS_ARCH == MINI_OS_ARCH_M3
#define MINI_OS_NVIC_PRIO_BITS 4
#define MINI_OS_ARCH_HAS_FPU 0
#elif MINI_OS_ARCH == MINI_OS_ARCH_M4
#define MINI_OS_NVIC_PRIO_BITS 4
#define MINI_OS_ARCH_HAS_FPU 1
#elif MINI_OS_ARCH == MINI_OS_ARCH_M7
#define MINI_OS_NVIC_PRIO_BITS 4
#define MINI_OS_ARCH_HAS_FPU 1
/* L1 D-cache maintenance flags for mini_os_dcache_ops. */
#define MINI_OS_CACHE_FLUSH (1 << 0)      /**< clean dirty lines to memory */
#define MINI_OS_CACHE_INVALIDATE (1 << 1) /**< discard cached lines */
#define MINI_OS_CACHE_LINESIZE 32u
#else
#error "unsupported MINI_OS_ARCH value"
#endif

/* Critical-section IRQ masking: undefined = mask all IRQs via PRIMASK; defined
 * (M3/M4/M7 only) = mask NVIC priorities >= MINI_OS_IRQ_MAX_SYSCALL_PRIORITY via
 * BASEPRI, leaving numerically lower (more urgent) interrupts unmasked. */
#ifdef CONFIG_MINI_OS_IRQ_MAX_SYSCALL_PRIORITY
#define MINI_OS_IRQ_MAX_SYSCALL_PRIORITY CONFIG_MINI_OS_IRQ_MAX_SYSCALL_PRIORITY
#elif defined(MINI_OS_IRQ_MAX_SYSCALL_PRIORITY)
/* external override */
#else
/* default: mask all interrupts via PRIMASK */
#endif

#if defined(MINI_OS_IRQ_MAX_SYSCALL_PRIORITY)
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
#error "MINI_OS_IRQ_MAX_SYSCALL_PRIORITY: Cortex-M0 has no BASEPRI hardware, remove it"
#endif
#if MINI_OS_IRQ_MAX_SYSCALL_PRIORITY == 0
#error "MINI_OS_IRQ_MAX_SYSCALL_PRIORITY must be non-zero (0 would mask nothing)"
#endif
#if MINI_OS_IRQ_MAX_SYSCALL_PRIORITY >= (1 << MINI_OS_NVIC_PRIO_BITS)
#error "MINI_OS_IRQ_MAX_SYSCALL_PRIORITY exceeds the NVIC priority range"
#endif
#define MINI_OS_IRQ_USE_BASEPRI 1

/* Shift priority number into the upper implemented bits of the 8-bit BASEPRI field. */
#define MINI_OS_IRQ_BASEPRI_THRESHOLD ((MINI_OS_IRQ_MAX_SYSCALL_PRIORITY) << (8u - MINI_OS_NVIC_PRIO_BITS))
#else
#define MINI_OS_IRQ_USE_BASEPRI 0
#endif

/* Lazy FPU s16-s31 context save/restore in PendSV (M4/M7; adds a flag word per frame). */
#define MINI_OS_NO_FPU 0
#define MINI_OS_FPU 1
#ifdef CONFIG_MINI_OS_USE_FPU
#define MINI_OS_USE_FPU CONFIG_MINI_OS_USE_FPU
#elif defined(MINI_OS_USE_FPU)
/* external override */
#else
#define MINI_OS_USE_FPU MINI_OS_NO_FPU
#endif

#define MINI_OS_CONTROL_REGISTER_MSP_PRIVILEGE 0u
#define MINI_OS_CONTROL_REGISTER_MSP_USER 1u
#define MINI_OS_CONTROL_REGISTER_PSP_PRIVILEGE 2u
#define MINI_OS_CONTROL_REGISTER_PSP_USER 3u
#define MINI_OS_NONE_THREAD_TO_RESTORE 0u /**< marker: no outgoing thread on first switch */

/* Prime-slot sorted expire-tick time wheel optimization:
 *  1 = 31-slot Mersenne prime wheel (2^5 - 1) with 31-bit occupancy bitmap,
 *      per-slot min-expire cache, ascending expire_tick early-exit (zero round-- writes),
 *      startup phase scattering, DEFER/COALESCE policies, and Tickless nearest_expire cache.
 *  0 = classic power-of-2 slot wheel with O(1) tail insert and per-revolution round countdown. */
#ifdef CONFIG_MINI_OS_TICK_WHEEL_OPT
#define MINI_OS_TICK_WHEEL_OPT CONFIG_MINI_OS_TICK_WHEEL_OPT
#elif defined(MINI_OS_TICK_WHEEL_OPT)
/* external override */
#else
#define MINI_OS_TICK_WHEEL_OPT 1
#endif

/* Time-wheel slot count: fixed at 31 (Mersenne prime 2^5 - 1, fits single 32-bit bitmap)
 * when MINI_OS_TICK_WHEEL_OPT=1; configurable power of 2 (default 32) when MINI_OS_TICK_WHEEL_OPT=0. */
#if MINI_OS_TICK_WHEEL_OPT
#define MINI_OS_TICK_WHEEL 31u
#elif defined(CONFIG_MINI_OS_TICK_WHEEL)
#define MINI_OS_TICK_WHEEL CONFIG_MINI_OS_TICK_WHEEL
#elif defined(MINI_OS_TICK_WHEEL)
/* external override */
#else
#define MINI_OS_TICK_WHEEL 32u
#endif

#define MINI_OS_TICK_WHEEL_MASK (MINI_OS_TICK_WHEEL - 1)

#if MINI_OS_TICK_WHEEL_OPT
/* Bucket node count threshold above which MINI_OS_TIMER_FLAG_DEFER shifts +1 slot. */
#ifdef CONFIG_MINI_OS_TIMER_DEFER_THRESHOLD
#define MINI_OS_TIMER_DEFER_THRESHOLD CONFIG_MINI_OS_TIMER_DEFER_THRESHOLD
#elif defined(MINI_OS_TIMER_DEFER_THRESHOLD)
/* external override */
#else
#define MINI_OS_TIMER_DEFER_THRESHOLD 4u
#endif

/* Default max startup phase-scatter window in ticks (1 .. MINI_OS_TIMER_SCATTER_MAX). */
#ifdef CONFIG_MINI_OS_TIMER_SCATTER_MAX
#define MINI_OS_TIMER_SCATTER_MAX CONFIG_MINI_OS_TIMER_SCATTER_MAX
#elif defined(MINI_OS_TIMER_SCATTER_MAX)
/* external override */
#else
#define MINI_OS_TIMER_SCATTER_MAX 31u
#endif
#endif /* MINI_OS_TICK_WHEEL_OPT */

/* Single-core automatic Tickless Idle low-power sleep (0 = plain WFI, 1 = automatic Tickless sleep).
 * Requires MINI_OS_SMP == 0 and MINI_OS_TICK_WHEEL_OPT == 1. */
#ifdef CONFIG_MINI_OS_TICKLESS_IDLE
#define MINI_OS_TICKLESS_IDLE CONFIG_MINI_OS_TICKLESS_IDLE
#elif defined(MINI_OS_TICKLESS_IDLE)
/* external override */
#else
#define MINI_OS_TICKLESS_IDLE 0
#endif

/* Minimum expected idle ticks required before entering Tickless sleep (must be >= 2). */
#ifdef CONFIG_MINI_OS_TICKLESS_MIN_TICKS
#define MINI_OS_TICKLESS_MIN_TICKS CONFIG_MINI_OS_TICKLESS_MIN_TICKS
#elif defined(MINI_OS_TICKLESS_MIN_TICKS)
/* external override */
#else
#define MINI_OS_TICKLESS_MIN_TICKS 2u
#endif

/* Optional software ceiling on a single Tickless sleep span (0 = auto hardware maximum). */
#ifdef CONFIG_MINI_OS_TICKLESS_MAX_TICKS
#define MINI_OS_TICKLESS_MAX_TICKS CONFIG_MINI_OS_TICKLESS_MAX_TICKS
#elif defined(MINI_OS_TICKLESS_MAX_TICKS)
/* external override */
#else
#define MINI_OS_TICKLESS_MAX_TICKS 0u
#endif

/* Optional fixed CPU cycle compensation when pausing/reprogramming SysTick across sleep. */
#ifdef CONFIG_MINI_OS_TICKLESS_STOP_COMP_CYCLES
#define MINI_OS_TICKLESS_STOP_COMP_CYCLES CONFIG_MINI_OS_TICKLESS_STOP_COMP_CYCLES
#elif defined(MINI_OS_TICKLESS_STOP_COMP_CYCLES)
/* external override */
#else
#define MINI_OS_TICKLESS_STOP_COMP_CYCLES 0u
#endif

/* 64-bit tick counting via 32-bit wrap-around counter (enables mini_os_get_tick_long_time()). */
#ifdef CONFIG_MINI_OS_LONG_TIME
#define MINI_OS_LONG_TIME CONFIG_MINI_OS_LONG_TIME
#elif defined(MINI_OS_LONG_TIME)
/* external override */
#else
#define MINI_OS_LONG_TIME 0
#endif

/* OS tick frequency in Hz (default 1000 = 1 ms per tick). */
#ifdef CONFIG_MINI_OS_DEFAULT_SYSTICK
#define MINI_OS_DEFAULT_SYSTICK CONFIG_MINI_OS_DEFAULT_SYSTICK
#elif defined(MINI_OS_DEFAULT_SYSTICK)
/* external override */
#else
#define MINI_OS_DEFAULT_SYSTICK 1000u
#endif

/* CPU clock in Hz used to compute the SysTick reload value. */
#ifdef CONFIG_MINI_OS_CPU_CLOCK_HZ
#define MINI_OS_CPU_CLOCK_HZ CONFIG_MINI_OS_CPU_CLOCK_HZ
#elif defined(MINI_OS_CPU_CLOCK_HZ)
/* external override */
#else
#define MINI_OS_CPU_CLOCK_HZ 72000000u
#endif

/* SMP multi-core support (0 = single-core, 1 = SMP spinlock critical section + per-core hooks). */
#ifdef CONFIG_MINI_OS_SMP
#define MINI_OS_SMP CONFIG_MINI_OS_SMP
#elif defined(MINI_OS_SMP)
/* external override */
#else
#define MINI_OS_SMP 0
#endif

#if MINI_OS_TICKLESS_IDLE
#if MINI_OS_SMP
#error "MINI_OS_TICKLESS_IDLE: single-core tickless sleep requires MINI_OS_SMP == 0"
#endif
#if !MINI_OS_TICK_WHEEL_OPT
#error "MINI_OS_TICKLESS_IDLE: requires MINI_OS_TICK_WHEEL_OPT == 1"
#endif
#endif

#ifdef CONFIG_MINI_OS_CPU_NUM
#define MINI_OS_CPU_NUM CONFIG_MINI_OS_CPU_NUM
#elif defined(MINI_OS_CPU_NUM)
/* external override */
#elif MINI_OS_SMP
#define MINI_OS_CPU_NUM 2
#else
#define MINI_OS_CPU_NUM 1
#endif

/* Round-robin time slicing among equal-priority NORMAL threads (enabled by default on SMP). */
#ifdef CONFIG_MINI_OS_TIME_SLICE
#define MINI_OS_TIME_SLICE CONFIG_MINI_OS_TIME_SLICE
#elif defined(MINI_OS_TIME_SLICE)
/* external override */
#elif MINI_OS_SMP
#define MINI_OS_TIME_SLICE 1
#else
#define MINI_OS_TIME_SLICE 0
#endif

/* Uniform default per-thread quantum in ticks (0 = FIFO/no rotation unless set per thread).
 * Defaults to 5 ticks across all non-idle priorities when MINI_OS_SMP == 1. */
#ifdef CONFIG_MINI_OS_DEFAULT_TIME_SLICE
#define MINI_OS_DEFAULT_TIME_SLICE CONFIG_MINI_OS_DEFAULT_TIME_SLICE
#elif defined(MINI_OS_DEFAULT_TIME_SLICE)
/* external override */
#elif MINI_OS_SMP
#define MINI_OS_DEFAULT_TIME_SLICE 5u
#else
#define MINI_OS_DEFAULT_TIME_SLICE 0
#endif

/* Idle stack size (>= MINI_OS_THREAD_MIN_STACK_SIZE; defaults to 512 when Tickless
 * Idle runs time-wheel/deadline/timer advance and deep-sleep hooks on idle stack). */
#ifdef CONFIG_MINI_OS_DEFAULT_IDLE_STACK_SIZE
#define MINI_OS_DEFAULT_IDLE_STACK_SIZE CONFIG_MINI_OS_DEFAULT_IDLE_STACK_SIZE
#elif defined(MINI_OS_DEFAULT_IDLE_STACK_SIZE)
/* external override */
#elif MINI_OS_TICKLESS_IDLE
#define MINI_OS_DEFAULT_IDLE_STACK_SIZE 512
#else
#define MINI_OS_DEFAULT_IDLE_STACK_SIZE 256
#endif

/* Object lookup registries by name (threads, semaphores, mutexes). */
#ifdef CONFIG_MINI_OS_FIND_BY_NAME
#define MINI_OS_FIND_BY_NAME CONFIG_MINI_OS_FIND_BY_NAME
#elif defined(MINI_OS_FIND_BY_NAME)
/* external override */
#else
#define MINI_OS_FIND_BY_NAME 0
#endif

/* 32-bit event groups. */
#ifdef CONFIG_MINI_OS_EVENT
#define MINI_OS_EVENT CONFIG_MINI_OS_EVENT
#elif defined(MINI_OS_EVENT)
/* external override */
#else
#define MINI_OS_EVENT 0
#endif

/* Max mutex priority-inheritance propagation depth (also bounds wait cycles). */
#ifdef CONFIG_MINI_OS_MUTEX_PI_CHAIN_MAX
#define MINI_OS_MUTEX_PI_CHAIN_MAX CONFIG_MINI_OS_MUTEX_PI_CHAIN_MAX
#elif defined(MINI_OS_MUTEX_PI_CHAIN_MAX)
/* external override */
#else
#define MINI_OS_MUTEX_PI_CHAIN_MAX 8u
#endif

/* Ticks after an automatic Push/Pull migration during which auto re-migration is blocked (0 = off). */
#ifdef CONFIG_MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS
#define MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS CONFIG_MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS
#elif defined(MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS)
/* external override */
#else
#define MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS 2u
#endif

/* Minimum admitted DL bandwidth (%) on a core before SCHED_DEADLINE auto-migration is allowed (100 = disable). */
#ifdef CONFIG_MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT
#define MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT CONFIG_MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT
#elif defined(MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT)
/* external override */
#else
#define MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT 50u
#endif

/* Initialize per-core SysTick on secondary cores during mini_os_schedule_start_secondary() (1 = local SysTick, 0 = primary IPI tick). */
#ifdef CONFIG_MINI_OS_SMP_PER_CORE_SYSTICK
#define MINI_OS_SMP_PER_CORE_SYSTICK CONFIG_MINI_OS_SMP_PER_CORE_SYSTICK
#elif defined(MINI_OS_SMP_PER_CORE_SYSTICK)
/* external override */
#else
#define MINI_OS_SMP_PER_CORE_SYSTICK 1
#endif

/* Hardware D-cache coherency across SMP cores (1 = coherent or non-M7, 0 = explicit M7 D-cache clean/invalidate on cross-core handoff). */
#ifdef CONFIG_MINI_OS_SMP_CACHE_COHERENT
#define MINI_OS_SMP_CACHE_COHERENT CONFIG_MINI_OS_SMP_CACHE_COHERENT
#elif defined(MINI_OS_SMP_CACHE_COHERENT)
/* external override */
#else
#define MINI_OS_SMP_CACHE_COHERENT 1
#endif

/* Power-of-2 static spinlock stripe count for sync object waitlists / ACLs in SMP mode. */
#ifdef CONFIG_MINI_OS_WAIT_LOCK_BUCKETS
#define MINI_OS_WAIT_LOCK_BUCKETS CONFIG_MINI_OS_WAIT_LOCK_BUCKETS
#elif defined(MINI_OS_WAIT_LOCK_BUCKETS)
/* external override */
#else
#define MINI_OS_WAIT_LOCK_BUCKETS 16u
#endif

/* Per-core lock-free MPSC interrupt bottom-half workqueue (0 = disabled, 1 = enabled). */
#if defined(CONFIG_MINI_OS_WORKQUEUE)
#define MINI_OS_WORKQUEUE CONFIG_MINI_OS_WORKQUEUE
#elif defined(CONFIG_OS_MINI_OS) && defined(CONFIG_BH_WORK_QUEUE)
#define MINI_OS_WORKQUEUE CONFIG_BH_WORK_QUEUE
#elif defined(MINI_OS_WORKQUEUE)
/* external override */
#else
#define MINI_OS_WORKQUEUE 0
#endif

#if defined(CONFIG_MINI_OS_WORKQUEUE_PRIO_LEVELS)
#define MINI_OS_WORKQUEUE_PRIO_LEVELS CONFIG_MINI_OS_WORKQUEUE_PRIO_LEVELS
#elif defined(CONFIG_BH_WORK_QUEUE_PRIO_LEVELS)
#define MINI_OS_WORKQUEUE_PRIO_LEVELS CONFIG_BH_WORK_QUEUE_PRIO_LEVELS
#elif defined(MINI_OS_WORKQUEUE_PRIO_LEVELS)
/* external override */
#else
#define MINI_OS_WORKQUEUE_PRIO_LEVELS 8u
#endif

#if defined(CONFIG_MINI_OS_WORKQUEUE_TASK_STACK_SIZE)
#define MINI_OS_WORKQUEUE_TASK_STACK_SIZE CONFIG_MINI_OS_WORKQUEUE_TASK_STACK_SIZE
#elif defined(CONFIG_BH_WORK_QUEUE_TASK_STACK_SIZE)
#define MINI_OS_WORKQUEUE_TASK_STACK_SIZE CONFIG_BH_WORK_QUEUE_TASK_STACK_SIZE
#elif defined(MINI_OS_WORKQUEUE_TASK_STACK_SIZE)
/* external override */
#else
#define MINI_OS_WORKQUEUE_TASK_STACK_SIZE 2048u
#endif

#if defined(CONFIG_MINI_OS_WORKQUEUE_TASK_PRIORITY)
#define MINI_OS_WORKQUEUE_TASK_PRIORITY CONFIG_MINI_OS_WORKQUEUE_TASK_PRIORITY
#elif defined(CONFIG_BH_WORK_QUEUE_TASK_PRIO)
#define MINI_OS_WORKQUEUE_TASK_PRIORITY CONFIG_BH_WORK_QUEUE_TASK_PRIO
#elif defined(MINI_OS_WORKQUEUE_TASK_PRIORITY)
/* external override */
#else
#define MINI_OS_WORKQUEUE_TASK_PRIORITY 1u
#endif

/* Same-priority earliest-deadline-first ordering. */
#ifdef CONFIG_MINI_OS_THREAD_EDF
#define MINI_OS_THREAD_EDF CONFIG_MINI_OS_THREAD_EDF
#elif defined(MINI_OS_THREAD_EDF)
/* external override */
#else
#define MINI_OS_THREAD_EDF 0
#endif

/* Global SCHED_DEADLINE class (EDF + CBS + GRUB reclaiming). */
#ifdef CONFIG_MINI_OS_THREAD_DEADLINE
#define MINI_OS_THREAD_DEADLINE CONFIG_MINI_OS_THREAD_DEADLINE
#elif defined(MINI_OS_THREAD_DEADLINE)
/* external override */
#else
#define MINI_OS_THREAD_DEADLINE 0
#endif

/* Permission whitelist, global integrity hook, topic pub-sub IPC, and zero-copy mbox IPC. */
#ifdef CONFIG_MINI_OS_PERMISSION
#define MINI_OS_PERMISSION CONFIG_MINI_OS_PERMISSION
#elif defined(MINI_OS_PERMISSION)
/* external override */
#else
#define MINI_OS_PERMISSION 0
#endif

#ifdef CONFIG_MINI_OS_TOPIC_NAME_LEN
#define MINI_OS_TOPIC_NAME_LEN CONFIG_MINI_OS_TOPIC_NAME_LEN
#elif defined(MINI_OS_TOPIC_NAME_LEN)
/* external override */
#else
#define MINI_OS_TOPIC_NAME_LEN 32
#endif

#ifdef CONFIG_MINI_OS_MBOX_NAME_LEN
#define MINI_OS_MBOX_NAME_LEN CONFIG_MINI_OS_MBOX_NAME_LEN
#elif defined(MINI_OS_MBOX_NAME_LEN)
/* external override */
#else
#define MINI_OS_MBOX_NAME_LEN 32
#endif

/* Digest buffer capacity in bytes for the global integrity verify hook (32 fits up to SHA-256). */
#ifdef CONFIG_MINI_OS_PERMISSION_DIGEST_SIZE
#define MINI_OS_PERMISSION_DIGEST_SIZE CONFIG_MINI_OS_PERMISSION_DIGEST_SIZE
#elif defined(MINI_OS_PERMISSION_DIGEST_SIZE)
/* external override */
#else
#define MINI_OS_PERMISSION_DIGEST_SIZE 32u
#endif

/* Optional section/alignment attributes for future hardware MPU integration. */
#ifndef MINI_OS_PERMISSION_SECTION
#define MINI_OS_PERMISSION_SECTION
#endif
#ifndef MINI_OS_PERMISSION_ALIGN
#define MINI_OS_PERMISSION_ALIGN 8u
#endif

/* Hardware ARMv7-M MPU + unprivileged thread sandbox + SVC gate + MemManage isolation (M3/M4/M7 only). */
#ifdef CONFIG_MINI_OS_MPU
#define MINI_OS_MPU CONFIG_MINI_OS_MPU
#elif defined(MINI_OS_MPU)
/* external override */
#else
#define MINI_OS_MPU 0
#endif

#if MINI_OS_MPU
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
#error "MINI_OS_MPU: Cortex-M0/M0+ has no ARMv7-M MPU; use MINI_OS_PERMISSION software mode"
#endif
#endif

#ifdef CONFIG_MINI_OS_MPU_REGION_SLOTS
#define MINI_OS_MPU_REGION_SLOTS CONFIG_MINI_OS_MPU_REGION_SLOTS
#elif defined(MINI_OS_MPU_REGION_SLOTS)
/* external override */
#else
#define MINI_OS_MPU_REGION_SLOTS 5u /**< Dynamic per-thread MPU slots (hardware regions 3..7) */
#endif

#ifdef CONFIG_MINI_OS_MPU_FLASH_BASE
#define MINI_OS_MPU_FLASH_BASE CONFIG_MINI_OS_MPU_FLASH_BASE
#elif defined(MINI_OS_MPU_FLASH_BASE)
/* external override */
#else
#define MINI_OS_MPU_FLASH_BASE 0x00000000u /**< Region 0 base (power-of-2 aligned) */
#endif

#ifdef CONFIG_MINI_OS_MPU_FLASH_SIZE
#define MINI_OS_MPU_FLASH_SIZE CONFIG_MINI_OS_MPU_FLASH_SIZE
#elif defined(MINI_OS_MPU_FLASH_SIZE)
/* external override */
#else
#define MINI_OS_MPU_FLASH_SIZE 0x20000000u /**< Region 0 size (power-of-2; default covers 0x00000000..512MB) */
#endif

#define MINI_OS_SVC_RAISE_PRIVILEGE 0xFEu /**< Reserved SVC immediate for .mini_os_syscalls gate */

#endif /* MINI_CONFIG_H */

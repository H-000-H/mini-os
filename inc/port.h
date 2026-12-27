/**
 * @file port.h
 * @author H-000-H
 * @brief Cortex-M architecture port interface
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef PORT_H
#define PORT_H
#ifdef __cplusplus
extern "C"
{
#endif
#include "minierr.h"
#include <redef.h>
typedef void (*svc_call_back)(mini_os_uint32_t* frame, void* arg);

/** @brief Register the SVC handler callback and opaque argument (`MINI_OS_NULL` disables). */
void mini_os_svc_set_callback(svc_call_back cb, void* arg);

/** @brief Extract the 8-bit SVC immediate from stacked exception @p frame. */
mini_os_uint8_t mini_os_svc_get_num(mini_os_uint32_t* frame);

/** @brief Invoke @p cb (if non-NULL) with stacked SVC @p frame and @p arg. */
void mini_os_svc_dispatch(mini_os_uint32_t* frame, svc_call_back cb, void* arg);

/* Context-switch and exception entry points (implemented in port.S) */
void pendsv_handler(void);

void svc_handler(void);

#if MINI_OS_MPU
void memmanage_handler(void);
#endif

void mini_os_start_first_thread(void);

void mini_os_yield_trigger(void);

/** @brief Full data and instruction synchronization barrier (`dsb` + `isb`). */
void mini_os_barrier(void);

/** @brief Enter low-power wait-for-event (`wfe`). */
void mini_os_wfe(void);

/** @brief Broadcast wakeup event (`sev`) to cores waiting in WFE. */
void mini_os_sev(void);

/** @brief Enter low-power wait-for-interrupt (`wfi`). */
void mini_os_wfi(void);

/** @brief Atomically mask all maskable exceptions via `PRIMASK` (even under `BASEPRI`) and return prior `PRIMASK`. */
mini_os_uint32_t mini_os_primask_save(void);

/** @brief Restore saved `PRIMASK` register followed by `isb`. */
void mini_os_primask_restore(mini_os_uint32_t primask);

/** @brief Synchronize data accesses (`dsb`), enter low-power wait-for-interrupt (`wfi`), and flush pipeline (`isb`). */
void mini_os_sleep_wfi(void);

/** @brief Spin-wait hint (`yield`). */
void mini_os_pause(void);

/** @brief Set NVIC priority for @p irq (`0` = highest). */
mini_os_err_t mini_os_nvic_set_priority(mini_os_uint32_t irq, mini_os_uint32_t priority);

/** @brief Write Process Stack Pointer (`PSP`). */
void mini_os_psp_set(mini_os_uint32_t psp);

/** @brief Read `CONTROL` register. */
mini_os_uint32_t mini_os_control_get(void);

/** @brief Write `CONTROL` register followed by `isb`. */
void mini_os_set_control(mini_os_uint32_t control);

/** @brief Return MINI_OS_TRUE when executing inside an active Cortex-M exception/ISR (`IPSR != 0`). */
mini_os_bool_t mini_os_port_in_isr(void);

/** @brief Return the current hardware core index (`0 .. MINI_OS_CPU_NUM - 1`). */
mini_os_uint32_t mini_os_port_core_id(void);

/** @brief Read current active Stack Pointer (implemented in port.S). */
mini_os_size_t mini_os_port_sp_get(void);

#if MINI_OS_MEM_TRACE
/** @brief Capture up to @p max_frames Thumb return PCs from current stack into @p frames. */
mini_os_uint32_t mini_os_port_backtrace(mini_os_size_t* frames, mini_os_uint32_t max_frames, mini_os_size_t first_caller);
#endif

/** @brief Hardware doorbell: assert an inter-processor interrupt (IPI) on @p core_id. */
void mini_os_port_ipi_trigger(mini_os_uint32_t core_id);

/** @brief Send an inter-processor interrupt (IPI) requesting @p core_id to yield/reschedule. */
void mini_os_port_ipi_yield(mini_os_uint32_t core_id);

/** @brief Initialize private CPU hardware (FPU, MPU, etc.) on a secondary SMP core before starting scheduling. */
void mini_os_port_secondary_cpu_init(void);

#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
/** @brief Enable local core FPU CPACR access and configure SMP-safe stacking in FPCCR. */
void mini_os_port_fpu_init(void);

/** @brief Flush any active lazy FP stacking state on the local core (`vmrs fpscr` + barrier). */
void mini_os_fpu_sync(void);
#endif

#if MINI_OS_STACK_OVERFLOW_CHECK
/** @brief Register @p stack_bottom as the MSP overflow sentinel for @p core_id and write the magic word. */
void mini_os_port_msp_sentinel_register(mini_os_uint32_t core_id, volatile mini_os_uint32_t* stack_bottom);
#endif

#if MINI_OS_MPU
/** @brief Execute `svc #MINI_OS_SVC_RAISE_PRIVILEGE` outside the gate (always denied for unprivileged callers). */
void mini_os_svc_raise_privilege(void);
#endif

/**
 * @brief Verify running Cortex-M CPUID part number matches compiled `MINI_OS_ARCH`.
 * @return MINI_OS_OK on match, MINI_OS_ERR_NOTSUPP on mismatch (also checked pre-main).
 */
mini_os_err_t mini_os_cpu_probe(void);

#if MINI_OS_STACK_OVERFLOW_CHECK
/**
 * @brief Check MSP stack sentinel at `__mini_os_heap_end` and all live thread PSP sentinels; halts if overwritten.
 */
void mini_os_stack_overflow_check(void);
#endif /* MINI_OS_STACK_OVERFLOW_CHECK */

#if MINI_OS_ARCH == MINI_OS_ARCH_M7
/** @brief Invalidate and enable L1 instruction cache. */
void mini_os_icache_enable(void);

/** @brief Disable L1 instruction cache. */
void mini_os_icache_disable(void);

/** @brief Invalidate all sets/ways and enable L1 data cache. */
void mini_os_dcache_enable(void);

/** @brief Disable L1 data cache and clean+invalidate all dirty lines. */
void mini_os_dcache_disable(void);

/** @brief Invalidate I-cache lines covering `[addr, addr + size)` (32-byte aligned out). */
void mini_os_icache_invalidate_by_addr(void* addr, mini_os_uint32_t size);

/**
 * @brief Perform D-cache maintenance (`MINI_OS_CACHE_FLUSH` / `MINI_OS_CACHE_INVALIDATE`) on `[addr, addr + size)`.
 * @return MINI_OS_OK, or MINI_OS_ERR_INVAL if @p ops selects neither operation.
 * @note Range rounds outward to 32-byte cache lines. DMA TX: `FLUSH` before transfer.
 *       DMA RX: `INVALIDATE` after transfer — invalidate-only discards dirty data
 *       without writeback, so the buffer must be cache-line aligned and untouched by CPU.
 */
mini_os_err_t mini_os_dcache_ops(void* addr, mini_os_uint32_t size, mini_os_uint32_t ops);
#endif /* MINI_OS_ARCH == MINI_OS_ARCH_M7 */

/**
 * @brief Clean or invalidate shared D-cache lines across non-coherent SMP Cortex-M7 cores.
 * @note Zero-cost no-op when `!MINI_OS_SMP`, non-M7, or `MINI_OS_SMP_CACHE_COHERENT == 1`.
 */
MINI_OS_STATIC_INLINE void mini_os_port_smp_cache_sync(const void* addr, mini_os_size_t size, mini_os_bool_t clean)
{
#if MINI_OS_SMP && (MINI_OS_ARCH == MINI_OS_ARCH_M7) && !MINI_OS_SMP_CACHE_COHERENT
    if (addr != MINI_OS_NULL && size > 0u)
    {
        mini_os_uint32_t op = (clean != MINI_OS_FALSE) ? MINI_OS_CACHE_FLUSH : MINI_OS_CACHE_INVALIDATE;
        (void)mini_os_dcache_ops((void*)(mini_os_size_t)addr, (mini_os_uint32_t)size, op);
    }
#else
    (void)addr;
    (void)size;
    (void)clean;
#endif
}

/** @brief Clean and invalidate dirty D-cache lines before transferring ownership to another core. */
MINI_OS_STATIC_INLINE void mini_os_port_smp_cache_evict(const void* addr, mini_os_size_t size)
{
#if MINI_OS_SMP && (MINI_OS_ARCH == MINI_OS_ARCH_M7) && !MINI_OS_SMP_CACHE_COHERENT
    if (addr != MINI_OS_NULL && size > 0u)
        (void)mini_os_dcache_ops((void*)(mini_os_size_t)addr, (mini_os_uint32_t)size, MINI_OS_CACHE_FLUSH | MINI_OS_CACHE_INVALIDATE);
#else
    (void)addr;
    (void)size;
#endif
}

#if MINI_OS_PERMISSION
#if MINI_OS_MPU
#include <mpu.h>

MINI_OS_STATIC_INLINE mini_os_err_t mini_os_port_mpu_validate(const void* base, mini_os_size_t size)
{
    mini_os_mpu_region_t dummy;

    return mini_os_mpu_encode_region(base, size, 1u, MINI_OS_FALSE, &dummy);
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_grant(const void* base, mini_os_size_t size, const void* thread, mini_os_uint8_t perm)
{
    if (base != MINI_OS_NULL && size >= 32u)
        (void)mini_os_mpu_thread_grant((struct mini_os_thread*)(mini_os_size_t)thread, base, size, perm);
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_revoke(const void* base, mini_os_size_t size, const void* thread)
{
    if (base != MINI_OS_NULL && size >= 32u)
        mini_os_mpu_thread_revoke((struct mini_os_thread*)(mini_os_size_t)thread, base, size);
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_window_open(const void* base, mini_os_size_t size, mini_os_uint8_t perm)
{
    if (base != MINI_OS_NULL && size >= 32u)
        mini_os_mpu_window_open_current(base, size, perm);
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_window_close(const void* base, mini_os_size_t size)
{
    if (base != MINI_OS_NULL && size >= 32u)
        mini_os_mpu_window_close_current(base, size);
}
#else
/**
 * @brief Future hardware MPU/PMP hook stubs (zero-cost no-ops until MPU port is enabled).
 * @details Keeping these hooks in the port layer lets permission/topic/mbox enforce
 *          software ACLs today and bind directly to hardware MPU regions later without
 *          changing application code.
 */
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_port_mpu_validate(const void* base, mini_os_size_t size)
{
    (void)base;
    (void)size;
    return MINI_OS_OK;
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_grant(const void* base, mini_os_size_t size, const void* thread, mini_os_uint8_t perm)
{
    (void)base;
    (void)size;
    (void)thread;
    (void)perm;
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_revoke(const void* base, mini_os_size_t size, const void* thread)
{
    (void)base;
    (void)size;
    (void)thread;
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_window_open(const void* base, mini_os_size_t size, mini_os_uint8_t perm)
{
    (void)base;
    (void)size;
    (void)perm;
}

MINI_OS_STATIC_INLINE void mini_os_port_mpu_window_close(const void* base, mini_os_size_t size)
{
    (void)base;
    (void)size;
}
#endif /* MINI_OS_MPU */
#endif /* MINI_OS_PERMISSION */

#ifdef __cplusplus
}
#endif
#endif /* PORT_H */

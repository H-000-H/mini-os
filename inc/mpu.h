/**
 * @file mpu.h
 * @author H-000-H
 * @brief ARMv7-M hardware MPU isolation, unprivileged syscall gate, and MemManage fault recovery.
 * @details Uses `MPU_CTRL = ENABLE | PRIVDEFENA`:
 *          - Privileged kernel threads and ISRs keep full background access (`PRIVDEFENA = 1`).
 *          - Unprivileged threads (`CONTROL.nPRIV = 1`) are strictly confined to:
 *            - Region 0: Flash RX (`.text` / `.rodata`, `0x00000000` .. 512 MB, RO + executable)
 *            - Region 1: Optional shared window (`mini_os_mpu_set_shared_region()`)
 *            - Region 2: Thread's own power-of-2 aligned PSP stack (RW + XN)
 *            - Regions 3..7: Up to `MINI_OS_MPU_REGION_SLOTS` (5) dynamic guarded regions
 *              granted via `mini_os_permission_add()` or `mini_os_mbox_*()` / `mini_os_topic_*()`.
 *          - Unprivileged threads invoke kernel services via `mini_os_syscall()` in
 *            `.mini_os_syscalls`; `svc_handler` verifies the stacked PC lies inside
 *            `[__mini_os_syscalls_start, __mini_os_syscalls_end)` before elevating privilege,
 *            and `mini_os_syscall()` validates user pointers and drops privilege before return.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MINI_OS_MPU_H
#define MINI_OS_MPU_H

#include "minierr.h"
#include <mini_config.h>
#include <redef.h>

#if defined(__cplusplus)
extern "C"
{
#endif

#if MINI_OS_MPU

struct mini_os_thread;

/** @brief Pre-encoded ARMv7-M MPU region descriptor cached on each TCB. */
typedef struct mini_os_mpu_region
{
    mini_os_uint32_t rbar;   /**< Base address (region number masked in on load) */
    mini_os_uint32_t rasr;   /**< Size, AP, attributes, XN, and ENABLE bit */
    const void*      base;   /**< Region start address */
    mini_os_size_t   size;   /**< Power-of-2 region size in bytes */
    mini_os_uint8_t  perm;   /**< MINI_OS_PERM_READ / WRITE / RW */
    mini_os_bool_t   in_use; /**< MINI_OS_TRUE when slot is occupied */
} mini_os_mpu_region_t;

/** @brief Fault notification callback invoked when an unprivileged thread triggers MemManage. */
typedef void (*mini_os_mpu_fault_hook_t)(struct mini_os_thread* thread, mini_os_uint32_t mmfar, mini_os_uint32_t cfsr, mini_os_uint32_t pc, void* context);

/** @brief Syscall IDs dispatched through the `.mini_os_syscalls` privilege gate. */
typedef enum mini_os_syscall_id
{
    MINI_OS_SYS_THREAD_DELAY_MS = 1,
    MINI_OS_SYS_THREAD_DELAY_TICK = 2,
    MINI_OS_SYS_THREAD_YIELD = 3,
    MINI_OS_SYS_THREAD_EXIT = 4,
    MINI_OS_SYS_SEM_TAKE = 5,
    MINI_OS_SYS_SEM_GIVE = 6,
    MINI_OS_SYS_MUTEX_LOCK = 7,
    MINI_OS_SYS_MUTEX_UNLOCK = 8,
    MINI_OS_SYS_QUEUE_SEND = 9,
    MINI_OS_SYS_QUEUE_RECEIVE = 10,
    MINI_OS_SYS_EVENT_SET = 11,
    MINI_OS_SYS_EVENT_WAIT = 12,
    MINI_OS_SYS_TOPIC_PUBLISH = 13,
    MINI_OS_SYS_TOPIC_READ = 14,
    MINI_OS_SYS_TOPIC_PEEK = 15,
    MINI_OS_SYS_MBOX_ACQUIRE_SEND = 16,
    MINI_OS_SYS_MBOX_POST = 17,
    MINI_OS_SYS_MBOX_CLAIM = 18,
    MINI_OS_SYS_MBOX_RELEASE = 19,
} mini_os_syscall_id_t;

/** @brief Initialize ARMv7-M MPU on the current core (Region 0 Flash RX, Region 1 shared if active, PRIVDEFENA, MEMFAULTENA). */
mini_os_err_t mini_os_mpu_init(void);

/** @brief Return MINI_OS_TRUE if @p core_id has completed MPU initialization. */
mini_os_bool_t mini_os_mpu_is_ready_core(mini_os_uint32_t core_id);

/** @brief Lock-free reload of local core Region 1 and current unprivileged thread Regions 2..7 (called via IPI sync). */
void mini_os_mpu_sync_local(void);

/**
 * @brief Configure optional Region 1 shared memory/peripheral window accessible to unprivileged threads.
 * @param[in] base Power-of-2 aligned base address.
 * @param[in] size Power-of-2 size in bytes (>= 32).
 * @param[in] perm MINI_OS_PERM_READ, MINI_OS_PERM_WRITE, or MINI_OS_PERM_RW.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL, or MINI_OS_ERR_NOTSUPP.
 */
mini_os_err_t mini_os_mpu_set_shared_region(const void* base, mini_os_size_t size, mini_os_uint8_t perm);

/** @brief Register or clear callback invoked when an unprivileged thread is terminated on MemManage fault. */
mini_os_err_t mini_os_mpu_set_fault_hook(mini_os_mpu_fault_hook_t hook, void* context);

/** @brief Round @p size up to a valid ARMv7-M MPU power-of-2 region size (>= 32 bytes). */
mini_os_size_t mini_os_mpu_align_size(mini_os_size_t size);

/** @brief Validate and encode `[base, base + size)` into a `mini_os_mpu_region_t`. */
mini_os_err_t mini_os_mpu_encode_region(const void* base, mini_os_size_t size, mini_os_uint8_t perm, mini_os_bool_t executable, mini_os_mpu_region_t* out_region);

/** @brief Program hardware MPU Regions 2..7 for @p thread (called on context switch). */
void mini_os_mpu_switch_thread(struct mini_os_thread* thread);

/** @brief Grant or update a dynamic MPU slot on @p thread (reloads hardware if @p thread is current). */
mini_os_err_t mini_os_mpu_thread_grant(struct mini_os_thread* thread, const void* base, mini_os_size_t size, mini_os_uint8_t perm);

/** @brief Revoke a dynamic MPU slot from @p thread (reloads hardware if @p thread is current). */
void mini_os_mpu_thread_revoke(struct mini_os_thread* thread, const void* base, mini_os_size_t size);

/** @brief Open or update a dynamic MPU window on the currently running thread. */
void mini_os_mpu_window_open_current(const void* base, mini_os_size_t size, mini_os_uint8_t perm);

/** @brief Close a dynamic MPU window on the currently running thread. */
void mini_os_mpu_window_close_current(const void* base, mini_os_size_t size);

/** @brief Controlled syscall trampoline residing in `.mini_os_syscalls` (port.S). */
mini_os_err_t mini_os_syscall(mini_os_syscall_id_t id, mini_os_uint32_t a0, mini_os_uint32_t a1, mini_os_uint32_t a2, mini_os_uint32_t a3);

/** @brief Privileged C dispatcher called from `mini_os_syscall` trampoline in port.S. */
mini_os_err_t mini_os_syscall_c(mini_os_syscall_id_t id, mini_os_uint32_t a0, mini_os_uint32_t a1, mini_os_uint32_t a2, mini_os_uint32_t a3);

/** @brief Privileged check invoked by `svc_handler`: returns 1 iff current unprivileged PSP has headroom. */
mini_os_uint32_t mini_os_mpu_svc_allow(const void* psp);

/** @brief True when running in unprivileged Thread mode (`nPRIV == 1` and not inside an ISR). */
MINI_OS_STATIC_INLINE mini_os_bool_t mini_os_mpu_is_unprivileged_thread(void)
{
    extern mini_os_bool_t   mini_os_port_in_isr(void);
    extern mini_os_uint32_t mini_os_control_get(void);

    return (mini_os_port_in_isr() == MINI_OS_FALSE && (mini_os_control_get() & 1u) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

/** @brief C handler invoked by `memmanage_handler` in `port.S`; returns 1 if isolated, 0 to escalate. */
mini_os_uint32_t mini_os_mpu_memmanage_c(mini_os_uint32_t* frame, mini_os_uint32_t exc_return);

/** @brief Kernel-internal: verify `[ptr, ptr + size)` is accessible to unprivileged @p thread. */
mini_os_bool_t mini_os_mpu_ptr_accessible(const struct mini_os_thread* thread, const void* ptr, mini_os_size_t size, mini_os_bool_t write);

#endif /* MINI_OS_MPU */

#if defined(__cplusplus)
}
#endif
#endif /* MINI_OS_MPU_H */

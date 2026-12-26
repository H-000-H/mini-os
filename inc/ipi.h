/**
 * @file ipi.h
 * @author H-000-H
 * @brief Inter-processor interrupt (IPI) mailbox: coalesced atomic op bitmap + lock-free FIFO payload queue
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef IPI_H
#define IPI_H
#include "minierr.h"
#ifdef __cplusplus
extern "C"
{
#endif
#include <mini_config.h>
#include <redef.h>

/** @brief Built-in and extensible IPI operation codes (0..31 map to 32-bit pending_mask). */
typedef enum
{
    MINI_OS_IPI_OP_NONE = 0,    /**< Reserved empty opcode */
    MINI_OS_IPI_OP_RESCHED = 1, /**< Trigger PendSV reschedule on target core */
    MINI_OS_IPI_OP_WORK = 2,    /**< Wake per-core bottom-half workqueue worker */
    MINI_OS_IPI_OP_CALL = 3,    /**< Execute payload callback msg->fn(op, data) */
    MINI_OS_IPI_OP_HALT = 4,     /**< Park target core cleanly in WFI (panic / debug freeze) */
    MINI_OS_IPI_OP_TICK = 5,     /**< Advance local core tick/timeslice/wheel from primary timer */
    MINI_OS_IPI_OP_MPU_SYNC = 6, /**< Reload core-private MPU regions from shared/current thread state */
    MINI_OS_IPI_OP_USER = 7,     /**< First user-defined IPI operation code */
    MINI_OS_IPI_OP_MAX = 32
} mini_os_ipi_op_t;

#define MINI_OS_IPI_BIT(op) (1u << (mini_os_uint32_t)(op))

/** @brief Callback executed on the target core for an IPI payload message or registered op handler. */
typedef void (*mini_os_ipi_fn_t)(mini_os_ipi_op_t op, void* data);

typedef struct mini_os_ipi_msg mini_os_ipi_msg_t;
/** @brief Caller-owned payload message queued lock-free onto target core's mailbox. */
struct mini_os_ipi_msg
{
    mini_os_ipi_op_t       op;   /**< Operation enum (valid in [1..31]) */
    mini_os_ipi_fn_t       fn;   /**< Optional per-message handler (falls back to registered op handler if NULL) */
    void*                  data; /**< Opaque payload pointer */
    mini_os_ipi_msg_t*     next; /**< Intrusive lock-free MPSC queue link */
    mini_os_atomic_uint8_t done; /**< 0 = pending, 1 = processed on target core */
}
#if MINI_OS_SMP && (MINI_OS_ARCH == MINI_OS_ARCH_M7) && !MINI_OS_SMP_CACHE_COHERENT
MINI_OS_ALIGN(32)
#endif
;

typedef struct mini_os_ipi_mailbox mini_os_ipi_mailbox_t;
/** @brief Per-core IPI mailbox combining an atomic coalesce bitmap with a lock-free MPSC payload stack. */
struct mini_os_ipi_mailbox
{
    mini_os_atomic_uint32_t pending_mask; /**< Coalesced bitmap of pending mini_os_ipi_op_t bits */
    mini_os_ipi_msg_t*      msg_head;     /**< Lock-free MPSC stack head of queued payload messages */
};

/** @brief Reset all per-core IPI mailboxes and custom op handlers (called by mini_os_schedule_init). */
void mini_os_ipi_init(void);

/**
 * @brief Register a default handler callback for @p op (e.g. MINI_OS_IPI_OP_USER + N)
 * @param[in] op      Operation enum in [1..31]
 * @param[in] handler Callback function (`MINI_OS_NULL` clears)
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL if @p op out of range
 */
mini_os_err_t mini_os_ipi_set_handler(mini_os_ipi_op_t op, mini_os_ipi_fn_t handler);

/**
 * @brief Send a bitmap-only IPI flag to @p core_id (idempotent, never overflows)
 * @param[in] core_id Destination core index (`0 .. MINI_OS_CPU_NUM - 1`)
 * @param[in] op      Operation enum in [1..31]
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL on invalid args
 */
mini_os_err_t mini_os_ipi_send(mini_os_uint32_t core_id, mini_os_ipi_op_t op);

/**
 * @brief Send a payload message to @p core_id's IPI mailbox via lock-free CAS
 * @param[in]     core_id   Destination core index (`0 .. MINI_OS_CPU_NUM - 1`)
 * @param[in,out] msg       Caller-owned message struct (must stay valid until @p msg->done == 1)
 * @param[in]     wait_done MINI_OS_TRUE to spin until target core completes @p msg
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL on invalid args
 */
mini_os_err_t mini_os_ipi_send_msg(mini_os_uint32_t core_id, mini_os_ipi_msg_t* msg, mini_os_bool_t wait_done);

/**
 * @brief Drain the current core's IPI mailbox (called from the SoC hardware IPI ISR)
 * @details Atomically snapshots `pending_mask` and `msg_head`, reverses MPSC payloads to FIFO
 *          order, dispatches payloads/registered handlers, wakes workqueue on `WORK`, and
 *          pends local PendSV reschedule on `RESCHED`.
 */
void mini_os_ipi_handler(void);

/** @brief Inspect a core's IPI mailbox (read-only diagnostic pointer, or NULL on invalid core). */
const mini_os_ipi_mailbox_t* mini_os_ipi_mailbox_get(mini_os_uint32_t core_id);

#ifdef __cplusplus
}
#endif
#endif /* IPI_H */

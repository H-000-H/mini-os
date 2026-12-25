/**
 * @file workqueue.h
 * @author H-000-H
 * @brief Per-core lock-free MPSC interrupt bottom-half workqueue (priority bitmap + CLZ + strict FIFO)
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef WORKQUEUE_H
#define WORKQUEUE_H
#include "minierr.h"
#ifdef __cplusplus
extern "C"
{
#endif
#include <mini_config.h>
#include <redef.h>

#if MINI_OS_WORKQUEUE

#define MINI_OS_WORK_CORE_ANY ((mini_os_uint8_t)0xFFu)
#define MINI_OS_WORK_PRIO_DEFAULT 0u
#define MINI_OS_WORK_PRIO_HIGHEST (MINI_OS_WORKQUEUE_PRIO_LEVELS - 1u)

MINI_OS_ASSERT((MINI_OS_WORKQUEUE_PRIO_LEVELS >= 1u) && (MINI_OS_WORKQUEUE_PRIO_LEVELS <= 32u), "MINI_OS_WORKQUEUE_PRIO_LEVELS must be in [1, 32]");

typedef void (*mini_os_work_fn_t)(void* arg);

typedef struct mini_os_work_token
{
    mini_os_work_fn_t fn; /**< Callback function anchor for container_of lookup */
} mini_os_work_token_t;

typedef mini_os_work_token_t* mini_os_work_handle_t;

typedef struct mini_os_work mini_os_work_t;
/**
 * @brief Intrusive work item (caller-owned static storage, unlimited nodes per priority).
 */
struct mini_os_work
{
    mini_os_work_token_t   tok;     /**< First member: token handle anchor */
    void*                  arg;     /**< Callback argument */
    struct mini_os_work*   next;    /**< Same-priority lock-free intrusive link */
    mini_os_uint8_t        prio;    /**< Work priority 0 .. MINI_OS_WORKQUEUE_PRIO_LEVELS - 1 (higher runs first) */
    mini_os_atomic_uint8_t state;   /**< CAS state: IDLE / PENDING / EXECUTING / RERUN */
    mini_os_uint8_t        core_id; /**< Target core index or MINI_OS_WORK_CORE_ANY (submitter's core) */
};

/** @brief Initialize all per-core workqueue control blocks and static semaphores (idempotent). */
void mini_os_workqueue_init(void);

/**
 * @brief Spawn per-core high-priority workqueue worker threads pinned 1:1 to each core (idempotent).
 * @return MINI_OS_OK on success, MINI_OS_ERR_ISR if called in ISR, MINI_OS_ERR_NOMEM on OOM
 */
mini_os_err_t mini_os_workqueue_start(void);

/** @brief Return MINI_OS_TRUE when per-core workqueues are initialized. */
mini_os_bool_t mini_os_workqueue_inited(void);

/**
 * @brief Bind a static @p work item with affinity to the submitting core (`MINI_OS_WORK_CORE_ANY`)
 * @param[out] work Caller-owned work item descriptor
 * @param[in]  fn   Bottom-half callback executed in thread context
 * @param[in]  arg  Opaque argument passed to @p fn
 * @param[in]  prio Priority in `0 .. MINI_OS_WORKQUEUE_PRIO_LEVELS - 1` (clamped if larger)
 * @return Work handle (`&work->tok`), or NULL if @p work or @p fn is NULL
 */
mini_os_work_handle_t mini_os_work_bind(mini_os_work_t* work, mini_os_work_fn_t fn, void* arg, mini_os_uint8_t prio);

/**
 * @brief Bind a static @p work item pinned to @p core_id (or `MINI_OS_WORK_CORE_ANY`)
 * @param[out] work    Caller-owned work item descriptor
 * @param[in]  fn      Bottom-half callback executed in thread context
 * @param[in]  arg     Opaque argument passed to @p fn
 * @param[in]  prio    Priority in `0 .. MINI_OS_WORKQUEUE_PRIO_LEVELS - 1` (clamped if larger)
 * @param[in]  core_id Target core index, or `MINI_OS_WORK_CORE_ANY`
 * @return Work handle (`&work->tok`), or NULL if @p work or @p fn is NULL
 */
mini_os_work_handle_t mini_os_work_bind_core(mini_os_work_t* work, mini_os_work_fn_t fn, void* arg, mini_os_uint8_t prio, mini_os_uint8_t core_id);

/**
 * @brief Submit @p handle lock-free via CAS (ISR-safe, deduplicated PENDING/RERUN)
 * @param[in] handle Handle returned by mini_os_work_bind() / mini_os_work_bind_core()
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL if unbound or uninitialized
 */
mini_os_err_t mini_os_work_submit(mini_os_work_handle_t handle);

/**
 * @brief Submit @p handle explicitly targeting @p core_id via lock-free CAS
 * @param[in] handle  Handle returned by mini_os_work_bind()
 * @param[in] core_id Target core index (`>= MINI_OS_CPU_NUM` uses submitting core)
 * @return MINI_OS_OK on success, MINI_OS_ERR_INVAL if unbound or uninitialized
 */
mini_os_err_t mini_os_work_submit_core(mini_os_work_handle_t handle, mini_os_uint8_t core_id);

/** @brief Drain pending work items on the current core manually in descending priority / FIFO order. */
void mini_os_workqueue_poll(void);

/** @brief Wake current core's workqueue worker from ISR/IPI context. */
void mini_os_workqueue_wake_isr(void);

#endif /* MINI_OS_WORKQUEUE */
#ifdef __cplusplus
}
#endif
#endif /* WORKQUEUE_H */

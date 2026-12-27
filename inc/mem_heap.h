/**
 * @file mem_heap.h
 * @author H-000-H
 * @brief Linker-provided global heap symbols and slab size-class configuration
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MEM_HEAP_H
#define MEM_HEAP_H
#if defined(__cplusplus)
extern "C"
{
#endif
#include <mini_config.h>
#include <redef.h>
extern char __mini_os_heap_start[];
extern char __mini_os_heap_end[];
#define MINI_OS_HEAP_SIZE ((mini_os_size_t)(__mini_os_heap_end - __mini_os_heap_start))
/**
 * @brief Slab geometry parameters.
 * @note `MINI_OS_SLAB_PAGE_SIZE` must be a power of 2 <= 64 KB (default 1 KB).
 *       With `CONFIG_OPEN_SLAB`, pages of `MINI_OS_SLAB_PAGE_SIZE` bytes of slot
 *       storage are borrowed on demand from the pool freelist and returned/merged
 *       back as soon as all slots in a page are freed.
 */
#ifdef CONFIG_MINI_OS_SLAB_PAGE_SIZE
#define MINI_OS_SLAB_PAGE_SIZE CONFIG_MINI_OS_SLAB_PAGE_SIZE
#else
#define MINI_OS_SLAB_PAGE_SIZE 1024
#endif
#if defined(CONFIG_MINI_OS_SLAB_PAGE_MAX_SIZE)
#define MINI_OS_SLAB_PAGE_MAX_SIZE CONFIG_MINI_OS_SLAB_PAGE_MAX_SIZE
#else
#define MINI_OS_SLAB_PAGE_MAX_SIZE (1 << 16)
#endif

#ifdef CONFIG_MINI_OS_SLAB_PAGE_MAX
#define MINI_OS_SLAB_PAGE_MAX CONFIG_MINI_OS_SLAB_PAGE_MAX
#elif defined(CONFIG_MINI_OS_SLAB_512)
#define MINI_OS_SLAB_PAGE_MAX 6
#else
#define MINI_OS_SLAB_PAGE_MAX 5
#endif

#ifdef CONFIG_MINI_OS_SLAB_PROPORTION
#define MINI_OS_SLAB_PROPORTION CONFIG_MINI_OS_SLAB_PROPORTION
#else
#define MINI_OS_SLAB_PROPORTION 4
#endif

#ifdef CONFIG_MINI_OS_SLAB_MINI_BYTES
#define MINI_OS_SLAB_MINI_BYTES CONFIG_MINI_OS_SLAB_MINI_BYTES
#else
#define MINI_OS_SLAB_MINI_BYTES 16
#endif

/**
 * @brief Slab size classes: default `16, 32, 64` B for dynamic `CONFIG_OPEN_SLAB`
 *        (every tier beats 8-byte freelist headers cleanly while keeping 16..64 slots
 *        per 1 KB page), `16..256` B for `CONFIG_MINI_OS_SLAB_STATIC`, or `..512` B
 *        with `CONFIG_MINI_OS_SLAB_512`. Requests above `MINI_OS_SLAB_MAX_BYTES` go
 *        directly to the freelist.
 */
#ifdef CONFIG_MINI_OS_SLAB_CLASS_COUNT
#define MINI_OS_SLAB_CLASS_COUNT CONFIG_MINI_OS_SLAB_CLASS_COUNT
#elif defined(CONFIG_MINI_OS_SLAB_512)
#define MINI_OS_SLAB_CLASS_COUNT 6
#else
#define MINI_OS_SLAB_CLASS_COUNT 5
#endif
#define MINI_OS_SLAB_MAX_BYTES   (MINI_OS_SLAB_MINI_BYTES << (MINI_OS_SLAB_CLASS_COUNT - 1))

#define MINI_OS_BM_QUANTUM       16u
#define MINI_OS_BM_PAGE_QUANTUMS 64u
#define MINI_OS_BM_PAGE_BYTES    (MINI_OS_BM_QUANTUM * MINI_OS_BM_PAGE_QUANTUMS)
#define MINI_OS_BM_BUCKET_COUNT  4u

#ifdef CONFIG_MINI_OS_OPEN_BM_MAX_BYTES
#define MINI_OS_OPEN_BM_MAX_BYTES CONFIG_MINI_OS_OPEN_BM_MAX_BYTES
#else
#define MINI_OS_OPEN_BM_MAX_BYTES 128u
#endif
MINI_OS_ASSERT((MINI_OS_OPEN_BM_MAX_BYTES >= MINI_OS_BM_QUANTUM) && (MINI_OS_OPEN_BM_MAX_BYTES <= MINI_OS_BM_PAGE_BYTES) &&
                   ((MINI_OS_OPEN_BM_MAX_BYTES % MINI_OS_BM_QUANTUM) == 0u),
               "MINI_OS_OPEN_BM_MAX_BYTES must be a 16-byte multiple within [16, 1024]");

MINI_OS_ASSERT(MINI_OS_SLAB_MINI_BYTES >= 16, "MINI_OS_SLAB_MINI_BYTES must not be less than 16");
MINI_OS_ASSERT(((MINI_OS_SLAB_PAGE_SIZE) & ((MINI_OS_SLAB_PAGE_SIZE)-1)) == 0, "MINI_OS_SLAB_PAGE_SIZE must be a power of 2");
MINI_OS_ASSERT((MINI_OS_SLAB_PAGE_SIZE) <= (1u << 16), "MINI_OS_SLAB_PAGE_SIZE must not exceed 64KB");
MINI_OS_ASSERT((MINI_OS_SLAB_PAGE_SIZE) >= (MINI_OS_SLAB_MAX_BYTES), "MINI_OS_SLAB_PAGE_SIZE must not be smaller than the max slab class");

/**
 * @brief Dedicated static slab buffer size (`CONFIG_MINI_OS_SLAB_STATIC` only).
 * @note Separate from the linker heap; must be a multiple of `MINI_OS_SLAB_PAGE_SIZE` <= 64 KB.
 *       Note: only classes with `page_index < total_pages` receive slots (`1` page covers `16 B` only).
 */
#ifdef CONFIG_MINI_OS_SLAB_STATIC
#ifdef CONFIG_MINI_OS_SLAB_STATIC_SIZE
#define MINI_OS_SLAB_STATIC_SIZE CONFIG_MINI_OS_SLAB_STATIC_SIZE
#else
#define MINI_OS_SLAB_STATIC_SIZE (MINI_OS_SLAB_CLASS_COUNT * MINI_OS_SLAB_PAGE_SIZE)
#endif
MINI_OS_ASSERT((MINI_OS_SLAB_STATIC_SIZE % MINI_OS_SLAB_PAGE_SIZE) == 0, "MINI_OS_SLAB_STATIC_SIZE must be a multiple of MINI_OS_SLAB_PAGE_SIZE (one "
                                                                         "size class per page)");
MINI_OS_ASSERT((MINI_OS_SLAB_STATIC_SIZE) <= (1u << 16), "MINI_OS_SLAB_STATIC_SIZE must not exceed 64KB");
#ifdef CONFIG_MINI_OS_SLAB_512
MINI_OS_ASSERT((MINI_OS_SLAB_STATIC_SIZE) >= (MINI_OS_SLAB_CLASS_COUNT * MINI_OS_SLAB_PAGE_SIZE), "CONFIG_MINI_OS_SLAB_512 needs at least 6 static pages");
#endif
#endif /* CONFIG_MINI_OS_SLAB_STATIC */

/**
 * @brief Verify that the global heap can fit at least one slab page within `1 / MINI_OS_SLAB_PROPORTION`.
 * @return MINI_OS_OK if valid, MINI_OS_ERR_NOMEM otherwise.
 */
#ifdef CONFIG_OPEN_SLAB
mini_os_err_t mini_os_heap_validate(void);
#endif

#if defined(__cplusplus)
}
#endif
#endif

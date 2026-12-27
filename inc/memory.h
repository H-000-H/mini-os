/**
 * @file memory.h
 * @author H-000-H
 * @brief Memory pool and global heap API (malloc/free model)
 * @details
 *  All allocations return 8-byte-aligned user pointers preceded by an in-band
 *  block header (freelist) or drawn from headerless size-class pages (slab).
 *  Three mutually exclusive compile-time modes:
 *   1. Default: segregated 23-bin freelist with 8-byte headers, splitting, and adjacent coalescing.
 *   2. CONFIG_OPEN_SLAB: requests <= MINI_OS_SLAB_MAX_BYTES borrow size-class
 *      pages on demand from the freelist and coalesce empty pages back automatically.
 *   3. CONFIG_MINI_OS_SLAB_STATIC: global malloc/free serves small requests
 *      from a dedicated static slab array first, leaving 100% of linker heap
 *      RAM to the freelist and falling back to the heap when exhausted.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef MEMORY_H
#define MEMORY_H
#if defined(__cplusplus)
extern "C"
{
#endif
#include <list.h>
#include <redef.h>

#include "mem_heap.h"

#ifdef CONFIG_MINI_OS_MEMORY_NAME_LEN
#define MINI_OS_MEMORY_NAME_LEN CONFIG_MINI_OS_MEMORY_NAME_LEN
#else
#define MINI_OS_MEMORY_NAME_LEN 16
#endif

#ifdef CONFIG_MINI_OS_MEMORY_MAX_SEGS
#define MINI_OS_MEMORY_MAX_SEGS CONFIG_MINI_OS_MEMORY_MAX_SEGS
#else
#define MINI_OS_MEMORY_MAX_SEGS 4
#endif

#define MINI_OS_MEMORY_BINS 23u /**< Segregated freelist bins (bits 0..22 of bin_bitmap) */
// clang-format off
typedef struct mini_os_buffer_freelist_config mini_os_buffer_freelist_config_t;
/**
 * @brief Compact 8-byte in-band freelist block header preceding each 8-byte-aligned payload.
 * @note While allocated, only these 8 bytes precede user payload. While free
 *       (`magic == MINI_OS_MEMORY_MAGIC_FREE`), the freelist link `mini_os_list_t`
 *       resides at payload offset +0 and a 4-byte boundary footer sits at payload end.
 */
struct mini_os_buffer_freelist_config
{
    mini_os_uint32_t size;  /**< Aligned payload capacity in bits 31..3 | flags in bits 1..0 */
    mini_os_uint32_t magic; /**< MINI_OS_MEMORY_MAGIC_ALLOC or _FREE */
};

/** @brief Registered pool memory segment (sorted by `len` ascending). */
struct mini_os_memory_seg
{
    mini_os_uint8_t* base;
    mini_os_size_t   len;
};

/** @brief Memory pool descriptor. */
struct mini_os_memory
{
    char             name[MINI_OS_MEMORY_NAME_LEN];             /**< NUL-terminated debug name */
    mini_os_uint8_t* pool_base;                                 /**< Initial segment base */
    mini_os_size_t   pool_size;                                 /**< Initial segment size in bytes */
    mini_os_size_t   total_size;                                /**< Sum of all segment sizes */
    mini_os_size_t   free_size;                                 /**< Free bytes on freelist (incl. free headers) */
    mini_os_uint32_t bin_bitmap;                                /**< Bit i = 1 iff free_bins[i] is non-empty */
    mini_os_list_t   free_bins[MINI_OS_MEMORY_BINS];            /**< Segregated size-class free block lists */
    struct mini_os_memory_seg segs[MINI_OS_MEMORY_MAX_SEGS];    /**< Registered segments */
    mini_os_uint32_t          seg_count;                        /**< Active segment count */
    mini_os_atomic_uint32_t   used_count;                       /**< Currently allocated blocks */
    mini_os_atomic_uint32_t   peak;                             /**< Peak allocated blocks */
#if MINI_OS_SMP
    mini_os_smp_lock_t        lock;                             /**< Per-pool leaf spinlock */
#endif
#ifdef CONFIG_OPEN_SLAB
    mini_os_list_t   bm_pages;                          /**< Active borrowed 1 KiB bitmap pages */
    mini_os_list_t   bm_avail[MINI_OS_BM_BUCKET_COUNT]; /**< Available pages bucketed by max contiguous run */
    mini_os_uint64_t bm_bloom;                          /**< Page bloom filter for O(1) non-bitmap free routing */
    mini_os_size_t   bm_size;                           /**< Total bytes across active borrowed bitmap pages */
    mini_os_uint32_t bm_page_count;                     /**< Active borrowed bitmap page count */
    mini_os_uint8_t  bm_avail_mask;                     /**< Bitmask of non-empty availability buckets */
#endif
};
typedef struct mini_os_memory mini_os_memory_t;

/** @brief Memory pool initialization parameters. */
typedef struct mini_os_memory_config
{
    const char* name;                                           /**< Optional debug name (may be MINI_OS_NULL) */
    void*       static_mem;                                     /**< Exclusive 8-byte-aligned backing buffer */
    mini_os_size_t static_len;                                  /**< Backing buffer size in bytes */
} mini_os_memory_config_t;
// clang-format on

/**
 * @brief Initialize a memory pool over caller-supplied backing storage.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL (bad args or buffer too small),
 *         MINI_OS_ERR_NOSPC, or MINI_OS_ERR_NOMEM (CONFIG_OPEN_SLAB: < 1 slab page fits).
 */
mini_os_err_t mini_os_memory_init(mini_os_memory_t* pool, const mini_os_memory_config_t* config);

/**
 * @brief Reset pool descriptor and release backing storage ownership to caller.
 * @note Invalidates all outstanding allocations from @p pool.
 */
mini_os_err_t mini_os_memory_deinit(mini_os_memory_t* pool);

/**
 * @brief Allocate an 8-byte-aligned block of at least @p size bytes.
 * @return Payload pointer, or MINI_OS_NULL on invalid args or exhaustion.
 * @note With CONFIG_OPEN_SLAB, sizes <= MINI_OS_SLAB_MAX_BYTES try the matching
 *       slab class first and fall back to the freelist when exhausted.
 */
void* mini_os_memory_alloc(mini_os_memory_t* pool, mini_os_size_t size);

/**
 * @brief Allocate a block of at least @p size bytes aligned to power-of-2 @p align.
 * @return Aligned payload pointer, or MINI_OS_NULL on invalid args or exhaustion.
 * @note Returned pointer is freed with standard mini_os_memory_free().
 */
void* mini_os_memory_alloc_aligned(mini_os_memory_t* pool, mini_os_size_t align, mini_os_size_t size);

/**
 * @brief Free a block allocated from @p pool and coalesce adjacent free blocks.
 * @return MINI_OS_OK, or MINI_OS_ERR_INVAL on NULL/foreign/misaligned/double-freed @p ptr.
 */
mini_os_err_t mini_os_memory_free(mini_os_memory_t* pool, void* ptr);

/** @brief ISR-safe alias of mini_os_memory_alloc() (pool lock masks IRQs). */
void* mini_os_memory_alloc_isr(mini_os_memory_t* pool, mini_os_size_t size);

/** @brief ISR-safe alias of mini_os_memory_free() (pool lock masks IRQs). */
mini_os_err_t mini_os_memory_free_isr(mini_os_memory_t* pool, void* ptr);

/**
 * @brief Append a non-overlapping memory segment to @p pool at runtime.
 * @return MINI_OS_OK, MINI_OS_ERR_INVAL (bad args or too small), or MINI_OS_ERR_NOSPC.
 */
mini_os_err_t mini_os_memory_expand(mini_os_memory_t* pool, void* mem, mini_os_size_t len);

/** @brief Return total bytes across all segments of @p pool (0 if NULL). */
mini_os_size_t mini_os_memory_size(const mini_os_memory_t* pool);

/**
 * @brief Return O(1) free bytes on @p pool's freelist (0 if NULL/uninitialized).
 * @note Includes returned empty bitmap pages already coalesced back into the freelist.
 */
mini_os_size_t mini_os_memory_free_space(const mini_os_memory_t* pool);

/** @brief Return current allocated block count of @p pool (0 if NULL). */
mini_os_uint32_t mini_os_memory_used(const mini_os_memory_t* pool);

/** @brief Return peak allocated block count of @p pool (0 if NULL). */
mini_os_uint32_t mini_os_memory_peak(const mini_os_memory_t* pool);

/** @brief Reset @p pool peak count to current allocated count. */
mini_os_err_t mini_os_memory_reset_peak(mini_os_memory_t* pool);

/** @brief Caller-owned static slab configuration (`slot_size == 0` selects multi-class pages). */
typedef struct mini_os_slab_config
{
    const char*    name;       /**< Optional slab name (truncated to MINI_OS_MEMORY_NAME_LEN - 1) */
    void*          static_mem; /**< Caller-supplied backing memory */
    mini_os_size_t static_len; /**< Backing memory size in bytes */
    mini_os_size_t slot_size;  /**< 0: multi-class 16..MAX_BYTES pages; >0: uniform fixed slots */
} mini_os_slab_config_t;

/** @brief Standalone static slab instance backed by a user or config `.bss` buffer. */
typedef struct mini_os_slab
{
    char                  name[MINI_OS_MEMORY_NAME_LEN];      /**< Optional slab identifier */
    mini_os_uint8_t*      base;                               /**< Aligned start of slab backing store */
    mini_os_size_t        size;                               /**< Usable byte span of initialized slab */
    mini_os_size_t        slot_stride;                        /**< >0: uniform slot stride; 0: multi-class paged */
    mini_os_uint32_t      class_count;                        /**< Active size classes (`1` when uniform) */
    mini_os_uint32_t      cookie;                             /**< Per-instance free-slot validation tag */
    mini_os_single_list_t   free_lists[MINI_OS_SLAB_CLASS_COUNT]; /**< Free slot LIFO heads per class */
    mini_os_atomic_uint32_t used_count;                         /**< Current live slot count */
    mini_os_atomic_uint32_t peak;                               /**< Peak live slot count */
#if MINI_OS_SMP
    mini_os_smp_lock_t    lock;                               /**< Internal spinlock protecting free_lists */
#endif
} mini_os_slab_t;

/**
 * @brief Initialize a standalone static @p slab over caller-supplied memory.
 * @return MINI_OS_OK on success, or MINI_OS_ERR_INVAL if arguments or backing span are too small.
 */
mini_os_err_t mini_os_slab_init(mini_os_slab_t* slab, const mini_os_slab_config_t* config);

/** @brief Reset @p slab metadata; does not touch caller-owned backing storage. */
mini_os_err_t mini_os_slab_deinit(mini_os_slab_t* slab);

/**
 * @brief Allocate @p size bytes from @p slab (O(1) LIFO pop).
 * @return 8-byte-aligned slot pointer, or MINI_OS_NULL if exhausted/invalid.
 */
void* mini_os_slab_alloc(mini_os_slab_t* slab, mini_os_size_t size);

/** @brief ISR-safe wrapper for mini_os_slab_alloc(). */
void* mini_os_slab_alloc_isr(mini_os_slab_t* slab, mini_os_size_t size);

/**
 * @brief Return @p ptr to @p slab with double-free and bounds validation.
 * @return MINI_OS_OK on success, or MINI_OS_ERR_INVAL if invalid/foreign/double-freed.
 */
mini_os_err_t mini_os_slab_free(mini_os_slab_t* slab, void* ptr);

/** @brief ISR-safe wrapper for mini_os_slab_free(). */
mini_os_err_t mini_os_slab_free_isr(mini_os_slab_t* slab, void* ptr);

/** @brief Return current allocated slot count of @p slab (0 if NULL). */
mini_os_uint32_t mini_os_slab_used(const mini_os_slab_t* slab);

/** @brief Return peak allocated slot count of @p slab (0 if NULL). */
mini_os_uint32_t mini_os_slab_peak(const mini_os_slab_t* slab);

/** @brief Reset @p slab peak count to current allocated slot count. */
mini_os_err_t mini_os_slab_reset_peak(mini_os_slab_t* slab);

/**
 * @brief Allocate @p size bytes (8-byte aligned) from the linker-backed global heap.
 * @return Payload pointer, or MINI_OS_NULL if `size == 0`, uninitialized, or OOM.
 * @note Initialized via pre-main constructor; safe from ISR once initialized.
 *       Small requests use CONFIG_MINI_OS_SLAB_STATIC (if enabled) or CONFIG_OPEN_SLAB
 *       (dynamic 16 B-quantum 1 KiB bitmap pages) first, falling back to the freelist.
 */
void* mini_os_malloc(mini_os_size_t size);

/**
 * @brief Allocate @p size bytes aligned to power-of-2 @p align from the global heap.
 * @return Aligned payload pointer, or MINI_OS_NULL on invalid args, uninitialized heap, or OOM.
 * @note Returned pointer is freed with standard mini_os_free().
 */
void* mini_os_malloc_aligned(mini_os_size_t align, mini_os_size_t size);

/**
 * @brief Free a pointer returned by mini_os_malloc() or mini_os_calloc().
 * @return MINI_OS_OK, MINI_OS_ERR_DEFER (heap not ready), or MINI_OS_ERR_INVAL.
 */
mini_os_err_t mini_os_free(void* ptr);

/**
 * @brief Allocate zero-initialized memory for `count * size` bytes.
 * @return 8-byte-aligned pointer, or MINI_OS_NULL on zero arg, overflow, or OOM.
 */
void* mini_os_calloc(mini_os_size_t count, mini_os_size_t size);

/** @brief Return O(1) free freelist bytes in the global heap (0 if not ready). */
mini_os_size_t mini_os_heap_free_space(void);

#if defined(__cplusplus)
}
#endif
#endif /* MEMORY_H */

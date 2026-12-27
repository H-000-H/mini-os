/**
 * @file memory.c
 * @author H-000-H
 * @brief Freelist + optional slab memory allocator and linker-backed global heap
 * @copyright SPDX-License-Identifier: Apache-2.0
 */

#include <memory.h>

#include "minierr.h"
#include <mem_heap.h>
#include <redef.h>

#define MINI_OS_MEMORY_ALIGN_SIZE 8u /**< Payload alignment in bytes */
#define MINI_OS_MEMORY_HDR_SIZE MINI_OS_MEMORY_ALIGN_UP(sizeof(mini_os_buffer_freelist_config_t), MINI_OS_MEMORY_ALIGN_SIZE)
#define MINI_OS_MEMORY_FREE_META (sizeof(mini_os_list_t) + sizeof(mini_os_uint32_t))
/* Minimum payload guarantees every free block accommodates `node` + boundary `footer`. */
#define MINI_OS_MEMORY_MIN_BLOCK MINI_OS_MEMORY_ALIGN_UP(MINI_OS_MEMORY_FREE_META, MINI_OS_MEMORY_ALIGN_SIZE)

#define MINI_OS_MEMORY_MAGIC_ALLOC 0xA5A5A5A5u
#define MINI_OS_MEMORY_MAGIC_FREE 0x5A5A5A5Au
#define MINI_OS_MEMORY_FLAG_PREV_FREE 0x1u /**< Preceding physical block in same segment is free */
#define MINI_OS_MEMORY_FLAG_LAST_SEG 0x2u  /**< Block is last physically in its segment */
#define MINI_OS_MEMORY_FLAG_MASK 0x3u
#define MINI_OS_MEMORY_ALIGN_LOW_MASK ((mini_os_size_t)(MINI_OS_MEMORY_ALIGN_SIZE - 1u))

MINI_OS_STATIC_INLINE mini_os_list_t* mini_os_mem_blk_node(mini_os_buffer_freelist_config_t* blk)
{
    return (mini_os_list_t*)((mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE);
}

MINI_OS_STATIC_INLINE mini_os_buffer_freelist_config_t* mini_os_mem_node_to_blk(mini_os_list_t* node)
{
    return (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)node - MINI_OS_MEMORY_HDR_SIZE);
}

MINI_OS_STATIC_INLINE mini_os_size_t mini_os_mem_blk_size(const mini_os_buffer_freelist_config_t* blk)
{
    return (mini_os_size_t)blk->size & ~MINI_OS_MEMORY_ALIGN_LOW_MASK;
}

MINI_OS_STATIC_INLINE void mini_os_mem_blk_set(mini_os_buffer_freelist_config_t* blk, mini_os_size_t payload_bytes, mini_os_uint32_t flags)
{
    blk->size = (mini_os_uint32_t)((payload_bytes & ~MINI_OS_MEMORY_ALIGN_LOW_MASK) | (flags & MINI_OS_MEMORY_FLAG_MASK));
}

MINI_OS_STATIC_INLINE mini_os_uint32_t* mini_os_mem_blk_footer(mini_os_buffer_freelist_config_t* blk)
{
    return (mini_os_uint32_t*)((mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE + mini_os_mem_blk_size(blk) - sizeof(mini_os_uint32_t));
}

/* Map aligned payload size (>= 8) monotonically onto 23 bins (exact 8..64 B + 2-subbin log2 >= 72 B). */
static mini_os_uint32_t mini_os_mem_bin_of(mini_os_size_t size)
{
    mini_os_uint32_t s32;
    mini_os_uint32_t msb;
    mini_os_uint32_t sub;
    mini_os_uint32_t idx;

    if (size < 8u)
        return 0u;
    if (size <= 64u)
        return (mini_os_uint32_t)((size >> 3) - 1u);
    if (size >= 8192u)
        return (mini_os_uint32_t)(MINI_OS_MEMORY_BINS - 1u);
    s32 = (mini_os_uint32_t)size;
    msb = 31u - (mini_os_uint32_t)MINI_OS_CLZ(s32);
    sub = (s32 >> (msb - 1u)) & 1u;
    idx = 8u + (msb - 6u) * 2u + sub;
    return (idx < (mini_os_uint32_t)MINI_OS_MEMORY_BINS) ? idx : (mini_os_uint32_t)(MINI_OS_MEMORY_BINS - 1u);
}

static void mini_os_mem_bins_reset(struct mini_os_memory* pool)
{
    mini_os_uint32_t i;

    pool->bin_bitmap = 0u;
    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_MEMORY_BINS; i++)
        mini_os_list_init(&pool->free_bins[i]);
}

#if MINI_OS_SMP
#define MINI_OS_MEMORY_LOCK_INIT(pool) mini_os_lock_init(&(pool)->lock)
#define MINI_OS_MEMORY_LOCK_ENTER(pool) mini_os_lock_enter((mini_os_smp_lock_t*)(mini_os_size_t)&(pool)->lock)
#define MINI_OS_MEMORY_LOCK_EXIT(pool, irq) mini_os_lock_exit((mini_os_smp_lock_t*)(mini_os_size_t)&(pool)->lock, (irq))
#else
#define MINI_OS_MEMORY_LOCK_INIT(pool) ((void)(pool))
#define MINI_OS_MEMORY_LOCK_ENTER(pool) ((void)(pool), mini_os_irq_save())
#define MINI_OS_MEMORY_LOCK_EXIT(pool, irq) ((void)(pool), mini_os_irq_restore(irq))
#endif

/* Insert free block into size bin, write boundary footer, and update right neighbor PREV_FREE. */
static void mini_os_memory_freelist_bin_insert(struct mini_os_memory* pool, mini_os_buffer_freelist_config_t* blk, mini_os_size_t payload_bytes, mini_os_uint32_t flags)
{
    mini_os_uint32_t bin = mini_os_mem_bin_of(payload_bytes);

    mini_os_mem_blk_set(blk, payload_bytes, flags);
    blk->magic = MINI_OS_MEMORY_MAGIC_FREE;
    *mini_os_mem_blk_footer(blk) = (mini_os_uint32_t)(MINI_OS_MEMORY_HDR_SIZE + payload_bytes);
    if ((flags & MINI_OS_MEMORY_FLAG_LAST_SEG) == 0u)
    {
        mini_os_buffer_freelist_config_t* right = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE + payload_bytes);

        right->size |= MINI_OS_MEMORY_FLAG_PREV_FREE;
    }
    {
        mini_os_list_t* bnode = mini_os_mem_blk_node(blk);

        mini_os_list_init(bnode);
        (void)mini_os_list_tail(bnode, &pool->free_bins[bin]);
    }
    pool->bin_bitmap |= (1u << bin);
    pool->free_size += MINI_OS_MEMORY_HDR_SIZE + payload_bytes;
}

static void mini_os_memory_freelist_bin_unlink(struct mini_os_memory* pool, mini_os_buffer_freelist_config_t* blk)
{
    mini_os_size_t   payload = mini_os_mem_blk_size(blk);
    mini_os_uint32_t bin = mini_os_mem_bin_of(payload);

    mini_os_list_remove(mini_os_mem_blk_node(blk));
    if (mini_os_list_is_empty(&pool->free_bins[bin]) != MINI_OS_FALSE)
        pool->bin_bitmap &= ~(1u << bin);
    pool->free_size -= MINI_OS_MEMORY_HDR_SIZE + payload;
}

/* O(1) physical boundary-tag coalesce with left/right neighbors inside same segment. */
static void mini_os_memory_freelist_merge(struct mini_os_memory* pool, mini_os_buffer_freelist_config_t* blk)
{
    mini_os_size_t   payload = mini_os_mem_blk_size(blk);
    mini_os_uint32_t flags = (mini_os_uint32_t)blk->size & MINI_OS_MEMORY_FLAG_MASK;

    if ((flags & MINI_OS_MEMORY_FLAG_PREV_FREE) != 0u)
    {
        mini_os_uint32_t                  prev_total = *((const mini_os_uint32_t*)((const mini_os_uint8_t*)blk - sizeof(mini_os_uint32_t)));
        mini_os_buffer_freelist_config_t* left = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)blk - prev_total);

        if (left->magic == MINI_OS_MEMORY_MAGIC_FREE)
        {
            mini_os_uint32_t left_prev = (mini_os_uint32_t)left->size & MINI_OS_MEMORY_FLAG_PREV_FREE;

            mini_os_memory_freelist_bin_unlink(pool, left);
            payload += MINI_OS_MEMORY_HDR_SIZE + mini_os_mem_blk_size(left);
            flags = left_prev | (flags & MINI_OS_MEMORY_FLAG_LAST_SEG);
            blk = left;
        }
    }

    if ((flags & MINI_OS_MEMORY_FLAG_LAST_SEG) == 0u)
    {
        mini_os_buffer_freelist_config_t* right = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE + payload);

        if (right->magic == MINI_OS_MEMORY_MAGIC_FREE)
        {
            mini_os_uint32_t right_last = (mini_os_uint32_t)right->size & MINI_OS_MEMORY_FLAG_LAST_SEG;

            mini_os_memory_freelist_bin_unlink(pool, right);
            payload += MINI_OS_MEMORY_HDR_SIZE + mini_os_mem_blk_size(right);
            flags = (flags & MINI_OS_MEMORY_FLAG_PREV_FREE) | right_last;
        }
    }

    mini_os_memory_freelist_bin_insert(pool, blk, payload, flags);
}

/* Validate and align allocation size without integer wrap or 32-bit block-tag truncation. */
static mini_os_bool_t mini_os_memory_align_size_checked(mini_os_size_t size, mini_os_size_t align, mini_os_size_t* out)
{
    mini_os_size_t aligned;
    mini_os_size_t max_payload = (mini_os_size_t)MINI_OS_UINT32_MAX - MINI_OS_MEMORY_HDR_SIZE;

    if (size == 0u || align == 0u || (align & (align - 1u)) != 0u)
        return MINI_OS_FALSE;
    if (size > ((mini_os_size_t)-1) - (align - 1u))
        return MINI_OS_FALSE;
    aligned = MINI_OS_MEMORY_ALIGN_UP(size, align);
    if (aligned > max_payload)
        return MINI_OS_FALSE;
    *out = aligned;
    return MINI_OS_TRUE;
}

/* Align [mem, mem + len) inward to 8-byte boundaries without integer wrap or >4GB tag overflow. */
static mini_os_bool_t mini_os_memory_align_span(void* mem, mini_os_size_t len, mini_os_uint8_t** out_base, mini_os_size_t* out_len)
{
    mini_os_size_t addr;
    mini_os_size_t end_raw;
    mini_os_size_t aligned_start;
    mini_os_size_t aligned_end;

    if (mem == MINI_OS_NULL || out_base == MINI_OS_NULL || out_len == MINI_OS_NULL)
        return MINI_OS_FALSE;
    addr = (mini_os_size_t)mem;
    if (len > ((mini_os_size_t)-1) - addr)
        return MINI_OS_FALSE;
    end_raw = addr + len;
    if (addr > ((mini_os_size_t)-1) - (MINI_OS_MEMORY_ALIGN_SIZE - 1u))
        return MINI_OS_FALSE;
    aligned_start = MINI_OS_MEMORY_ALIGN_UP(addr, MINI_OS_MEMORY_ALIGN_SIZE);
    aligned_end = MINI_OS_MEMORY_ALIGN_DOWN(end_raw, MINI_OS_MEMORY_ALIGN_SIZE);
    if (aligned_end <= aligned_start)
        return MINI_OS_FALSE;
    if (aligned_end - aligned_start < MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
        return MINI_OS_FALSE;
    if (aligned_end - aligned_start > (mini_os_size_t)MINI_OS_UINT32_MAX)
        return MINI_OS_FALSE;
    *out_base = (mini_os_uint8_t*)aligned_start;
    *out_len = aligned_end - aligned_start;
    return MINI_OS_TRUE;
}

static mini_os_bool_t mini_os_memory_ranges_overlap(const mini_os_uint8_t* a_start, mini_os_size_t a_len, const mini_os_uint8_t* b_start, mini_os_size_t b_len)
{
    if (a_start == MINI_OS_NULL || b_start == MINI_OS_NULL || a_len == 0u || b_len == 0u)
        return MINI_OS_FALSE;
    return ((mini_os_size_t)a_start < (mini_os_size_t)b_start + b_len &&
            (mini_os_size_t)b_start < (mini_os_size_t)a_start + a_len) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

/* Segregated O(1) bin search with optional high-end split (`split_high`) to keep dynamic slab pages grouped. */
static mini_os_buffer_freelist_config_t* mini_os_memory_freelist_alloc_core(struct mini_os_memory* pool, mini_os_size_t size, mini_os_bool_t split_high)
{
    mini_os_buffer_freelist_config_t* it = MINI_OS_NULL;
    mini_os_uint32_t                  bin;
    mini_os_uint32_t                  bigger_mask;
    mini_os_size_t                    it_size;
    mini_os_uint32_t                  orig_flags;
    mini_os_size_t                    remain;

    if (mini_os_memory_align_size_checked(size, MINI_OS_MEMORY_ALIGN_SIZE, &size) == MINI_OS_FALSE)
        return MINI_OS_NULL;
    if (size < MINI_OS_MEMORY_MIN_BLOCK)
        size = MINI_OS_MEMORY_MIN_BLOCK;

    bin = mini_os_mem_bin_of(size);
    if ((pool->bin_bitmap & (1u << bin)) != 0u)
    {
        mini_os_list_t* node;

        for (node = pool->free_bins[bin].next; node != &pool->free_bins[bin]; node = node->next)
        {
            mini_os_buffer_freelist_config_t* cand = mini_os_mem_node_to_blk(node);

            if (mini_os_mem_blk_size(cand) >= size)
            {
                it = cand;
                break;
            }
        }
    }

    if (it == MINI_OS_NULL)
    {
        bigger_mask = pool->bin_bitmap & ~((1u << (bin + 1u)) - 1u);
        while (bigger_mask != 0u)
        {
            mini_os_uint32_t next_bin = (mini_os_uint32_t)MINI_OS_CTZ(bigger_mask);

            bigger_mask &= (bigger_mask - 1u);
            if (next_bin < (mini_os_uint32_t)(MINI_OS_MEMORY_BINS - 1u))
            {
                /* Every block in any higher bin strictly exceeds max size of bin. */
                it = mini_os_mem_node_to_blk(pool->free_bins[next_bin].next);
                break;
            }
            {
                mini_os_list_t* node;

                for (node = pool->free_bins[next_bin].next; node != &pool->free_bins[next_bin]; node = node->next)
                {
                    mini_os_buffer_freelist_config_t* cand = mini_os_mem_node_to_blk(node);

                    if (mini_os_mem_blk_size(cand) >= size)
                    {
                        it = cand;
                        break;
                    }
                }
            }
        }
    }

    if (it == MINI_OS_NULL)
        return MINI_OS_NULL;

    it_size = mini_os_mem_blk_size(it);
    orig_flags = (mini_os_uint32_t)it->size & MINI_OS_MEMORY_FLAG_MASK;
    mini_os_memory_freelist_bin_unlink(pool, it);

    remain = it_size - size;
    if (remain >= MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
    {
        if (split_high != MINI_OS_FALSE)
        {
            mini_os_buffer_freelist_config_t* alloc_blk = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)it + remain);
            mini_os_uint32_t                  last_flag = orig_flags & MINI_OS_MEMORY_FLAG_LAST_SEG;

            mini_os_memory_freelist_bin_insert(pool, it, remain - MINI_OS_MEMORY_HDR_SIZE, orig_flags & MINI_OS_MEMORY_FLAG_PREV_FREE);
            mini_os_mem_blk_set(alloc_blk, size, MINI_OS_MEMORY_FLAG_PREV_FREE | last_flag);
            if (last_flag == 0u)
            {
                mini_os_buffer_freelist_config_t* right = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)alloc_blk + MINI_OS_MEMORY_HDR_SIZE + size);

                right->size &= ~MINI_OS_MEMORY_FLAG_PREV_FREE;
            }
            alloc_blk->magic = MINI_OS_MEMORY_MAGIC_ALLOC;
            return alloc_blk;
        }
        else
        {
            mini_os_buffer_freelist_config_t* split = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)it + MINI_OS_MEMORY_HDR_SIZE + size);

            mini_os_memory_freelist_bin_insert(pool, split, remain - MINI_OS_MEMORY_HDR_SIZE, orig_flags & MINI_OS_MEMORY_FLAG_LAST_SEG);
            mini_os_mem_blk_set(it, size, orig_flags & MINI_OS_MEMORY_FLAG_PREV_FREE);
        }
    }
    else
    {
        mini_os_mem_blk_set(it, it_size, orig_flags);
        if ((orig_flags & MINI_OS_MEMORY_FLAG_LAST_SEG) == 0u)
        {
            mini_os_buffer_freelist_config_t* right = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)it + MINI_OS_MEMORY_HDR_SIZE + it_size);

            right->size &= ~MINI_OS_MEMORY_FLAG_PREV_FREE;
        }
    }
    it->magic = MINI_OS_MEMORY_MAGIC_ALLOC;
    return it;
}

static mini_os_buffer_freelist_config_t* mini_os_memory_freelist_alloc(struct mini_os_memory* pool, mini_os_size_t size)
{
    return mini_os_memory_freelist_alloc_core(pool, size, MINI_OS_FALSE);
}

/* Segregated bin search returning a payload aligned to power-of-2 `align` (>= 8). */
static mini_os_buffer_freelist_config_t* mini_os_memory_freelist_alloc_aligned(struct mini_os_memory* pool, mini_os_size_t align, mini_os_size_t size)
{
    mini_os_uint32_t start_bin;
    mini_os_uint32_t bm;

    if (align < MINI_OS_MEMORY_ALIGN_SIZE)
        align = MINI_OS_MEMORY_ALIGN_SIZE;
    if (mini_os_memory_align_size_checked(size, MINI_OS_MEMORY_ALIGN_SIZE, &size) == MINI_OS_FALSE)
        return MINI_OS_NULL;
    if (size < MINI_OS_MEMORY_MIN_BLOCK)
        size = MINI_OS_MEMORY_MIN_BLOCK;
    if ((align & (align - 1u)) != 0u)
        return MINI_OS_NULL;
    if (align < MINI_OS_MEMORY_ALIGN_SIZE)
        align = MINI_OS_MEMORY_ALIGN_SIZE;
    if (size > ((mini_os_size_t)-1) - (MINI_OS_MEMORY_ALIGN_SIZE - 1u))
        return MINI_OS_NULL;
    size = MINI_OS_MEMORY_ALIGN_UP(size, MINI_OS_MEMORY_ALIGN_SIZE);

    start_bin = mini_os_mem_bin_of(size);
    bm = pool->bin_bitmap & ~((1u << start_bin) - 1u);
    while (bm != 0u)
    {
        mini_os_uint32_t bin = (mini_os_uint32_t)MINI_OS_CTZ(bm);
        mini_os_list_t*  node;

        bm &= (bm - 1u);
        for (node = pool->free_bins[bin].next; node != &pool->free_bins[bin]; node = node->next)
        {
            mini_os_buffer_freelist_config_t* it = mini_os_mem_node_to_blk(node);
            mini_os_size_t                    it_size = mini_os_mem_blk_size(it);
            mini_os_uint8_t*                  payload_start = (mini_os_uint8_t*)it + MINI_OS_MEMORY_HDR_SIZE;
            mini_os_uint8_t*                  block_end = payload_start + it_size;
            mini_os_size_t                    raw_top;
            mini_os_uint8_t*                  aligned_payload;
            mini_os_size_t                    prefix_bytes;
            mini_os_size_t                    remain;
            mini_os_uint32_t                  orig_flags;
            mini_os_uint32_t                  alloc_prev;
            mini_os_buffer_freelist_config_t* alloc_blk;

            if ((mini_os_size_t)(block_end - payload_start) < size)
                continue;
            /* #2 High-end split: keep low free memory contiguous and stack high-align/bitmap pages downward. */
            raw_top = (mini_os_size_t)(block_end - size);
            aligned_payload = (mini_os_uint8_t*)(raw_top & ~((mini_os_size_t)align - 1u));
            if (aligned_payload < payload_start)
                continue;
            while (aligned_payload != payload_start &&
                   (mini_os_size_t)(aligned_payload - payload_start) < MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
            {
                if ((mini_os_size_t)(aligned_payload - payload_start) < align)
                {
                    aligned_payload = MINI_OS_NULL;
                    break;
                }
                aligned_payload -= align;
            }
            if (aligned_payload == MINI_OS_NULL || (mini_os_size_t)(block_end - aligned_payload) < size)
                continue;

            orig_flags = (mini_os_uint32_t)it->size & MINI_OS_MEMORY_FLAG_MASK;
            mini_os_memory_freelist_bin_unlink(pool, it);

            if (aligned_payload == payload_start)
            {
                alloc_blk = it;
                alloc_prev = orig_flags & MINI_OS_MEMORY_FLAG_PREV_FREE;
            }
            else
            {
                prefix_bytes = (mini_os_size_t)(aligned_payload - payload_start);
                alloc_blk = (mini_os_buffer_freelist_config_t*)(aligned_payload - MINI_OS_MEMORY_HDR_SIZE);
                mini_os_memory_freelist_bin_insert(pool, it, prefix_bytes - MINI_OS_MEMORY_HDR_SIZE, orig_flags & MINI_OS_MEMORY_FLAG_PREV_FREE);
                alloc_prev = MINI_OS_MEMORY_FLAG_PREV_FREE;
            }

            remain = (mini_os_size_t)(block_end - (aligned_payload + size));
            if (remain >= MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
            {
                mini_os_buffer_freelist_config_t* split = (mini_os_buffer_freelist_config_t*)(aligned_payload + size);

                mini_os_memory_freelist_bin_insert(pool, split, remain - MINI_OS_MEMORY_HDR_SIZE, orig_flags & MINI_OS_MEMORY_FLAG_LAST_SEG);
                mini_os_mem_blk_set(alloc_blk, size, alloc_prev);
            }
            else
            {
                mini_os_uint32_t alloc_last = orig_flags & MINI_OS_MEMORY_FLAG_LAST_SEG;

                mini_os_mem_blk_set(alloc_blk, size + remain, alloc_prev | alloc_last);
                if (alloc_last == 0u)
                {
                    mini_os_buffer_freelist_config_t* right = (mini_os_buffer_freelist_config_t*)(aligned_payload + size + remain);

                    right->size &= ~MINI_OS_MEMORY_FLAG_PREV_FREE;
                }
            }
            alloc_blk->magic = MINI_OS_MEMORY_MAGIC_ALLOC;
            return alloc_blk;
        }
    }
    return MINI_OS_NULL;
}

/* Validate header magic/alignment (rejects double-free or corruption) and coalesce in O(1). */
static mini_os_bool_t mini_os_memory_freelist_free(struct mini_os_memory* pool, void* ptr)
{
    mini_os_buffer_freelist_config_t* blk;
    mini_os_size_t                    blk_sz;

    if (((mini_os_size_t)ptr & MINI_OS_MEMORY_ALIGN_LOW_MASK) != 0u)
        return MINI_OS_FALSE;
    blk = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)ptr - MINI_OS_MEMORY_HDR_SIZE);
    if (blk->magic != MINI_OS_MEMORY_MAGIC_ALLOC)
        return MINI_OS_FALSE;
    if ((blk->size & (MINI_OS_MEMORY_ALIGN_LOW_MASK & ~MINI_OS_MEMORY_FLAG_MASK)) != 0u)
        return MINI_OS_FALSE;
    blk_sz = mini_os_mem_blk_size(blk);
    if (blk_sz < MINI_OS_MEMORY_MIN_BLOCK)
        return MINI_OS_FALSE;
    blk->magic = MINI_OS_MEMORY_MAGIC_FREE;
    mini_os_memory_freelist_merge(pool, blk);
    return MINI_OS_TRUE;
}

/* Insert segment keeping `pool->segs` sorted by `len` ascending; returns 0 or -1 if full. */
static mini_os_int32_t mini_os_memory_seg_add(struct mini_os_memory* pool, mini_os_uint8_t* base, mini_os_size_t len)
{
    mini_os_uint32_t insert_index;
    mini_os_uint32_t shift_index;

    if (pool->seg_count >= MINI_OS_MEMORY_MAX_SEGS)
        return -1;
    for (insert_index = 0; insert_index < pool->seg_count; insert_index++)
        if (len < pool->segs[insert_index].len)
            break;
    for (shift_index = pool->seg_count; shift_index > insert_index; shift_index--)
        pool->segs[shift_index] = pool->segs[shift_index - 1];
    pool->segs[insert_index].base = base;
    pool->segs[insert_index].len = len;
    pool->seg_count++;
    return 0;
}

/* Return TRUE if `ptr` lies within `[base + HDR_SIZE, base + len]` of any segment. */
static mini_os_bool_t mini_os_memory_ptr_in_segments(const struct mini_os_memory* pool, const void* ptr)
{
    mini_os_uint32_t i;

    for (i = 0; i < pool->seg_count; i++)
    {
        const mini_os_uint8_t* base = pool->segs[i].base;
        const mini_os_uint8_t* end = base + pool->segs[i].len;

        if ((const mini_os_uint8_t*)ptr >= base + MINI_OS_MEMORY_HDR_SIZE && (const mini_os_uint8_t*)ptr < end)
            return MINI_OS_TRUE;
    }
    return MINI_OS_FALSE;
}

static void mini_os_copy_name(char* dst, const char* src)
{
    mini_os_size_t len = 0u;

    if (src != MINI_OS_NULL)
    {
        while (len < (mini_os_size_t)(MINI_OS_MEMORY_NAME_LEN - 1) && src[len] != '\0')
        {
            dst[len] = src[len];
            len++;
        }
    }
    dst[len] = '\0';
}

/* Shared slab helpers: slot cookie double-free guard, O(1) push/pop, and standalone mini_os_slab_t API. */
static mini_os_uint32_t* mini_os_slab_slot_tag(void* ptr)
{
    return (mini_os_uint32_t*)((mini_os_single_list_t*)ptr + 1);
}

/* Map `size` to class `0..CLASS_COUNT-1`, or `CLASS_COUNT` if above max slab size. */
static mini_os_uint32_t mini_os_slab_class_of(mini_os_size_t size)
{
    mini_os_uint32_t cls = 0;

    while (cls + 1u < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT && size > ((mini_os_size_t)MINI_OS_SLAB_MINI_BYTES << cls))
        cls++;
    if (size > ((mini_os_size_t)MINI_OS_SLAB_MINI_BYTES << cls))
        return (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT;
    return cls;
}

static void* mini_os_slab_pop_slot(mini_os_single_list_t* free_head)
{
    mini_os_single_list_t* slot;

    if (mini_os_single_list_is_empty(free_head) == MINI_OS_TRUE)
        return MINI_OS_NULL;
    slot = free_head->next;
    mini_os_single_list_remove(slot, free_head);
    *mini_os_slab_slot_tag(slot) = 0u;
    return (void*)slot;
}

static mini_os_int32_t mini_os_slab_push_slot(mini_os_single_list_t* free_head, mini_os_uint32_t cookie, void* ptr)
{
    mini_os_single_list_t* slot = (mini_os_single_list_t*)ptr;

    if (*mini_os_slab_slot_tag(slot) == cookie)
    {
        mini_os_single_list_t* it;

        for (it = free_head->next; it != free_head; it = it->next)
        {
            if (it == slot)
                return -1;
        }
    }
    mini_os_single_list_init(slot);
    *mini_os_slab_slot_tag(slot) = cookie;
    mini_os_single_list_push_heap(free_head, slot);
    return 1;
}

static void mini_os_slab_link_range(mini_os_uint8_t* ptr, mini_os_size_t count, mini_os_size_t stride, mini_os_single_list_t* head,
                                    mini_os_uint32_t cookie)
{
    mini_os_size_t i = count;

    while (i > 0u)
    {
        mini_os_single_list_t* slot;

        i--;
        slot = (mini_os_single_list_t*)(ptr + i * stride);
        mini_os_single_list_init(slot);
        *mini_os_slab_slot_tag(slot) = cookie;
        mini_os_single_list_push_heap(head, slot);
    }
}

mini_os_err_t mini_os_slab_init(mini_os_slab_t* slab, const mini_os_slab_config_t* config)
{
    mini_os_uint8_t* aligned_base;
    mini_os_size_t   aligned_len;
    mini_os_uint32_t cls;
    mini_os_uint32_t cookie;

    if (slab == MINI_OS_NULL || config == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_memory_align_span(config->static_mem, config->static_len, &aligned_base, &aligned_len) == MINI_OS_FALSE)
        return MINI_OS_ERR_INVAL;

    for (cls = 0u; cls < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT; cls++)
        mini_os_single_list_init(&slab->free_lists[cls]);

    cookie = MINI_OS_MEMORY_MAGIC_FREE ^ (mini_os_uint32_t)(mini_os_size_t)slab;
    if (config->slot_size > 0u)
    {
        mini_os_size_t stride;
        mini_os_size_t count;

        if (config->slot_size > ((mini_os_size_t)-1) - (MINI_OS_MEMORY_ALIGN_SIZE - 1u))
            return MINI_OS_ERR_INVAL;
        stride = MINI_OS_MEMORY_ALIGN_UP(config->slot_size, MINI_OS_MEMORY_ALIGN_SIZE);
        if (stride < (mini_os_size_t)MINI_OS_SLAB_MINI_BYTES)
            stride = (mini_os_size_t)MINI_OS_SLAB_MINI_BYTES;
        count = aligned_len / stride;
        if (count == 0u)
            return MINI_OS_ERR_INVAL;
        slab->base = aligned_base;
        slab->size = count * stride;
        slab->slot_stride = stride;
        slab->class_count = 1u;
        slab->cookie = cookie;
        mini_os_slab_link_range(aligned_base, count, stride, &slab->free_lists[0], cookie);
    }
    else
    {
        mini_os_size_t seg_total = aligned_len / (mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE;
        mini_os_size_t i;

        if (seg_total == 0u)
            return MINI_OS_ERR_INVAL;
        slab->base = aligned_base;
        slab->size = seg_total * (mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE;
        slab->slot_stride = 0u;
        slab->class_count = (seg_total < (mini_os_size_t)MINI_OS_SLAB_CLASS_COUNT) ? (mini_os_uint32_t)seg_total
                                                                                 : (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT;
        slab->cookie = cookie;
        for (i = 0u; i < seg_total; i++)
        {
            mini_os_size_t slot_sz;
            mini_os_size_t slot_cnt;

            cls = (mini_os_uint32_t)(i % slab->class_count);
            slot_sz = (mini_os_size_t)MINI_OS_SLAB_MINI_BYTES << cls;
            slot_cnt = (mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE / slot_sz;
            mini_os_slab_link_range(aligned_base + i * (mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE, slot_cnt, slot_sz, &slab->free_lists[cls], cookie);
        }
    }

    mini_os_copy_name(slab->name, config->name);
    MINI_OS_MEMORY_LOCK_INIT(slab);
    MINI_OS_ATOMIC_STORE(&slab->used_count, 0u, MINI_OS_RELEASE);
    MINI_OS_ATOMIC_STORE(&slab->peak, 0u, MINI_OS_RELEASE);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_slab_deinit(mini_os_slab_t* slab)
{
    mini_os_uint32_t cls;
    mini_os_irq_t    lock_state;

    if (slab == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(slab);
    slab->base = MINI_OS_NULL;
    slab->size = 0u;
    slab->slot_stride = 0u;
    slab->class_count = 0u;
    slab->cookie = 0u;
    for (cls = 0u; cls < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT; cls++)
        mini_os_single_list_init(&slab->free_lists[cls]);
    MINI_OS_ATOMIC_STORE(&slab->used_count, 0u, MINI_OS_RELEASE);
    MINI_OS_ATOMIC_STORE(&slab->peak, 0u, MINI_OS_RELEASE);
    MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
    return MINI_OS_OK;
}

void* mini_os_slab_alloc(mini_os_slab_t* slab, mini_os_size_t size)
{
    void*            ptr = MINI_OS_NULL;
    mini_os_uint32_t cls;
    mini_os_irq_t    lock_state;

    if (slab == MINI_OS_NULL || size == 0u)
        return MINI_OS_NULL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(slab);
    if (slab->base == MINI_OS_NULL || slab->class_count == 0u)
    {
        MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
        return MINI_OS_NULL;
    }
    if (slab->slot_stride > 0u)
    {
        if (size > slab->slot_stride)
        {
            MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
            return MINI_OS_NULL;
        }
        cls = 0u;
    }
    else
    {
        cls = mini_os_slab_class_of(size);
        if (cls >= slab->class_count)
        {
            MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
            return MINI_OS_NULL;
        }
    }
    ptr = mini_os_slab_pop_slot(&slab->free_lists[cls]);
    if (ptr != MINI_OS_NULL)
    {
        mini_os_uint32_t used = MINI_OS_ATOMIC_LOAD(&slab->used_count, MINI_OS_RELAXED) + 1u;

        MINI_OS_ATOMIC_STORE(&slab->used_count, used, MINI_OS_RELEASE);
        if (used > MINI_OS_ATOMIC_LOAD(&slab->peak, MINI_OS_RELAXED))
            MINI_OS_ATOMIC_STORE(&slab->peak, used, MINI_OS_RELEASE);
    }
    MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
    return ptr;
}

void* mini_os_slab_alloc_isr(mini_os_slab_t* slab, mini_os_size_t size) { return mini_os_slab_alloc(slab, size); }

/* Return: 1 = freed, 0 = outside slab (caller falls back to heap), -1 = misaligned or double-free. */
static mini_os_int32_t mini_os_slab_try_free(mini_os_slab_t* slab, void* ptr)
{
    mini_os_irq_t          lock_state;
    const mini_os_uint8_t* p;
    mini_os_size_t         offset;
    mini_os_uint32_t       cls;
    mini_os_int32_t        ret;

    if (slab == MINI_OS_NULL || ptr == MINI_OS_NULL)
        return 0;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(slab);
    if (slab->base == MINI_OS_NULL || slab->class_count == 0u)
    {
        MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
        return 0;
    }
    p = (const mini_os_uint8_t*)ptr;
    if (p < slab->base || p >= slab->base + slab->size)
    {
        MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
        return 0;
    }
    offset = (mini_os_size_t)(p - slab->base);
    if (slab->slot_stride > 0u)
    {
        if ((offset % slab->slot_stride) != 0u)
        {
            MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
            return -1;
        }
        cls = 0u;
    }
    else
    {
        mini_os_size_t page_idx = offset / (mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE;
        mini_os_size_t page_off = offset & ((mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE - 1u);
        mini_os_size_t slot_sz;

        cls = (mini_os_uint32_t)(page_idx % slab->class_count);
        slot_sz = (mini_os_size_t)MINI_OS_SLAB_MINI_BYTES << cls;
        if ((page_off & (slot_sz - 1u)) != 0u)
        {
            MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
            return -1;
        }
    }
    ret = mini_os_slab_push_slot(&slab->free_lists[cls], slab->cookie, ptr);
    if (ret == 1)
    {
        mini_os_uint32_t used = MINI_OS_ATOMIC_LOAD(&slab->used_count, MINI_OS_RELAXED);

        if (used > 0u)
            MINI_OS_ATOMIC_STORE(&slab->used_count, used - 1u, MINI_OS_RELEASE);
    }
    MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
    return ret;
}

mini_os_err_t mini_os_slab_free(mini_os_slab_t* slab, void* ptr)
{
    return (mini_os_slab_try_free(slab, ptr) == 1) ? MINI_OS_OK : MINI_OS_ERR_INVAL;
}

mini_os_err_t mini_os_slab_free_isr(mini_os_slab_t* slab, void* ptr) { return mini_os_slab_free(slab, ptr); }

mini_os_uint32_t mini_os_slab_used(const mini_os_slab_t* slab)
{
    if (slab == MINI_OS_NULL)
        return 0u;
    return MINI_OS_ATOMIC_LOAD(&slab->used_count, MINI_OS_ACQUIRE);
}

mini_os_uint32_t mini_os_slab_peak(const mini_os_slab_t* slab)
{
    if (slab == MINI_OS_NULL)
        return 0u;
    return MINI_OS_ATOMIC_LOAD(&slab->peak, MINI_OS_ACQUIRE);
}

mini_os_err_t mini_os_slab_reset_peak(mini_os_slab_t* slab)
{
    mini_os_irq_t lock_state;

    if (slab == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(slab);
    MINI_OS_ATOMIC_STORE(&slab->peak, MINI_OS_ATOMIC_LOAD(&slab->used_count, MINI_OS_RELAXED), MINI_OS_RELEASE);
    MINI_OS_MEMORY_LOCK_EXIT(slab, lock_state);
    return MINI_OS_OK;
}

/* #3 Dynamic 16 B-quantum dual-bitmap 1 KiB pages (CONFIG_OPEN_SLAB). */
#ifdef CONFIG_OPEN_SLAB

#define MINI_OS_BM_BLOOM_SHIFT 10u
#define MINI_OS_BM_BUCKET_NONE 0xFFu

typedef struct mini_os_bm_page
{
    mini_os_list_t   all_node; /**< Member in pool->bm_pages */
    mini_os_list_t   bkt_node; /**< Member in pool->bm_avail[bucket] while non-full */
    mini_os_uint64_t busy_bm;  /**< Bit q = 1 while quantum q (16 B) is allocated */
    mini_os_uint64_t end_bm;   /**< Bit q = 1 at the final quantum of an allocation */
    mini_os_uint8_t  bucket;   /**< Current availability bucket 0..3, or MINI_OS_BM_BUCKET_NONE */
} mini_os_bm_page_t;

#define MINI_OS_BM_PAGE_HDR_SIZE MINI_OS_MEMORY_ALIGN_UP(sizeof(mini_os_bm_page_t), MINI_OS_MEMORY_ALIGN_SIZE)

static mini_os_uint32_t mini_os_ctz64(mini_os_uint64_t v)
{
    mini_os_uint32_t lo = (mini_os_uint32_t)v;

    if (lo != 0u)
        return (mini_os_uint32_t)MINI_OS_CTZ(lo);
    return 32u + (mini_os_uint32_t)MINI_OS_CTZ((mini_os_uint32_t)(v >> 32));
}

static void mini_os_bm_bloom_mark(mini_os_uint64_t* bloom, const mini_os_uint8_t* start, mini_os_size_t len)
{
    mini_os_size_t a = (mini_os_size_t)start >> MINI_OS_BM_BLOOM_SHIFT;
    mini_os_size_t b = ((mini_os_size_t)start + len - 1u) >> MINI_OS_BM_BLOOM_SHIFT;
    mini_os_size_t c;

    if (b - a >= 64u)
    {
        *bloom = ~(mini_os_uint64_t)0u;
        return;
    }
    for (c = a; c <= b; c++)
        *bloom |= ((mini_os_uint64_t)1u << (c & 63u));
}

static void mini_os_bm_bloom_rebuild(struct mini_os_memory* pool)
{
    mini_os_list_t* node;

    pool->bm_bloom = 0u;
    for (node = pool->bm_pages.next; node != &pool->bm_pages; node = node->next)
    {
        mini_os_bm_page_t* pg = mini_os_container_of(node, mini_os_bm_page_t, all_node);

        mini_os_bm_bloom_mark(&pool->bm_bloom, (const mini_os_uint8_t*)pg, MINI_OS_BM_PAGE_HDR_SIZE + (mini_os_size_t)MINI_OS_BM_PAGE_BYTES);
    }
}

/* SWAR contiguous k-bit free-run finder over a 64-quantum bitmap (O(log k) shifts). */
static mini_os_uint64_t mini_os_bm_find_run(mini_os_uint64_t f, mini_os_uint32_t k)
{
    mini_os_uint64_t run = ~(mini_os_uint64_t)0u;
    mini_os_uint64_t step = f;
    mini_os_uint32_t rem = k;
    mini_os_uint32_t shift = 0u;
    mini_os_uint32_t width = 1u;

    if (k == 0u || k > (mini_os_uint32_t)MINI_OS_BM_PAGE_QUANTUMS)
        return 0u;
    while (rem != 0u)
    {
        if ((rem & 1u) != 0u)
        {
            run &= (shift == 0u) ? step : (step >> shift);
            shift += width;
        }
        rem >>= 1u;
        if (rem == 0u)
            break;
        step &= (step >> width);
        width <<= 1u;
    }
    return run;
}

static mini_os_uint8_t mini_os_bm_calc_bucket(mini_os_uint64_t f)
{
    mini_os_uint64_t f2;
    mini_os_uint64_t f4;
    mini_os_uint64_t f8;

    if (f == 0u)
        return MINI_OS_BM_BUCKET_NONE;
    f2 = f & (f >> 1u);
    if (f2 == 0u)
        return 0u; /* max_run == 1 */
    f4 = f2 & (f2 >> 2u);
    if (f4 == 0u)
        return 1u; /* max_run in 2..3 */
    f8 = f4 & (f4 >> 4u);
    if (f8 == 0u)
        return 2u; /* max_run in 4..7 */
    return 3u;     /* max_run >= 8 */
}

static mini_os_uint32_t mini_os_bm_req_bucket(mini_os_uint32_t k)
{
    if (k <= 1u)
        return 0u;
    if (k == 2u)
        return 1u;
    if (k <= 4u)
        return 2u;
    return 3u;
}

static void mini_os_bm_page_unlist_bucket(struct mini_os_memory* pool, mini_os_bm_page_t* pg)
{
    mini_os_uint8_t bkt = pg->bucket;

    if (bkt >= (mini_os_uint8_t)MINI_OS_BM_BUCKET_COUNT)
        return;
    mini_os_list_remove(&pg->bkt_node);
    if (mini_os_list_is_empty(&pool->bm_avail[bkt]) == MINI_OS_TRUE)
        pool->bm_avail_mask &= (mini_os_uint8_t)~(1u << bkt);
    pg->bucket = MINI_OS_BM_BUCKET_NONE;
}

static void mini_os_bm_page_rebalance(struct mini_os_memory* pool, mini_os_bm_page_t* pg, mini_os_bool_t on_free)
{
    mini_os_uint8_t new_bkt = mini_os_bm_calc_bucket(~pg->busy_bm);
    mini_os_uint8_t old_bkt = pg->bucket;

    if (new_bkt == old_bkt)
        return;
    mini_os_bm_page_unlist_bucket(pool, pg);
    if (new_bkt < (mini_os_uint8_t)MINI_OS_BM_BUCKET_COUNT)
    {
        /* Keep partial draining pages toward tail of bucket 3 while filling hot/newly opened gaps from head. */
        if (on_free != MINI_OS_FALSE && new_bkt == 3u && old_bkt < 3u)
            (void)mini_os_list_tail(&pg->bkt_node, &pool->bm_avail[new_bkt]);
        else
            (void)mini_os_list_head(&pg->bkt_node, &pool->bm_avail[new_bkt]);
        pool->bm_avail_mask |= (mini_os_uint8_t)(1u << new_bkt);
        pg->bucket = new_bkt;
    }
}

static void mini_os_memory_bm_reset(struct mini_os_memory* pool)
{
    mini_os_uint32_t bkt;

    mini_os_list_init(&pool->bm_pages);
    for (bkt = 0u; bkt < (mini_os_uint32_t)MINI_OS_BM_BUCKET_COUNT; bkt++)
        mini_os_list_init(&pool->bm_avail[bkt]);
    pool->bm_bloom = 0u;
    pool->bm_size = 0u;
    pool->bm_page_count = 0u;
    pool->bm_avail_mask = 0u;
}

/* Allocate `size` (1..MINI_OS_OPEN_BM_MAX_BYTES) from a 16 B-quantum 1 KiB bitmap page; borrows high-split page on demand. */
static void* mini_os_memory_bm_alloc(struct mini_os_memory* pool, mini_os_size_t size)
{
    mini_os_uint32_t   k = (mini_os_uint32_t)((size + (mini_os_size_t)MINI_OS_BM_QUANTUM - 1u) / (mini_os_size_t)MINI_OS_BM_QUANTUM);
    mini_os_uint32_t   req_bkt;
    mini_os_uint32_t   bmask;
    mini_os_bm_page_t* chosen_pg = MINI_OS_NULL;
    mini_os_uint64_t   chosen_run = 0u;
    mini_os_uint32_t   q;
    mini_os_uint64_t   run_mask;
    mini_os_uint8_t*   slots;

    if (k == 0u)
        k = 1u;
    if (k > (mini_os_uint32_t)MINI_OS_BM_PAGE_QUANTUMS)
        return MINI_OS_NULL;

    req_bkt = mini_os_bm_req_bucket(k);
    bmask = (mini_os_uint32_t)pool->bm_avail_mask & ~((1u << req_bkt) - 1u);
    while (bmask != 0u && chosen_pg == MINI_OS_NULL)
    {
        mini_os_uint32_t bkt = (mini_os_uint32_t)MINI_OS_CTZ(bmask);
        mini_os_list_t*  node;

        bmask &= (bmask - 1u);
        for (node = pool->bm_avail[bkt].next; node != &pool->bm_avail[bkt]; node = node->next)
        {
            mini_os_bm_page_t* pg = mini_os_container_of(node, mini_os_bm_page_t, bkt_node);
            mini_os_uint64_t   run = mini_os_bm_find_run(~pg->busy_bm, k);

            if (run != 0u)
            {
                chosen_pg = pg;
                chosen_run = run;
                break;
            }
        }
    }

    if (chosen_pg == MINI_OS_NULL)
    {
        /* Borrow 1 KiB page from high end of freelist so variable allocations stay contiguous below. */
        mini_os_buffer_freelist_config_t* blk =
            mini_os_memory_freelist_alloc_core(pool, MINI_OS_BM_PAGE_HDR_SIZE + (mini_os_size_t)MINI_OS_BM_PAGE_BYTES, MINI_OS_TRUE);

        if (blk == MINI_OS_NULL)
            return MINI_OS_NULL;
        chosen_pg = (mini_os_bm_page_t*)((mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE);
        mini_os_list_init(&chosen_pg->all_node);
        mini_os_list_init(&chosen_pg->bkt_node);
        chosen_pg->busy_bm = 0u;
        chosen_pg->end_bm = 0u;
        chosen_pg->bucket = MINI_OS_BM_BUCKET_NONE;
        (void)mini_os_list_tail(&chosen_pg->all_node, &pool->bm_pages);
        pool->bm_size += (mini_os_size_t)MINI_OS_BM_PAGE_BYTES;
        pool->bm_page_count++;
        mini_os_bm_bloom_mark(&pool->bm_bloom, (const mini_os_uint8_t*)chosen_pg,
                              MINI_OS_BM_PAGE_HDR_SIZE + (mini_os_size_t)MINI_OS_BM_PAGE_BYTES);
        mini_os_bm_page_rebalance(pool, chosen_pg, MINI_OS_FALSE);
        chosen_run = mini_os_bm_find_run(~chosen_pg->busy_bm, k);
        if (chosen_run == 0u)
            return MINI_OS_NULL;
    }

    q = mini_os_ctz64(chosen_run);
    run_mask = (k == 64u) ? ~(mini_os_uint64_t)0u : ((((mini_os_uint64_t)1u << k) - 1u) << q);
    chosen_pg->busy_bm |= run_mask;
    chosen_pg->end_bm |= ((mini_os_uint64_t)1u << (q + k - 1u));
    mini_os_bm_page_rebalance(pool, chosen_pg, MINI_OS_FALSE);
    slots = (mini_os_uint8_t*)chosen_pg + MINI_OS_BM_PAGE_HDR_SIZE;
    return slots + ((mini_os_size_t)q * (mini_os_size_t)MINI_OS_BM_QUANTUM);
}

/* Return quantum run to owning page and coalesce the entire page back to freelist when empty. */
static mini_os_int32_t mini_os_memory_bm_free(struct mini_os_memory* pool, void* ptr)
{
    const mini_os_uint8_t* p = (const mini_os_uint8_t*)ptr;
    mini_os_uint64_t       bit;
    mini_os_list_t*        node;

    if (pool->bm_page_count == 0u)
        return 0;
    bit = (mini_os_uint64_t)1u << (((mini_os_size_t)ptr >> MINI_OS_BM_BLOOM_SHIFT) & 63u);
    if ((pool->bm_bloom & bit) == 0u)
        return 0;

    for (node = pool->bm_pages.next; node != &pool->bm_pages; node = node->next)
    {
        mini_os_bm_page_t*     pg = mini_os_container_of(node, mini_os_bm_page_t, all_node);
        const mini_os_uint8_t* slots = (const mini_os_uint8_t*)pg + MINI_OS_BM_PAGE_HDR_SIZE;

        if (p >= (const mini_os_uint8_t*)pg && p < slots)
            return -1;
        if (p >= slots && p < slots + (mini_os_size_t)MINI_OS_BM_PAGE_BYTES)
        {
            mini_os_size_t   off = (mini_os_size_t)(p - slots);
            mini_os_uint32_t q;
            mini_os_uint64_t end_tail;
            mini_os_uint32_t len_q;
            mini_os_uint64_t run_mask;

            if ((off & ((mini_os_size_t)MINI_OS_BM_QUANTUM - 1u)) != 0u)
                return -1;
            q = (mini_os_uint32_t)(off / (mini_os_size_t)MINI_OS_BM_QUANTUM);
            if (q >= (mini_os_uint32_t)MINI_OS_BM_PAGE_QUANTUMS)
                return -1;
            if (((pg->busy_bm >> q) & (mini_os_uint64_t)1u) == 0u)
                return -1;
            if (q > 0u &&
                ((pg->busy_bm >> (q - 1u)) & (mini_os_uint64_t)1u) != 0u &&
                ((pg->end_bm >> (q - 1u)) & (mini_os_uint64_t)1u) == 0u)
                return -1;
            end_tail = pg->end_bm >> q;
            if (end_tail == 0u)
                return -1;
            len_q = mini_os_ctz64(end_tail) + 1u;
            if (q + len_q > (mini_os_uint32_t)MINI_OS_BM_PAGE_QUANTUMS)
                return -1;
            run_mask = (len_q == 64u) ? ~(mini_os_uint64_t)0u : ((((mini_os_uint64_t)1u << len_q) - 1u) << q);
            if ((pg->busy_bm & run_mask) != run_mask)
                return -1;
            pg->busy_bm &= ~run_mask;
            pg->end_bm &= ~((mini_os_uint64_t)1u << (q + len_q - 1u));
            if (pg->busy_bm == 0u)
            {
                mini_os_bm_page_unlist_bucket(pool, pg);
                mini_os_list_remove(&pg->all_node);
                pool->bm_size -= (mini_os_size_t)MINI_OS_BM_PAGE_BYTES;
                pool->bm_page_count--;
                mini_os_bm_bloom_rebuild(pool);
                (void)mini_os_memory_freelist_free(pool, (void*)pg);
            }
            else
            {
                mini_os_bm_page_rebalance(pool, pg, MINI_OS_TRUE);
            }
            return 1;
        }
    }
    return 0;
}

#endif /* CONFIG_OPEN_SLAB */

mini_os_err_t mini_os_memory_init(mini_os_memory_t* pool, const mini_os_memory_config_t* config)
{
    mini_os_buffer_freelist_config_t* whole;
    mini_os_uint8_t*                  aligned_base;
    mini_os_size_t                    aligned_len;

    if (pool == MINI_OS_NULL || config == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (mini_os_memory_align_span(config->static_mem, config->static_len, &aligned_base, &aligned_len) == MINI_OS_FALSE)
        return MINI_OS_ERR_INVAL;

    mini_os_copy_name(pool->name, config->name);

    pool->pool_base = aligned_base;
    pool->pool_size = aligned_len;
    pool->total_size = aligned_len;
    pool->free_size = 0;
    mini_os_mem_bins_reset(pool);
    MINI_OS_MEMORY_LOCK_INIT(pool);
    pool->seg_count = 0;
    MINI_OS_ATOMIC_STORE(&pool->used_count, 0, MINI_OS_RELEASE);
    MINI_OS_ATOMIC_STORE(&pool->peak, 0, MINI_OS_RELEASE);
#ifdef CONFIG_OPEN_SLAB
    mini_os_memory_bm_reset(pool);
#endif

    if (mini_os_memory_seg_add(pool, aligned_base, aligned_len) != 0)
    {
        pool->pool_base = MINI_OS_NULL;
        pool->pool_size = 0;
        pool->total_size = 0;
        return MINI_OS_ERR_NOSPC;
    }
    whole = (mini_os_buffer_freelist_config_t*)aligned_base;
    mini_os_memory_freelist_bin_insert(pool, whole, aligned_len - MINI_OS_MEMORY_HDR_SIZE, MINI_OS_MEMORY_FLAG_LAST_SEG);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_memory_deinit(mini_os_memory_t* pool)
{
    mini_os_irq_t lock_state;

    if (pool == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    mini_os_mem_bins_reset(pool);
    pool->seg_count = 0;
    pool->pool_base = MINI_OS_NULL;
    pool->pool_size = 0;
    pool->total_size = 0;
    pool->free_size = 0;
    MINI_OS_ATOMIC_STORE(&pool->used_count, 0, MINI_OS_RELEASE);
    MINI_OS_ATOMIC_STORE(&pool->peak, 0, MINI_OS_RELEASE);
#ifdef CONFIG_OPEN_SLAB
    mini_os_memory_bm_reset(pool);
#endif
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return MINI_OS_OK;
}

/* Update `used_count` and `peak` (caller holds pool lock). */
static void mini_os_memory_count_alloc(struct mini_os_memory* pool)
{
    mini_os_uint32_t used = MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_RELAXED) + 1u;

    MINI_OS_ATOMIC_STORE(&pool->used_count, used, MINI_OS_RELEASE);
    if (used > MINI_OS_ATOMIC_LOAD(&pool->peak, MINI_OS_RELAXED))
        MINI_OS_ATOMIC_STORE(&pool->peak, used, MINI_OS_RELEASE);
}

void* mini_os_memory_alloc(mini_os_memory_t* pool, mini_os_size_t size)
{
    void*         ptr = MINI_OS_NULL;
    mini_os_irq_t lock_state;

    if (pool == MINI_OS_NULL || size == 0)
        return MINI_OS_NULL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
#ifdef CONFIG_OPEN_SLAB
    if (size <= MINI_OS_OPEN_BM_MAX_BYTES)
        ptr = mini_os_memory_bm_alloc(pool, size);
#endif
    if (ptr == MINI_OS_NULL)
    {
        mini_os_buffer_freelist_config_t* blk = mini_os_memory_freelist_alloc(pool, size);

        if (blk != MINI_OS_NULL)
            ptr = (mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE;
    }
    if (ptr != MINI_OS_NULL)
        mini_os_memory_count_alloc(pool);
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return ptr;
}

void* mini_os_memory_alloc_aligned(mini_os_memory_t* pool, mini_os_size_t align, mini_os_size_t size)
{
    void*                             ptr = MINI_OS_NULL;
    mini_os_buffer_freelist_config_t* blk;
    mini_os_irq_t                     lock_state;

    if (pool == MINI_OS_NULL || size == 0u || align == 0u || (align & (align - 1u)) != 0u)
        return MINI_OS_NULL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    blk = mini_os_memory_freelist_alloc_aligned(pool, align, size);
    if (blk != MINI_OS_NULL)
    {
        ptr = (mini_os_uint8_t*)blk + MINI_OS_MEMORY_HDR_SIZE;
        mini_os_memory_count_alloc(pool);
    }
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return ptr;
}

mini_os_err_t mini_os_memory_free(mini_os_memory_t* pool, void* ptr)
{
    mini_os_irq_t   lock_state;
    mini_os_int32_t bm_ret = 0;
    mini_os_bool_t  freed = MINI_OS_FALSE;

    if (pool == MINI_OS_NULL || ptr == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
#ifdef CONFIG_OPEN_SLAB
    bm_ret = mini_os_memory_bm_free(pool, ptr);
    if (bm_ret > 0)
        freed = MINI_OS_TRUE;
#endif
    /* bm_ret == 0: outside bitmap zone -> try freelist; -1: invalid/double-free bitmap ptr -> reject */
    if (freed == MINI_OS_FALSE && bm_ret == 0 && mini_os_memory_ptr_in_segments(pool, ptr) == MINI_OS_TRUE)
    {
        freed = mini_os_memory_freelist_free(pool, ptr);
    }
    if (freed == MINI_OS_TRUE)
    {
        mini_os_uint32_t used = MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_RELAXED);

        if (used > 0u)
            MINI_OS_ATOMIC_STORE(&pool->used_count, used - 1u, MINI_OS_RELEASE);
    }
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return (freed == MINI_OS_TRUE) ? MINI_OS_OK : MINI_OS_ERR_INVAL;
}

mini_os_err_t mini_os_memory_expand(mini_os_memory_t* pool, void* mem, mini_os_size_t len)
{
    mini_os_buffer_freelist_config_t* seg;
    mini_os_uint8_t*                  seg_base;
    mini_os_size_t                    seg_len;
    mini_os_uint32_t                  i;
    mini_os_irq_t                     lock_state;

    if (pool == MINI_OS_NULL || mini_os_memory_align_span(mem, len, &seg_base, &seg_len) == MINI_OS_FALSE)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    if (pool->pool_base == MINI_OS_NULL)
    {
        MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
        return MINI_OS_ERR_INVAL;
    }
    for (i = 0; i < pool->seg_count; i++)
    {
        if (mini_os_memory_ranges_overlap(seg_base, seg_len, pool->segs[i].base, pool->segs[i].len) != MINI_OS_FALSE)
        {
            MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
            return MINI_OS_ERR_INVAL;
        }
    }
    if (mini_os_memory_seg_add(pool, seg_base, seg_len) != 0)
    {
        MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
        return MINI_OS_ERR_NOSPC;
    }
    seg = (mini_os_buffer_freelist_config_t*)seg_base;
    mini_os_memory_freelist_bin_insert(pool, seg, seg_len - MINI_OS_MEMORY_HDR_SIZE, MINI_OS_MEMORY_FLAG_LAST_SEG);
    pool->total_size += seg_len;
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return MINI_OS_OK;
}

void* mini_os_memory_alloc_isr(mini_os_memory_t* pool, mini_os_size_t size) { return mini_os_memory_alloc(pool, size); }

mini_os_err_t mini_os_memory_free_isr(mini_os_memory_t* pool, void* ptr) { return mini_os_memory_free(pool, ptr); }

mini_os_size_t mini_os_memory_size(const mini_os_memory_t* pool)
{
    if (pool == MINI_OS_NULL)
        return 0;
    return pool->total_size;
}

mini_os_size_t mini_os_memory_free_space(const mini_os_memory_t* pool)
{
    mini_os_size_t total = 0u;
    mini_os_irq_t  lock_state;

    if (pool == MINI_OS_NULL)
        return 0;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    if (pool->pool_base != MINI_OS_NULL)
        total = pool->free_size;
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return total;
}

mini_os_uint32_t mini_os_memory_used(const mini_os_memory_t* pool)
{
    if (pool == MINI_OS_NULL)
        return 0;
    return MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_ACQUIRE);
}

mini_os_uint32_t mini_os_memory_peak(const mini_os_memory_t* pool)
{
    if (pool == MINI_OS_NULL)
        return 0;
    return MINI_OS_ATOMIC_LOAD(&pool->peak, MINI_OS_ACQUIRE);
}

mini_os_err_t mini_os_memory_reset_peak(mini_os_memory_t* pool)
{
    mini_os_irq_t lock_state;

    if (pool == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    MINI_OS_ATOMIC_STORE(&pool->peak, MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_RELAXED), MINI_OS_RELEASE);
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return MINI_OS_OK;
}

/* Global heap state (backed by `[__mini_os_heap_start, __mini_os_heap_end)`). */
static mini_os_memory_t s_mini_os_heap_pool;
static mini_os_bool_t   s_mini_os_heap_ready = MINI_OS_FALSE;

/* Dedicated static slab buffer (CONFIG_MINI_OS_SLAB_STATIC); trimmed when disabled. */
#ifdef CONFIG_MINI_OS_SLAB_STATIC

static mini_os_uint8_t s_mini_os_slab_static_mem[MINI_OS_SLAB_STATIC_SIZE] MINI_OS_ALIGN(8);
static mini_os_slab_t  s_mini_os_slab_static;
static mini_os_bool_t  s_mini_os_slab_static_ready = MINI_OS_FALSE;

#endif /* CONFIG_MINI_OS_SLAB_STATIC */

#ifdef CONFIG_OPEN_SLAB
MINI_OS_CONSTRUCTOR(103) mini_os_err_t mini_os_heap_validate(void)
{
    mini_os_uint8_t* aligned_base;
    mini_os_size_t   aligned_len;

    if ((__mini_os_heap_end - __mini_os_heap_start) <= 0)
        return MINI_OS_OK;
    if (mini_os_memory_align_span((void*)__mini_os_heap_start, MINI_OS_HEAP_SIZE, &aligned_base, &aligned_len) == MINI_OS_FALSE)
        return MINI_OS_ERR_NOMEM;
    return MINI_OS_OK;
}

/* Pre-main guard: halt if linker heap cannot fit initial aligned span. */
MINI_OS_CONSTRUCTOR(103) static void mini_os_bm_validate_ctor(void)
{
    if (mini_os_heap_validate() != MINI_OS_OK)
    {
        for (;;)
        {
        }
    }
}
#endif /* CONFIG_OPEN_SLAB */

#define MINI_OS_MEMORY_PRESTRUCTOR 104

/* Pre-main constructor: initialize built-in static slab (if enabled) and linker-backed global heap. */
MINI_OS_CONSTRUCTOR(MINI_OS_MEMORY_PRESTRUCTOR) static void mini_os_heap_init_ctor(void)
{
    mini_os_memory_config_t cfg;

#ifdef CONFIG_MINI_OS_SLAB_STATIC
    {
        mini_os_slab_config_t slab_cfg;

        slab_cfg.name = "slab";
        slab_cfg.static_mem = s_mini_os_slab_static_mem;
        slab_cfg.static_len = sizeof(s_mini_os_slab_static_mem);
        slab_cfg.slot_size = 0u;
        if (mini_os_slab_init(&s_mini_os_slab_static, &slab_cfg) == MINI_OS_OK)
            s_mini_os_slab_static_ready = MINI_OS_TRUE;
    }
#endif
    if ((__mini_os_heap_end - __mini_os_heap_start) <= 0)
        return;
    cfg.name = "heap";
    cfg.static_mem = (void*)__mini_os_heap_start;
    cfg.static_len = MINI_OS_HEAP_SIZE;
    if (mini_os_memory_init(&s_mini_os_heap_pool, &cfg) == MINI_OS_OK)
        s_mini_os_heap_ready = MINI_OS_TRUE;
}

void* mini_os_malloc(mini_os_size_t size)
{
#ifdef CONFIG_MINI_OS_SLAB_STATIC
    void* ptr;
#endif

    if (size == 0)
        return MINI_OS_NULL;
#ifdef CONFIG_MINI_OS_SLAB_STATIC
    if (size <= MINI_OS_SLAB_MAX_BYTES && s_mini_os_slab_static_ready == MINI_OS_TRUE)
    {
        ptr = mini_os_slab_alloc(&s_mini_os_slab_static, size);
        if (ptr != MINI_OS_NULL)
            return ptr;
    }
#endif
    if (s_mini_os_heap_ready != MINI_OS_TRUE)
        return MINI_OS_NULL;
    return mini_os_memory_alloc(&s_mini_os_heap_pool, size);
}

void* mini_os_malloc_aligned(mini_os_size_t align, mini_os_size_t size)
{
    if (size == 0u || align == 0u || (align & (align - 1u)) != 0u)
        return MINI_OS_NULL;
    if (s_mini_os_heap_ready != MINI_OS_TRUE)
        return MINI_OS_NULL;
    return mini_os_memory_alloc_aligned(&s_mini_os_heap_pool, align, size);
}

mini_os_err_t mini_os_free(void* ptr)
{
#ifdef CONFIG_MINI_OS_SLAB_STATIC
    if (ptr == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (s_mini_os_slab_static_ready == MINI_OS_TRUE)
    {
        mini_os_int32_t result = mini_os_slab_try_free(&s_mini_os_slab_static, ptr);

        if (result == 1)
            return MINI_OS_OK;
        if (result < 0)
            return MINI_OS_ERR_INVAL;
    }
#endif
    if (s_mini_os_heap_ready != MINI_OS_TRUE)
        return MINI_OS_ERR_DEFER;
    return mini_os_memory_free(&s_mini_os_heap_pool, ptr);
}

void* mini_os_calloc(mini_os_size_t count, mini_os_size_t size)
{
    mini_os_size_t total;
    void*          ptr;

    if (count == 0 || size == 0)
        return MINI_OS_NULL;
    if (count > ((mini_os_size_t)-1) / size)
        return MINI_OS_NULL;
    total = count * size;
    ptr = mini_os_malloc(total);
    if (ptr != MINI_OS_NULL)
        MINI_OS_MEMSET(ptr, 0, total);
    return ptr;
}

mini_os_size_t mini_os_heap_free_space(void)
{
    if (s_mini_os_heap_ready != MINI_OS_TRUE)
        return 0;
    return mini_os_memory_free_space(&s_mini_os_heap_pool);
}

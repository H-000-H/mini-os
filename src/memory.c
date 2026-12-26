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
#define MINI_OS_MEMORY_MIN_BLOCK 16u /**< Minimum splittable payload remainder */

#define MINI_OS_MEMORY_HDR_SIZE MINI_OS_MEMORY_ALIGN_UP(sizeof(mini_os_buffer_freelist_config_t), MINI_OS_MEMORY_ALIGN_SIZE)

#define MINI_OS_MEMORY_MAGIC_ALLOC 0xA5A5A5A5u
#define MINI_OS_MEMORY_MAGIC_FREE 0x5A5A5A5Au

#if MINI_OS_SMP
#define MINI_OS_MEMORY_LOCK_INIT(pool) mini_os_lock_init(&(pool)->lock)
#define MINI_OS_MEMORY_LOCK_ENTER(pool) mini_os_lock_enter((mini_os_smp_lock_t*)(mini_os_size_t)&(pool)->lock)
#define MINI_OS_MEMORY_LOCK_EXIT(pool, irq) mini_os_lock_exit((mini_os_smp_lock_t*)(mini_os_size_t)&(pool)->lock, (irq))
#else
#define MINI_OS_MEMORY_LOCK_INIT(pool) ((void)(pool))
#define MINI_OS_MEMORY_LOCK_ENTER(pool) ((void)(pool), mini_os_irq_save())
#define MINI_OS_MEMORY_LOCK_EXIT(pool, irq) ((void)(pool), mini_os_irq_restore(irq))
#endif

/* Mark block free, credit free_size (header + payload), and insert before `next_pos`. */
static void mini_os_memory_freelist_insert_before(struct mini_os_memory* pool, mini_os_buffer_freelist_config_t* blk, mini_os_list_t* next_pos)
{
    blk->magic = MINI_OS_MEMORY_MAGIC_FREE;
    pool->free_size += MINI_OS_MEMORY_HDR_SIZE + blk->size;
    (void)mini_os_list_add(next_pos, next_pos->prev, &blk->node);
}

/* Push unlinked `blk` while keeping `pool->free_list` ascending by block address. */
static void mini_os_memory_freelist_push(struct mini_os_memory* pool, mini_os_buffer_freelist_config_t* blk)
{
    mini_os_list_t* pos;

    for (pos = pool->free_list.next; pos != &pool->free_list; pos = pos->next)
    {
        mini_os_buffer_freelist_config_t* it = mini_os_container_of(pos, mini_os_buffer_freelist_config_t, node);

        if ((mini_os_uint8_t*)it > (mini_os_uint8_t*)blk)
            break;
    }
    mini_os_memory_freelist_insert_before(pool, blk, pos);
}

/* Insert `blk` in address order with early-exit and coalesce only with direct left/right neighbors. */
static void mini_os_memory_freelist_merge(struct mini_os_memory* pool, mini_os_buffer_freelist_config_t* blk)
{
    mini_os_list_t*                   next_pos;
    mini_os_buffer_freelist_config_t* left_it = MINI_OS_NULL;
    mini_os_buffer_freelist_config_t* right_it = MINI_OS_NULL;
    mini_os_size_t                    blk_bytes = MINI_OS_MEMORY_HDR_SIZE + blk->size;
    mini_os_uint8_t*                  blk_end = (mini_os_uint8_t*)blk + blk_bytes;

    for (next_pos = pool->free_list.next; next_pos != &pool->free_list; next_pos = next_pos->next)
    {
        mini_os_buffer_freelist_config_t* it = mini_os_container_of(next_pos, mini_os_buffer_freelist_config_t, node);

        if ((mini_os_uint8_t*)it > (mini_os_uint8_t*)blk)
        {
            right_it = it;
            break;
        }
    }

    if (next_pos->prev != &pool->free_list)
    {
        mini_os_buffer_freelist_config_t* cand = mini_os_container_of(next_pos->prev, mini_os_buffer_freelist_config_t, node);

        if ((mini_os_uint8_t*)cand + MINI_OS_MEMORY_HDR_SIZE + cand->size == (mini_os_uint8_t*)blk)
            left_it = cand;
    }
    if (right_it != MINI_OS_NULL && blk_end != (mini_os_uint8_t*)right_it)
        right_it = MINI_OS_NULL;

    if (left_it != MINI_OS_NULL)
    {
        left_it->size += blk_bytes;
        pool->free_size += blk_bytes;
        if (right_it != MINI_OS_NULL)
        {
            left_it->size += MINI_OS_MEMORY_HDR_SIZE + right_it->size;
            mini_os_list_remove(&right_it->node);
        }
        return;
    }

    if (right_it != MINI_OS_NULL)
    {
        blk->size += MINI_OS_MEMORY_HDR_SIZE + right_it->size;
        blk->magic = MINI_OS_MEMORY_MAGIC_FREE;
        pool->free_size += blk_bytes;
        (void)mini_os_list_add(right_it->node.next, &right_it->node, &blk->node);
        mini_os_list_remove(&right_it->node);
        return;
    }

    mini_os_memory_freelist_insert_before(pool, blk, next_pos);
}

/* First-fit freelist search; splits remainder in-place keeping address order. */
static mini_os_buffer_freelist_config_t* mini_os_memory_freelist_alloc(struct mini_os_memory* pool, mini_os_size_t size)
{
    mini_os_list_t* node;

    size = MINI_OS_MEMORY_ALIGN_UP(size, MINI_OS_MEMORY_ALIGN_SIZE);
    for (node = pool->free_list.next; node != &pool->free_list; node = node->next)
    {
        mini_os_buffer_freelist_config_t* it = mini_os_container_of(node, mini_os_buffer_freelist_config_t, node);

        if (it->size < size)
            continue;
        {
            mini_os_size_t  remain = it->size - size;
            mini_os_list_t* next_pos = it->node.next;

            pool->free_size -= MINI_OS_MEMORY_HDR_SIZE + it->size;
            mini_os_list_remove(&it->node);
            if (remain >= MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
            {
                mini_os_buffer_freelist_config_t* split = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)it + MINI_OS_MEMORY_HDR_SIZE + size);
                split->size = remain - MINI_OS_MEMORY_HDR_SIZE;
                mini_os_list_init(&split->node);
                mini_os_memory_freelist_insert_before(pool, split, next_pos);
                it->size = size;
            }
            it->magic = MINI_OS_MEMORY_MAGIC_ALLOC;
            return it;
        }
    }
    return MINI_OS_NULL;
}

/* Freelist search returning a payload aligned to power-of-2 `align` (>= 8). */
static mini_os_buffer_freelist_config_t* mini_os_memory_freelist_alloc_aligned(struct mini_os_memory* pool, mini_os_size_t align, mini_os_size_t size)
{
    mini_os_list_t* node;

    if (align < MINI_OS_MEMORY_ALIGN_SIZE)
        align = MINI_OS_MEMORY_ALIGN_SIZE;
    if ((align & (align - 1u)) != 0u)
        return MINI_OS_NULL;
    size = MINI_OS_MEMORY_ALIGN_UP(size, MINI_OS_MEMORY_ALIGN_SIZE);

    for (node = pool->free_list.next; node != &pool->free_list; node = node->next)
    {
        mini_os_buffer_freelist_config_t* it = mini_os_container_of(node, mini_os_buffer_freelist_config_t, node);
        mini_os_uint8_t*                  payload_start = (mini_os_uint8_t*)it + MINI_OS_MEMORY_HDR_SIZE;
        mini_os_uint8_t*                  block_end = payload_start + it->size;
        mini_os_size_t                    aligned_addr = MINI_OS_MEMORY_ALIGN_UP((mini_os_size_t)payload_start, align);
        mini_os_uint8_t*                  aligned_payload = (mini_os_uint8_t*)aligned_addr;
        mini_os_size_t                    prefix_bytes;
        mini_os_size_t                    remain;
        mini_os_buffer_freelist_config_t* alloc_blk;
        mini_os_list_t*                   next_pos;

        if (aligned_addr < (mini_os_size_t)payload_start || aligned_payload > block_end)
            continue;
        if (aligned_payload != payload_start)
        {
            prefix_bytes = (mini_os_size_t)(aligned_payload - payload_start);
            if (prefix_bytes < MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
            {
                if ((mini_os_size_t)(block_end - aligned_payload) < align)
                    continue;
                aligned_payload += align;
            }
        }
        if ((mini_os_size_t)(block_end - aligned_payload) < size)
            continue;

        next_pos = it->node.next;
        pool->free_size -= MINI_OS_MEMORY_HDR_SIZE + it->size;
        mini_os_list_remove(&it->node);

        if (aligned_payload == payload_start)
        {
            alloc_blk = it;
        }
        else
        {
            prefix_bytes = (mini_os_size_t)(aligned_payload - payload_start);
            alloc_blk = (mini_os_buffer_freelist_config_t*)(aligned_payload - MINI_OS_MEMORY_HDR_SIZE);
            it->size = prefix_bytes - MINI_OS_MEMORY_HDR_SIZE;
            mini_os_list_init(&it->node);
            mini_os_memory_freelist_insert_before(pool, it, next_pos);
        }

        remain = (mini_os_size_t)(block_end - (aligned_payload + size));
        if (remain >= MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
        {
            mini_os_buffer_freelist_config_t* split = (mini_os_buffer_freelist_config_t*)(aligned_payload + size);

            split->size = remain - MINI_OS_MEMORY_HDR_SIZE;
            mini_os_list_init(&split->node);
            mini_os_memory_freelist_insert_before(pool, split, next_pos);
            alloc_blk->size = size;
        }
        else
        {
            alloc_blk->size = size + remain;
        }
        alloc_blk->magic = MINI_OS_MEMORY_MAGIC_ALLOC;
        return alloc_blk;
    }
    return MINI_OS_NULL;
}

/* Validate header magic/alignment (rejects double-free or corruption) and coalesce. */
static mini_os_bool_t mini_os_memory_freelist_free(struct mini_os_memory* pool, void* ptr)
{
    mini_os_buffer_freelist_config_t* blk;

    if (((mini_os_size_t)ptr & (MINI_OS_MEMORY_ALIGN_SIZE - 1u)) != 0u)
        return MINI_OS_FALSE;
    blk = (mini_os_buffer_freelist_config_t*)((mini_os_uint8_t*)ptr - MINI_OS_MEMORY_HDR_SIZE);
    if (blk->magic != MINI_OS_MEMORY_MAGIC_ALLOC)
        return MINI_OS_FALSE;
    if ((blk->size & (MINI_OS_MEMORY_ALIGN_SIZE - 1)) != 0)
        return MINI_OS_FALSE;
    blk->magic = MINI_OS_MEMORY_MAGIC_FREE;
    mini_os_list_init(&blk->node);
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

        if ((const mini_os_uint8_t*)ptr >= base + MINI_OS_MEMORY_HDR_SIZE && (const mini_os_uint8_t*)ptr <= end)
            return MINI_OS_TRUE;
    }
    return MINI_OS_FALSE;
}

/* Shared slab helpers: page `i` serves class `i % CLASS_COUNT`; free slots embed next-links. */
#if defined(CONFIG_OPEN_SLAB) || defined(CONFIG_MINI_OS_SLAB_STATIC)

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

/* Partition `zone_size` into `MINI_OS_SLAB_PAGE_SIZE` pages and link all slots per class. */
static void mini_os_slab_zone_link(mini_os_uint8_t* base, mini_os_size_t zone_size, mini_os_single_list_t* free_list)
{
    mini_os_size_t   seg_total = zone_size / MINI_OS_SLAB_PAGE_SIZE;
    mini_os_size_t   i;
    mini_os_uint32_t cls;

    for (i = 0; i < seg_total; i++)
    {
        mini_os_size_t slot_size = (mini_os_size_t)MINI_OS_SLAB_MINI_BYTES << (i % MINI_OS_SLAB_CLASS_COUNT);
        mini_os_size_t slot_total = MINI_OS_SLAB_PAGE_SIZE / slot_size;
        mini_os_size_t j;

        cls = (mini_os_uint32_t)(i % MINI_OS_SLAB_CLASS_COUNT);
        for (j = 0; j < slot_total; j++)
        {
            mini_os_single_list_t* slot = (mini_os_single_list_t*)(base + i * MINI_OS_SLAB_PAGE_SIZE + j * slot_size);

            mini_os_single_list_init(slot);
            mini_os_single_list_push_heap(&free_list[cls], slot);
        }
    }
}

/* Pop one slot from `free_list[cls]`, or return MINI_OS_NULL if empty. */
static void* mini_os_slab_class_alloc(mini_os_single_list_t* free_list, mini_os_uint32_t cls)
{
    mini_os_single_list_t* slot;

    if (mini_os_single_list_is_empty(&free_list[cls]) == MINI_OS_TRUE)
        return MINI_OS_NULL;
    slot = free_list[cls].next;
    mini_os_single_list_remove(slot, &free_list[cls]);
    return (void*)slot;
}

/* Return slot to page-derived class: 1 = freed, 0 = outside zone, -1 = misaligned. */
static mini_os_int32_t mini_os_slab_zone_free(const mini_os_uint8_t* base, mini_os_size_t zone_size, mini_os_single_list_t* free_list, void* ptr)
{
    const mini_os_uint8_t* p = (const mini_os_uint8_t*)ptr;
    mini_os_size_t         offset;
    mini_os_size_t         slot_size;
    mini_os_uint32_t       cls;

    if (zone_size == 0 || p < base || p >= base + zone_size)
        return 0;
    offset = (mini_os_size_t)(p - base);
    cls = (mini_os_uint32_t)((offset / MINI_OS_SLAB_PAGE_SIZE) % MINI_OS_SLAB_CLASS_COUNT);
    slot_size = (mini_os_size_t)MINI_OS_SLAB_MINI_BYTES << cls;
    if ((offset % slot_size) != 0)
        return -1;
    {
        mini_os_single_list_t* slot = (mini_os_single_list_t*)ptr;

        mini_os_single_list_init(slot);
        mini_os_single_list_push_heap(&free_list[cls], slot);
    }
    return 1;
}

#endif /* CONFIG_OPEN_SLAB || CONFIG_MINI_OS_SLAB_STATIC */

#ifdef CONFIG_OPEN_SLAB

/* Carve `min(PAGE_MAX, (len / PROPORTION) / PAGE_SIZE)` slab pages from pool head. */
static mini_os_err_t mini_os_memory_slab_zone_setup(struct mini_os_memory* pool, mini_os_uint8_t* base, mini_os_size_t len)
{
    mini_os_size_t   pages = MINI_OS_SLAB_PAGE_MAX;
    mini_os_uint32_t cls;

    if (pages * MINI_OS_SLAB_PAGE_SIZE > len / MINI_OS_SLAB_PROPORTION)
        pages = (len / MINI_OS_SLAB_PROPORTION) / MINI_OS_SLAB_PAGE_SIZE;
    if (pages == 0)
    {
        return MINI_OS_ERR_NOMEM;
    }
    pool->slab_base = base;
    pool->slab_size = pages * MINI_OS_SLAB_PAGE_SIZE;
    pool->slab_page_count = pages;
    for (cls = 0; cls < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT; cls++)
        mini_os_single_list_init(&pool->slab_free[cls]);
    mini_os_slab_zone_link(base, pool->slab_size, pool->slab_free);
    return MINI_OS_OK;
}

static void* mini_os_memory_slab_alloc(struct mini_os_memory* pool, mini_os_size_t size)
{
    mini_os_uint32_t cls = mini_os_slab_class_of(size);

    if (cls >= (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT)
        return MINI_OS_NULL;
    return mini_os_slab_class_alloc(pool->slab_free, cls);
}

static mini_os_int32_t mini_os_memory_slab_free(struct mini_os_memory* pool, void* ptr) { return mini_os_slab_zone_free(pool->slab_base, pool->slab_size, pool->slab_free, ptr); }

#endif /* CONFIG_OPEN_SLAB */

mini_os_err_t mini_os_memory_init(mini_os_memory_t* pool, const mini_os_memory_config_t* config)
{
    mini_os_buffer_freelist_config_t* whole;
    mini_os_size_t                    name_len;
#ifdef CONFIG_OPEN_SLAB
    mini_os_uint32_t cls;
#endif

    if (pool == MINI_OS_NULL || config == MINI_OS_NULL || config->static_mem == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    if (config->static_len < MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
        return MINI_OS_ERR_INVAL;

    name_len = 0;
    if (config->name != MINI_OS_NULL)
    {
        while (name_len < (mini_os_size_t)(MINI_OS_MEMORY_NAME_LEN - 1) && config->name[name_len] != '\0')
        {
            pool->name[name_len] = config->name[name_len];
            name_len++;
        }
    }
    pool->name[name_len] = '\0';

    pool->pool_base = (mini_os_uint8_t*)config->static_mem;
    pool->pool_size = config->static_len;
    pool->total_size = config->static_len;
    pool->free_size = 0;
    mini_os_list_init(&pool->free_list);
    MINI_OS_MEMORY_LOCK_INIT(pool);
    pool->seg_count = 0;
    MINI_OS_ATOMIC_STORE(&pool->used_count, 0, MINI_OS_SEQ_CST);
    MINI_OS_ATOMIC_STORE(&pool->peak, 0, MINI_OS_SEQ_CST);
#ifdef CONFIG_OPEN_SLAB
    for (cls = 0; cls < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT; cls++)
        mini_os_single_list_init(&pool->slab_free[cls]);
    pool->slab_base = MINI_OS_NULL;
    pool->slab_size = 0;
    pool->slab_page_count = 0;
#endif

    /* Carve optional slab zone at pool head, then push remainder as one free block. */
    {
        mini_os_uint8_t* free_base = pool->pool_base;
        mini_os_size_t   free_len = config->static_len;

#ifdef CONFIG_OPEN_SLAB
        if (mini_os_memory_slab_zone_setup(pool, free_base, free_len) != MINI_OS_OK)
        {
            return MINI_OS_ERR_NOMEM;
        }
        free_base += pool->slab_size;
        free_len -= pool->slab_size;
#endif
        if (mini_os_memory_seg_add(pool, free_base, free_len) != 0)
            return MINI_OS_ERR_NOSPC;
        whole = (mini_os_buffer_freelist_config_t*)free_base;
        whole->size = free_len - MINI_OS_MEMORY_HDR_SIZE;
        mini_os_list_init(&whole->node);
        mini_os_memory_freelist_push(pool, whole);
    }
    return MINI_OS_OK;
}

mini_os_err_t mini_os_memory_deinit(mini_os_memory_t* pool)
{
#ifdef CONFIG_OPEN_SLAB
    mini_os_uint32_t cls;
#endif

    if (pool == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    mini_os_list_init(&pool->free_list);
    pool->seg_count = 0;
    pool->pool_base = MINI_OS_NULL;
    pool->pool_size = 0;
    pool->total_size = 0;
    pool->free_size = 0;
    MINI_OS_ATOMIC_STORE(&pool->used_count, 0, MINI_OS_SEQ_CST);
    MINI_OS_ATOMIC_STORE(&pool->peak, 0, MINI_OS_SEQ_CST);
#ifdef CONFIG_OPEN_SLAB
    for (cls = 0; cls < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT; cls++)
        mini_os_single_list_init(&pool->slab_free[cls]);
    pool->slab_base = MINI_OS_NULL;
    pool->slab_size = 0;
    pool->slab_page_count = 0;
#endif
    return MINI_OS_OK;
}

/* Update `used_count` and `peak` (caller holds IRQ lock). */
static void mini_os_memory_count_alloc(struct mini_os_memory* pool)
{
    mini_os_uint32_t used = MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_SEQ_CST) + 1;

    MINI_OS_ATOMIC_STORE(&pool->used_count, used, MINI_OS_SEQ_CST);
    if (used > MINI_OS_ATOMIC_LOAD(&pool->peak, MINI_OS_SEQ_CST))
        MINI_OS_ATOMIC_STORE(&pool->peak, used, MINI_OS_SEQ_CST);
}

void* mini_os_memory_alloc(mini_os_memory_t* pool, mini_os_size_t size)
{
    void*         ptr = MINI_OS_NULL;
    mini_os_irq_t lock_state;

    if (pool == MINI_OS_NULL || size == 0)
        return MINI_OS_NULL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
#ifdef CONFIG_OPEN_SLAB
    if (size <= MINI_OS_SLAB_MAX_BYTES)
        ptr = mini_os_memory_slab_alloc(pool, size);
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
    mini_os_int32_t slab_ret = 0;
    mini_os_bool_t  freed = MINI_OS_FALSE;

    if (pool == MINI_OS_NULL || ptr == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
#ifdef CONFIG_OPEN_SLAB
    slab_ret = mini_os_memory_slab_free(pool, ptr);
    if (slab_ret > 0)
        freed = MINI_OS_TRUE;
#endif
    /* slab_ret == 0: outside slab zone -> try freelist; -1: misaligned slab ptr -> reject */
    if (freed == MINI_OS_FALSE && slab_ret == 0 && mini_os_memory_ptr_in_segments(pool, ptr) == MINI_OS_TRUE)
    {
        freed = mini_os_memory_freelist_free(pool, ptr);
    }
    if (freed == MINI_OS_TRUE)
    {
        mini_os_uint32_t used = MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_SEQ_CST);

        if (used > 0)
            MINI_OS_ATOMIC_STORE(&pool->used_count, used - 1, MINI_OS_SEQ_CST);
    }
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return (freed == MINI_OS_TRUE) ? MINI_OS_OK : MINI_OS_ERR_INVAL;
}

mini_os_err_t mini_os_memory_expand(mini_os_memory_t* pool, void* mem, mini_os_size_t len)
{
    mini_os_buffer_freelist_config_t* seg;
    mini_os_irq_t                     lock_state;

    if (pool == MINI_OS_NULL || mem == MINI_OS_NULL || len < MINI_OS_MEMORY_HDR_SIZE + MINI_OS_MEMORY_MIN_BLOCK)
        return MINI_OS_ERR_INVAL;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    if (mini_os_memory_seg_add(pool, (mini_os_uint8_t*)mem, len) != 0)
    {
        MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
        return MINI_OS_ERR_NOSPC;
    }
    seg = (mini_os_buffer_freelist_config_t*)mem;
    seg->size = len - MINI_OS_MEMORY_HDR_SIZE;
    mini_os_list_init(&seg->node);
    mini_os_memory_freelist_merge(pool, seg);
    pool->total_size += len;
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
    mini_os_size_t total;
    mini_os_irq_t  lock_state;

    if (pool == MINI_OS_NULL || pool->pool_base == MINI_OS_NULL)
        return 0;
    lock_state = MINI_OS_MEMORY_LOCK_ENTER(pool);
    total = pool->free_size;
    MINI_OS_MEMORY_LOCK_EXIT(pool, lock_state);
    return total;
}

mini_os_uint32_t mini_os_memory_used(const mini_os_memory_t* pool)
{
    if (pool == MINI_OS_NULL)
        return 0;
    return MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_SEQ_CST);
}

mini_os_uint32_t mini_os_memory_peak(const mini_os_memory_t* pool)
{
    if (pool == MINI_OS_NULL)
        return 0;
    return MINI_OS_ATOMIC_LOAD(&pool->peak, MINI_OS_SEQ_CST);
}

mini_os_err_t mini_os_memory_reset_peak(mini_os_memory_t* pool)
{
    if (pool == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    MINI_OS_ATOMIC_STORE(&pool->peak, MINI_OS_ATOMIC_LOAD(&pool->used_count, MINI_OS_SEQ_CST), MINI_OS_SEQ_CST);
    return MINI_OS_OK;
}

/* Global heap state (backed by `[__mini_os_heap_start, __mini_os_heap_end)`). */
static mini_os_memory_t s_mini_os_heap_pool;
static mini_os_bool_t   s_mini_os_heap_ready = MINI_OS_FALSE;

/* Dedicated static slab buffer (CONFIG_MINI_OS_SLAB_STATIC); falls back to heap when full. */
#ifdef CONFIG_MINI_OS_SLAB_STATIC

static mini_os_uint8_t       s_mini_os_slab_static_mem[MINI_OS_SLAB_STATIC_SIZE] MINI_OS_ALIGN(8);
static mini_os_single_list_t s_mini_os_slab_static_free[MINI_OS_SLAB_CLASS_COUNT];
static mini_os_bool_t        s_mini_os_slab_static_ready = MINI_OS_FALSE;
static mini_os_smp_lock_t    s_mini_os_slab_static_lock = MINI_OS_SMP_LOCK_INIT;

static void mini_os_slab_static_zone_setup(void)
{
    mini_os_uint32_t cls;

    for (cls = 0; cls < (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT; cls++)
        mini_os_single_list_init(&s_mini_os_slab_static_free[cls]);
    mini_os_slab_zone_link(s_mini_os_slab_static_mem, MINI_OS_SLAB_STATIC_SIZE, s_mini_os_slab_static_free);
    s_mini_os_slab_static_ready = MINI_OS_TRUE;
}

static void* mini_os_slab_static_alloc(mini_os_size_t size)
{
    mini_os_uint32_t cls = mini_os_slab_class_of(size);
    mini_os_irq_t    irq;
    void*            ptr;

    if (cls >= (mini_os_uint32_t)MINI_OS_SLAB_CLASS_COUNT)
        return MINI_OS_NULL;
    irq = mini_os_lock_enter(&s_mini_os_slab_static_lock);
    ptr = mini_os_slab_class_alloc(s_mini_os_slab_static_free, cls);
    mini_os_lock_exit(&s_mini_os_slab_static_lock, irq);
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

static mini_os_int32_t mini_os_slab_static_free(void* ptr)
{
    mini_os_irq_t   irq = mini_os_lock_enter(&s_mini_os_slab_static_lock);
    mini_os_int32_t ret = mini_os_slab_zone_free(s_mini_os_slab_static_mem, MINI_OS_SLAB_STATIC_SIZE, s_mini_os_slab_static_free, ptr);

    mini_os_lock_exit(&s_mini_os_slab_static_lock, irq);
    return ret;
}

#endif /* CONFIG_MINI_OS_SLAB_STATIC */

#ifdef CONFIG_OPEN_SLAB
MINI_OS_CONSTRUCTOR(103) mini_os_err_t mini_os_heap_validate(void)
{
    if ((mini_os_size_t)MINI_OS_HEAP_SIZE < ((mini_os_size_t)MINI_OS_SLAB_PAGE_SIZE * MINI_OS_SLAB_PROPORTION))
        return MINI_OS_ERR_NOMEM;
    return MINI_OS_OK;
}

/* Pre-main guard: halt if linker heap cannot fit even one slab page. */
MINI_OS_CONSTRUCTOR(103) static void mini_os_slab_validate_ctor(void)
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

/* Pre-main constructor: initialize static slab (if enabled) and linker-backed global heap. */
MINI_OS_CONSTRUCTOR(MINI_OS_MEMORY_PRESTRUCTOR) static void mini_os_heap_init_ctor(void)
{
    mini_os_memory_config_t cfg;

#ifdef CONFIG_MINI_OS_SLAB_STATIC
    mini_os_slab_static_zone_setup();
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
        ptr = mini_os_slab_static_alloc(size);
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
    mini_os_int32_t result;

    if (ptr == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    result = mini_os_slab_static_free(ptr);
    if (result == 1)
        return MINI_OS_OK;
    if (result < 0)
        return MINI_OS_ERR_INVAL;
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

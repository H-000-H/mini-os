/**
 * @file timer.c
 * @author H-000-H
 * @brief Dedicated tick-wheel timer implementation (HARD ISR and SOFT thread modes)
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <timer.h>

#include "critical_internal.h"
#include "minierr.h"
#include <list.h>
#include <memory.h>
#include <mini_config.h>
#include <obj.h>
#include <redef.h>
#include <schedule.h>
#include <semaphore.h>
#include <thread.h>

#if MINI_OS_TIMER

extern mini_os_uint32_t g_global_tick;

/* Dedicated timer wheel, separate from the scheduler thread wheel. */
static mini_os_list_t s_timer_wheel[MINI_OS_TICK_WHEEL];

#if MINI_OS_TICK_WHEEL_OPT
MINI_OS_ASSERT(MINI_OS_TICK_WHEEL == 31u, "MINI_OS_TICK_WHEEL_OPT requires 31-slot Mersenne prime wheel");

static mini_os_uint32_t s_timer_slot_min[MINI_OS_TICK_WHEEL];
static mini_os_uint16_t s_timer_slot_load[MINI_OS_TICK_WHEEL];
static mini_os_uint32_t s_timer_slot_bitmap = 0u;
static mini_os_uint32_t s_timer_nearest_expire = 0u;
static mini_os_bool_t   s_timer_nearest_valid = MINI_OS_FALSE;
static mini_os_bool_t   s_timer_nearest_dirty = MINI_OS_FALSE;
static mini_os_uint32_t s_timer_scatter_cursor = 1u;
#endif

/* Expired SOFT timers awaiting execution on s_timer_thread, signaled via s_timer_sem. */
static mini_os_list_t      s_soft_pending;
static mini_os_semaphore_t s_timer_sem;

static mini_os_thread_t  s_timer_tcb;
static mini_os_uint32_t  s_timer_stack[MINI_OS_TIMER_THREAD_STACK_SIZE / 4u] MINI_OS_ALIGN(8);
static mini_os_thread_t* s_timer_thread = MINI_OS_NULL;
static mini_os_bool_t    s_timer_thread_creating = MINI_OS_FALSE;

#if MINI_OS_FIND_BY_NAME
static mini_os_list_t s_mini_os_timer_list;
#endif

/* Pre-main constructor: initialize wheel, pending list, and empty wakeup semaphore. */
MINI_OS_CONSTRUCTOR(MINI_OS_TIMER_DESTRUCTOR) void mini_os_g_timer_init(void)
{
    mini_os_uint32_t i;

    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_TICK_WHEEL; i++)
    {
        mini_os_list_init(&s_timer_wheel[i]);
#if MINI_OS_TICK_WHEEL_OPT
        s_timer_slot_min[i] = 0u;
        s_timer_slot_load[i] = 0u;
#endif
    }
#if MINI_OS_TICK_WHEEL_OPT
    s_timer_slot_bitmap = 0u;
    s_timer_nearest_expire = 0u;
    s_timer_nearest_valid = MINI_OS_FALSE;
    s_timer_nearest_dirty = MINI_OS_FALSE;
    s_timer_scatter_cursor = 1u;
#endif
    mini_os_list_init(&s_soft_pending);
    (void)mini_os_semaphore_create_static("timer_sem", 1u, 0u, &s_timer_sem);
#if MINI_OS_FIND_BY_NAME
    mini_os_list_init(&s_mini_os_timer_list);
#endif
}

#if MINI_OS_TICK_WHEEL_OPT
/* Rotate 31-bit occupancy bitmap right so start_slot lands at bit 0. */
MINI_OS_STATIC_INLINE mini_os_uint32_t timer_bitmap31_rotate(mini_os_uint32_t bm, mini_os_uint32_t start_slot)
{
    if (start_slot == 0u)
        return bm;
    return ((bm >> start_slot) | (bm << ((mini_os_uint32_t)MINI_OS_TICK_WHEEL - start_slot))) & 0x7FFFFFFFu;
}

/* Golden-ratio Weyl low-discrepancy phase offset in [1 .. min(base_delay, scatter_max)]. Caller holds IRQ lock. */
static mini_os_tick_t timer_scatter_delay(mini_os_tick_t base_delay, mini_os_uint16_t scatter_max)
{
    mini_os_uint32_t span = (mini_os_uint32_t)base_delay;
    mini_os_uint32_t hi16;

    if (scatter_max == 0u || span <= 1u)
        return base_delay;
    if ((mini_os_uint32_t)scatter_max < span)
        span = (mini_os_uint32_t)scatter_max;
    s_timer_scatter_cursor += 2654435761u;
    hi16 = s_timer_scatter_cursor >> 16;
    /* Lemire 16x16->32 fixed-point range map: uniform [0 .. span-1] with zero division on M0. */
    return (mini_os_tick_t)(1u + ((hi16 * span) >> 16));
}

/* Arm timer for delay_ticks from g_global_tick, applying DEFER or COALESCE policy and
 * inserting in ascending expire_tick order with O(1) head/tail fast paths. Caller holds IRQ lock. */
static void timer_wheel_insert_delay(mini_os_timer_t* timer, mini_os_uint32_t delay_ticks)
{
    mini_os_uint32_t now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_uint32_t slot;
    mini_os_uint32_t expire;
    mini_os_list_t*  head;

    if (delay_ticks == 0u)
        delay_ticks = 1u;

    expire = now + delay_ticks;
    slot = mini_os_wheel_mod31(expire);

    /* Policy Branch 1 (DEFER): cap single-tick ISR latency by shifting +1..slack_tick slots when congested. */
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEFER) != 0u &&
        s_timer_slot_load[slot] >= (mini_os_uint16_t)MINI_OS_TIMER_DEFER_THRESHOLD)
    {
        mini_os_uint32_t max_shift = (timer->slack_tick > 0u) ? (mini_os_uint32_t)timer->slack_tick : 1u;
        mini_os_uint32_t best_slot = slot;
        mini_os_uint32_t best_shift = 0u;
        mini_os_uint16_t best_load = s_timer_slot_load[slot];
        mini_os_uint32_t sh;

        if (max_shift >= (mini_os_uint32_t)MINI_OS_TICK_WHEEL)
            max_shift = (mini_os_uint32_t)MINI_OS_TICK_WHEEL - 1u;
        for (sh = 1u; sh <= max_shift; sh++)
        {
            mini_os_uint32_t probe = mini_os_wheel_mod31(expire + sh);

            if (s_timer_slot_load[probe] < best_load)
            {
                best_load = s_timer_slot_load[probe];
                best_slot = probe;
                best_shift = sh;
                if (best_load < (mini_os_uint16_t)MINI_OS_TIMER_DEFER_THRESHOLD)
                    break;
            }
        }
        slot = best_slot;
        expire += best_shift;
    }
    /* Policy Branch 2 (COALESCE): snap soft timer to earliest occupied expiry in [expire, expire + slack_tick]. */
    else if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_COALESCE) != 0u &&
             timer->slack_tick > 0u && s_timer_slot_bitmap != 0u)
    {
        mini_os_uint32_t slack = (mini_os_uint32_t)timer->slack_tick;
        mini_os_uint32_t cand;
        mini_os_bool_t   wraps_u32 = (slack > (MINI_OS_UINT32_MAX - expire)) ? MINI_OS_TRUE : MINI_OS_FALSE;
        mini_os_uint32_t best_exp = 0u;
        mini_os_bool_t   found = MINI_OS_FALSE;

        if (wraps_u32 != MINI_OS_FALSE || slack >= (mini_os_uint32_t)(MINI_OS_TICK_WHEEL - 1u))
        {
            /* Across 0xFFFFFFFF -> 0 or full-wheel windows, scan all occupied prime slots via CTZ. */
            cand = s_timer_slot_bitmap;
        }
        else
        {
            mini_os_uint32_t rot = timer_bitmap31_rotate(s_timer_slot_bitmap, slot);
            mini_os_uint32_t mask = (1u << (slack + 1u)) - 1u;

            cand = rot & mask;
        }

        while (cand != 0u)
        {
            mini_os_uint32_t cslot;
            mini_os_list_t*  chead;
            mini_os_list_t*  n;

            if (wraps_u32 != MINI_OS_FALSE || slack >= (mini_os_uint32_t)(MINI_OS_TICK_WHEEL - 1u))
            {
                cslot = (mini_os_uint32_t)MINI_OS_CTZ(cand);
            }
            else
            {
                cslot = slot + (mini_os_uint32_t)MINI_OS_CTZ(cand);
                if (cslot >= (mini_os_uint32_t)MINI_OS_TICK_WHEEL)
                    cslot -= (mini_os_uint32_t)MINI_OS_TICK_WHEEL;
            }
            cand &= (cand - 1u);

            chead = &s_timer_wheel[cslot];
            for (n = chead->next; n != chead; n = n->next)
            {
                mini_os_timer_t* cur = mini_os_container_of(n, mini_os_timer_t, list_node);
                mini_os_uint32_t delta_from_exp = (mini_os_uint32_t)(cur->expire_tick - expire);

                if ((mini_os_int32_t)delta_from_exp > (mini_os_int32_t)slack)
                {
                    /* Note delta_from_exp wraps large when cur->expire_tick < expire; handle past vs future cleanly. */
                    if ((mini_os_int32_t)delta_from_exp >= 0)
                        break;
                    continue;
                }
                if (delta_from_exp <= slack)
                {
                    if (found == MINI_OS_FALSE || (mini_os_int32_t)(cur->expire_tick - best_exp) < 0)
                    {
                        best_exp = cur->expire_tick;
                        slot = cslot;
                        found = MINI_OS_TRUE;
                    }
                    break;
                }
            }
            if (found != MINI_OS_FALSE && best_exp == expire)
                break;
        }
        if (found != MINI_OS_FALSE)
            expire = best_exp;
    }

    timer->flag |= (mini_os_uint8_t)MINI_OS_TIMER_FLAG_ACTIVE;
    timer->expire_tick = expire;
    timer->wheel_slot = (mini_os_uint8_t)slot;

    head = &s_timer_wheel[slot];
    if (mini_os_list_is_empty(head))
    {
        (void)mini_os_list_tail(&timer->list_node, head);
        s_timer_slot_min[slot] = expire;
        s_timer_slot_bitmap |= (1u << slot);
    }
    else if ((mini_os_int32_t)(expire - s_timer_slot_min[slot]) < 0)
    {
        (void)mini_os_list_head(&timer->list_node, head);
        s_timer_slot_min[slot] = expire;
    }
    else
    {
        mini_os_timer_t* tail = mini_os_container_of(head->prev, mini_os_timer_t, list_node);

        if ((mini_os_int32_t)(expire - tail->expire_tick) >= 0)
        {
            (void)mini_os_list_tail(&timer->list_node, head);
        }
        else
        {
            mini_os_list_t* pos;

            if ((mini_os_uint32_t)(expire - s_timer_slot_min[slot]) <= (mini_os_uint32_t)(tail->expire_tick - expire))
            {
                for (pos = head->next->next; pos != head; pos = pos->next)
                {
                    mini_os_timer_t* cur = mini_os_container_of(pos, mini_os_timer_t, list_node);

                    if ((mini_os_int32_t)(expire - cur->expire_tick) < 0)
                        break;
                }
                (void)mini_os_list_add(pos, pos->prev, &timer->list_node);
            }
            else
            {
                for (pos = head->prev->prev; pos != head; pos = pos->prev)
                {
                    mini_os_timer_t* cur = mini_os_container_of(pos, mini_os_timer_t, list_node);

                    if ((mini_os_int32_t)(expire - cur->expire_tick) >= 0)
                        break;
                }
                (void)mini_os_list_add(pos->next, pos, &timer->list_node);
            }
        }
    }

    if (s_timer_slot_load[slot] < MINI_OS_UINT16_MAX)
        s_timer_slot_load[slot]++;

    if (s_timer_nearest_valid == MINI_OS_FALSE)
    {
        s_timer_nearest_expire = expire;
        s_timer_nearest_valid = MINI_OS_TRUE;
        s_timer_nearest_dirty = MINI_OS_FALSE;
    }
    else if (s_timer_nearest_dirty == MINI_OS_FALSE && (mini_os_int32_t)(expire - s_timer_nearest_expire) < 0)
    {
        s_timer_nearest_expire = expire;
    }
}

static void timer_wheel_insert(mini_os_timer_t* timer)
{
    timer_wheel_insert_delay(timer, (mini_os_uint32_t)timer->trigger_tick);
}

/* Detach timer from wheel, expired_hard, or s_soft_pending and update slot bitmap/cache.
 * Caller holds IRQ lock. */
static void timer_unlink(mini_os_timer_t* timer)
{
    mini_os_uint32_t s = timer->wheel_slot;

    mini_os_list_remove(&timer->list_node);
    if (s < (mini_os_uint32_t)MINI_OS_TICK_WHEEL)
    {
        if (s_timer_slot_load[s] > 0u)
            s_timer_slot_load[s]--;
        if (mini_os_list_is_empty(&s_timer_wheel[s]))
        {
            s_timer_slot_bitmap &= ~(1u << s);
            if (s_timer_slot_bitmap == 0u)
            {
                s_timer_nearest_valid = MINI_OS_FALSE;
                s_timer_nearest_dirty = MINI_OS_FALSE;
            }
            else if (s_timer_nearest_valid != MINI_OS_FALSE && timer->expire_tick == s_timer_nearest_expire)
            {
                s_timer_nearest_dirty = MINI_OS_TRUE;
            }
        }
        else
        {
            s_timer_slot_min[s] = mini_os_container_of(s_timer_wheel[s].next, mini_os_timer_t, list_node)->expire_tick;
            if (s_timer_nearest_valid != MINI_OS_FALSE && timer->expire_tick == s_timer_nearest_expire)
                s_timer_nearest_dirty = MINI_OS_TRUE;
        }
        timer->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
    }
    timer->expire_tick = 0u;
    timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_ACTIVE;
}
#else
/* Arm timer into the wheel derived from g_global_tick. Caller holds timer lock. */
static void timer_wheel_insert(mini_os_timer_t* timer)
{
    mini_os_uint32_t now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_uint32_t ticks = (mini_os_uint32_t)timer->trigger_tick;
    mini_os_uint32_t cur_slot = now & MINI_OS_TICK_WHEEL_MASK;
    mini_os_uint32_t slot = (now + ticks) & MINI_OS_TICK_WHEEL_MASK;
    mini_os_uint32_t shift = (mini_os_uint32_t)MINI_OS_CTZ(MINI_OS_TICK_WHEEL);

    timer->flag |= (mini_os_uint8_t)MINI_OS_TIMER_FLAG_ACTIVE;
    if (slot == cur_slot)
    {
        timer->round = (ticks >> shift) - 1u;
        (void)mini_os_list_head(&timer->list_node, &s_timer_wheel[slot]);
    }
    else
    {
        timer->round = (ticks - 1u) >> shift;
        (void)mini_os_list_tail(&timer->list_node, &s_timer_wheel[slot]);
    }
}

/* Detach timer from wheel or soft-pending list (no-op if unlinked) and clear ACTIVE.
 * Caller holds IRQ lock. */
static void timer_unlink(mini_os_timer_t* timer)
{
    mini_os_list_remove(&timer->list_node);
    timer->round = 0;
    timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_ACTIVE;
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

/* Validate ONE_SHOT/PERIODIC and HARD/SOFT selector flags. */
static mini_os_bool_t timer_selectors_valid(mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode)
{
    if ((trigger_num & (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_PERIODIC) != 0u)
        return MINI_OS_FALSE;
    if ((trigger_mode & (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_SOFT) != 0u)
        return MINI_OS_FALSE;
    return MINI_OS_TRUE;
}

/* Populate timer descriptor and link into name registry if enabled. */
static mini_os_err_t timer_init(mini_os_timer_t* timer, const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t slack_tick, mini_os_uint8_t flag, mini_os_bool_t heap_owned)
{
#if MINI_OS_TICK_WHEEL_OPT
    const mini_os_uint8_t allowed_flags = (mini_os_uint8_t)(MINI_OS_TIMER_FLAG_PERIODIC | MINI_OS_TIMER_FLAG_SOFT | MINI_OS_TIMER_FLAG_SCATTER | MINI_OS_TIMER_FLAG_DEFER | MINI_OS_TIMER_FLAG_COALESCE);
#else
    const mini_os_uint8_t allowed_flags = 0x03u;
    (void)init_delay;
    (void)slack_tick;
#endif
    if (timer == MINI_OS_NULL || cb == MINI_OS_NULL || period <= 0 || (flag & (mini_os_uint8_t)~allowed_flags) != 0u)
        return MINI_OS_ERR_INVAL;
#if MINI_OS_TICK_WHEEL_OPT
    if (init_delay < 0)
        return MINI_OS_ERR_INVAL;
#endif

    mini_os_set_name(timer->timer_name, name, sizeof(timer->timer_name));
    timer->callback = cb;
    timer->arg = arg;
    timer->trigger_tick = period;
    timer->flag = flag;
#if MINI_OS_TICK_WHEEL_OPT
    timer->init_tick = (init_delay > 0) ? init_delay : period;
    timer->expire_tick = 0u;
    timer->slack_tick = slack_tick;
    timer->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
#else
    timer->round = 0;
#endif
    mini_os_obj_init(&timer->obj, heap_owned);
    mini_os_obj_set_magic(&timer->obj, MINI_OS_OBJ_MAGIC_TIMER);
    mini_os_list_init(&timer->list_node);
#if MINI_OS_FIND_BY_NAME
    {
        mini_os_irq_t irq = mini_os_registry_lock_enter();

        mini_os_list_init(&timer->list_name_node);
        mini_os_list_tail(&timer->list_name_node, &s_mini_os_timer_list);
        mini_os_registry_lock_exit(irq);
    }
#endif
    return MINI_OS_OK;
}

/* Shared heap/static timer allocation + initialization helper. */
static mini_os_timer_t* timer_create_common(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t slack_tick, mini_os_uint8_t flag, mini_os_timer_t* static_buf)
{
    mini_os_timer_t* timer;

    if (static_buf != MINI_OS_NULL)
    {
        if (timer_init(static_buf, name, cb, arg, init_delay, period, slack_tick, flag, MINI_OS_FALSE) != MINI_OS_OK)
            return MINI_OS_NULL;
        return static_buf;
    }

    timer = (mini_os_timer_t*)mini_os_malloc(sizeof(mini_os_timer_t));
    if (timer == MINI_OS_NULL)
        return MINI_OS_NULL;
    if (timer_init(timer, name, cb, arg, init_delay, period, slack_tick, flag, MINI_OS_TRUE) != MINI_OS_OK)
    {
        (void)mini_os_free(timer);
        return MINI_OS_NULL;
    }
    return timer;
}

mini_os_timer_t* mini_os_timer_create(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t trigger_tick, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode)
{
    if (cb == MINI_OS_NULL || trigger_tick <= 0 || timer_selectors_valid(trigger_num, trigger_mode) == MINI_OS_FALSE)
        return MINI_OS_NULL;
    return timer_create_common(name, cb, arg, trigger_tick, trigger_tick, 0u, (mini_os_uint8_t)(trigger_num | trigger_mode), MINI_OS_NULL);
}

mini_os_timer_t* mini_os_timer_create_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t trigger_tick, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode, mini_os_timer_t* timer)
{
    if (timer == MINI_OS_NULL || cb == MINI_OS_NULL || trigger_tick <= 0 || timer_selectors_valid(trigger_num, trigger_mode) == MINI_OS_FALSE)
        return MINI_OS_NULL;
    return timer_create_common(name, cb, arg, trigger_tick, trigger_tick, 0u, (mini_os_uint8_t)(trigger_num | trigger_mode), timer);
}

#if MINI_OS_TICK_WHEEL_OPT
/* Shared factory for phase-separated, DEFER, and COALESCE timer descriptors. */
static mini_os_timer_t* timer_create_policy(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint16_t slack_tick, mini_os_uint8_t extra_flags,
                                            mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode, mini_os_timer_t* static_buf)
{
    mini_os_tick_t  eff_init;
    mini_os_uint8_t flag;
    mini_os_irq_t   irq;

    if (cb == MINI_OS_NULL || period <= 0 || init_delay < 0 || timer_selectors_valid(trigger_num, trigger_mode) == MINI_OS_FALSE)
        return MINI_OS_NULL;

    eff_init = (init_delay > 0) ? init_delay : period;
    if (scatter_max > 0u)
    {
        irq = mini_os_timer_lock_enter();
        eff_init = timer_scatter_delay(eff_init, scatter_max);
        mini_os_timer_lock_exit(irq);
        extra_flags |= (mini_os_uint8_t)MINI_OS_TIMER_FLAG_SCATTER;
    }

    flag = (mini_os_uint8_t)(trigger_num | trigger_mode | extra_flags);
    return timer_create_common(name, cb, arg, eff_init, period, slack_tick, flag, static_buf);
}

mini_os_timer_t* mini_os_timer_create_phased(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode)
{
    return timer_create_policy(name, cb, arg, init_delay, period, scatter_max, 0u, 0u, trigger_num, trigger_mode, MINI_OS_NULL);
}

mini_os_timer_t* mini_os_timer_create_phased_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode,
                                                    mini_os_timer_t* timer)
{
    if (timer == MINI_OS_NULL)
        return MINI_OS_NULL;
    return timer_create_policy(name, cb, arg, init_delay, period, scatter_max, 0u, 0u, trigger_num, trigger_mode, timer);
}

mini_os_timer_t* mini_os_timer_create_defer(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint16_t max_defer_slots, mini_os_uint8_t trigger_num,
                                            mini_os_uint8_t trigger_mode)
{
    mini_os_uint16_t eff_defer = (max_defer_slots > 0u) ? max_defer_slots : 1u;
    return timer_create_policy(name, cb, arg, init_delay, period, scatter_max, eff_defer, (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEFER, trigger_num, trigger_mode, MINI_OS_NULL);
}

mini_os_timer_t* mini_os_timer_create_defer_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t scatter_max, mini_os_uint16_t max_defer_slots,
                                                   mini_os_uint8_t trigger_num, mini_os_uint8_t trigger_mode, mini_os_timer_t* timer)
{
    mini_os_uint16_t eff_defer;

    if (timer == MINI_OS_NULL)
        return MINI_OS_NULL;
    eff_defer = (max_defer_slots > 0u) ? max_defer_slots : 1u;
    return timer_create_policy(name, cb, arg, init_delay, period, scatter_max, eff_defer, (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEFER, trigger_num, trigger_mode, timer);
}

mini_os_timer_t* mini_os_timer_create_coalesce(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t coalesce_window, mini_os_uint8_t trigger_num)
{
    if (coalesce_window == 0u)
        return MINI_OS_NULL;
    return timer_create_policy(name, cb, arg, init_delay, period, 0u, coalesce_window, (mini_os_uint8_t)MINI_OS_TIMER_FLAG_COALESCE, trigger_num, (mini_os_uint8_t)MINI_OS_TIMER_FLAG_SOFT, MINI_OS_NULL);
}

mini_os_timer_t* mini_os_timer_create_coalesce_static(const char* name, mini_os_timer_callback cb, void* arg, mini_os_tick_t init_delay, mini_os_tick_t period, mini_os_uint16_t coalesce_window, mini_os_uint8_t trigger_num, mini_os_timer_t* timer)
{
    if (timer == MINI_OS_NULL || coalesce_window == 0u)
        return MINI_OS_NULL;
    return timer_create_policy(name, cb, arg, init_delay, period, 0u, coalesce_window, (mini_os_uint8_t)MINI_OS_TIMER_FLAG_COALESCE, trigger_num, (mini_os_uint8_t)MINI_OS_TIMER_FLAG_SOFT, timer);
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

static void timer_destroy_finalize(mini_os_timer_t* timer)
{
#if MINI_OS_FIND_BY_NAME
    mini_os_irq_t reg_irq = mini_os_registry_lock_enter();

    mini_os_list_remove(&timer->list_name_node);
    mini_os_registry_lock_exit(reg_irq);
#endif
    (void)mini_os_obj_request_destroy(&timer->obj, timer, sizeof(mini_os_timer_t));
}

/* Pop from queue under timer_lock, re-arm/deactivate, and dispatch unlocked with DISPATCH guard. */
static void timer_pop_and_dispatch(mini_os_list_t* queue)
{
    for (;;)
    {
        mini_os_irq_t          irq = mini_os_timer_lock_enter();
        mini_os_list_t*        node;
        mini_os_timer_t*       timer;
        mini_os_timer_callback cb;
        void*                  arg;
        mini_os_bool_t         reclaim = MINI_OS_FALSE;

        if (mini_os_list_is_empty(queue) != MINI_OS_FALSE)
        {
            mini_os_timer_lock_exit(irq);
            break;
        }
        node = queue->next;
        timer = mini_os_container_of(node, mini_os_timer_t, list_node);
        mini_os_list_remove(node);
        if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
        {
            timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_ACTIVE;
            reclaim = ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DISPATCH) == 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
            mini_os_timer_lock_exit(irq);
            if (reclaim != MINI_OS_FALSE)
                timer_destroy_finalize(timer);
            continue;
        }
        if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_PERIODIC) != 0u)
            timer_wheel_insert(timer);
        else
            timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_ACTIVE;
        timer->flag |= (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DISPATCH;
        cb = timer->callback;
        arg = timer->arg;
        mini_os_timer_lock_exit(irq);

        if (cb != MINI_OS_NULL)
            cb(arg);

        irq = mini_os_timer_lock_enter();
        timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_DISPATCH;
        if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
        {
            timer_unlink(timer);
            reclaim = MINI_OS_TRUE;
        }
        mini_os_timer_lock_exit(irq);
        if (reclaim != MINI_OS_FALSE)
            timer_destroy_finalize(timer);
    }
}

/* Drain s_soft_pending in thread context. */
static void timer_run_soft_callbacks(void) { timer_pop_and_dispatch(&s_soft_pending); }

/* Dispatch collected HARD callbacks and signal timer service thread if SOFT timers expired. */
static void timer_dispatch_collected(mini_os_list_t* expired_hard, mini_os_bool_t wake)
{
    timer_pop_and_dispatch(expired_hard);

    if (wake != MINI_OS_FALSE)
    {
        (void)mini_os_semaphore_give_isr(&s_timer_sem);
        (void)mini_os_schedule_yield_isr();
    }
}

/* Service thread entry: drain before parking so items queued prior to first run are not missed. */
static void mini_os_timer_thread_entry(void* param)
{
    (void)param;
    for (;;)
    {
        timer_run_soft_callbacks();
        (void)mini_os_semaphore_take(&s_timer_sem, MINI_OS_WAIT_FOREVER);
    }
}

/* Lazily spawn static service thread on first SOFT start in thread context. */
static mini_os_err_t timer_thread_ensure(void)
{
    for (;;)
    {
        mini_os_irq_t irq = mini_os_timer_lock_enter();

        if (s_timer_thread != MINI_OS_NULL)
        {
            mini_os_timer_lock_exit(irq);
            return MINI_OS_OK;
        }
        if (mini_os_port_in_isr() != MINI_OS_FALSE)
        {
            mini_os_timer_lock_exit(irq);
            return MINI_OS_ERR_ISR;
        }
        if (s_timer_thread_creating != MINI_OS_FALSE)
        {
            mini_os_timer_lock_exit(irq);
            (void)mini_os_schedule_yield();
            continue;
        }
        s_timer_thread_creating = MINI_OS_TRUE;
        mini_os_timer_lock_exit(irq);
        break;
    }

    if (mini_os_thread_create_static(MINI_OS_TIMER_THREAD_NAME, MINI_OS_TIMER_THREAD_STACK_SIZE, MINI_OS_TIMER_THREAD_PRIORITY, mini_os_timer_thread_entry, MINI_OS_NULL, s_timer_stack, &s_timer_tcb) == MINI_OS_NULL)
    {
        mini_os_irq_t irq = mini_os_timer_lock_enter();

        s_timer_thread_creating = MINI_OS_FALSE;
        mini_os_timer_lock_exit(irq);
        return MINI_OS_ERR_NOMEM;
    }
    {
        mini_os_irq_t irq = mini_os_timer_lock_enter();

        s_timer_thread = &s_timer_tcb;
        s_timer_thread_creating = MINI_OS_FALSE;
        mini_os_timer_lock_exit(irq);
    }
    return MINI_OS_OK;
}

mini_os_err_t mini_os_timer_start(mini_os_timer_t* timer)
{
    mini_os_irq_t irq;
    mini_os_err_t err;

    if (timer == MINI_OS_NULL || timer->trigger_tick <= 0)
        return MINI_OS_ERR_INVAL;
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_SOFT) != 0u)
    {
        err = timer_thread_ensure();
        if (err != MINI_OS_OK)
            return err;
    }
    irq = mini_os_timer_lock_enter();
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    timer_unlink(timer);
#if MINI_OS_TICK_WHEEL_OPT
    timer_wheel_insert_delay(timer, (mini_os_uint32_t)timer->init_tick);
#else
    timer_wheel_insert(timer);
#endif
    mini_os_timer_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_timer_stop(mini_os_timer_t* timer)
{
    mini_os_irq_t irq;

    if (timer == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_timer_lock_enter();
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    timer_unlink(timer);
    mini_os_timer_lock_exit(irq);
    return MINI_OS_OK;
}

/* Unlink timer and reclaim heap or static descriptor safely once no dispatch holds it. */
static mini_os_err_t mini_os_timer_delete_common(mini_os_timer_t* timer, mini_os_bool_t is_static)
{
    mini_os_bool_t defer = MINI_OS_FALSE;
    mini_os_irq_t  irq;
    mini_os_err_t  err;

    if (timer == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_obj_delete_preflight(&timer->obj, is_static, MINI_OS_FALSE);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_timer_lock_enter();
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    timer_unlink(timer);
    timer->flag |= (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD;
    defer = ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DISPATCH) != 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
    mini_os_timer_lock_exit(irq);

    if (defer == MINI_OS_FALSE)
        timer_destroy_finalize(timer);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_timer_delete(mini_os_timer_t* timer) { return mini_os_timer_delete_common(timer, MINI_OS_FALSE); }

mini_os_err_t mini_os_timer_delete_static(mini_os_timer_t* timer) { return mini_os_timer_delete_common(timer, MINI_OS_TRUE); }

mini_os_err_t mini_os_timer_set_trigger_tick(mini_os_timer_t* timer, mini_os_tick_t trigger_tick)
{
    mini_os_irq_t  irq;
    mini_os_bool_t was_active;

    if (timer == MINI_OS_NULL || trigger_tick <= 0)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_timer_lock_enter();
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    was_active = (mini_os_bool_t)((timer->flag & MINI_OS_TIMER_FLAG_ACTIVE) != 0u);
    timer_unlink(timer);
    timer->trigger_tick = trigger_tick;
#if MINI_OS_TICK_WHEEL_OPT
    timer->init_tick = trigger_tick;
#endif
    if (was_active != MINI_OS_FALSE)
        timer_wheel_insert(timer);
    mini_os_timer_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_err_t mini_os_timer_set_callback(mini_os_timer_t* timer, mini_os_timer_callback cb, void* arg)
{
    mini_os_irq_t irq;

    if (timer == MINI_OS_NULL || cb == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_timer_lock_enter();
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEAD) != 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_ERR_INVAL;
    }
    timer->callback = cb;
    timer->arg = arg;
    mini_os_timer_lock_exit(irq);
    return MINI_OS_OK;
}

#if MINI_OS_TICK_WHEEL_OPT
/* Detach due timers from one sorted bucket into expired_hard or s_soft_pending; early-exits
 * as soon as the bucket head's expire_tick is still in the future. Caller holds IRQ lock. */
static void timer_collect_due_slot(mini_os_uint32_t slot, mini_os_uint32_t now, mini_os_list_t* expired_hard, mini_os_bool_t* wake)
{
    mini_os_list_t*  head;
    mini_os_timer_t* timer;

    if ((s_timer_slot_bitmap & (1u << slot)) == 0u)
        return;
    if ((mini_os_int32_t)(s_timer_slot_min[slot] - now) > 0)
        return;

    head = &s_timer_wheel[slot];
    while (mini_os_list_is_empty(head) == MINI_OS_FALSE)
    {
        timer = mini_os_container_of(head->next, mini_os_timer_t, list_node);
        if ((mini_os_int32_t)(timer->expire_tick - now) > 0)
        {
            s_timer_slot_min[slot] = timer->expire_tick;
            break;
        }

        mini_os_list_remove(&timer->list_node);
        if (s_timer_slot_load[slot] > 0u)
            s_timer_slot_load[slot]--;
        timer->wheel_slot = (mini_os_uint8_t)MINI_OS_TICK_WHEEL;
        if (s_timer_nearest_valid != MINI_OS_FALSE && timer->expire_tick == s_timer_nearest_expire)
            s_timer_nearest_dirty = MINI_OS_TRUE;

        if ((timer->flag & MINI_OS_TIMER_FLAG_SOFT) != 0u)
        {
            (void)mini_os_list_tail(&timer->list_node, &s_soft_pending);
            *wake = MINI_OS_TRUE;
        }
        else
        {
            (void)mini_os_list_tail(&timer->list_node, expired_hard);
        }
    }

    if (mini_os_list_is_empty(head))
    {
        s_timer_slot_bitmap &= ~(1u << slot);
        if (s_timer_slot_bitmap == 0u)
        {
            s_timer_nearest_valid = MINI_OS_FALSE;
            s_timer_nearest_dirty = MINI_OS_FALSE;
        }
    }
    else
    {
        s_timer_slot_min[slot] = mini_os_container_of(head->next, mini_os_timer_t, list_node)->expire_tick;
    }
}

static void timer_refresh_nearest_locked(void)
{
    mini_os_uint32_t bm = s_timer_slot_bitmap;
    mini_os_uint32_t best = 0u;
    mini_os_bool_t   first = MINI_OS_TRUE;

    if (bm == 0u)
    {
        s_timer_nearest_valid = MINI_OS_FALSE;
        s_timer_nearest_dirty = MINI_OS_FALSE;
        return;
    }
    while (bm != 0u)
    {
        mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);
        mini_os_uint32_t smin = s_timer_slot_min[s];

        bm &= (bm - 1u);
        if (first != MINI_OS_FALSE || (mini_os_int32_t)(smin - best) < 0)
        {
            best = smin;
            first = MINI_OS_FALSE;
        }
    }
    s_timer_nearest_expire = best;
    s_timer_nearest_valid = MINI_OS_TRUE;
    s_timer_nearest_dirty = MINI_OS_FALSE;
}

static void timer_collect_due_all_locked(mini_os_uint32_t now, mini_os_list_t* expired_hard, mini_os_bool_t* wake)
{
    mini_os_uint32_t bm;

    if (s_timer_slot_bitmap == 0u)
        return;
    if (s_timer_nearest_valid != MINI_OS_FALSE && s_timer_nearest_dirty == MINI_OS_FALSE &&
        (mini_os_int32_t)(s_timer_nearest_expire - now) > 0)
        return;

    bm = s_timer_slot_bitmap;
    while (bm != 0u)
    {
        mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);

        bm &= (bm - 1u);
        if ((mini_os_int32_t)(s_timer_slot_min[s] - now) <= 0)
            timer_collect_due_slot(s, now, expired_hard, wake);
    }
    if (s_timer_slot_bitmap != 0u && (s_timer_nearest_valid == MINI_OS_FALSE || s_timer_nearest_dirty != MINI_OS_FALSE))
        timer_refresh_nearest_locked();
}

void mini_os_timer_tick(void)
{
    mini_os_list_t   expired_hard;
    mini_os_bool_t   wake = MINI_OS_FALSE;
    mini_os_uint32_t now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_irq_t    irq = mini_os_timer_lock_enter();

    if (s_timer_slot_bitmap == 0u ||
        (s_timer_nearest_valid != MINI_OS_FALSE && s_timer_nearest_dirty == MINI_OS_FALSE &&
         (mini_os_int32_t)(s_timer_nearest_expire - now) > 0))
    {
        mini_os_timer_lock_exit(irq);
        return;
    }

    mini_os_list_init(&expired_hard);
    timer_collect_due_all_locked(now, &expired_hard, &wake);
    mini_os_timer_lock_exit(irq);
    timer_dispatch_collected(&expired_hard, wake);
}

mini_os_uint32_t mini_os_timer_next_expire_delta(void)
{
    mini_os_irq_t    irq = mini_os_timer_lock_enter();
    mini_os_uint32_t now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_uint32_t delta;

    if (s_timer_slot_bitmap == 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_UINT32_MAX;
    }

    if (s_timer_nearest_valid == MINI_OS_FALSE || s_timer_nearest_dirty != MINI_OS_FALSE)
        timer_refresh_nearest_locked();

    delta = ((mini_os_int32_t)(s_timer_nearest_expire - now) <= 0) ? 0u : (s_timer_nearest_expire - now);
    mini_os_timer_lock_exit(irq);
    return delta;
}

void mini_os_timer_tick_advance(mini_os_uint32_t elapsed_ticks)
{
    mini_os_list_t   expired_hard;
    mini_os_bool_t   wake = MINI_OS_FALSE;
    mini_os_uint32_t now;
    mini_os_irq_t    irq;

    if (elapsed_ticks == 0u)
        return;

    irq = mini_os_timer_lock_enter();
    if (s_timer_slot_bitmap == 0u)
    {
        mini_os_timer_lock_exit(irq);
        return;
    }

    now = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE);
    mini_os_list_init(&expired_hard);
    timer_collect_due_all_locked(now, &expired_hard, &wake);
    mini_os_timer_lock_exit(irq);
    timer_dispatch_collected(&expired_hard, wake);
}
#else
void mini_os_timer_tick(void)
{
    mini_os_list_t   expired_hard;
    mini_os_list_t*  node;
    mini_os_list_t*  next;
    mini_os_timer_t* timer;
    mini_os_uint32_t cur_slot = MINI_OS_ATOMIC_LOAD(&g_global_tick, MINI_OS_ACQUIRE) & MINI_OS_TICK_WHEEL_MASK;
    mini_os_bool_t   wake = MINI_OS_FALSE;
    mini_os_irq_t    irq = mini_os_timer_lock_enter();

    mini_os_list_init(&expired_hard);

    /* Phase 1: detach all due timers before running any user callback so callbacks
     * stopping, deleting, or re-arming sibling timers in this slot cannot corrupt traversal. */
    for (node = s_timer_wheel[cur_slot].next; node != &s_timer_wheel[cur_slot]; node = next)
    {
        next = node->next;
        timer = mini_os_container_of(node, mini_os_timer_t, list_node);
        if (timer->round > 0)
        {
            timer->round--;
            continue;
        }
        mini_os_list_remove(&timer->list_node);

        if ((timer->flag & MINI_OS_TIMER_FLAG_SOFT) != 0u)
        {
            mini_os_list_tail(&timer->list_node, &s_soft_pending);
            wake = MINI_OS_TRUE;
        }
        else
        {
            mini_os_list_tail(&timer->list_node, &expired_hard);
        }
    }
    mini_os_timer_lock_exit(irq);

    /* Phase 2: pop from expired_hard head one by one under timer_lock and run callbacks unlocked. */
    timer_dispatch_collected(&expired_hard, wake);
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

#endif /* MINI_OS_TIMER */

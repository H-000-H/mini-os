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
static mini_os_list_t   s_timer_wheel[MINI_OS_TICK_WHEEL];
static mini_os_uint32_t s_timer_slot = 0u;

#if MINI_OS_TICK_WHEEL_OPT
MINI_OS_ASSERT(MINI_OS_TICK_WHEEL == 31u, "MINI_OS_TICK_WHEEL_OPT requires 31-slot Mersenne prime wheel");

static mini_os_uint32_t s_timer_slot_min[MINI_OS_TICK_WHEEL];
static mini_os_uint8_t  s_timer_slot_load[MINI_OS_TICK_WHEEL];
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
    s_timer_slot = 0u;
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
    mini_os_uint32_t now = g_global_tick;
    mini_os_uint32_t slot;
    mini_os_uint32_t expire;
    mini_os_list_t*  head;

    if (delay_ticks == 0u)
        delay_ticks = 1u;

    slot = mini_os_wheel_mod31(s_timer_slot + delay_ticks);
    expire = now + delay_ticks;

    /* Policy Branch 1 (DEFER): cap single-tick ISR latency by shifting +1..slack_tick slots when congested. */
    if ((timer->flag & (mini_os_uint8_t)MINI_OS_TIMER_FLAG_DEFER) != 0u &&
        s_timer_slot_load[slot] >= (mini_os_uint8_t)MINI_OS_TIMER_DEFER_THRESHOLD)
    {
        mini_os_uint32_t max_shift = (timer->slack_tick > 0u) ? (mini_os_uint32_t)timer->slack_tick : 1u;
        mini_os_uint32_t best_slot = slot;
        mini_os_uint32_t best_shift = 0u;
        mini_os_uint8_t  best_load = s_timer_slot_load[slot];
        mini_os_uint32_t probe = slot;
        mini_os_uint32_t sh;

        for (sh = 1u; sh <= max_shift; sh++)
        {
            probe = (probe + 1u == (mini_os_uint32_t)MINI_OS_TICK_WHEEL) ? 0u : (probe + 1u);
            if (s_timer_slot_load[probe] < best_load)
            {
                best_load = s_timer_slot_load[probe];
                best_slot = probe;
                best_shift = sh;
                if (best_load < (mini_os_uint8_t)MINI_OS_TIMER_DEFER_THRESHOLD)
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
        mini_os_uint32_t max_expire = expire + slack;
        mini_os_uint32_t rot = timer_bitmap31_rotate(s_timer_slot_bitmap, slot);
        mini_os_uint32_t width = (slack < 30u) ? (slack + 1u) : 31u;
        mini_os_uint32_t mask = (width >= 31u) ? 0x7FFFFFFFu : ((1u << width) - 1u);
        mini_os_uint32_t cand = rot & mask;
        mini_os_uint32_t best_exp = 0u;
        mini_os_bool_t   found = MINI_OS_FALSE;

        while (cand != 0u)
        {
            mini_os_uint32_t off = (mini_os_uint32_t)MINI_OS_CTZ(cand);
            mini_os_uint32_t cslot = slot + off;
            mini_os_list_t*  chead;
            mini_os_list_t*  n;

            cand &= (cand - 1u);
            if (cslot >= (mini_os_uint32_t)MINI_OS_TICK_WHEEL)
                cslot -= (mini_os_uint32_t)MINI_OS_TICK_WHEEL;

            chead = &s_timer_wheel[cslot];
            for (n = chead->next; n != chead; n = n->next)
            {
                mini_os_timer_t* cur = mini_os_container_of(n, mini_os_timer_t, list_node);

                if ((mini_os_int32_t)(cur->expire_tick - max_expire) > 0)
                    break;
                if ((mini_os_int32_t)(cur->expire_tick - expire) >= 0)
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

    if (s_timer_slot_load[slot] < MINI_OS_UINT8_MAX)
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
/* Arm timer into the wheel. When slot == s_timer_slot (period is a multiple of wheel size),
 * insert at head with round - 1 so an active mini_os_timer_tick() scan neither counts this
 * pass nor revisits a newly appended tail node. Caller holds IRQ lock. */
static void timer_wheel_insert(mini_os_timer_t* timer)
{
    mini_os_uint32_t ticks = (mini_os_uint32_t)timer->trigger_tick;
    mini_os_uint32_t slot = (s_timer_slot + ticks) & MINI_OS_TICK_WHEEL_MASK;
    mini_os_uint32_t shift = (mini_os_uint32_t)MINI_OS_CTZ(MINI_OS_TICK_WHEEL);

    timer->flag |= (mini_os_uint8_t)MINI_OS_TIMER_FLAG_ACTIVE;
    if (slot == s_timer_slot)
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

/* Drain s_soft_pending in thread context. Re-arm/deactivate under IRQ lock BEFORE running
 * the callback (unlocked), since the callback may block, stop, or delete the timer. */
static void timer_run_soft_callbacks(void)
{
    mini_os_timer_t* timer;
    mini_os_list_t*  node;
    mini_os_irq_t    irq;

    for (;;)
    {
        mini_os_timer_callback cb;
        void*                  arg;

        irq = mini_os_timer_lock_enter();
        if (mini_os_list_is_empty(&s_soft_pending))
        {
            mini_os_timer_lock_exit(irq);
            break;
        }
        node = s_soft_pending.next;
        timer = mini_os_container_of(node, mini_os_timer_t, list_node);
        mini_os_list_remove(node);
        if ((timer->flag & MINI_OS_TIMER_FLAG_PERIODIC) != 0u)
            timer_wheel_insert(timer);
        else
            timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_ACTIVE;
        cb = timer->callback;
        arg = timer->arg;
        mini_os_timer_lock_exit(irq);

        if (cb != MINI_OS_NULL)
            cb(arg);
    }
}

/* Dispatch collected HARD callbacks and signal timer service thread if SOFT timers expired.
 * Runs timer_lock around each list pop/re-arm and drops timer_lock before invoking cb or
 * giving s_timer_sem (which acquires Level 3 wait_lock). */
static void timer_dispatch_collected(mini_os_list_t* expired_hard, mini_os_bool_t wake)
{
    for (;;)
    {
        mini_os_irq_t          irq = mini_os_timer_lock_enter();
        mini_os_list_t*        node;
        mini_os_timer_t*       timer;
        mini_os_timer_callback cb;
        void*                  arg;

        if (mini_os_list_is_empty(expired_hard) != MINI_OS_FALSE)
        {
            mini_os_timer_lock_exit(irq);
            break;
        }
        node = expired_hard->next;
        timer = mini_os_container_of(node, mini_os_timer_t, list_node);
        mini_os_list_remove(node);
        if ((timer->flag & MINI_OS_TIMER_FLAG_PERIODIC) != 0u)
            timer_wheel_insert(timer);
        else
            timer->flag &= (mini_os_uint8_t)~MINI_OS_TIMER_FLAG_ACTIVE;
        cb = timer->callback;
        arg = timer->arg;
        mini_os_timer_lock_exit(irq);

        if (cb != MINI_OS_NULL)
            cb(arg);
    }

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

/* Lazily spawn static service thread on first SOFT start (scheduler ready list is not
 * initialized yet when pre-main constructors run). */
static void timer_thread_ensure(void)
{
    mini_os_irq_t irq = mini_os_timer_lock_enter();

    if (s_timer_thread != MINI_OS_NULL)
    {
        mini_os_timer_lock_exit(irq);
        return;
    }
    s_timer_thread = &s_timer_tcb;
    mini_os_timer_lock_exit(irq);

    if (mini_os_thread_create_static(MINI_OS_TIMER_THREAD_NAME, MINI_OS_TIMER_THREAD_STACK_SIZE, MINI_OS_TIMER_THREAD_PRIORITY, mini_os_timer_thread_entry, MINI_OS_NULL, s_timer_stack, &s_timer_tcb) == MINI_OS_NULL)
    {
        irq = mini_os_timer_lock_enter();
        s_timer_thread = MINI_OS_NULL;
        mini_os_timer_lock_exit(irq);
    }
}

mini_os_err_t mini_os_timer_start(mini_os_timer_t* timer)
{
    mini_os_irq_t irq;

    if (timer == MINI_OS_NULL || timer->trigger_tick <= 0)
        return MINI_OS_ERR_INVAL;
    if ((timer->flag & MINI_OS_TIMER_FLAG_SOFT) != 0u)
        timer_thread_ensure();
    irq = mini_os_timer_lock_enter();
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
    timer_unlink(timer);
    mini_os_timer_lock_exit(irq);
    return MINI_OS_OK;
}

/* Unlink timer and reclaim heap or static descriptor immediately. */
static mini_os_err_t mini_os_timer_delete_common(mini_os_timer_t* timer, mini_os_bool_t is_static)
{
    mini_os_irq_t irq;
    mini_os_err_t err;

    if (timer == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_obj_delete_preflight(&timer->obj, is_static, MINI_OS_FALSE);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_timer_lock_enter();
    timer_unlink(timer);
    mini_os_timer_lock_exit(irq);
#if MINI_OS_FIND_BY_NAME
    {
        mini_os_irq_t reg_irq = mini_os_registry_lock_enter();

        mini_os_list_remove(&timer->list_name_node);
        mini_os_registry_lock_exit(reg_irq);
    }
#endif
    (void)mini_os_obj_request_destroy(&timer->obj, timer, sizeof(mini_os_timer_t));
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

void mini_os_timer_tick(void)
{
    mini_os_list_t   expired_hard;
    mini_os_bool_t   wake = MINI_OS_FALSE;
    mini_os_uint32_t now = g_global_tick;
    mini_os_irq_t    irq = mini_os_timer_lock_enter();

    s_timer_slot = (s_timer_slot + 1u == (mini_os_uint32_t)MINI_OS_TICK_WHEEL) ? 0u : (s_timer_slot + 1u);
    if ((s_timer_slot_bitmap & (1u << s_timer_slot)) == 0u || (mini_os_int32_t)(s_timer_slot_min[s_timer_slot] - now) > 0)
    {
        mini_os_timer_lock_exit(irq);
        return;
    }

    mini_os_list_init(&expired_hard);
    timer_collect_due_slot(s_timer_slot, now, &expired_hard, &wake);
    mini_os_timer_lock_exit(irq);
    timer_dispatch_collected(&expired_hard, wake);
}

mini_os_uint32_t mini_os_timer_next_expire_delta(void)
{
    mini_os_irq_t    irq = mini_os_timer_lock_enter();
    mini_os_uint32_t now = g_global_tick;
    mini_os_uint32_t delta;

    if (s_timer_slot_bitmap == 0u)
    {
        mini_os_timer_lock_exit(irq);
        return MINI_OS_UINT32_MAX;
    }

    if (s_timer_nearest_valid == MINI_OS_FALSE || s_timer_nearest_dirty != MINI_OS_FALSE)
    {
        mini_os_uint32_t bm = s_timer_slot_bitmap;
        mini_os_uint32_t best = 0u;
        mini_os_bool_t   first = MINI_OS_TRUE;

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

    delta = ((mini_os_int32_t)(s_timer_nearest_expire - now) <= 0) ? 0u : (s_timer_nearest_expire - now);
    mini_os_timer_lock_exit(irq);
    return delta;
}

void mini_os_timer_tick_advance(mini_os_uint32_t elapsed_ticks)
{
    mini_os_list_t   expired_hard;
    mini_os_bool_t   wake = MINI_OS_FALSE;
    mini_os_uint32_t bm;
    mini_os_uint32_t now;
    mini_os_irq_t    irq;

    if (elapsed_ticks == 0u)
        return;

    irq = mini_os_timer_lock_enter();
    s_timer_slot = mini_os_wheel_mod31(s_timer_slot + elapsed_ticks);
    if (s_timer_slot_bitmap == 0u)
    {
        mini_os_timer_lock_exit(irq);
        return;
    }

    now = g_global_tick;
    mini_os_list_init(&expired_hard);
    bm = s_timer_slot_bitmap;
    while (bm != 0u)
    {
        mini_os_uint32_t s = (mini_os_uint32_t)MINI_OS_CTZ(bm);

        bm &= (bm - 1u);
        if ((mini_os_int32_t)(s_timer_slot_min[s] - now) <= 0)
            timer_collect_due_slot(s, now, &expired_hard, &wake);
    }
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
    mini_os_bool_t   wake = MINI_OS_FALSE;
    mini_os_irq_t    irq = mini_os_timer_lock_enter();

    mini_os_list_init(&expired_hard);
    s_timer_slot = (s_timer_slot + 1) & MINI_OS_TICK_WHEEL_MASK;

    /* Phase 1: detach all due timers before running any user callback so callbacks
     * stopping, deleting, or re-arming sibling timers in this slot cannot corrupt traversal. */
    for (node = s_timer_wheel[s_timer_slot].next; node != &s_timer_wheel[s_timer_slot]; node = next)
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

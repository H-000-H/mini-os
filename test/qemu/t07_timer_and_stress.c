/* Phase 07: HARD & SOFT timers (reentrancy, reconfiguration) and multi-thread concurrency/churn stress. */
#include "tst.h"

/* --- HARD & SOFT timers, reconfiguration, and same-slot callback stop/delete reentrancy --- */
static volatile int     s_hard_hits;
static volatile int     s_soft_hits;
static volatile int     s_soft_in_thread_ctx;
static mini_os_timer_t* s_sib_stop;
static mini_os_timer_t* s_sib_del;
static mini_os_timer_t* s_self_del;
static volatile int     s_sib_a_hits, s_sib_b_hits, s_sib_c_hits, s_self_del_hits;

static void hard_cb(void* arg) { s_hard_hits += (int)(intptr_t)arg; }

static void soft_cb(void* arg)
{
    (void)arg;
    /* SOFT timer must execute on timer_thread (non-NULL current thread, IPSR == 0) */
    uint32_t ipsr = 0;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    if (ipsr == 0u && mini_os_thread_get_current() != NULL)
        s_soft_in_thread_ctx = 1;
    s_soft_hits++;
}

static void reentrant_cb_a(void* p)
{
    (void)p;
    s_sib_a_hits++;
    (void)mini_os_timer_stop(s_sib_stop);
    (void)mini_os_timer_delete(s_sib_del);
    s_sib_del = NULL;
}

static void reentrant_cb_b(void* p) { (void)p; s_sib_b_hits++; }
static void reentrant_cb_c(void* p) { (void)p; s_sib_c_hits++; }

static void self_delete_cb(void* p)
{
    (void)p;
    s_self_del_hits++;
    (void)mini_os_timer_delete(s_self_del);
    s_self_del = NULL;
}

static void test_timers(void)
{
    static mini_os_timer_t st_tmr;
    mini_os_timer_t *      th, *ts, *ta;
    int                    snap;

    CHECK("timer rejects NULL callback or <=0 period",
          mini_os_timer_create("bad", NULL, NULL, 10, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD) == NULL &&
              mini_os_timer_create("bad", hard_cb, NULL, 0, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD) == NULL);

    /* 1. One-shot restart deduplication + set_trigger_tick / set_callback */
    s_hard_hits = 0;
    th = mini_os_timer_create("oneshot", hard_cb, (void*)(intptr_t)1, 8,
                              MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(th);
    (void)mini_os_timer_start(th); /* re-arm while active must not double-insert */
    (void)mini_os_thread_delay_ms(20U);
    CHECK("re-armed ONE_SHOT fires exactly once", s_hard_hits == 1);
    (void)mini_os_timer_delete(th);

    /* 2. Periodic HARD & static SOFT timers + dynamic period/callback update + active delete */
    s_hard_hits = s_soft_hits = s_soft_in_thread_ctx = 0;
    th = mini_os_timer_create("phard", hard_cb, (void*)(intptr_t)1, 5,
                              MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_HARD);
    ts = mini_os_timer_create_static("psoft", soft_cb, NULL, 6,
                                     MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_SOFT, &st_tmr);
    CHECK("HARD & static SOFT timers started",
          th && ts && mini_os_timer_start(th) == MINI_OS_OK && mini_os_timer_start(ts) == MINI_OS_OK);
    (void)mini_os_thread_delay_ms(32U);
    CHECK("periodic HARD and SOFT timers fire in expected contexts",
          s_hard_hits >= 5 && s_soft_hits >= 4 && s_soft_in_thread_ctx == 1);

    CHECK("set_callback and set_trigger_tick on active timer",
          mini_os_timer_set_callback(th, hard_cb, (void*)(intptr_t)10) == MINI_OS_OK &&
              mini_os_timer_set_trigger_tick(th, 4) == MINI_OS_OK);
    snap = s_hard_hits;
    (void)mini_os_thread_delay_ms(15U);
    CHECK("updated callback & period took effect", s_hard_hits >= snap + 20);

    CHECK("stop SOFT timer & delete running HARD timer",
          mini_os_timer_stop(ts) == MINI_OS_OK &&
              mini_os_timer_delete(th) == MINI_OS_OK &&
              mini_os_timer_delete_static(ts) == MINI_OS_OK);
    snap = s_hard_hits + s_soft_hits;
    (void)mini_os_thread_delay_ms(15U);
    CHECK("stopped/deleted timers never fire again", (s_hard_hits + s_soft_hits) == snap);

    /* 3. HARD callback stopping/deleting sibling timers expiring in the exact same wheel slot */
    s_sib_a_hits = s_sib_b_hits = s_sib_c_hits = 0;
    ta = mini_os_timer_create("sa", reentrant_cb_a, NULL, 6, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    s_sib_stop = mini_os_timer_create("sb", reentrant_cb_b, NULL, 6, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    s_sib_del = mini_os_timer_create("sc", reentrant_cb_c, NULL, 6, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    {
        mini_os_irq_t irq = mini_os_irq_save();
        (void)mini_os_timer_start(ta);
        (void)mini_os_timer_start(s_sib_stop);
        (void)mini_os_timer_start(s_sib_del);
        mini_os_irq_restore(irq);
    }
    (void)mini_os_thread_delay_ms(15U);
    CHECK("HARD callback stopping/deleting same-slot siblings is reentrant-safe",
          s_sib_a_hits == 1 && s_sib_b_hits == 0 && s_sib_c_hits == 0);
    (void)mini_os_timer_delete(ta);
    (void)mini_os_timer_delete(s_sib_stop);

    s_self_del_hits = 0;
    s_self_del = mini_os_timer_create("sdel", self_delete_cb, NULL, 2U,
                                      MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(s_self_del);
    (void)mini_os_thread_delay_ms(6U);
    CHECK("HARD callback self-delete defers destroy cleanly", s_self_del_hits == 1 && s_self_del == NULL);
}

#if MINI_OS_TICK_WHEEL_OPT
static void test_timer_wheel_opt(void)
{
    static mini_os_timer_t st_coal;
    mini_os_timer_t*        batch[6];
    mini_os_timer_t *      t_short, *t_long, *t_phased, *t_anchor, *t_c1, *t_c2;
    mini_os_tick_t         t0 = 0, t_first = 0;
    mini_os_uint32_t       d1, d2;
    int                    distinct_init = 0;

    /* 1. Multi-revolution sorted bucket (5 ticks + 62 ticks = 2*31 revolutions in prime wheel) */
    s_hard_hits = 0;
    t_long = mini_os_timer_create("rev2", hard_cb, (void*)(intptr_t)100, 62,
                                  MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    t_short = mini_os_timer_create("rev0", hard_cb, (void*)(intptr_t)1, 31,
                                   MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    {
        mini_os_irq_t irq = mini_os_irq_save();
        (void)mini_os_timer_start(t_long);  /* inserted first with later expire_tick (+62) */
        (void)mini_os_timer_start(t_short); /* inserted second into same slot (+31): must sort ahead! */
        mini_os_irq_restore(irq);
    }
    (void)mini_os_thread_delay_ms(40U);
    CHECK("same-slot earlier timer fires on rev 1 while rev 2 stays armed", s_hard_hits == 1);
    (void)mini_os_thread_delay_ms(30U);
    CHECK("same-slot 2-revolution (62-tick) timer fires accurately", s_hard_hits == 101);
    (void)mini_os_timer_delete(t_short);
    (void)mini_os_timer_delete(t_long);

    /* 2. Phase separation (init_delay != period) and 1..x startup phase scattering */
    s_hard_hits = 0;
    (void)mini_os_get_tick(&t0);
    t_phased = mini_os_timer_create_phased("phased", hard_cb, (void*)(intptr_t)1,
                                           3, 18, 0, MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(t_phased);
    (void)mini_os_thread_delay_ms(8U);
    (void)mini_os_get_tick(&t_first);
    CHECK("phased timer fires initial shot at init_delay (3) before period (18)",
          s_hard_hits == 1 && (uint32_t)(t_first - t0) < 15U);
    (void)mini_os_thread_delay_ms(20U);
    CHECK("phased timer reloads with period (18) on subsequent shots", s_hard_hits == 2);
    (void)mini_os_timer_delete(t_phased);

    for (int i = 0; i < 6; i++)
    {
        batch[i] = mini_os_timer_create_phased("scat", hard_cb, (void*)(intptr_t)1,
                                               0, 30, 20, MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_HARD);
        if (i > 0 && batch[i]->init_tick != batch[0]->init_tick)
            distinct_init++;
        if (batch[i]->init_tick < 1 || batch[i]->init_tick > 20)
            distinct_init = -100;
    }
    CHECK("startup phase scatter distributes init_tick across [1..scatter_max]", distinct_init >= 3);
    for (int i = 0; i < 6; i++)
        (void)mini_os_timer_delete(batch[i]);

    /* 3. Policy Branch 1 (DEFER): congested slot (> MINI_OS_TIMER_DEFER_THRESHOLD) shifts +1 slot */
    s_hard_hits = 0;
    for (int i = 0; i < 6; i++)
    {
        batch[i] = mini_os_timer_create_defer("def", hard_cb, (void*)(intptr_t)1,
                                              20, 20, 0, 2, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    }
    {
        mini_os_irq_t irq = mini_os_irq_save();
        for (int i = 0; i < 6; i++)
            (void)mini_os_timer_start(batch[i]);
        CHECK("DEFER policy shifts excess timers past threshold to next slot",
              batch[0]->wheel_slot == batch[3]->wheel_slot &&
                  batch[4]->wheel_slot != batch[0]->wheel_slot &&
                  batch[4]->expire_tick == batch[0]->expire_tick + 1u);
        mini_os_irq_restore(irq);
    }
    (void)mini_os_thread_delay_ms(30U);
    CHECK("all deferred timers still fire cleanly", s_hard_hits == 6);
    for (int i = 0; i < 6; i++)
        (void)mini_os_timer_delete(batch[i]);

    /* 4. Policy Branch 2 (COALESCE): soft timers snap to existing due point within window */
    s_soft_hits = 0;
    t_anchor = mini_os_timer_create("anch", soft_cb, NULL, 25,
                                    MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_SOFT);
    t_c1 = mini_os_timer_create_coalesce("c1", soft_cb, NULL, 20, 20, 6, MINI_OS_TIMER_FLAG_ONE_SHOT);
    t_c2 = mini_os_timer_create_coalesce_static("c2", soft_cb, NULL, 22, 22, 5,
                                                MINI_OS_TIMER_FLAG_ONE_SHOT, &st_coal);
    {
        mini_os_irq_t irq = mini_os_irq_save();
        (void)mini_os_timer_start(t_anchor);
        (void)mini_os_timer_start(t_c1);
        (void)mini_os_timer_start(t_c2);
        CHECK("COALESCE snaps soft timers to anchor expire_tick & slot",
              t_c1->expire_tick == t_anchor->expire_tick &&
                  t_c2->expire_tick == t_anchor->expire_tick &&
                  t_c1->wheel_slot == t_anchor->wheel_slot);
        mini_os_irq_restore(irq);
    }
    (void)mini_os_thread_delay_ms(35U);
    CHECK("coalesced soft timers all execute on single wakeup", s_soft_hits == 3);
    (void)mini_os_timer_delete(t_anchor);
    (void)mini_os_timer_delete(t_c1);
    (void)mini_os_timer_delete_static(t_c2);

    /* 4b. COALESCE across 32-bit g_global_tick 0xFFFFFFFF -> 0 wrap boundary */
    {
        extern uint32_t  g_global_tick;
        uint32_t         saved_tick;
        mini_os_timer_t* t_w_anch = mini_os_timer_create("wa", soft_cb, NULL, 8U,
                                                         MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_SOFT);
        mini_os_timer_t* t_w_coal = mini_os_timer_create_coalesce("wc", soft_cb, NULL, 4U, 4U, 6U, MINI_OS_TIMER_FLAG_ONE_SHOT);
        mini_os_irq_t    irq = mini_os_irq_save();
        mini_os_bool_t   snapped;

        saved_tick = g_global_tick;
        g_global_tick = 0xFFFFFFFCu;
        (void)mini_os_timer_start(t_w_anch);
        (void)mini_os_timer_start(t_w_coal);
        snapped = (mini_os_bool_t)(t_w_coal->expire_tick == t_w_anch->expire_tick &&
                                   t_w_coal->wheel_slot == t_w_anch->wheel_slot &&
                                   t_w_coal->expire_tick == 4u);
        (void)mini_os_timer_stop(t_w_anch);
        (void)mini_os_timer_stop(t_w_coal);
        g_global_tick = saved_tick;
        mini_os_irq_restore(irq);
        CHECK("COALESCE snaps soft timer across 32-bit wrap boundary", snapped == MINI_OS_TRUE);
        (void)mini_os_timer_delete(t_w_anch);
        (void)mini_os_timer_delete(t_w_coal);
    }

    /* 5. Tickless nearest_expire cache + bitmap lazy rebuild + multi-revolution step */
    s_hard_hits = 0;
    t_short = mini_os_timer_create("tk40", hard_cb, (void*)(intptr_t)10, 40,
                                   MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    t_long = mini_os_timer_create("tk150", hard_cb, (void*)(intptr_t)20, 150,
                                  MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    {
        mini_os_irq_t irq = mini_os_irq_save();
        (void)mini_os_timer_start(t_short);
        (void)mini_os_timer_start(t_long);
        d1 = mini_os_timer_next_expire_delta();
        (void)mini_os_timer_stop(t_short); /* invalidates nearest_expire -> triggers bitmap lazy rebuild */
        d2 = mini_os_timer_next_expire_delta();
        mini_os_irq_restore(irq);
    }
    CHECK("Tickless nearest_expire cache & bitmap lazy rebuild accurate", d1 == 40U && d2 == 150U);
    /* Jump 150 ticks (~4.84 revolutions of 31-slot wheel) in one O(1) Tickless step */
    mini_os_tickless_step(150U);
    CHECK("Tickless multi-revolution O(1) step fires 150-tick timer", s_hard_hits == 20);
    (void)mini_os_timer_delete(t_short);
    (void)mini_os_timer_delete(t_long);
}
#endif /* MINI_OS_TICK_WHEEL_OPT */

/* --- Multi-thread mixed primitive stress & mass object churn leak check --- */
enum
{
    STRESS_WORKERS = 6,
    STRESS_ITERS = 80,
    CHURN_ROUNDS = 100
};

static mini_os_queue_t*        s_st_q;
static mini_os_mutex_t*        s_st_mx;
static mini_os_semaphore_t*    s_st_sem;
static mini_os_event_t*        s_st_ev;
static mini_os_semaphore_t*    s_st_done;
static uint32_t                s_shared_counter;
static mini_os_atomic_uint32_t s_alloc_ok;

static void mixed_stress_worker(void* p)
{
    uint32_t id = (uint32_t)(uintptr_t)p;

    for (int i = 0; i < STRESS_ITERS; i++)
    {
        mini_os_uint32_t msg = (id << 16) | (mini_os_uint32_t)i;
        mini_os_uint32_t rx = 0;
        void*    mem;

        if (mini_os_mutex_lock(s_st_mx, 100U) == MINI_OS_OK)
        {
            s_shared_counter++;
            (void)mini_os_mutex_unlock(s_st_mx);
        }
        (void)mini_os_semaphore_give(s_st_sem);
        (void)mini_os_semaphore_take(s_st_sem, 20U);

        if (mini_os_queue_send(s_st_q, &msg, 5U) == MINI_OS_OK)
            (void)mini_os_queue_receive(s_st_q, &rx, 5U);

        (void)mini_os_event_give(s_st_ev, 1u << (id & 7u));
        (void)mini_os_event_try_take(s_st_ev, 0xFFu, &rx);

        mem = mini_os_malloc(24U + (uint32_t)(i & 31));
        if (mem != NULL)
        {
            memset(mem, (int)id, 24U);
            if (mini_os_free(mem) == MINI_OS_OK)
                MINI_OS_ATOMIC_FETCH_ADD(&s_alloc_ok, 1U, MINI_OS_RELAXED);
        }
        if ((i & 7) == 0)
            (void)mini_os_thread_yield();
    }
    (void)mini_os_semaphore_give(s_st_done);
}

static void churn_entry(void* p) { (*(volatile uint32_t*)p)++; }

static void test_concurrency_stress_and_churn(void)
{
    /* Snapshot baseline heap AFTER timer_thread lazy static init has already run */
    size_t   heap_before = mini_os_heap_free_space();
    uint32_t churn_ran = 0;
    int      churn_ok = 1;

    s_shared_counter = 0;
    s_alloc_ok = 0;
    s_st_q = mini_os_queue_create("stq", sizeof(uint32_t), 8U);
    s_st_mx = mini_os_mutex_create("stmx");
    s_st_sem = mini_os_semaphore_create("sts", STRESS_WORKERS * 2U, 0U);
    s_st_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
    s_st_done = mini_os_semaphore_create("std", STRESS_WORKERS, 0U);

    for (int i = 0; i < STRESS_WORKERS; i++)
        (void)mini_os_thread_create("stw", 640U, 5U, mixed_stress_worker, (void*)(uintptr_t)i);
    for (int i = 0; i < STRESS_WORKERS; i++)
        (void)mini_os_semaphore_take(s_st_done, 1000U);

    CHECK("6x80 mutex critical sections lost zero increments",
          s_shared_counter == (uint32_t)(STRESS_WORKERS * STRESS_ITERS));
    CHECK("6x80 concurrent heap alloc/free cycles succeeded",
          s_alloc_ok == (uint32_t)(STRESS_WORKERS * STRESS_ITERS));

    (void)mini_os_queue_delete(s_st_q);
    (void)mini_os_mutex_delete(s_st_mx);
    (void)mini_os_semaphore_delete(s_st_sem);
    (void)mini_os_event_delete(s_st_ev);
    (void)mini_os_semaphore_delete(s_st_done);

    /* Rapid create/join/delete churn across all kernel object types */
    for (int i = 0; i < CHURN_ROUNDS; i++)
    {
        mini_os_thread_t*    th = mini_os_thread_create("ch", 384U, 6U, churn_entry, &churn_ran);
        mini_os_semaphore_t* sm = mini_os_semaphore_create("cs", 2U, 1U);
        mini_os_mutex_t*     mx = mini_os_mutex_create("cm");
        mini_os_queue_t*     qu = mini_os_queue_create("cq", sizeof(uint32_t), 4U);
        mini_os_event_t*     ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        mini_os_timer_t*     tm = mini_os_timer_create("ct", hard_cb, NULL, 10,
                                                       MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);

        if (!th || !sm || !mx || !qu || !ev || !tm)
        {
            churn_ok = 0;
            break;
        }
        (void)mini_os_thread_set_joinable(th);
        if (mini_os_thread_join(th, NULL, 100U) != MINI_OS_OK)
            churn_ok = 0;
        (void)mini_os_timer_start(tm);
        (void)mini_os_timer_stop(tm);
        (void)mini_os_timer_delete(tm);
        (void)mini_os_event_delete(ev);
        (void)mini_os_queue_delete(qu);
        (void)mini_os_mutex_delete(mx);
        (void)mini_os_semaphore_delete(sm);
    }
    /* Yield briefly to lowest priority so idle thread reaps exited worker corpses */
    (void)mini_os_thread_delay_ms(10U);

    CHECK("100 full object-lifecycle churn rounds succeeded", churn_ok == 1 && churn_ran == CHURN_ROUNDS);
    CHECK("zero heap leak after stress & 600 object teardowns",
          mini_os_heap_free_space() == heap_before);
}

#if MINI_OS_TICKLESS_IDLE
static volatile uint32_t s_lp_mode;
static volatile uint32_t s_lp_custom_enter;
static volatile uint32_t s_lp_custom_exit;
static volatile uint32_t s_lp_exit_before_cb;
static volatile uint32_t s_lp_cb_saw_exit;
static volatile uint32_t s_lp_abort_cnt;

static mini_os_lp_sleep_result_t test_lp_enter(mini_os_uint32_t expected_ticks, mini_os_uint32_t* out_elapsed, void* param)
{
    (void)param;
    if (s_lp_mode == 1u)
    {
        s_lp_custom_enter++;
        s_lp_exit_before_cb = 0u;
        *out_elapsed = expected_ticks;
        return MINI_OS_LP_SLEEP_HANDLED;
    }
    if (s_lp_mode == 2u)
    {
        s_lp_abort_cnt++;
        if (s_lp_abort_cnt <= 2u)
            return MINI_OS_LP_SLEEP_ABORT;
    }
    return MINI_OS_LP_SLEEP_FALLBACK;
}

static void test_lp_exit(mini_os_uint32_t elapsed_ticks, void* param)
{
    (void)elapsed_ticks;
    (void)param;
    s_lp_custom_exit++;
    s_lp_exit_before_cb = 1u;
}

static void lp_order_cb(void* arg)
{
    (void)arg;
    s_lp_cb_saw_exit = s_lp_exit_before_cb;
}

static void test_tickless_idle(void)
{
    mini_os_lp_stats_t  st0, st1;
    mini_os_lp_ops_t    ops = {test_lp_enter, test_lp_exit, NULL};
    mini_os_tick_t      t0 = 0, t1 = 0, target;
    mini_os_timer_t*    tm;

    /* 1. Automatic SysTick Tickless sleep during idle delay */
    (void)mini_os_lp_set_ops(NULL);
    CHECK("tickless lp_reset_stats succeeds", mini_os_lp_reset_stats() == MINI_OS_OK);
    (void)mini_os_get_tick(&t0);
    (void)mini_os_thread_delay_ms(50U);
    (void)mini_os_get_tick(&t1);
    CHECK("tickless lp_get_stats rejects NULL and captures auto sleep",
          mini_os_lp_get_stats(NULL) == MINI_OS_ERR_INVAL &&
              mini_os_lp_get_stats(&st1) == MINI_OS_OK &&
              (uint32_t)(t1 - t0) >= 48U && (uint32_t)(t1 - t0) <= 55U &&
              st1.tickless_entries >= 1U && st1.tickless_entries <= 3U &&
              st1.total_slept_ticks >= 45U);

    /* 2. Periodic delay_tick_until remains drift-free under automatic Tickless idle */
    (void)mini_os_get_tick(&t0);
    target = t0;
    for (int i = 0; i < 5; i++)
    {
        target += 20;
        (void)mini_os_thread_delay_tick_until((mini_os_uint32_t)target);
    }
    (void)mini_os_get_tick(&t1);
    CHECK("periodic delay_tick_until 5x20 has zero drift under Tickless idle",
          (uint32_t)(t1 - t0) >= 100U && (uint32_t)(t1 - t0) <= 103U);

    /* 3. Wake lock blocks Tickless sleep and reverts to plain WFI fallbacks */
    CHECK("wake_unlock underflow rejected", mini_os_lp_wake_unlock() == MINI_OS_ERR_INVAL);
    CHECK("wake_lock nesting tracked",
          mini_os_lp_wake_lock() == MINI_OS_OK &&
              mini_os_lp_wake_lock() == MINI_OS_OK &&
              mini_os_lp_wake_lock_count() == 2U &&
              mini_os_lp_wake_unlock() == MINI_OS_OK &&
              mini_os_lp_wake_lock_count() == 1U);
    (void)mini_os_lp_get_stats(&st0);
    (void)mini_os_thread_delay_ms(12U);
    (void)mini_os_lp_get_stats(&st1);
    CHECK("wake_lock inhibits Tickless entries and falls back to WFI",
          st1.tickless_entries == st0.tickless_entries && st1.wfi_fallbacks > st0.wfi_fallbacks);
    CHECK("wake_unlock re-enables Tickless idle",
          mini_os_lp_wake_unlock() == MINI_OS_OK && mini_os_lp_wake_lock_count() == 0U);
    (void)mini_os_lp_get_stats(&st0);
    (void)mini_os_thread_delay_ms(20U);
    (void)mini_os_lp_get_stats(&st1);
    CHECK("Tickless resumes after final wake_unlock", st1.tickless_entries > st0.tickless_entries);

    /* 4. Board custom deep-sleep hook HANDLED calls exit() before timer callbacks & ABORT falls back to WFI */
    s_lp_mode = 1u;
    s_lp_custom_enter = s_lp_custom_exit = s_lp_exit_before_cb = s_lp_cb_saw_exit = 0u;
    (void)mini_os_lp_set_ops(&ops);
    tm = mini_os_timer_create("lpc", lp_order_cb, NULL, 10, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    CHECK("custom LP timer created", tm != NULL);
    (void)mini_os_lp_get_stats(&st0);
    (void)mini_os_timer_start(tm);
    (void)mini_os_thread_delay_tick(15U);
    (void)mini_os_lp_get_stats(&st1);
    CHECK("custom LP HANDLED restores exit() hook before timer dispatch",
          s_lp_custom_enter >= 1U && s_lp_custom_exit >= 1U && s_lp_cb_saw_exit == 1U &&
              st1.custom_entries > st0.custom_entries);
    (void)mini_os_timer_delete(tm);

    s_lp_mode = 2u;
    s_lp_abort_cnt = 0u;
    (void)mini_os_lp_get_stats(&st0);
    (void)mini_os_thread_delay_ms(12U);
    (void)mini_os_lp_get_stats(&st1);
    CHECK("custom LP ABORT vetoes tick suppression cleanly",
          s_lp_abort_cnt >= 2U && st1.wfi_fallbacks > st0.wfi_fallbacks);

    (void)mini_os_lp_set_ops(NULL);
}
#endif /* MINI_OS_TICKLESS_IDLE */

void t07_timer_and_stress(void)
{
    test_timers();
#if MINI_OS_TICK_WHEEL_OPT
    test_timer_wheel_opt();
#endif
#if MINI_OS_TICKLESS_IDLE
    test_tickless_idle();
#endif
    test_concurrency_stress_and_churn();
}

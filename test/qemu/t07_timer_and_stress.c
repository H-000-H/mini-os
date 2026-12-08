/* Phase 07: HARD & SOFT timers (reentrancy, reconfiguration) and multi-thread concurrency/churn stress. */
#include "tst.h"

/* --- HARD & SOFT timers, reconfiguration, and same-slot callback stop/delete reentrancy --- */
static volatile int     s_hard_hits;
static volatile int     s_soft_hits;
static volatile int     s_soft_in_thread_ctx;
static mini_os_timer_t* s_sib_stop;
static mini_os_timer_t* s_sib_del;
static volatile int     s_sib_a_hits, s_sib_b_hits, s_sib_c_hits;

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
}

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

void t07_timer_and_stress(void)
{
    test_timers();
    test_concurrency_stress_and_churn();
}

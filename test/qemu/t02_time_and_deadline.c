/* Phase 02: Tick/delay accuracy, 32-bit tick wrap-around, 64-bit long time, EDF, and SCHED_DEADLINE. */
#include "tst.h"

/* --- Relative delay, drift-free absolute delay, and 32-bit wrap-around --- */
static mini_os_semaphore_t* s_wrap_done_sem;
static mini_os_semaphore_t* s_wrap_wait_sem;
static volatile int         s_wrap_delay_ok;
static volatile int         s_wrap_timeout_ok;

static void wrap_delay_worker(void* p)
{
    (void)p;
    (void)mini_os_thread_delay_tick(60U); /* crosses 0xFFFFFFFF -> 0 */
    s_wrap_delay_ok = 1;
    (void)mini_os_semaphore_give(s_wrap_done_sem);
}

static void wrap_timeout_worker(void* p)
{
    (void)p;
    if (mini_os_semaphore_take(s_wrap_wait_sem, 60U) == MINI_OS_ERR_TIMEOUT)
        s_wrap_timeout_ok = 1;
    (void)mini_os_semaphore_give(s_wrap_done_sem);
}

static void test_delays_and_tick_wrap(void)
{
    extern uint32_t  g_global_tick;
    mini_os_tick_t   t0 = 0, t1 = 0, target;
    mini_os_uint32_t lo = 0, hi0 = 0, hi1 = 0;

    CHECK("get_tick rejects NULL", mini_os_get_tick(NULL) == MINI_OS_ERR_INVAL);
    CHECK("delay_ms(0) and delay_tick(0) return immediately",
          mini_os_thread_delay_ms(0U) == MINI_OS_OK && mini_os_thread_delay_tick(0U) == MINI_OS_OK);

    (void)mini_os_get_tick(&t0);
    (void)mini_os_thread_delay_ms(40U);
    (void)mini_os_get_tick(&t1);
    CHECK("relative delay(40ms) accurate within 38..45 ticks",
          (uint32_t)(t1 - t0) >= 38U && (uint32_t)(t1 - t0) <= 45U);

    /* Drift-free periodic absolute delay (10 x 10 ticks = exact 100 ticks) */
    (void)mini_os_get_tick(&t0);
    target = t0;
    for (int i = 0; i < 10; i++)
    {
        target += 10;
        (void)mini_os_thread_delay_tick_until((mini_os_uint32_t)target);
    }
    (void)mini_os_get_tick(&t1);
    CHECK("delay_tick_until 10x10 ticks has zero cumulative drift",
          (uint32_t)(t1 - t0) >= 100U && (uint32_t)(t1 - t0) <= 103U);

    /* 32-bit wrap-around + 64-bit overflow counter */
#if MINI_OS_LONG_TIME
    CHECK("get_tick_long_time rejects NULL", mini_os_get_tick_long_time(NULL, &hi0) == MINI_OS_ERR_INVAL);
    (void)mini_os_get_tick_long_time(&lo, &hi0);
#endif
    s_wrap_delay_ok = s_wrap_timeout_ok = 0;
    s_wrap_done_sem = mini_os_semaphore_create("wds", 2U, 0U);
    s_wrap_wait_sem = mini_os_semaphore_create("wws", 1U, 0U);

    {
        mini_os_irq_t irq = mini_os_irq_save();
        g_global_tick = 0xFFFFFFE0u; /* 32 ticks before wrap */
        mini_os_irq_restore(irq);
    }
    (void)mini_os_thread_create("wd", 512U, 5U, wrap_delay_worker, NULL);
    (void)mini_os_thread_create("wt", 512U, 5U, wrap_timeout_worker, NULL);
    (void)mini_os_semaphore_take(s_wrap_done_sem, 300U);
    (void)mini_os_semaphore_take(s_wrap_done_sem, 300U);
    CHECK("delay and sync timeout survive 32-bit tick wrap",
          s_wrap_delay_ok == 1 && s_wrap_timeout_ok == 1 && g_global_tick < 200U);
#if MINI_OS_LONG_TIME
    (void)mini_os_get_tick_long_time(&lo, &hi1);
    CHECK("64-bit tick overflow incremented across wrap", hi1 == hi0 + 1U);
#endif
    (void)mini_os_semaphore_delete(s_wrap_done_sem);
    (void)mini_os_semaphore_delete(s_wrap_wait_sem);
}

/* --- Same-priority EDF ordering --- */
static char         s_edf_order[8];
static volatile int s_edf_idx;

static void edf_peer(void* p)
{
    s_edf_order[s_edf_idx++] = (char)(intptr_t)p;
}

static void test_same_priority_edf(void)
{
    mini_os_thread_t *normal, *late_edf, *early_edf, *mid_edf, *tail_edf;

    s_edf_idx = 0;
    /* Runner is priority 4; create five peers at priority 6 so none runs yet */
    normal = mini_os_thread_create("en", 512U, 6U, edf_peer, (void*)(intptr_t)'N');
    late_edf = mini_os_thread_create("el", 512U, 6U, edf_peer, (void*)(intptr_t)'L');
    early_edf = mini_os_thread_create("ee", 512U, 6U, edf_peer, (void*)(intptr_t)'E');
    mid_edf = mini_os_thread_create("em", 512U, 6U, edf_peer, (void*)(intptr_t)'M');
    tail_edf = mini_os_thread_create("ex", 512U, 6U, edf_peer, (void*)(intptr_t)'X');
    CHECK("set_deadline orders EDF ahead of NORMAL",
          normal != NULL &&
              mini_os_thread_set_deadline(late_edf, 100U) == MINI_OS_OK &&
              mini_os_thread_set_deadline(early_edf, 20U) == MINI_OS_OK &&
              mini_os_thread_set_deadline(mid_edf, 50U) == MINI_OS_OK &&
              mini_os_thread_set_deadline(tail_edf, 200U) == MINI_OS_OK);
    (void)mini_os_thread_delay_ms(5U);
    s_edf_order[s_edf_idx] = '\0';
    CHECK("EDF earliest runs first, then later EDF, then NORMAL", strcmp(s_edf_order, "EMLXN") == 0);
}

/* --- Global SCHED_DEADLINE (CBS throttle, miss & finish accounting, hooks, static zero-heap, bandwidth) --- */
static volatile uint32_t    s_hook_misses;
static volatile uint32_t    s_hook_finishes;
static mini_os_semaphore_t* s_never_sem;

static void on_dl_miss(mini_os_thread_t* t, mini_os_tick_t dl, void* arg)
{
    (void)t;
    (void)dl;
    if (arg == (void*)(uintptr_t)0xA5u)
        s_hook_misses++;
}

static void on_dl_finish(mini_os_thread_t* t, mini_os_tick_t dl, void* arg)
{
    (void)t;
    (void)dl;
    if (arg == (void*)(uintptr_t)0x5Au)
        s_hook_finishes++;
}

static void dl_cpu_hog(void* p)
{
    (void)p;
    for (;;)
        __asm volatile("nop");
}

static void dl_forever_blocker(void* p)
{
    (void)p;
    (void)mini_os_semaphore_take(s_never_sem, MINI_OS_WAIT_FOREVER);
}

static void dl_periodic_finisher(void* p)
{
    (void)p;
    for (;;)
        (void)mini_os_deadline_job_finish();
}

static void test_sched_deadline(void)
{
    static mini_os_uint32_t st_dl_stack[160] __attribute__((aligned(8)));
    static mini_os_thread_t st_dl_tcb __attribute__((aligned(8)));
    mini_os_thread_t*       t;
    mini_os_uint32_t        thr = 0, mis = 0, fin = 0;
    size_t                  h0;

    /* Parameter validation: requires 0 < runtime <= deadline <= period */
    CHECK("deadline create rejects invalid CBS triples",
          mini_os_deadline_thread_create("bad1", 512U, 10U, 20U, 15U, dl_cpu_hog, NULL) == NULL &&
              mini_os_deadline_thread_create("bad2", 512U, 30U, 20U, 5U, dl_cpu_hog, NULL) == NULL);

    s_hook_misses = s_hook_finishes = 0;
    (void)mini_os_dl_miss_hook_set(on_dl_miss, (void*)(uintptr_t)0xA5u);
    (void)mini_os_dl_finish_hook_set(on_dl_finish, (void*)(uintptr_t)0x5Au);

    /* 1. CBS budget exhaustion -> throttled + miss counted */
    t = mini_os_deadline_thread_create("dlhog", 640U, 15U, 15U, 1U, dl_cpu_hog, NULL);
    CHECK("deadline hog created", t != NULL);
    (void)mini_os_thread_delay_ms(55U);
    (void)mini_os_thread_get_dl_throttle_count(t, &thr);
    (void)mini_os_thread_get_dl_miss_count(t, &mis);
    CHECK("CBS budget exhaustion throttles and reports misses", thr >= 3U && mis >= 2U && s_hook_misses >= 2U);
    (void)mini_os_thread_delete(t);

    /* 2. Deadlines missed while permanently blocked are swept by SysTick */
    s_never_sem = mini_os_semaphore_create("nvr", 1U, 0U);
    t = mini_os_deadline_thread_create("dlblk", 640U, 10U, 15U, 2U, dl_forever_blocker, NULL);
    (void)mini_os_thread_delay_ms(50U);
    (void)mini_os_thread_get_dl_miss_count(t, &mis);
    CHECK("blocked DL task misses swept on period boundaries", mis >= 2U);
    /* Bandwidth renegotiation while BLOCKED: exceeding 95% cap fails and rolls back cleanly */
    CHECK("set_bandwidth rejects >95% cap and accepts valid reservation",
          mini_os_deadline_thread_set_bandwidth(t, 99U, 100U) == MINI_OS_ERR_BUSY &&
              mini_os_deadline_thread_set_bandwidth(t, 3U, 20U) == MINI_OS_OK);
    (void)mini_os_thread_delete(t);
    (void)mini_os_semaphore_delete(s_never_sem);

    /* 3. Static DL periodic finisher: zero heap allocation, finish hook runs, zero misses */
    (void)mini_os_thread_delay_ms(5U);
    h0 = mini_os_heap_free_space();
    t = mini_os_deadline_thread_create_static("dls", sizeof(st_dl_stack), 10U, 10U, 3U,
                                              dl_periodic_finisher, NULL, st_dl_stack, &st_dl_tcb);
    CHECK("static DL thread uses zero heap", t != NULL && mini_os_heap_free_space() == h0);
    (void)mini_os_thread_delay_ms(45U);
    (void)mini_os_thread_get_dl_finish_count(t, &fin);
    (void)mini_os_thread_get_dl_miss_count(t, &mis);
    CHECK("periodic job_finish increments finish count & hook with 0 misses",
          fin >= 4U && s_hook_finishes >= 4U && mis == 0U);
    CHECK("delete_static DL thread succeeds",
          mini_os_thread_delete_static(t, st_dl_stack, &st_dl_tcb) == MINI_OS_OK);

    (void)mini_os_dl_miss_hook_set(NULL, NULL);
    (void)mini_os_dl_finish_hook_set(NULL, NULL);
}

void t02_time_and_deadline(void)
{
    test_delays_and_tick_wrap();
    test_same_priority_edf();
    test_sched_deadline();
}

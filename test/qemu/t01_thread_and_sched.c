/* Phase 01: Thread lifecycle (heap/static, join/detach, cleanup, attributes) and scheduler preemption/RR. */
#include "tst.h"

static void noop_entry(void* p) { (void)p; }

/* --- Creation boundaries & metadata APIs --- */
static void test_thread_boundaries_and_attrs(void)
{
    mini_os_thread_t*        t;
    char                     name_buf[16];
    mini_os_uint32_t         len = sizeof(name_buf);
    mini_os_user_data_t      ud = 0;
    mini_os_thread_state_t   st = MINI_OS_THREAD_STATE_INVALID;
    mini_os_uint8_t          prio = 0;

    CHECK("create rejects prio >= 32, tiny stack, NULL entry",
          mini_os_thread_create("bad1", 512U, 250U, noop_entry, NULL) == NULL &&
              mini_os_thread_create("bad2", 64U, 5U, noop_entry, NULL) == NULL &&
              mini_os_thread_create("bad3", 512U, 5U, NULL, NULL) == NULL);
    CHECK("delete NULL and self-delete/self-join rejected",
          mini_os_thread_delete(NULL) == MINI_OS_ERR_INVAL &&
              mini_os_thread_delete(mini_os_thread_get_current()) == MINI_OS_ERR_INVAL &&
              mini_os_thread_join(mini_os_thread_get_current(), NULL, 0U) == MINI_OS_ERR_INVAL);
    CHECK("idle handle non-NULL", mini_os_thread_get_idle_handle() != NULL);

    t = mini_os_thread_create(NULL, 512U, 8U, noop_entry, NULL);
    CHECK("unnamed thread creation allowed", t != NULL);
    if (t != NULL)
    {
        CHECK("set/get thread name & registry lookup",
              mini_os_thread_set_name(t, "worker_x") == MINI_OS_OK &&
                  mini_os_thread_get_name(t, name_buf, &len) == MINI_OS_OK &&
                  strcmp(name_buf, "worker_x") == 0 &&
                  mini_os_thread_find_by_name("worker_x") == t);
        CHECK("set/get user_data & state",
              mini_os_thread_set_user_data(t, 0x55AA) == MINI_OS_OK &&
                  mini_os_thread_get_user_data(t, &ud) == MINI_OS_OK && ud == 0x55AA &&
                  mini_os_thread_get_state(t, &st) == MINI_OS_OK && st == MINI_OS_THREAD_STATE_READY);
        CHECK("set/get priority",
              mini_os_thread_set_priority(t, 6U) == MINI_OS_OK &&
                  mini_os_thread_get_priority(t, &prio) == MINI_OS_OK && prio == 6U);
        CHECK("delete ready thread before it runs", mini_os_thread_delete(t) == MINI_OS_OK);
        CHECK("deleted thread removed from registry", mini_os_thread_find_by_name("worker_x") == NULL);
    }
}

/* --- Preemption ordering & non-rotation on lower-priority wakeup --- */
static char                 s_ord[8];
static volatile int         s_ord_n;
static mini_os_semaphore_t* s_ord_sem;

static void prio_recorder(void* p)
{
    s_ord[s_ord_n++] = (char)(intptr_t)p;
}

static void low_waiter_c(void* p)
{
    (void)p;
    (void)mini_os_semaphore_take(s_ord_sem, MINI_OS_WAIT_FOREVER);
    s_ord[s_ord_n++] = 'C';
}

static void peer_a(void* p)
{
    (void)p;
    s_ord[s_ord_n++] = 'a';
    (void)mini_os_semaphore_give(s_ord_sem); /* wakes lower-priority C; must NOT rotate to B */
    s_ord[s_ord_n++] = 'A';
}

static void peer_b(void* p)
{
    (void)p;
    s_ord[s_ord_n++] = 'B';
}

static void test_preemption_and_yield(void)
{
    mini_os_thread_t *hi, *lo;

    /* Priority 0 must preempt runner (prio 4) immediately upon creation */
    s_ord_n = 0;
    lo = mini_os_thread_create("lo", 512U, 6U, prio_recorder, (void*)(intptr_t)'6');
    hi = mini_os_thread_create("hi", 512U, 0U, prio_recorder, (void*)(intptr_t)'0');
    CHECK("prio 0 preempts runner synchronously", lo && hi && s_ord_n == 1 && s_ord[0] == '0');
    (void)mini_os_thread_delay_ms(5U);
    CHECK("prio 6 runs when runner blocks", s_ord_n == 2 && s_ord[1] == '6');

    /* Signaling a lower-priority waiter must keep the running equal-priority thread on CPU */
    s_ord_n = 0;
    s_ord_sem = mini_os_semaphore_create("ords", 1U, 0U);
    (void)mini_os_thread_create("c", 512U, 15U, low_waiter_c, NULL);
    (void)mini_os_thread_delay_ms(2U);
    (void)mini_os_thread_create("a", 512U, 10U, peer_a, NULL);
    (void)mini_os_thread_create("b", 512U, 10U, peer_b, NULL);
    (void)mini_os_thread_delay_ms(5U);
    s_ord[s_ord_n] = '\0';
    CHECK("waking lower-prio thread does not rotate same-prio peer", strcmp(s_ord, "aABC") == 0);
    CHECK("explicit yield succeeds", mini_os_thread_yield() == MINI_OS_OK);
    (void)mini_os_semaphore_delete(s_ord_sem);
}

/* --- Join, detach, static thread, and cleanup callback semantics --- */
static volatile int         s_cleanup_hits;
static mini_os_semaphore_t* s_hold_exit;

static void cleanup_hook(void* arg) { s_cleanup_hits += (int)(intptr_t)arg; }

static void join_target(void* p)
{
    (void)mini_os_semaphore_take(s_hold_exit, MINI_OS_WAIT_FOREVER);
    mini_os_thread_exit(p);
}

static void test_join_detach_static_and_cleanup(void)
{
    static mini_os_uint32_t st_stack[160] __attribute__((aligned(8)));
    static mini_os_thread_t st_tcb __attribute__((aligned(8)));
    mini_os_thread_t*       t;
    void*                   ret = NULL;
    size_t                  h0;

    s_cleanup_hits = 0;
    s_hold_exit = mini_os_semaphore_create("he", 2U, 0U);

    /* Heap joinable thread: poll AGAIN -> timeout -> BUSY on delete -> collect retval + cleanup */
    t = mini_os_thread_create("jt", 512U, 6U, join_target, (void*)(uintptr_t)0xBEEFu);
    CHECK("joinable setup", t != NULL && mini_os_thread_set_joinable(t) == MINI_OS_OK);
    (void)mini_os_thread_set_cleanup(t, cleanup_hook, (void*)(intptr_t)10);
    CHECK("join(0) on live thread -> AGAIN", mini_os_thread_join(t, &ret, 0U) == MINI_OS_ERR_AGAIN);
    CHECK("join short timeout -> TIMEOUT", mini_os_thread_join(t, &ret, 5U) == MINI_OS_ERR_TIMEOUT);
    CHECK("delete joinable thread -> BUSY", mini_os_thread_delete(t) == MINI_OS_ERR_BUSY);
    (void)mini_os_semaphore_give(s_hold_exit);
    CHECK("join collects exit retval", mini_os_thread_join(t, &ret, 200U) == MINI_OS_OK && ret == (void*)(uintptr_t)0xBEEFu);
    CHECK("cleanup callback ran on normal exit", s_cleanup_hits == 10);

    /* Forced thread_delete must NOT invoke cleanup hook */
    t = mini_os_thread_create("fdel", 512U, 6U, join_target, NULL);
    (void)mini_os_thread_set_cleanup(t, cleanup_hook, (void*)(intptr_t)99);
    CHECK("forced delete skips cleanup callback",
          mini_os_thread_delete(t) == MINI_OS_OK && s_cleanup_hits == 10);

    /* Static thread uses zero heap and buffer is reusable after delete_static */
    (void)mini_os_thread_delay_ms(5U); /* let idle reap previous corpse first */
    h0 = mini_os_heap_free_space();
    (void)mini_os_semaphore_give(s_hold_exit);
    t = mini_os_thread_create_static("stt", sizeof(st_stack), 6U, join_target, (void*)(uintptr_t)0x42u, st_stack, &st_tcb);
    CHECK("static thread uses zero heap", t != NULL && mini_os_heap_free_space() == h0);
    (void)mini_os_thread_set_joinable(t);
    CHECK("static thread join + delete_static",
          mini_os_thread_join(t, &ret, 200U) == MINI_OS_OK && ret == (void*)(uintptr_t)0x42u &&
              mini_os_thread_delete_static(t, st_stack, &st_tcb) == MINI_OS_OK);

    (void)mini_os_semaphore_delete(s_hold_exit);
}

/* --- Suspend / resume (delay freeze & sync-wait reference release) + time-slicing --- */
static volatile int         s_susp_progress;
static mini_os_semaphore_t* s_susp_sem;
static volatile int         s_susp_wait_ret;

static void delay_loop_worker(void* p)
{
    (void)p;
    for (;;)
    {
        s_susp_progress++;
        (void)mini_os_thread_delay_ms(5U);
    }
}

static void sync_parked_worker(void* p)
{
    (void)p;
    s_susp_wait_ret = (int)mini_os_semaphore_take(s_susp_sem, MINI_OS_WAIT_FOREVER);
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

static volatile uint32_t s_rr_a, s_rr_b;

static void busy_spin_worker(void* p)
{
    volatile uint32_t* cnt = (volatile uint32_t*)p;
    for (;;)
        (*cnt)++;
}

static void test_suspend_resume_and_timeslice(void)
{
    mini_os_thread_t *t, *a, *b;
    mini_os_tick_t    ts = 0;
    int               snap;

    /* Plain delay suspend/resume + delete while suspended */
    s_susp_progress = 0;
    t = mini_os_thread_create("sp1", 512U, 6U, delay_loop_worker, NULL);
    (void)mini_os_thread_delay_ms(15U);
    CHECK("suspend delayed thread", mini_os_thread_suspend(t) == MINI_OS_OK);
    snap = s_susp_progress;
    (void)mini_os_thread_delay_ms(20U);
    CHECK("suspended thread makes no progress", s_susp_progress == snap);
    CHECK("resume restores execution", mini_os_thread_resume(t) == MINI_OS_OK);
    (void)mini_os_thread_delay_ms(15U);
    CHECK("resumed thread advances", s_susp_progress > snap);
    CHECK("delete suspended thread",
          mini_os_thread_suspend(t) == MINI_OS_OK && mini_os_thread_delete(t) == MINI_OS_OK);

    /* Suspending a sync-blocked thread drops its object ref so object deletes cleanly without UAF */
    s_susp_wait_ret = -999;
    s_susp_sem = mini_os_semaphore_create("sps", 1U, 0U);
    t = mini_os_thread_create("sp2", 512U, 6U, sync_parked_worker, NULL);
    (void)mini_os_thread_delay_ms(5U);
    CHECK("suspend sync-blocked thread & delete object cleanly",
          mini_os_thread_suspend(t) == MINI_OS_OK &&
              mini_os_semaphore_delete(s_susp_sem) == MINI_OS_OK &&
              mini_os_thread_resume(t) == MINI_OS_OK);
    (void)mini_os_thread_delay_ms(5U);
    CHECK("resumed former waiter returns TIMEOUT without UAF", s_susp_wait_ret == MINI_OS_ERR_TIMEOUT);
    (void)mini_os_thread_delete(t);

    /* Round-robin time-slicing between two CPU-bound peers */
    s_rr_a = s_rr_b = 0;
    a = mini_os_thread_create("rra", 448U, 5U, busy_spin_worker, (void*)&s_rr_a);
    b = mini_os_thread_create("rrb", 448U, 5U, busy_spin_worker, (void*)&s_rr_b);
    CHECK("timeslice set/get",
          mini_os_thread_set_timeslice(a, 3U) == MINI_OS_OK &&
              mini_os_thread_set_timeslice(b, 3U) == MINI_OS_OK &&
              mini_os_thread_get_timeslice(a, &ts) == MINI_OS_OK && ts == 3U);
    (void)mini_os_thread_delay_ms(30U);
    CHECK("timeslice rotates both busy threads", s_rr_a > 0U && s_rr_b > 0U);
    (void)mini_os_thread_delete(a);
    (void)mini_os_thread_delete(b);
}

void t01_thread_and_sched(void)
{
    test_thread_boundaries_and_attrs();
    test_preemption_and_yield();
    test_join_detach_static_and_cleanup();
    test_suspend_resume_and_timeslice();
}

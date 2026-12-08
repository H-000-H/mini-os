/* Phase 04: Non-recursive & recursive mutexes, transitive PI chain, ISR lock, owner-death & kill. */
#include "tst.h"

/* --- Non-recursive, 50-deep recursive, foreign unlock rejection, ISR variants, registry --- */
static mini_os_mutex_t*     s_xo_mx;
static mini_os_semaphore_t* s_xo_ready;
static mini_os_semaphore_t* s_xo_release;
static volatile int         s_isr_mx_ok;

static void foreign_owner_worker(void* p)
{
    (void)p;
    (void)mini_os_mutex_lock(s_xo_mx, MINI_OS_WAIT_FOREVER);
    (void)mini_os_semaphore_give(s_xo_ready);
    (void)mini_os_semaphore_take(s_xo_release, MINI_OS_WAIT_FOREVER);
    (void)mini_os_mutex_unlock(s_xo_mx);
    (void)mini_os_semaphore_give(s_xo_ready);
}

static void mutex_isr_cb(void* arg)
{
    mini_os_mutex_t* m = (mini_os_mutex_t*)arg;
    if (mini_os_mutex_lock_isr(m) == MINI_OS_OK && mini_os_mutex_unlock_isr(m) == MINI_OS_OK)
        s_isr_mx_ok = 1;
}

static void test_mutex_semantics_and_isr(void)
{
    mini_os_mutex_t *m, *r;
    mini_os_timer_t* tmr;
    int              deep_ok = 1;

    CHECK("mutex NULL rejected",
          mini_os_mutex_lock(NULL, 0U) == MINI_OS_ERR_INVAL &&
              mini_os_mutex_unlock(NULL) == MINI_OS_ERR_INVAL);

    m = mini_os_mutex_create("mx_reg");
    r = mini_os_mutex_recursive_create("mx_rec");
    CHECK("mutex create + registry lookup", m && r && mini_os_mutex_find_by_name("mx_reg") == m);

    CHECK("unheld unlock rejected", mini_os_mutex_unlock(m) == MINI_OS_ERR_INVAL);
    CHECK("non-recursive self-relock returns BUSY",
          mini_os_mutex_lock(m, 10U) == MINI_OS_OK &&
              mini_os_mutex_lock(m, 10U) == MINI_OS_ERR_BUSY &&
              mini_os_mutex_unlock(m) == MINI_OS_OK &&
              mini_os_mutex_unlock(m) == MINI_OS_ERR_INVAL);

    /* 50-level recursive lock/unlock + over-unlock rejection */
    for (int i = 0; i < 50; i++)
        if (mini_os_mutex_lock(r, 10U) != MINI_OS_OK)
            deep_ok = 0;
    for (int i = 0; i < 50; i++)
        if (mini_os_mutex_unlock(r) != MINI_OS_OK)
            deep_ok = 0;
    CHECK("50-deep recursive lock/unlock + 51st unlock rejected",
          deep_ok == 1 && mini_os_mutex_unlock(r) == MINI_OS_ERR_INVAL);

    /* Cross-thread foreign unlock must fail and keep owner intact */
    s_xo_mx = m;
    s_xo_ready = mini_os_semaphore_create("xor", 2U, 0U);
    s_xo_release = mini_os_semaphore_create("xol", 1U, 0U);
    (void)mini_os_thread_create("xoh", 512U, 6U, foreign_owner_worker, NULL);
    (void)mini_os_semaphore_take(s_xo_ready, 100U);
    CHECK("cross-thread unlock rejected & mutex remains locked",
          mini_os_mutex_unlock(m) == MINI_OS_ERR_INVAL &&
              mini_os_mutex_lock(m, 0U) == MINI_OS_ERR_AGAIN);
    (void)mini_os_semaphore_give(s_xo_release);
    (void)mini_os_semaphore_take(s_xo_ready, 100U);

    /* ISR lock_isr / unlock_isr */
    s_isr_mx_ok = 0;
    tmr = mini_os_timer_create("mxi", mutex_isr_cb, m, 5U, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(tmr);
    (void)mini_os_thread_delay_ms(12U);
    CHECK("mutex lock_isr/unlock_isr succeed in ISR", s_isr_mx_ok == 1);
    (void)mini_os_timer_delete(tmr);

    (void)mini_os_semaphore_delete(s_xo_ready);
    (void)mini_os_semaphore_delete(s_xo_release);
    (void)mini_os_mutex_delete(m);
    (void)mini_os_mutex_delete(r);
}

/* --- Transitive priority inheritance chain (L(8) <- M(6) <- H(2)) + recursive PI --- */
static mini_os_mutex_t*     s_m1;
static mini_os_mutex_t*     s_m2;
static mini_os_semaphore_t* s_pi_step;
static mini_os_semaphore_t* s_pi_gate;
static mini_os_semaphore_t* s_pi_done;

static void pi_chain_low(void* p)
{
    (void)p;
    (void)mini_os_mutex_lock(s_m1, MINI_OS_WAIT_FOREVER);
    (void)mini_os_mutex_lock(s_m1, MINI_OS_WAIT_FOREVER); /* recursive depth 2 */
    (void)mini_os_semaphore_give(s_pi_step);
    (void)mini_os_semaphore_take(s_pi_gate, MINI_OS_WAIT_FOREVER);
    (void)mini_os_mutex_unlock(s_m1);
    (void)mini_os_mutex_unlock(s_m1);
    (void)mini_os_semaphore_give(s_pi_done);
}

static void pi_chain_mid(void* p)
{
    (void)p;
    (void)mini_os_mutex_lock(s_m2, MINI_OS_WAIT_FOREVER);
    (void)mini_os_semaphore_give(s_pi_step);
    (void)mini_os_mutex_lock(s_m1, MINI_OS_WAIT_FOREVER); /* blocks on L */
    (void)mini_os_mutex_unlock(s_m1);
    (void)mini_os_mutex_unlock(s_m2);
    (void)mini_os_semaphore_give(s_pi_done);
}

static void pi_chain_high(void* p)
{
    (void)p;
    (void)mini_os_mutex_lock(s_m2, MINI_OS_WAIT_FOREVER); /* blocks on M -> boosts M and L to 2 */
    (void)mini_os_mutex_unlock(s_m2);
    (void)mini_os_semaphore_give(s_pi_done);
}

static void test_transitive_priority_inheritance(void)
{
    mini_os_thread_t *l, *m, *h;
    mini_os_uint8_t   pl = 0, pm = 0;

    /* Runner is prio 4; use H=2, M=6, L=8 */
    s_m1 = mini_os_mutex_recursive_create("pi1");
    s_m2 = mini_os_mutex_create("pi2");
    s_pi_step = mini_os_semaphore_create("pis", 3U, 0U);
    s_pi_gate = mini_os_semaphore_create("pig", 1U, 0U);
    s_pi_done = mini_os_semaphore_create("pid", 3U, 0U);

    l = mini_os_thread_create("pil", 640U, 8U, pi_chain_low, NULL);
    (void)mini_os_semaphore_take(s_pi_step, 100U); /* L holds recursive s_m1 */

    m = mini_os_thread_create("pim", 640U, 6U, pi_chain_mid, NULL);
    (void)mini_os_semaphore_take(s_pi_step, 100U); /* M holds s_m2, then parks on s_m1 */
    (void)mini_os_thread_delay_ms(2U);
    (void)mini_os_thread_get_priority(l, &pl);
    CHECK("recursive holder inherits direct waiter prio (8 -> 6)", pl == 6U);

    h = mini_os_thread_create("pih", 640U, 2U, pi_chain_high, NULL); /* preempts & parks on s_m2 */
    (void)mini_os_thread_get_priority(m, &pm);
    (void)mini_os_thread_get_priority(l, &pl);
    CHECK("transitive PI boosts both M and L to H's prio (2)", h != NULL && pm == 2U && pl == 2U);

    /* Release L; since boosted L is prio 2 (< runner prio 4), H, M, L all finish before we continue! */
    (void)mini_os_thread_set_joinable(l);
    (void)mini_os_semaphore_give(s_pi_gate);
    for (int i = 0; i < 3; i++)
        (void)mini_os_semaphore_take(s_pi_done, 100U);
    (void)mini_os_thread_get_priority(l, &pl);
    CHECK("owner base priority restored to 8 after unlock", pl == 8U);
    (void)mini_os_thread_join(l, NULL, 50U);

    (void)mini_os_semaphore_delete(s_pi_step);
    (void)mini_os_semaphore_delete(s_pi_gate);
    (void)mini_os_semaphore_delete(s_pi_done);
    (void)mini_os_mutex_delete(s_m1);
    (void)mini_os_mutex_delete(s_m2);
}

/* --- Owner deletion with multiple waiters, kill_held, and static mutex kill-delete --- */
static mini_os_mutex_t*     s_dead_mx;
static mini_os_semaphore_t* s_dead_sync;
static volatile int         s_wret[2];
static volatile int         s_late_unlock_ret;

static void doomed_holder(void* p)
{
    int sleep_then_unlock = (int)(intptr_t)p;
    (void)mini_os_mutex_lock(s_dead_mx, MINI_OS_WAIT_FOREVER);
    (void)mini_os_semaphore_give(s_dead_sync);
    if (sleep_then_unlock)
    {
        (void)mini_os_thread_delay_ms(20U);
        s_late_unlock_ret = (int)mini_os_mutex_unlock(s_dead_mx);
        (void)mini_os_semaphore_give(s_dead_sync);
        return;
    }
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

static void multi_waiter(void* p)
{
    int idx = (int)(intptr_t)p;
    s_wret[idx] = (int)mini_os_mutex_lock(s_dead_mx, 500U);
    (void)mini_os_semaphore_give(s_dead_sync);
}

static void test_mutex_owner_death_and_kill(void)
{
    static mini_os_mutex_t st_mx;
    mini_os_thread_t*      h;

    s_dead_sync = mini_os_semaphore_create("dms", 4U, 0U);

    /* 1. Owner deleted while 2 waiters are parked (without enable_kill) */
    s_wret[0] = s_wret[1] = -999;
    s_dead_mx = mini_os_mutex_create("dmx");
    h = mini_os_thread_create("dh", 512U, 8U, doomed_holder, (void*)(intptr_t)0);
    (void)mini_os_semaphore_take(s_dead_sync, 100U);
    (void)mini_os_thread_create("dw0", 512U, 6U, multi_waiter, (void*)(intptr_t)0);
    (void)mini_os_thread_create("dw1", 512U, 6U, multi_waiter, (void*)(intptr_t)1);
    (void)mini_os_thread_delay_ms(3U);

    CHECK("delete mutex holder wakes all waiters with TIMEOUT",
          mini_os_thread_delete(h) == MINI_OS_OK &&
              mini_os_semaphore_take(s_dead_sync, 100U) == MINI_OS_OK &&
              mini_os_semaphore_take(s_dead_sync, 100U) == MINI_OS_OK &&
              s_wret[0] == MINI_OS_ERR_TIMEOUT && s_wret[1] == MINI_OS_ERR_TIMEOUT);
    CHECK("mutex clean and reusable after owner deletion",
          s_dead_mx->owner == NULL && s_dead_mx->semaphore.count == 1U &&
              mini_os_mutex_lock(s_dead_mx, 10U) == MINI_OS_OK &&
              mini_os_mutex_unlock(s_dead_mx) == MINI_OS_OK);

    /* 2. Explicit mutex_kill_held revokes ownership so holder's later unlock fails with INVAL */
    s_late_unlock_ret = -999;
    h = mini_os_thread_create("kh", 512U, 6U, doomed_holder, (void*)(intptr_t)1);
    (void)mini_os_semaphore_take(s_dead_sync, 100U);
    (void)mini_os_mutex_kill_held(h);
    (void)mini_os_semaphore_take(s_dead_sync, 100U);
    CHECK("holder unlock after kill_held rejected with INVAL", s_late_unlock_ret == MINI_OS_ERR_INVAL);
    (void)mini_os_mutex_delete(s_dead_mx);

    /* 3. Static mutex kill-delete + immediate reuse */
    s_wret[0] = -999;
    s_dead_mx = mini_os_mutex_create_static(&st_mx, "stmx");
    (void)mini_os_mutex_lock(&st_mx, 0U);
    (void)mini_os_thread_create("sw0", 512U, 10U, multi_waiter, (void*)(intptr_t)0);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("delete held static mutex without kill -> REJECT", mini_os_mutex_delete_static(&st_mx) == MINI_OS_ERR_REJECT);
    (void)mini_os_mutex_enable_kill(&st_mx);
    CHECK("static mutex kill-delete + immediate recreate",
          mini_os_mutex_delete_static(&st_mx) == MINI_OS_OK &&
              mini_os_mutex_create_static(&st_mx, "stmx2") == &st_mx);
    (void)mini_os_semaphore_take(s_dead_sync, 100U);
    CHECK("static mutex waiter got TIMEOUT and reused static mutex intact",
          s_wret[0] == MINI_OS_ERR_TIMEOUT &&
              mini_os_mutex_lock(&st_mx, 0U) == MINI_OS_OK &&
              mini_os_mutex_unlock(&st_mx) == MINI_OS_OK);
    (void)mini_os_mutex_delete_static(&st_mx);

    (void)mini_os_semaphore_delete(s_dead_sync);
}

void t04_mutex(void)
{
    test_mutex_semantics_and_isr();
    test_transitive_priority_inheritance();
    test_mutex_owner_death_and_kill();
}

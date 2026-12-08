/* Phase 03: Counting and binary semaphores (heap/static, mode conversion, ISR, concurrency, kill). */
#include "tst.h"

/* --- Basic counting, binary, mode conversion, and name registry --- */
static void test_sem_core_and_conversions(void)
{
    mini_os_semaphore_t *s, *b;
    mini_os_uint16_t     cnt = 99U;

    CHECK("semaphore NULL/invalid args rejected",
          mini_os_semaphore_create("bad", 0U, 0U) == NULL &&
              mini_os_semaphore_create("bad", 2U, 3U) == NULL &&
              mini_os_semaphore_take(NULL, 0U) == MINI_OS_ERR_INVAL &&
              mini_os_semaphore_give(NULL) == MINI_OS_ERR_INVAL &&
              mini_os_semaphore_delete(NULL) == MINI_OS_ERR_INVAL);

    b = mini_os_binary_semaphore_create("bin_s");
    CHECK("binary semaphore starts empty (count=0)",
          b != NULL && mini_os_semaphore_try_take(b) == MINI_OS_ERR_AGAIN &&
              mini_os_semaphore_take(b, 5U) == MINI_OS_ERR_TIMEOUT);
    CHECK("binary semaphore give + over-give cap",
          mini_os_semaphore_give(b) == MINI_OS_OK &&
              mini_os_semaphore_give(b) == MINI_OS_ERR_BUSY);
    CHECK("widen binary -> counting(3)",
          mini_os_semaphore_to_counting(b, 3U) == MINI_OS_OK &&
              mini_os_semaphore_give(b) == MINI_OS_OK &&
              mini_os_semaphore_give(b) == MINI_OS_OK &&
              mini_os_semaphore_give(b) == MINI_OS_ERR_BUSY);
    CHECK("to_binary rejected while unit held, succeeds when full",
          mini_os_semaphore_take(b, 0U) == MINI_OS_OK &&
              mini_os_semaphore_to_binary(b) == MINI_OS_ERR_BUSY &&
              mini_os_semaphore_give(b) == MINI_OS_OK &&
              mini_os_semaphore_to_binary(b) == MINI_OS_OK &&
              mini_os_semaphore_get_count(b, &cnt) == MINI_OS_OK && cnt == 1U);

    s = mini_os_semaphore_create("reg_sem", 4U, 2U);
    CHECK("registry lookup finds live semaphore and NULL on missing",
          mini_os_semaphore_find_by_name("reg_sem") == s &&
              mini_os_semaphore_find_by_name("no_such_sem") == NULL);
    (void)mini_os_semaphore_delete(s);
    (void)mini_os_semaphore_delete(b);
    CHECK("deleted semaphore unlinked from registry", mini_os_semaphore_find_by_name("reg_sem") == NULL);
}

/* --- Multi-thread concurrent over-give cap --- */
static mini_os_semaphore_t*     s_cap_sem;
static mini_os_semaphore_t*     s_spam_done;
static mini_os_atomic_uint32_t  s_spam_ok;
static mini_os_atomic_uint32_t  s_spam_bad;

static void spam_giver(void* p)
{
    (void)p;
    for (int i = 0; i < 50; i++)
    {
        if (mini_os_semaphore_give(s_cap_sem) == MINI_OS_OK)
            MINI_OS_ATOMIC_FETCH_ADD(&s_spam_ok, 1U, MINI_OS_RELAXED);
        else
            MINI_OS_ATOMIC_FETCH_ADD(&s_spam_bad, 1U, MINI_OS_RELAXED);
    }
    (void)mini_os_semaphore_give(s_spam_done);
}

static void test_sem_concurrent_overgive(void)
{
    mini_os_uint16_t cnt = 0;

    s_spam_ok = s_spam_bad = 0;
    s_cap_sem = mini_os_semaphore_create("cap8", 8U, 0U);
    s_spam_done = mini_os_semaphore_create("spd", 4U, 0U);
    for (int i = 0; i < 4; i++)
        (void)mini_os_thread_create("sp", 448U, 5U, spam_giver, NULL);
    for (int i = 0; i < 4; i++)
        (void)mini_os_semaphore_take(s_spam_done, 200U);

    (void)mini_os_semaphore_get_count(s_cap_sem, &cnt);
    CHECK("concurrent 4x50 gives strictly capped at max_count (8)",
          cnt == 8U && s_spam_ok == 8U && s_spam_bad == 192U);
    (void)mini_os_semaphore_delete(s_cap_sem);
    (void)mini_os_semaphore_delete(s_spam_done);
}

/* --- ISR wakeup latency, heap kill-delete, and static delete_static immediate buffer reuse --- */
static mini_os_semaphore_t* s_isr_sem;
static volatile uint32_t    s_isr_give_tick;
static volatile uint32_t    s_isr_wake_tick;

static void sem_isr_cb(void* arg)
{
    (void)arg;
    s_isr_give_tick = tst_now_tick();
    (void)mini_os_semaphore_give_isr(s_isr_sem);
    (void)mini_os_schedule_yield_isr();
}

static void sem_isr_waiter(void* p)
{
    mini_os_semaphore_t* done = (mini_os_semaphore_t*)p;
    if (mini_os_semaphore_take(s_isr_sem, 200U) == MINI_OS_OK)
        s_isr_wake_tick = tst_now_tick();
    (void)mini_os_semaphore_give(done);
}

static mini_os_semaphore_t* s_kill_target;
static volatile int         s_kill_ret;

static void sem_kill_waiter(void* p)
{
    mini_os_semaphore_t* done = (mini_os_semaphore_t*)p;
    s_kill_ret = (int)mini_os_semaphore_take(s_kill_target, MINI_OS_WAIT_FOREVER);
    if (done)
        (void)mini_os_semaphore_give(done);
}

static void test_sem_isr_and_kill_lifecycle(void)
{
    static mini_os_semaphore_t st_sem;
    mini_os_semaphore_t*       done = mini_os_semaphore_create("done", 2U, 0U);
    mini_os_timer_t*           tmr;
    mini_os_uint16_t           cnt = 0;

    /* 1. ISR give wakes higher-priority thread promptly */
    s_isr_give_tick = 0;
    s_isr_wake_tick = 9999U;
    s_isr_sem = mini_os_semaphore_create("isrs", 2U, 0U);
    (void)mini_os_thread_create("iw", 448U, 2U, sem_isr_waiter, done);
    tmr = mini_os_timer_create("it", sem_isr_cb, NULL, 10U, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(tmr);
    (void)mini_os_semaphore_take(done, 200U);
    CHECK("give_isr wakes high-prio waiter within 1 tick",
          s_isr_wake_tick >= s_isr_give_tick && (s_isr_wake_tick - s_isr_give_tick) <= 1U);
    (void)mini_os_timer_delete(tmr);
    (void)mini_os_semaphore_delete(s_isr_sem);

    /* 2. Heap kill-delete rejects without enable_kill, then wakes waiter with ERR_DEAD */
    s_kill_ret = -999;
    s_kill_target = mini_os_semaphore_create("ks", 1U, 0U);
    CHECK("delete_static on heap sem -> NOTSUPP", mini_os_semaphore_delete_static(s_kill_target) == MINI_OS_ERR_NOTSUPP);
    (void)mini_os_thread_create("kw", 448U, 6U, sem_kill_waiter, done);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("delete busy sem without kill -> REJECT", mini_os_semaphore_delete(s_kill_target) == MINI_OS_ERR_REJECT);
    CHECK("enable_kill + delete wakes waiter with ERR_DEAD",
          mini_os_semaphore_enable_kill(s_kill_target) == MINI_OS_OK &&
              mini_os_semaphore_delete(s_kill_target) == MINI_OS_OK &&
              mini_os_semaphore_take(done, 100U) == MINI_OS_OK &&
              s_kill_ret == MINI_OS_ERR_DEAD);

    /* 3. Static delete_static with active lower-prio waiter + immediate buffer reuse */
    s_kill_ret = -999;
    s_kill_target = mini_os_semaphore_create_static("sts", 1U, 0U, &st_sem);
    CHECK("delete on static sem -> NOTSUPP", mini_os_semaphore_delete(&st_sem) == MINI_OS_ERR_NOTSUPP);
    (void)mini_os_semaphore_enable_kill(&st_sem);
    (void)mini_os_thread_create("skw", 448U, 10U, sem_kill_waiter, done);
    (void)mini_os_thread_delay_ms(3U);
    /* Runner (prio 4) deletes & immediately re-inits &st_sem BEFORE waiter (prio 10) executes */
    CHECK("static delete_static + immediate re-init",
          mini_os_semaphore_delete_static(&st_sem) == MINI_OS_OK &&
              mini_os_semaphore_create_static("sts2", 3U, 2U, &st_sem) == &st_sem);
    (void)mini_os_semaphore_take(done, 100U);
    (void)mini_os_semaphore_get_count(&st_sem, &cnt);
    CHECK("woken static waiter got DEAD without corrupting reused static sem",
          s_kill_ret == MINI_OS_ERR_DEAD && cnt == 2U && st_sem.max_count == 3U && st_sem.obj.obj_ref == 1U);
    (void)mini_os_semaphore_delete_static(&st_sem);

    (void)mini_os_semaphore_delete(done);
}

void t03_semaphore(void)
{
    test_sem_core_and_conversions();
    test_sem_concurrent_overgive();
    test_sem_isr_and_kill_lifecycle();
}

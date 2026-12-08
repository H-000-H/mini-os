/* Phase 06: Unified 32-bit event bitmap (OR/WHOLE, snapshot take, registered cache, ISR, kill). */
#include "tst.h"

static void test_event_modes_and_nonblocking(void)
{
    static mini_os_event_t st_ev;
    mini_os_event_t *      eor, *ewhole;
    mini_os_uint32_t       got = 0;

    eor = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
    ewhole = mini_os_event_create(0U, MINI_OS_EVENT_WHOLE_TYPE);
    CHECK("event create & static/heap delete mismatch guards",
          eor && ewhole &&
              mini_os_event_create_static(&st_ev, 0U, MINI_OS_EVENT_OR_TYPE) == &st_ev &&
              mini_os_event_delete_static(eor) == MINI_OS_ERR_NOTSUPP &&
              mini_os_event_delete(&st_ev) == MINI_OS_ERR_NOTSUPP &&
              mini_os_event_delete_static(&st_ev) == MINI_OS_OK);

    CHECK("event invalid arguments rejected",
          mini_os_event_give(eor, 0U) == MINI_OS_ERR_INVAL &&
              mini_os_event_wait(eor, 0U, 0U, &got) == MINI_OS_ERR_INVAL &&
              mini_os_event_wait(eor, 1U, 0U, NULL) == MINI_OS_ERR_INVAL &&
              mini_os_event_take_all(eor, 0U, NULL) == MINI_OS_ERR_INVAL &&
              mini_os_event_try_take(eor, 1U, &got) == MINI_OS_ERR_AGAIN);

    /* OR mode: snapshot consumes only matched bits, preserves unmatched bits */
    (void)mini_os_event_give(eor, 0x1U | 0x4U | 0x20U);
    CHECK("OR snapshot consumes all matched mask bits at once",
          mini_os_event_try_take(eor, 0x5U, &got) == MINI_OS_OK && got == 0x5U &&
              mini_os_event_get(eor, &got) == MINI_OS_OK && got == 0x20U);
    CHECK("event clear + give_all + take_all",
          mini_os_event_clear(eor, 0x20U) == MINI_OS_OK &&
              mini_os_event_give_all(eor) == MINI_OS_OK &&
              mini_os_event_take_all(eor, 0U, &got) == MINI_OS_OK && got == 0xFFFFFFFFU &&
              mini_os_event_try_take(eor, 0xFFFFFFFFU, &got) == MINI_OS_ERR_AGAIN);

    /* Auto-clear toggle */
    (void)mini_os_event_set_auto_clear(eor, MINI_OS_FALSE);
    (void)mini_os_event_give(eor, 0x2U);
    CHECK("auto_clear=FALSE retains matched bits across waits",
          mini_os_event_try_take(eor, 0x2U, &got) == MINI_OS_OK &&
              mini_os_event_try_take(eor, 0x2U, &got) == MINI_OS_OK);
    (void)mini_os_event_set_auto_clear(eor, MINI_OS_TRUE);
    CHECK("re-enabling auto_clear consumes latched bit",
          mini_os_event_try_take(eor, 0x2U, &got) == MINI_OS_OK &&
              mini_os_event_try_take(eor, 0x2U, &got) == MINI_OS_ERR_AGAIN);

    /* WHOLE mode: set() replaces state word and requires all mask bits simultaneously */
    (void)mini_os_event_set(ewhole, 0x1U);
    CHECK("WHOLE partial mask misses & set() replaces prior bits",
          mini_os_event_wait(ewhole, 0x3U, 5U, &got) == MINI_OS_ERR_TIMEOUT &&
              mini_os_event_set(ewhole, 0x2U) == MINI_OS_OK &&
              mini_os_event_try_take(ewhole, 0x1U, &got) == MINI_OS_ERR_AGAIN &&
              mini_os_event_set(ewhole, 0x7U) == MINI_OS_OK &&
              mini_os_event_try_take(ewhole, 0x3U, &got) == MINI_OS_OK && got == 0x3U &&
              mini_os_event_get(ewhole, &got) == MINI_OS_OK && got == 0x4U);

    (void)mini_os_event_delete(eor);
    (void)mini_os_event_delete(ewhole);
}

/* --- Multi-waiter registered_bits cache, re-park, ISR give_isr, and kill-destroy --- */
static mini_os_event_t*     s_bev;
static mini_os_semaphore_t* s_bev_done;
static volatile int         s_mret[2];
static volatile uint32_t    s_mbits[2];
static volatile uint32_t    s_end_mask;

static void mask_waiter(void* p)
{
    int              idx = (int)(intptr_t)p;
    mini_os_uint32_t mask = (idx == 0) ? 0x1U : 0x2U;
    mini_os_uint32_t out = 0;

    s_mret[idx] = (int)mini_os_event_take(s_bev, mask, 500U, &out);
    s_mbits[idx] = out;
    s_end_mask = mini_os_thread_get_current()->wait_mask;
    (void)mini_os_semaphore_give(s_bev_done);
}

static void event_isr_cb(void* arg)
{
    mini_os_event_t* ev = (mini_os_event_t*)arg;
    (void)mini_os_event_give_isr(ev, 0x10U);
    (void)mini_os_schedule_yield_isr();
}

static void test_event_blocking_cache_isr_and_kill(void)
{
    static mini_os_event_t st_kev;
    mini_os_timer_t*       tmr;
    mini_os_uint32_t       got = 0;

    s_bev_done = mini_os_semaphore_create("evd", 4U, 0U);

    /* 1. Multi-waiter selective wake & registered_bits union/rebuild */
    s_bev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
    s_mret[0] = s_mret[1] = -999;
    (void)mini_os_thread_create("ew0", 448U, 6U, mask_waiter, (void*)(intptr_t)0);
    (void)mini_os_thread_create("ew1", 448U, 6U, mask_waiter, (void*)(intptr_t)1);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("registered_bits tracks union of parked masks (0x3)", s_bev->registered_bits == 0x3U);

    (void)mini_os_event_give(s_bev, 0x2U);
    (void)mini_os_semaphore_take(s_bev_done, 100U);
    CHECK("selective give wakes only matching waiter & shrinks registered_bits to 0x1",
          s_mret[1] == MINI_OS_OK && s_mbits[1] == 0x2U &&
              s_mret[0] == -999 && s_bev->registered_bits == 0x1U);

    (void)mini_os_event_give(s_bev, 0x1U);
    (void)mini_os_semaphore_take(s_bev_done, 100U);
    CHECK("second waiter woken, registered_bits=0, TCB wait_mask=0",
          s_mret[0] == MINI_OS_OK && s_mbits[0] == 0x1U &&
              s_bev->registered_bits == 0U && s_end_mask == 0U);

    /* 2. ISR give_isr wakes blocked thread */
    tmr = mini_os_timer_create("evi", event_isr_cb, s_bev, 5U, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(tmr);
    CHECK("give_isr wakes parked event waiter",
          mini_os_event_take(s_bev, 0x10U, 100U, &got) == MINI_OS_OK && got == 0x10U);
    (void)mini_os_timer_delete(tmr);

    /* 3. Heap kill-delete */
    s_mret[0] = -999;
    (void)mini_os_thread_create("ekw", 448U, 6U, mask_waiter, (void*)(intptr_t)0);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("delete busy event without kill -> REJECT", mini_os_event_delete(s_bev) == MINI_OS_ERR_REJECT);
    CHECK("enable_kill + delete wakes waiter with ERR_DEAD & clears wait_mask",
          mini_os_event_enable_kill(s_bev) == MINI_OS_OK &&
              mini_os_event_delete(s_bev) == MINI_OS_OK &&
              mini_os_semaphore_take(s_bev_done, 100U) == MINI_OS_OK &&
              s_mret[0] == MINI_OS_ERR_DEAD && s_end_mask == 0U);

    /* 4. Static event kill-delete + immediate buffer reuse */
    s_mret[0] = -999;
    s_bev = mini_os_event_create_static(&st_kev, 0U, MINI_OS_EVENT_OR_TYPE);
    (void)mini_os_event_enable_kill(&st_kev);
    (void)mini_os_thread_create("sekw", 448U, 10U, mask_waiter, (void*)(intptr_t)0);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("static event kill-delete + immediate recreate",
          mini_os_event_delete_static(&st_kev) == MINI_OS_OK &&
              mini_os_event_create_static(&st_kev, 0x8U, MINI_OS_EVENT_OR_TYPE) == &st_kev);
    (void)mini_os_semaphore_take(s_bev_done, 100U);
    CHECK("woken static event waiter got DEAD without wiping reused static event",
          s_mret[0] == MINI_OS_ERR_DEAD &&
              mini_os_event_get(&st_kev, &got) == MINI_OS_OK && got == 0x8U && st_kev.obj.obj_ref == 1U);
    (void)mini_os_event_delete_static(&st_kev);

    (void)mini_os_semaphore_delete(s_bev_done);
}

void t06_event(void)
{
    test_event_modes_and_nonblocking();
    test_event_blocking_cache_isr_and_kill();
}

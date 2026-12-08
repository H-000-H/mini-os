/* Phase 05: Fixed-size FIFO message queue (heap/static, large payload, blocking, ISR, kill). */
#include "tst.h"

typedef struct
{
    uint32_t seq;
    uint32_t xor_tag;
    uint8_t  payload[12];
} large_msg_t;

static void test_queue_basics_and_large_msg(void)
{
    static mini_os_queue_t st_q;
    static uint8_t         st_pool[3 * sizeof(large_msg_t)];
    size_t                 h0 = mini_os_heap_free_space();
    large_msg_t            tx, rx;

    CHECK("queue invalid args rejected",
          mini_os_queue_create("bad", 0U, 4U) == NULL &&
              mini_os_queue_create("bad", 4U, 0U) == NULL &&
              mini_os_queue_create_static("bad", sizeof(large_msg_t), 3U, &st_q, st_pool, 8U) == NULL &&
              mini_os_queue_receive(NULL, &rx, 0U) == MINI_OS_ERR_INVAL &&
              mini_os_queue_send(NULL, &tx, 0U) == MINI_OS_ERR_INVAL);

    CHECK("static queue uses zero heap",
          mini_os_queue_create_static("stq", sizeof(large_msg_t), 3U, &st_q, st_pool, sizeof(st_pool)) == &st_q &&
              mini_os_heap_free_space() == h0 &&
              mini_os_queue_is_empty(&st_q) == MINI_OS_TRUE);

    CHECK("empty queue poll -> AGAIN, timed -> TIMEOUT",
          mini_os_queue_receive(&st_q, &rx, 0U) == MINI_OS_ERR_AGAIN &&
              mini_os_queue_receive(&st_q, &rx, 5U) == MINI_OS_ERR_TIMEOUT);

    for (uint32_t i = 0; i < 3U; i++)
    {
        tx.seq = i + 100U;
        tx.xor_tag = tx.seq ^ 0xA5A55A5Au;
        for (size_t k = 0; k < sizeof(tx.payload); k++)
            tx.payload[k] = (uint8_t)(i * 17U + k);
        (void)mini_os_queue_send(&st_q, &tx, 0U);
    }
    CHECK("full queue reports depth=3, is_full=TRUE, poll -> AGAIN, timed -> TIMEOUT",
          mini_os_queue_get_depth(&st_q) == 3U &&
              mini_os_queue_is_full(&st_q) == MINI_OS_TRUE &&
              mini_os_queue_send(&st_q, &tx, 0U) == MINI_OS_ERR_AGAIN &&
              mini_os_queue_send(&st_q, &tx, 5U) == MINI_OS_ERR_TIMEOUT);

    /* Verify strict FIFO order and multi-word payload integrity */
    {
        int fifo_ok = 1;
        for (uint32_t i = 0; i < 3U; i++)
        {
            memset(&rx, 0, sizeof(rx));
            if (mini_os_queue_receive(&st_q, &rx, 0U) != MINI_OS_OK ||
                rx.seq != i + 100U || rx.xor_tag != (rx.seq ^ 0xA5A55A5Au))
                fifo_ok = 0;
            for (size_t k = 0; k < sizeof(rx.payload); k++)
                if (rx.payload[k] != (uint8_t)(i * 17U + k))
                    fifo_ok = 0;
        }
        CHECK("FIFO ordering and 20-byte struct payload intact",
              fifo_ok == 1 && mini_os_queue_is_empty(&st_q) == MINI_OS_TRUE);
    }

    CHECK("delete mismatch rejected & delete_static succeeds",
          mini_os_queue_delete(&st_q) == MINI_OS_ERR_NOTSUPP &&
              mini_os_queue_delete_static(&st_q) == MINI_OS_OK);
}

/* --- Blocking sender/receiver handoff, ISR variants, and kill-destroy --- */
static mini_os_queue_t*     s_q;
static mini_os_semaphore_t* s_q_done;
static volatile int         s_q_isr_ok;
static volatile int         s_q_kill_ret;

static void blocking_sender(void* p)
{
    uint32_t v = (uint32_t)(uintptr_t)p;
    (void)mini_os_queue_send(s_q, &v, 200U);
    (void)mini_os_semaphore_give(s_q_done);
}

static void queue_isr_cb(void* arg)
{
    mini_os_queue_t* q = (mini_os_queue_t*)arg;
    uint32_t         tx = 0x778899AAu, rx = 0;

    if (mini_os_queue_send_isr(q, &tx) == MINI_OS_OK &&
        mini_os_queue_receive_isr(q, &rx) == MINI_OS_OK && rx == tx &&
        mini_os_queue_send_isr(q, &tx) == MINI_OS_OK)
    {
        s_q_isr_ok = 1;
    }
    (void)mini_os_schedule_yield_isr();
}

static void queue_kill_waiter(void* p)
{
    uint32_t rx = 0;
    (void)p;
    s_q_kill_ret = (int)mini_os_queue_receive(s_q, &rx, MINI_OS_WAIT_FOREVER);
    (void)mini_os_semaphore_give(s_q_done);
}

static void test_queue_blocking_isr_and_kill(void)
{
    static mini_os_queue_t st_kq;
    static uint32_t        st_kbuf[2];
    mini_os_timer_t*       tmr;
    uint32_t               v = 1U, got = 0U;

    s_q_done = mini_os_semaphore_create("qd", 3U, 0U);
    s_q = mini_os_queue_create("hq", sizeof(uint32_t), 1U);
    CHECK("heap queue created & delete_static rejected",
          s_q != NULL && mini_os_queue_delete_static(s_q) == MINI_OS_ERR_NOTSUPP);

    /* Fill capacity=1, park sender on full queue, pop to unblock sender */
    (void)mini_os_queue_send(s_q, &v, 0U);
    (void)mini_os_thread_create("qs", 448U, 6U, blocking_sender, (void*)(uintptr_t)0x55AAu);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("popping full queue wakes blocked sender",
          mini_os_queue_receive(s_q, &got, 0U) == MINI_OS_OK && got == 1U &&
              mini_os_semaphore_take(s_q_done, 100U) == MINI_OS_OK &&
              mini_os_queue_receive(s_q, &got, 10U) == MINI_OS_OK && got == 0x55AAu);

    /* ISR send_isr / receive_isr + waking thread receiver */
    s_q_isr_ok = 0;
    tmr = mini_os_timer_create("qi", queue_isr_cb, s_q, 5U, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(tmr);
    CHECK("thread wakes on message sent by ISR",
          mini_os_queue_receive(s_q, &got, 100U) == MINI_OS_OK && got == 0x778899AAu && s_q_isr_ok == 1);
    (void)mini_os_timer_delete(tmr);

    /* Heap kill-delete */
    s_q_kill_ret = -999;
    (void)mini_os_thread_create("qkw", 448U, 6U, queue_kill_waiter, NULL);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("delete busy queue without kill -> REJECT", mini_os_queue_delete(s_q) == MINI_OS_ERR_REJECT);
    CHECK("enable_kill + delete wakes receiver with ERR_DEAD",
          mini_os_queue_enable_kill(s_q) == MINI_OS_OK &&
              mini_os_queue_delete(s_q) == MINI_OS_OK &&
              mini_os_semaphore_take(s_q_done, 100U) == MINI_OS_OK &&
              s_q_kill_ret == MINI_OS_ERR_DEAD);

    /* Static kill-delete + immediate buffer reuse */
    s_q_kill_ret = -999;
    s_q = mini_os_queue_create_static("stkq", sizeof(uint32_t), 2U, &st_kq, st_kbuf, sizeof(st_kbuf));
    (void)mini_os_queue_enable_kill(&st_kq);
    (void)mini_os_thread_create("sqkw", 448U, 10U, queue_kill_waiter, NULL);
    (void)mini_os_thread_delay_ms(3U);
    CHECK("static queue kill-delete + immediate recreate",
          mini_os_queue_delete_static(&st_kq) == MINI_OS_OK &&
              mini_os_queue_create_static("stkq2", sizeof(uint32_t), 2U, &st_kq, st_kbuf, sizeof(st_kbuf)) == &st_kq);
    (void)mini_os_semaphore_take(s_q_done, 100U);
    CHECK("woken static queue waiter got DEAD & reused static queue works",
          s_q_kill_ret == MINI_OS_ERR_DEAD &&
              mini_os_queue_send(&st_kq, &v, 0U) == MINI_OS_OK &&
              mini_os_queue_receive(&st_kq, &got, 0U) == MINI_OS_OK && got == 1U);
    (void)mini_os_queue_delete_static(&st_kq);

    (void)mini_os_semaphore_delete(s_q_done);
}

void t05_queue(void)
{
    test_queue_basics_and_large_msg();
    test_queue_blocking_isr_and_kill();
}

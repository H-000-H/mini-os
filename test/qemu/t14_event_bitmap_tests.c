/* phase 14: unified bitmap event object (OR/WHOLE, snapshot consumption, give/take aliases) */
#include "fixtures.h"

/* --- shared worker state ------------------------------------------------- */
static mini_os_event_t*  s_ev;
static volatile int      s_res0;
static volatile int      s_res1;
static volatile uint32_t s_bit0;
static volatile uint32_t s_bit1;

/* Parked taker: mask depends on idx (0 -> 0x1, 1 -> 0x2), parks once then idles. */
static void ev_mask_worker(void* p)
{
    int              idx = (int)(intptr_t)p;
    mini_os_uint32_t bit = 0;
    mini_os_err_t    r;

    r = mini_os_event_take(s_ev, (idx == 0) ? 0x1U : 0x2U, 3000U, &bit);
    if (idx == 0)
    {
        s_res0 = (int)r;
        s_bit0 = bit;
    }
    else
    {
        s_res1 = (int)r;
        s_bit1 = bit;
    }
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

/* Two consecutive blocking takes from one thread: the TCB mask must be re-published each time. */
static volatile int      s_repark_res[2];
static volatile uint32_t s_repark_bit[2];
static volatile uint32_t s_repark_mask;

static void ev_repark_worker(void* p)
{
    mini_os_uint32_t bit = 0;
    int              i;

    (void)p;
    for (i = 0; i < 2; i++)
    {
        bit = 0;
        s_repark_res[i] = (int)mini_os_event_take(s_ev, 0x3U, 3000U, &bit);
        s_repark_bit[i] = bit;
    }
    s_repark_mask = mini_os_thread_get_current()->wait_mask;
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

/* Parks forever so destroy can abort it. */
static mini_os_event_t*  s_del_ev;
static volatile int      s_del_ret;
static volatile uint32_t s_del_mask;

static void ev_del_worker(void* p)
{
    mini_os_uint32_t bit = 0;

    (void)p;
    s_del_ret = (int)mini_os_event_take(s_del_ev, 0xFFFFFFFFU, MINI_OS_WAIT_FOREVER, &bit);
    s_del_mask = mini_os_thread_get_current()->wait_mask;
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

/* HARD timer callback runs in SysTick ISR: trigger through the ISR entry point. */
static mini_os_event_t* s_isr_ev;
static volatile int     s_isr_hits;

static void ev_bitmap_isr_cb(void* arg)
{
    (void)arg;
    s_isr_hits++;
    (void)mini_os_event_give_isr(s_isr_ev, 0x10U);
}

/* Parked take_all taker: accepts every bit and expects them in one snapshot. */
static volatile int      s_all_res;
static volatile uint32_t s_all_bits;

static void ev_all_worker(void* p)
{
    mini_os_uint32_t bits = 0;

    (void)p;
    s_all_res = (int)mini_os_event_take_all(s_ev, 3000U, &bits);
    s_all_bits = bits;
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

/* Parked WHOLE taker: needs every bit of its mask. */
static volatile int      s_whole_res;
static volatile uint32_t s_whole_bits;

static void ev_whole_worker(void* p)
{
    mini_os_uint32_t bits = 0;

    (void)p;
    s_whole_res = (int)mini_os_event_take(s_ev, 0x3U, 3000U, &bits);
    s_whole_bits = bits;
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

void t14_run(void)
{
    mini_os_uint32_t bit = 0;
    mini_os_err_t    r;

    MT_LOG_INFO("st", "==== unified event bitmap ====");

    /* N1. 生命周期与参数校验 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);

        CHECK("event create", n != NULL);
        if (n != NULL)
        {
            CHECK("event give 0 invalid", mini_os_event_give(n, 0U) == MINI_OS_ERR_INVAL);
            CHECK("event wait null out invalid", mini_os_event_wait(n, 0x1U, 0, NULL) == MINI_OS_ERR_INVAL);
            CHECK("event wait mask 0 invalid", mini_os_event_wait(n, 0U, 0, &bit) == MINI_OS_ERR_INVAL);
            CHECK("event take_all null out invalid", mini_os_event_take_all(n, 0, NULL) == MINI_OS_ERR_INVAL);
            CHECK("event try_take empty", mini_os_event_try_take(n, 0x1U, &bit) == MINI_OS_ERR_AGAIN);
            CHECK("event delete heap", mini_os_event_delete(n) == MINI_OS_OK);
        }
    }

    /* N2. static / heap 生命周期匹配 */
    {
        static mini_os_event_t sn;
        mini_os_event_t*       n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);

        CHECK("event create for static mismatch", n != NULL);
        if (n != NULL)
        {
            CHECK("event delete_static rejects heap", mini_os_event_delete_static(n) == MINI_OS_ERR_NOTSUPP);
            CHECK("event delete heap after mismatch", mini_os_event_delete(n) == MINI_OS_OK);
        }
        CHECK("event static create", mini_os_event_create_static(&sn, 0U, MINI_OS_EVENT_OR_TYPE) == &sn);
        CHECK("event delete rejects static", mini_os_event_delete(&sn) == MINI_OS_ERR_NOTSUPP);
        CHECK("event delete_static", mini_os_event_delete_static(&sn) == MINI_OS_OK);
    }

    /* N3. 一次 give 多位：take 一次取走 mask 内全部命中位，mask 之外保持挂起 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);

        if (n != NULL)
        {
            CHECK("event give 0x2|0x8", mini_os_event_give(n, 0x2U | 0x8U) == MINI_OS_OK);
            bit = 0;
            CHECK("event take mask 0x2 takes only 0x2", mini_os_event_take(n, 0x2U, 0, &bit) == MINI_OS_OK && bit == 0x2U);
            bit = 0;
            CHECK("event take mask 0xF gets rest 0x8", mini_os_event_take(n, 0xFU, 0, &bit) == MINI_OS_OK && bit == 0x8U);
            CHECK("event take empty", mini_os_event_take(n, 0xFU, 0, &bit) == MINI_OS_ERR_AGAIN);

            CHECK("event give 0x1|0x4|0x20", mini_os_event_give(n, 0x1U | 0x4U | 0x20U) == MINI_OS_OK);
            bit = 0;
            CHECK("event take consumes all matching bits", mini_os_event_take(n, 0xFU | 0x20U, 0, &bit) == MINI_OS_OK && bit == 0x25U);
            CHECK("event take nothing left", mini_os_event_take(n, 0xFFFFFFFFU, 0, &bit) == MINI_OS_ERR_AGAIN);
            (void)mini_os_event_delete(n);
        }
    }

    /* N4. 触发位与注册位分离：未被 mask 接受的事件保持挂起 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);

        if (n != NULL)
        {
            CHECK("event give 0x4", mini_os_event_give(n, 0x4U) == MINI_OS_OK);
            CHECK("event take mask 0x1 misses", mini_os_event_take(n, 0x1U, 0, &bit) == MINI_OS_ERR_AGAIN);
            bit = 0;
            CHECK("event take mask 0x4 gets latched bit", mini_os_event_take(n, 0x4U, 0, &bit) == MINI_OS_OK && bit == 0x4U);
            CHECK("event give_all", mini_os_event_give_all(n) == MINI_OS_OK);
            bit = 0;
            CHECK("event give_all take returns every bit", mini_os_event_take(n, 0xFFFFFFFFU, 0, &bit) == MINI_OS_OK && bit == 0xFFFFFFFFU);
            CHECK("event give_all drained", mini_os_event_take(n, 0xFFFFFFFFU, 0, &bit) == MINI_OS_ERR_AGAIN);
            (void)mini_os_event_delete(n);
        }
    }

    /* N5. 无事件时有限超时 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        uint32_t         t0, dt;

        if (n != NULL)
        {
            t0 = HAL_GetTick();
            r = mini_os_event_take(n, 0x1U, 50U, &bit);
            dt = HAL_GetTick() - t0;
            MT_LOG_INFO("st", "event timeout cost=%ums", (unsigned)dt);
            CHECK("event timeout returns TIMEOUT", r == MINI_OS_ERR_TIMEOUT);
            CHECK("event timeout duration", dt >= 40U && dt <= 150U);
            CHECK("event tcb mask cleared after timeout", mini_os_thread_get_current()->wait_mask == 0U);
            (void)mini_os_event_delete(n);
        }
    }

    /* N6. 阻塞 take 被 give 唤醒 */
    {
        mini_os_thread_t* t;

        s_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        s_res0 = -999;
        s_bit0 = 0;
        CHECK("event wake: create", s_ev != NULL);
        if (s_ev != NULL)
        {
            t = mini_os_thread_create("ew0", 512U, 6U, ev_mask_worker, (void*)(intptr_t)0);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event wake: taker parked", t != NULL && s_res0 == -999);
            CHECK("event wake: registered cache set", s_ev->registered_bits == 0x1U);
            CHECK("event wake: give 0x1", mini_os_event_give(s_ev, 0x1U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event wake: taker OK", s_res0 == MINI_OS_OK);
            CHECK("event wake: taker got 0x1", s_bit0 == 0x1U);
            CHECK("event wake: registered cache rebuilt", s_ev->registered_bits == 0U);
            if (t != NULL)
                (void)mini_os_thread_delete(t);
            (void)mini_os_event_delete(s_ev);
            s_ev = NULL;
        }
    }

    /* N7. 多个等待者不同 mask：只唤醒命中的那个 */
    {
        mini_os_thread_t *t0, *t1;

        s_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        s_res0 = s_res1 = -999;
        s_bit0 = s_bit1 = 0;
        CHECK("event multi: create", s_ev != NULL);
        if (s_ev != NULL)
        {
            t0 = mini_os_thread_create("em0", 512U, 6U, ev_mask_worker, (void*)(intptr_t)0);
            t1 = mini_os_thread_create("em1", 512U, 6U, ev_mask_worker, (void*)(intptr_t)1);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event multi: both parked", t0 != NULL && t1 != NULL && s_res0 == -999 && s_res1 == -999);
            CHECK("event multi: registered cache is union", s_ev->registered_bits == 0x3U);
            CHECK("event multi: give 0x2", mini_os_event_give(s_ev, 0x2U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event multi: mask 0x2 woken", s_res1 == MINI_OS_OK && s_bit1 == 0x2U);
            CHECK("event multi: mask 0x1 still parked", s_res0 == -999);
            CHECK("event multi: registered cache shrank", s_ev->registered_bits == 0x1U);
            CHECK("event multi: give 0x1", mini_os_event_give(s_ev, 0x1U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event multi: mask 0x1 woken", s_res0 == MINI_OS_OK && s_bit0 == 0x1U);
            CHECK("event multi: registered cache empty", s_ev->registered_bits == 0U);
            if (t0 != NULL)
                (void)mini_os_thread_delete(t0);
            if (t1 != NULL)
                (void)mini_os_thread_delete(t1);
            (void)mini_os_event_delete(s_ev);
            s_ev = NULL;
        }
    }

    /* N8. 同一线程连续两次阻塞 take：TCB mask 每次重新发布并在返回后清零 */
    {
        mini_os_thread_t* t;

        s_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        s_repark_res[0] = s_repark_res[1] = -999;
        s_repark_bit[0] = s_repark_bit[1] = 0;
        s_repark_mask = 0xFFFFFFFFU;
        CHECK("event repark: create", s_ev != NULL);
        if (s_ev != NULL)
        {
            t = mini_os_thread_create("er0", 512U, 6U, ev_repark_worker, NULL);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event repark: give 0x1", mini_os_event_give(s_ev, 0x1U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event repark: first take OK", s_repark_res[0] == MINI_OS_OK && s_repark_bit[0] == 0x1U);
            CHECK("event repark: give 0x2", mini_os_event_give(s_ev, 0x2U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event repark: second take OK", s_repark_res[1] == MINI_OS_OK && s_repark_bit[1] == 0x2U);
            CHECK("event repark: tcb mask cleared", s_repark_mask == 0U);
            if (t != NULL)
                (void)mini_os_thread_delete(t);
            (void)mini_os_event_delete(s_ev);
            s_ev = NULL;
        }
    }

    /* N9. 有等待者时 delete 默认拒绝，开启 kill 后唤醒并置 DEAD */
    {
        mini_os_thread_t* t;

        s_del_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        s_del_ret = -999;
        s_del_mask = 0xFFFFFFFFU;
        CHECK("event kill: create", s_del_ev != NULL);
        if (s_del_ev != NULL)
        {
            t = mini_os_thread_create("ek0", 512U, 6U, ev_del_worker, NULL);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event kill: taker parked", t != NULL && s_del_ret == -999);
            CHECK("event kill: delete busy rejected", mini_os_event_delete(s_del_ev) == MINI_OS_ERR_REJECT);
            CHECK("event kill: taker still parked", s_del_ret == -999);
            CHECK("event kill: enable_kill", mini_os_event_enable_kill(s_del_ev) == MINI_OS_OK);
            CHECK("event kill: delete with kill", mini_os_event_delete(s_del_ev) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event kill: taker got DEAD", s_del_ret == MINI_OS_ERR_DEAD);
            CHECK("event kill: tcb mask cleared", s_del_mask == 0U);
            if (t != NULL)
                (void)mini_os_thread_delete(t);
            s_del_ev = NULL;
        }
    }

    /* N10. ISR 触发：HARD 定时器在中断里 give_isr 唤醒阻塞者 */
    {
        mini_os_timer_t* tm;

        s_isr_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        s_isr_hits = 0;
        bit = 0;
        tm = mini_os_timer_create("eisr", ev_bitmap_isr_cb, NULL, 20U, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
        CHECK("event isr: objects ready", s_isr_ev != NULL && tm != NULL);
        if (s_isr_ev != NULL && tm != NULL)
        {
            CHECK("event isr: timer start", mini_os_timer_start(tm) == MINI_OS_OK);
            r = mini_os_event_take(s_isr_ev, 0x10U, 200U, &bit);
            MT_LOG_INFO("st", "event isr: hits=%d bit=0x%x", s_isr_hits, (unsigned)bit);
            CHECK("event isr: taker woken by ISR", r == MINI_OS_OK && bit == 0x10U);
            CHECK("event isr: callback ran", s_isr_hits >= 1);
            (void)mini_os_timer_delete(tm);
            (void)mini_os_event_delete(s_isr_ev);
            s_isr_ev = NULL;
        }
    }

    /* N11. take_all 非阻塞：一次取走所有 pending 位 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);

        if (n != NULL)
        {
            CHECK("event take_all give 0x1|0x800", mini_os_event_give(n, 0x1U | 0x800U) == MINI_OS_OK);
            bit = 0;
            CHECK("event take_all takes every bit", mini_os_event_take_all(n, 0, &bit) == MINI_OS_OK && bit == 0x801U);
            CHECK("event take_all empty", mini_os_event_take_all(n, 0, &bit) == MINI_OS_ERR_AGAIN);
            (void)mini_os_event_delete(n);
        }
    }

    /* N12. take_all 阻塞唤醒后一次拿到全部位 */
    {
        mini_os_thread_t* t;

        s_ev = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        s_all_res = -999;
        s_all_bits = 0;
        CHECK("event take_all block: create", s_ev != NULL);
        if (s_ev != NULL)
        {
            t = mini_os_thread_create("ea0", 512U, 6U, ev_all_worker, NULL);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event take_all block: parked", t != NULL && s_all_res == -999);
            CHECK("event take_all block: give 3 bits", mini_os_event_give(s_ev, 0x1U | 0x2U | 0x40U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event take_all block: OK", s_all_res == MINI_OS_OK);
            CHECK("event take_all block: got all bits", s_all_bits == 0x43U);
            if (t != NULL)
                (void)mini_os_thread_delete(t);
            (void)mini_os_event_delete(s_ev);
            s_ev = NULL;
        }
    }

    /* N13. WHOLE 模式：give 是整字替换，缺位不满足 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_WHOLE_TYPE);

        if (n != NULL)
        {
            CHECK("event whole: give 0x1", mini_os_event_give(n, 0x1U) == MINI_OS_OK);
            CHECK("event whole: partial misses", mini_os_event_try_take(n, 0x3U, &bit) == MINI_OS_ERR_AGAIN);
            CHECK("event whole: give replaces bitmap", mini_os_event_give(n, 0x2U) == MINI_OS_OK);
            CHECK("event whole: partial still misses", mini_os_event_try_take(n, 0x3U, &bit) == MINI_OS_ERR_AGAIN);
            CHECK("event whole: set 0x3", mini_os_event_set(n, 0x3U) == MINI_OS_OK);
            bit = 0;
            CHECK("event whole: take consumes all", mini_os_event_try_take(n, 0x3U, &bit) == MINI_OS_OK && bit == 0x3U);
            CHECK("event whole: drained", mini_os_event_try_take(n, 0x3U, &bit) == MINI_OS_ERR_AGAIN);
            (void)mini_os_event_delete(n);
        }
    }

    /* N14. WHOLE 阻塞：registered 短路不影响精确唤醒 */
    {
        mini_os_thread_t* t;

        s_ev = mini_os_event_create(0U, MINI_OS_EVENT_WHOLE_TYPE);
        s_whole_res = -999;
        s_whole_bits = 0;
        CHECK("event whole block: create", s_ev != NULL);
        if (s_ev != NULL)
        {
            t = mini_os_thread_create("ewh0", 512U, 6U, ev_whole_worker, NULL);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event whole block: parked", t != NULL && s_whole_res == -999);
            CHECK("event whole block: registered cache", s_ev->registered_bits == 0x3U);
            CHECK("event whole block: partial give", mini_os_event_give(s_ev, 0x1U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event whole block: still parked", s_whole_res == -999);
            CHECK("event whole block: set 0x3", mini_os_event_set(s_ev, 0x3U) == MINI_OS_OK);
            (void)mini_os_thread_delay_ms(60U);
            CHECK("event whole block: woken", s_whole_res == MINI_OS_OK && s_whole_bits == 0x3U);
            CHECK("event whole block: registered rebuilt", s_ev->registered_bits == 0U);
            if (t != NULL)
                (void)mini_os_thread_delete(t);
            (void)mini_os_event_delete(s_ev);
            s_ev = NULL;
        }
    }

    /* N15. get / clear 状态查询 */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);
        mini_os_uint32_t cur = 0;

        if (n != NULL)
        {
            CHECK("event get: give 0x5", mini_os_event_give(n, 0x5U) == MINI_OS_OK);
            CHECK("event get", mini_os_event_get(n, &cur) == MINI_OS_OK && cur == 0x5U);
            CHECK("event clear 0x1", mini_os_event_clear(n, 0x1U) == MINI_OS_OK);
            CHECK("event get after clear", mini_os_event_get(n, &cur) == MINI_OS_OK && cur == 0x4U);
            (void)mini_os_event_delete(n);
        }
    }

    /* N16. 关闭 auto-clear：退化为状态字，可重复 wait */
    {
        mini_os_event_t* n = mini_os_event_create(0U, MINI_OS_EVENT_OR_TYPE);

        if (n != NULL)
        {
            CHECK("event keep: disable auto clear", mini_os_event_set_auto_clear(n, MINI_OS_FALSE) == MINI_OS_OK);
            CHECK("event keep: give 0x1", mini_os_event_give(n, 0x1U) == MINI_OS_OK);
            bit = 0;
            CHECK("event keep: first wait", mini_os_event_try_take(n, 0x1U, &bit) == MINI_OS_OK && bit == 0x1U);
            bit = 0;
            CHECK("event keep: second wait still matches", mini_os_event_try_take(n, 0x1U, &bit) == MINI_OS_OK && bit == 0x1U);
            CHECK("event keep: re-enable auto clear", mini_os_event_set_auto_clear(n, MINI_OS_TRUE) == MINI_OS_OK);
            bit = 0;
            CHECK("event keep: consume after re-enable", mini_os_event_try_take(n, 0x1U, &bit) == MINI_OS_OK && bit == 0x1U);
            CHECK("event keep: drained", mini_os_event_try_take(n, 0x1U, &bit) == MINI_OS_ERR_AGAIN);
            (void)mini_os_event_delete(n);
        }
    }
}

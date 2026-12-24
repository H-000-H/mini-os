/* Phase 08: Object permission whitelist, global integrity hook, topic pub-sub & zero-copy mbox. */
#include "tst.h"

/* Salted 256-bit test digest hook (multi-lane FNV-1a) exercising the global verify callback. */
static uint32_t s_hook_calls;

static mini_os_err_t test_salted_digest_hook(const void* base, mini_os_size_t size, void* out_digest, mini_os_size_t digest_cap, void* context)
{
    const uint8_t* bytes = (const uint8_t*)base;
    uint32_t       salt = (context != NULL) ? *(const uint32_t*)context : 0u;
    uint32_t       lanes[8];
    mini_os_size_t copy_len;

    s_hook_calls++;
    for (unsigned lane = 0u; lane < 8u; lane++)
    {
        uint32_t h = 2166136261u ^ salt ^ (lane * 0x9E3779B9u);

        for (mini_os_size_t i = 0u; i < size; i++)
        {
            h ^= (uint32_t)bytes[i] + lane;
            h *= 16777619u;
        }
        lanes[lane] = h;
    }
    copy_len = (digest_cap < sizeof(lanes)) ? digest_cap : sizeof(lanes);
    memcpy(out_digest, lanes, copy_len);
    return MINI_OS_OK;
}

/* --------------------------------------------------------------------------
 * 1. Whitelist lifecycle (dynamic/static), dynamic remove eviction, seal,
 *    TCB-reuse UID anti-spoofing, ISR guard, and PI isolation on old primitives
 * -------------------------------------------------------------------------- */
static mini_os_semaphore_t* s_done_sem;
static mini_os_semaphore_t* s_guard_sem;
static mini_os_mutex_t*     s_guard_mtx;
static mini_os_queue_t*     s_guard_q;
static mini_os_event_t*     s_guard_ev;

static volatile mini_os_err_t s_worker_err;
static volatile mini_os_err_t s_worker_err2;
static volatile uint8_t       s_holder_prio_during_rogue;
static volatile mini_os_err_t s_isr_thread_api_err;
static volatile mini_os_err_t s_isr_denied_err;
static volatile mini_os_err_t s_isr_allowed_err;

static void outsider_probe_worker(void* arg)
{
    mini_os_uint32_t dummy = 0x11u;

    (void)arg;
    /* Outsider is NOT in whitelist for any of the 4 guarded primitives. */
    if (mini_os_semaphore_take(s_guard_sem, 0u) == MINI_OS_ERR_PERM && mini_os_semaphore_give(s_guard_sem) == MINI_OS_ERR_PERM && mini_os_queue_send(s_guard_q, &dummy, 0u) == MINI_OS_ERR_PERM &&
        mini_os_queue_receive(s_guard_q, &dummy, 0u) == MINI_OS_ERR_PERM && mini_os_event_set(s_guard_ev, 1u) == MINI_OS_ERR_PERM && mini_os_event_wait(s_guard_ev, 1u, 0u, &dummy) == MINI_OS_ERR_PERM &&
        mini_os_permission_add(&s_guard_q->obj, mini_os_thread_get_current(), MINI_OS_PERM_RW) == MINI_OS_ERR_PERM && mini_os_queue_delete(s_guard_q) == MINI_OS_ERR_PERM)
    {
        s_worker_err = MINI_OS_OK;
    }
    else
    {
        s_worker_err = MINI_OS_ERR_STATE;
    }
    (void)mini_os_semaphore_give(s_done_sem);
}

static void role_split_worker(void* arg)
{
    int              role = (int)(intptr_t)arg; /* 0 = writer-only, 1 = reader-only */
    mini_os_uint32_t val = 0xCAFE1234u;

    if (role == 0)
    {
        /* Granted WRITE only: send/give/set succeed; receive/take/get return ERR_PERM. */
        if (mini_os_queue_receive(s_guard_q, &val, 0u) == MINI_OS_ERR_PERM && mini_os_semaphore_take(s_guard_sem, 0u) == MINI_OS_ERR_PERM && mini_os_event_get(s_guard_ev, &val) == MINI_OS_ERR_PERM &&
            mini_os_queue_send(s_guard_q, &val, 0u) == MINI_OS_OK && mini_os_semaphore_give(s_guard_sem) == MINI_OS_OK && mini_os_event_set(s_guard_ev, 0x4u) == MINI_OS_OK)
        {
            s_worker_err = MINI_OS_OK;
        }
    }
    else
    {
        mini_os_uint32_t rx = 0u, ev_bits = 0u;

        /* Granted READ only: send/give/set return ERR_PERM; receive/take/wait succeed. */
        if (mini_os_queue_send(s_guard_q, &val, 0u) == MINI_OS_ERR_PERM && mini_os_semaphore_give(s_guard_sem) == MINI_OS_ERR_PERM && mini_os_event_set(s_guard_ev, 0x8u) == MINI_OS_ERR_PERM &&
            mini_os_queue_receive(s_guard_q, &rx, 0u) == MINI_OS_OK && rx == 0xCAFE1234u && mini_os_semaphore_take(s_guard_sem, 0u) == MINI_OS_OK && mini_os_event_wait(s_guard_ev, 0x4u, 0u, &ev_bits) == MINI_OS_OK && ev_bits == 0x4u)
        {
            s_worker_err2 = MINI_OS_OK;
        }
    }
    (void)mini_os_semaphore_give(s_done_sem);
}

/* Urgent prio-2 rogue thread attempts to lock guarded mutex held by prio-4 runner:
 * must fail with ERR_PERM without boosting runner's priority from 4 to 2. */
static void rogue_hi_prio_mutex_attacker(void* arg)
{
    mini_os_thread_t* holder = (mini_os_thread_t*)arg;
    uint8_t           p = 99u;

    s_worker_err = mini_os_mutex_lock(s_guard_mtx, 50u);
    s_worker_err2 = mini_os_mutex_unlock(s_guard_mtx);
    (void)mini_os_thread_get_priority(holder, &p);
    s_holder_prio_during_rogue = p;
    (void)mini_os_semaphore_give(s_done_sem);
}

/* Prio-3 waiter parks on empty guarded queue; runner then dynamically removes it from whitelist. */
static void parked_evict_worker(void* arg)
{
    uint32_t rx = 0u;

    (void)arg;
    s_worker_err = mini_os_queue_receive(s_guard_q, &rx, MINI_OS_WAIT_FOREVER);
    (void)mini_os_semaphore_give(s_done_sem);
}

/* Static TCB reuse test workers */
static void tcb_reuse_authorized_worker(void* arg)
{
    uint32_t v = 0x77u;

    (void)arg;
    s_worker_err = mini_os_queue_send(s_guard_q, &v, 0u);
    (void)mini_os_semaphore_give(s_done_sem);
}

static void tcb_reuse_impostor_worker(void* arg)
{
    uint32_t rx = 0u;

    (void)arg;
    /* Reuses the exact same TCB address as the prior authorized thread, without a new grant. */
    s_worker_err2 = mini_os_queue_receive(s_guard_q, &rx, 0u);
    (void)mini_os_semaphore_give(s_done_sem);
}

static void sem_isr_perm_probe(void* arg)
{
    mini_os_semaphore_t* sem = (mini_os_semaphore_t*)arg;

    /* Calling thread-context API from HARD timer ISR must return MINI_OS_ERR_ISR. */
    s_isr_thread_api_err = mini_os_semaphore_give(sem);
    if (s_isr_denied_err == 0)
        s_isr_denied_err = mini_os_semaphore_give_isr(sem);
    else
        s_isr_allowed_err = mini_os_semaphore_give_isr(sem);
    (void)mini_os_schedule_yield_isr();
}

static void test_permission_on_existing_primitives(void)
{
    static mini_os_permission_t       st_perm;
    static mini_os_permission_entry_t st_entries[2];
    static mini_os_thread_t           st_reused_tcb __attribute__((aligned(8)));
    static mini_os_uint32_t           st_reused_stack[128] __attribute__((aligned(8)));
    mini_os_thread_t*                 self = mini_os_thread_get_current();
    mini_os_thread_t*                 t_evict;
    mini_os_thread_t*                 t_static;
    mini_os_timer_t*                  tmr;
    size_t                            heap_before_objs;
    size_t                            heap_base;
    uint32_t                          v = 0u;

    s_done_sem = mini_os_semaphore_create("p_done", 8u, 0u);
    heap_before_objs = mini_os_heap_free_space();
    s_guard_sem = mini_os_semaphore_create("g_sem", 4u, 0u);
    s_guard_mtx = mini_os_mutex_create("g_mtx");
    s_guard_q = mini_os_queue_create("g_q", sizeof(uint32_t), 2u);
    s_guard_ev = mini_os_event_create(0u, MINI_OS_EVENT_OR_TYPE);

    /* Static whitelist uses zero heap */
    heap_base = mini_os_heap_free_space();
    CHECK("static permission enable uses zero heap & enters default-deny", mini_os_permission_enable_static(&s_guard_sem->obj, &st_perm, st_entries, 2u) == MINI_OS_OK && mini_os_heap_free_space() == heap_base &&
                                                                               mini_os_permission_is_enabled(&s_guard_sem->obj) == MINI_OS_TRUE && mini_os_semaphore_give(s_guard_sem) == MINI_OS_ERR_PERM &&
                                                                               mini_os_permission_disable(&s_guard_sem->obj) == MINI_OS_OK && mini_os_permission_is_enabled(&s_guard_sem->obj) == MINI_OS_FALSE);

    /* Enable dynamic whitelists on all 4 primitives */
    CHECK("dynamic permission enable on sem/mutex/queue/event", mini_os_permission_enable(&s_guard_sem->obj, 3u) == MINI_OS_OK && mini_os_permission_enable(&s_guard_mtx->obj, 2u) == MINI_OS_OK &&
                                                                    mini_os_permission_enable(&s_guard_q->obj, 3u) == MINI_OS_OK && mini_os_permission_enable(&s_guard_ev->obj, 3u) == MINI_OS_OK &&
                                                                    mini_os_permission_enable(&s_guard_q->obj, 2u) == MINI_OS_ERR_BUSY);

    /* Outsider thread rejected across all primitives and admin actions */
    s_worker_err = MINI_OS_ERR_INVAL;
    (void)mini_os_thread_create("outsider", 512u, 3u, outsider_probe_worker, NULL);
    (void)mini_os_semaphore_take(s_done_sem, 100u);
    CHECK("unregistered thread rejected with ERR_PERM across sem/queue/event/admin", s_worker_err == MINI_OS_OK);

    /* Fine-grained READ vs WRITE direction separation */
    {
        mini_os_thread_t* tw;
        mini_os_thread_t* tr;

        s_worker_err = MINI_OS_ERR_INVAL;
        s_worker_err2 = MINI_OS_ERR_INVAL;
        /* Create at lower priority (6 < runner 4) so runner grants permissions before workers run. */
        tw = mini_os_thread_create("w_only", 512u, 6u, role_split_worker, (void*)(intptr_t)0);
        tr = mini_os_thread_create("r_only", 512u, 7u, role_split_worker, (void*)(intptr_t)1);
        (void)mini_os_permission_add(&s_guard_q->obj, tw, MINI_OS_PERM_WRITE);
        (void)mini_os_permission_add(&s_guard_sem->obj, tw, MINI_OS_PERM_WRITE);
        (void)mini_os_permission_add(&s_guard_ev->obj, tw, MINI_OS_PERM_WRITE);
        (void)mini_os_permission_add(&s_guard_q->obj, tr, MINI_OS_PERM_READ);
        (void)mini_os_permission_add(&s_guard_sem->obj, tr, MINI_OS_PERM_READ);
        (void)mini_os_permission_add(&s_guard_ev->obj, tr, MINI_OS_PERM_READ);

        (void)mini_os_semaphore_take(s_done_sem, 100u);
        (void)mini_os_semaphore_take(s_done_sem, 100u);
        CHECK("fine-grained READ vs WRITE permissions enforced on queue/sem/event", s_worker_err == MINI_OS_OK && s_worker_err2 == MINI_OS_OK);
    }

    /* Mutex PI isolation: unauthorized high-priority thread cannot boost holder priority */
    (void)mini_os_permission_add(&s_guard_mtx->obj, self, MINI_OS_PERM_RW);
    CHECK("authorized owner locks guarded mutex", mini_os_mutex_lock(s_guard_mtx, 0u) == MINI_OS_OK);
    s_worker_err = MINI_OS_OK;
    s_worker_err2 = MINI_OS_OK;
    s_holder_prio_during_rogue = 0u;
    (void)mini_os_thread_create("rogue_pi", 512u, 2u, rogue_hi_prio_mutex_attacker, self);
    (void)mini_os_semaphore_take(s_done_sem, 100u);
    CHECK("unauthorized prio-2 attacker rejected before PI (holder stays prio 4)", s_worker_err == MINI_OS_ERR_PERM && s_worker_err2 == MINI_OS_ERR_PERM && s_holder_prio_during_rogue == 4u && mini_os_mutex_unlock(s_guard_mtx) == MINI_OS_OK);

    /* Dynamic whitelist removal evicts an actively BLOCKED waiter immediately with ERR_PERM */
    (void)mini_os_permission_clear(&s_guard_q->obj);
    s_worker_err = MINI_OS_OK;
    t_evict = mini_os_thread_create("evict_w", 512u, 6u, parked_evict_worker, NULL);
    (void)mini_os_permission_add(&s_guard_q->obj, t_evict, MINI_OS_PERM_READ);
    /* Boost waiter to prio 3 (> runner prio 4) so it preempts immediately and parks BLOCKED on s_guard_q */
    (void)mini_os_thread_set_priority(t_evict, 3u);
    CHECK("waiter is parked BLOCKED on guarded queue before dynamic removal", t_evict->state == MINI_OS_THREAD_STATE_BLOCKED);
    CHECK("dynamic mini_os_permission_remove immediately evicts sleeper with ERR_PERM",
          mini_os_permission_remove(&s_guard_q->obj, t_evict) == MINI_OS_OK && mini_os_semaphore_take(s_done_sem, 100u) == MINI_OS_OK && s_worker_err == MINI_OS_ERR_PERM && mini_os_permission_remove(&s_guard_q->obj, t_evict) == MINI_OS_ERR_NODEV);

    /* TCB address reuse anti-spoofing via monotonic thread_uid */
    s_worker_err = MINI_OS_ERR_INVAL;
    s_worker_err2 = MINI_OS_OK;
    t_static = mini_os_thread_create_static("tcb_old", sizeof(st_reused_stack), 6u, tcb_reuse_authorized_worker, NULL, st_reused_stack, &st_reused_tcb);
    (void)mini_os_permission_add(&s_guard_q->obj, t_static, MINI_OS_PERM_RW);
    (void)mini_os_semaphore_take(s_done_sem, 100u);
    (void)mini_os_thread_delete_static(t_static, st_reused_stack, &st_reused_tcb);

    /* Recreate a brand-new thread at the EXACT same &st_reused_tcb address without adding to whitelist */
    t_static = mini_os_thread_create_static("tcb_new", sizeof(st_reused_stack), 3u, tcb_reuse_impostor_worker, NULL, st_reused_stack, &st_reused_tcb);
    (void)mini_os_semaphore_take(s_done_sem, 100u);
    (void)mini_os_thread_delete_static(t_static, st_reused_stack, &st_reused_tcb);
    CHECK("recreated thread at identical TCB address rejected via thread_uid mismatch", s_worker_err == MINI_OS_OK && s_worker_err2 == MINI_OS_ERR_PERM);
    /* Drain queued item as authorized self */
    (void)mini_os_permission_add(&s_guard_q->obj, self, MINI_OS_PERM_READ);
    (void)mini_os_queue_receive(s_guard_q, &v, 0u);

    /* ISR context isolation: thread API from ISR -> ERR_ISR; *_isr -> ERR_PERM until set_isr_allowed(TRUE) */
    (void)mini_os_permission_add(&s_guard_sem->obj, self, MINI_OS_PERM_READ);
    s_isr_thread_api_err = MINI_OS_OK;
    s_isr_denied_err = 0;
    s_isr_allowed_err = MINI_OS_ERR_INVAL;
    tmr = mini_os_timer_create("p_isr", sem_isr_perm_probe, s_guard_sem, 2u, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(tmr);
    CHECK("ISR give_isr denied when ISR flag off, thread API in ISR returns ERR_ISR", mini_os_semaphore_take(s_guard_sem, 10u) == MINI_OS_ERR_TIMEOUT && s_isr_thread_api_err == MINI_OS_ERR_ISR && s_isr_denied_err == MINI_OS_ERR_PERM);

    (void)mini_os_permission_set_isr_allowed(&s_guard_sem->obj, MINI_OS_TRUE);
    (void)mini_os_timer_start(tmr);
    CHECK("ISR give_isr wakes authorized taker once set_isr_allowed(TRUE)", mini_os_semaphore_take(s_guard_sem, 50u) == MINI_OS_OK && s_isr_allowed_err == MINI_OS_OK);
    (void)mini_os_timer_delete(tmr);

    /* Seal locks whitelist permanently against owner mutations and disable */
    CHECK("mini_os_permission_seal freezes whitelist against add/remove/clear/disable", mini_os_permission_seal(&s_guard_q->obj) == MINI_OS_OK && mini_os_permission_is_sealed(&s_guard_q->obj) == MINI_OS_TRUE &&
                                                                                            mini_os_permission_add(&s_guard_q->obj, self, MINI_OS_PERM_RW) == MINI_OS_ERR_PERM && mini_os_permission_remove(&s_guard_q->obj, self) == MINI_OS_ERR_PERM &&
                                                                                            mini_os_permission_clear(&s_guard_q->obj) == MINI_OS_ERR_PERM && mini_os_permission_disable(&s_guard_q->obj) == MINI_OS_ERR_PERM);

    /* Deleting objects automatically reclaims attached dynamic permission storage */
    CHECK("deleting guarded objects reclaims all dynamic permission memory cleanly", mini_os_semaphore_delete(s_guard_sem) == MINI_OS_OK && mini_os_mutex_delete(s_guard_mtx) == MINI_OS_OK && mini_os_queue_delete(s_guard_q) == MINI_OS_OK &&
                                                                                         mini_os_event_delete(s_guard_ev) == MINI_OS_OK && mini_os_heap_free_space() == heap_before_objs);

    (void)mini_os_semaphore_delete(s_done_sem);
}

/* --------------------------------------------------------------------------
 * 2. One-to-many Publish-Subscribe Topic IPC + Global Verify Hook Tamper Detection
 * -------------------------------------------------------------------------- */
typedef struct
{
    uint32_t frame_id;
    int32_t  roll_mdeg;
    int32_t  pitch_mdeg;
    uint32_t status_flags;
} imu_state_t;

static mini_os_topic_t*     s_topic;
static mini_os_semaphore_t* s_topic_done;
static imu_state_t          s_sub_rx[2];
static volatile int         s_sub_ret[2];

static void topic_subscriber_worker(void* arg)
{
    int idx = (int)(intptr_t)arg;

    s_sub_ret[idx] = (int)mini_os_topic_read(s_topic, &s_sub_rx[idx], 200u);
    (void)mini_os_semaphore_give(s_topic_done);
}

static void topic_isr_pub_cb(void* arg)
{
    mini_os_topic_t* t = (mini_os_topic_t*)arg;
    uint32_t         val = 0xABCD9876u;

    (void)mini_os_topic_publish_isr(t, &val);
    (void)mini_os_schedule_yield_isr();
}

static void test_topic_pubsub_and_tamper_hook(void)
{
    static mini_os_topic_t st_topic;
    static uint32_t        st_tbuf;
    uint32_t               salt = 0x51525354u;
    mini_os_thread_t*      self = mini_os_thread_get_current();
    mini_os_thread_t *     sub0, *sub1;
    mini_os_timer_t*       tmr;
    imu_state_t            tx = {1u, -1250, 3400, 0xA5u};
    imu_state_t            rx_peek;
    mini_os_uint32_t       seq = 0u, isr_rx = 0u;

    s_hook_calls = 0u;
    (void)mini_os_permission_set_verify_hook(test_salted_digest_hook, &salt);
    s_topic_done = mini_os_semaphore_create("t_done", 4u, 0u);

    s_topic = mini_os_topic_create("imu", sizeof(imu_state_t), MINI_OS_VERIFY_ENABLE);
    (void)mini_os_permission_enable(&s_topic->obj, 4u);
    /* Grant self WRITE+READ (publisher + inspector), sub0 and sub1 READ-only */
    (void)mini_os_permission_add(&s_topic->obj, self, MINI_OS_PERM_RW);

    s_sub_ret[0] = s_sub_ret[1] = -999;
    memset(s_sub_rx, 0, sizeof(s_sub_rx));
    sub0 = mini_os_thread_create("sub0", 512u, 6u, topic_subscriber_worker, (void*)(intptr_t)0);
    sub1 = mini_os_thread_create("sub1", 512u, 6u, topic_subscriber_worker, (void*)(intptr_t)1);
    (void)mini_os_permission_add(&s_topic->obj, sub0, MINI_OS_PERM_READ);
    (void)mini_os_permission_add(&s_topic->obj, sub1, MINI_OS_PERM_READ);
    /* Promote subscribers above runner so both deterministically park BLOCKED awaiting publish */
    (void)mini_os_thread_set_priority(sub0, 3u);
    (void)mini_os_thread_set_priority(sub1, 3u);

    CHECK("both subscribers parked BLOCKED before first publish & peek returns ERR_AGAIN", sub0->state == MINI_OS_THREAD_STATE_BLOCKED && sub1->state == MINI_OS_THREAD_STATE_BLOCKED && mini_os_topic_peek(s_topic, &rx_peek) == MINI_OS_ERR_AGAIN);

    /* Single publish broadcasts and wakes BOTH subscribers with independent cursors */
    CHECK("topic publish signs payload via global verify hook and wakes all subscribers", mini_os_topic_publish(s_topic, &tx) == MINI_OS_OK && mini_os_semaphore_take(s_topic_done, 100u) == MINI_OS_OK &&
                                                                                              mini_os_semaphore_take(s_topic_done, 100u) == MINI_OS_OK && s_sub_ret[0] == MINI_OS_OK && s_sub_ret[1] == MINI_OS_OK &&
                                                                                              memcmp(&s_sub_rx[0], &tx, sizeof(tx)) == 0 && memcmp(&s_sub_rx[1], &tx, sizeof(tx)) == 0 && s_hook_calls > 0u);

    /* Self also has its own unread cursor (0 != seq 1): first read succeeds, second poll -> ERR_AGAIN */
    memset(&rx_peek, 0, sizeof(rx_peek));
    CHECK("per-thread cursor tracks unread vs already-consumed sequence", mini_os_topic_read(s_topic, &rx_peek, 0u) == MINI_OS_OK && rx_peek.frame_id == 1u && mini_os_topic_read(s_topic, &rx_peek, 0u) == MINI_OS_ERR_AGAIN &&
                                                                              mini_os_topic_peek(s_topic, &rx_peek) == MINI_OS_OK && mini_os_topic_get_seq(s_topic, &seq) == MINI_OS_OK && seq == 1u);

    /* Raw-pointer memory corruption outside OS APIs -> caught by global verify hook! */
    ((uint8_t*)s_topic->data_base)[4] ^= 0xFFu;
    tx.frame_id = 2u;
    CHECK("raw-pointer tampering rejected with ERR_CORRUPT on peek, read, AND publish",
          mini_os_topic_peek(s_topic, &rx_peek) == MINI_OS_ERR_CORRUPT && mini_os_topic_read(s_topic, &rx_peek, 0u) == MINI_OS_ERR_CORRUPT && mini_os_topic_publish(s_topic, &tx) == MINI_OS_ERR_CORRUPT);

    /* Owner recover resets corrupted latch, re-signs clean data, and advances seq */
    CHECK("mini_os_topic_recover restores signed state and unblocks normal reads", mini_os_topic_recover(s_topic, &tx) == MINI_OS_OK && mini_os_topic_read(s_topic, &rx_peek, 0u) == MINI_OS_OK && rx_peek.frame_id == 2u);

    (void)mini_os_topic_delete(s_topic);

    /* Static topic + ISR publish_isr (VERIFY_NONE + set_isr_allowed) */
    CHECK("static topic + ISR publish_isr wakes parked subscriber", mini_os_topic_create_static("st_t", sizeof(uint32_t), MINI_OS_VERIFY_NONE, &st_topic, &st_tbuf, sizeof(st_tbuf)) == &st_topic);
    (void)mini_os_permission_enable(&st_topic.obj, 2u);
    (void)mini_os_permission_add(&st_topic.obj, self, MINI_OS_PERM_READ);
    (void)mini_os_permission_set_isr_allowed(&st_topic.obj, MINI_OS_TRUE);
    tmr = mini_os_timer_create("t_isr", topic_isr_pub_cb, &st_topic, 3u, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(tmr);
    CHECK("subscriber woken by publish_isr receives exact ISR payload", mini_os_topic_read(&st_topic, &isr_rx, 100u) == MINI_OS_OK && isr_rx == 0xABCD9876u);
    (void)mini_os_timer_delete(tmr);
    (void)mini_os_topic_delete_static(&st_topic);
    (void)mini_os_semaphore_delete(s_topic_done);
}

/* --------------------------------------------------------------------------
 * 3. Zero-Copy Ownership-Transfer Mailbox (`mini_os_mbox_t`) + Tamper Detection
 * -------------------------------------------------------------------------- */
static mini_os_mbox_t*      s_mbox;
static mini_os_semaphore_t* s_mbox_done;
static const void*          s_claimed_ptr;
static volatile size_t      s_claimed_len;
static volatile int         s_mbox_rx_ok;

static void mbox_directed_receiver(void* arg)
{
    const uint8_t* ptr = NULL;
    mini_os_size_t len = 0u;

    (void)arg;
    if (mini_os_mbox_claim(s_mbox, (const void**)&ptr, &len, 200u) == MINI_OS_OK && ptr != NULL && len == 64u && ptr[0] == 0x42u && ptr[63] == 0x99u)
    {
        s_claimed_ptr = ptr;
        s_claimed_len = len;
        if (mini_os_mbox_release(s_mbox) == MINI_OS_OK)
            s_mbox_rx_ok = 1;
    }
    (void)mini_os_semaphore_give(s_mbox_done);
}

static void mbox_other_reader(void* arg)
{
    const void*    ptr = NULL;
    mini_os_size_t len = 0u;

    (void)arg;
    /* Parcel is addressed specifically to mbox_directed_receiver, so non-target poll gets ERR_AGAIN */
    s_worker_err = mini_os_mbox_claim(s_mbox, &ptr, &len, 0u);
    (void)mini_os_semaphore_give(s_mbox_done);
}

static void test_zero_copy_mbox_and_ownership(void)
{
    uint32_t             salt = 0x99887766u;
    mini_os_thread_t*    self = mini_os_thread_get_current();
    mini_os_thread_t*    rx_target;
    mini_os_thread_t*    rx_other;
    uint8_t*             tx_ptr = NULL;
    const uint8_t*       ro_ptr = NULL;
    mini_os_size_t       rx_len = 0u;
    mini_os_mbox_state_t st = MINI_OS_MBOX_STATE_CORRUPT;

    (void)mini_os_permission_set_verify_hook(test_salted_digest_hook, &salt);
    s_mbox_done = mini_os_semaphore_create("m_done", 4u, 0u);
    s_mbox = mini_os_mbox_create("zc_box", 128u, MINI_OS_VERIFY_ENABLE);
    (void)mini_os_permission_enable(&s_mbox->obj, 4u);
    (void)mini_os_permission_add(&s_mbox->obj, self, MINI_OS_PERM_RW);

    /* Spawn target receiver (initially lower prio so we register it first) and non-target reader */
    s_mbox_rx_ok = 0;
    s_claimed_ptr = NULL;
    rx_target = mini_os_thread_create("mb_rx", 512u, 6u, mbox_directed_receiver, NULL);
    (void)mini_os_permission_add(&s_mbox->obj, rx_target, MINI_OS_PERM_READ);

    /* Acquire zero-copy send buffer */
    CHECK("acquire_send grants exclusive zero-copy pointer to backing buffer",
          mini_os_mbox_acquire_send(s_mbox, (void**)&tx_ptr, 0u) == MINI_OS_OK && tx_ptr == (uint8_t*)s_mbox->buf_base && mini_os_mbox_get_state(s_mbox, &st) == MINI_OS_OK && st == MINI_OS_MBOX_STATE_FILLING);

    memset(tx_ptr, 0x55, 64u);
    tx_ptr[0] = 0x42u;
    tx_ptr[63] = 0x99u;

    /* Post directed specifically to rx_target: sender immediately loses ownership */
    CHECK("mbox_post seals parcel and revokes sender's own post/release rights",
          mini_os_mbox_post(s_mbox, 64u, rx_target) == MINI_OS_OK && mini_os_mbox_post(s_mbox, 64u, rx_target) == MINI_OS_ERR_PERM && mini_os_mbox_release(s_mbox) == MINI_OS_ERR_PERM);

    /* Another authorized reader cannot steal a parcel addressed to rx_target */
    s_worker_err = MINI_OS_OK;
    rx_other = mini_os_thread_create("mb_oth", 512u, 6u, mbox_other_reader, NULL);
    (void)mini_os_permission_add(&s_mbox->obj, rx_other, MINI_OS_PERM_READ);
    (void)mini_os_thread_set_priority(rx_other, 3u);
    (void)mini_os_semaphore_take(s_mbox_done, 100u);
    CHECK("non-target reader cannot claim parcel addressed to rx_target", s_worker_err == MINI_OS_ERR_AGAIN);

    /* Now let rx_target run and claim + release the zero-copy parcel */
    (void)mini_os_thread_set_priority(rx_target, 3u);
    (void)mini_os_semaphore_take(s_mbox_done, 100u);
    CHECK("target receiver claims zero-copy pointer (0 memcpy) and releases back to FREE",
          s_mbox_rx_ok == 1 && s_claimed_ptr == s_mbox->buf_base && s_claimed_len == 64u && mini_os_mbox_get_state(s_mbox, &st) == MINI_OS_OK && st == MINI_OS_MBOX_STATE_FREE);

    /* Test read-only receiver casting away const and mutating buffer -> caught on release()! */
    (void)mini_os_mbox_acquire_send(s_mbox, (void**)&tx_ptr, 0u);
    tx_ptr[0] = 0xAAu;
    (void)mini_os_mbox_post(s_mbox, 16u, NULL);
    CHECK("claim succeeds before naughty const-cast write", mini_os_mbox_claim(s_mbox, (const void**)&ro_ptr, &rx_len, 0u) == MINI_OS_OK && ro_ptr == (const uint8_t*)s_mbox->buf_base && rx_len == 16u);

    /* Illegally mutate read-only buffer via cast! */
    ((uint8_t*)(uintptr_t)ro_ptr)[0] ^= 0x01u;
    CHECK("mbox_release catches read-only const-cast tampering with ERR_CORRUPT & locks mbox", mini_os_mbox_release(s_mbox) == MINI_OS_ERR_CORRUPT && mini_os_mbox_acquire_send(s_mbox, (void**)&tx_ptr, 0u) == MINI_OS_ERR_CORRUPT &&
                                                                                                   mini_os_mbox_recover(s_mbox) == MINI_OS_OK && mini_os_mbox_acquire_send(s_mbox, (void**)&tx_ptr, 0u) == MINI_OS_OK &&
                                                                                                   mini_os_mbox_release(s_mbox) == MINI_OS_OK);

    CHECK("mbox delete succeeds cleanly once returned to FREE", mini_os_mbox_delete(s_mbox) == MINI_OS_OK);
    (void)mini_os_semaphore_delete(s_mbox_done);
    (void)mini_os_permission_set_verify_hook(NULL, NULL);
}

static void reap_timer_cb(void* arg)
{
    (void)mini_os_semaphore_give_isr((mini_os_semaphore_t*)arg);
    (void)mini_os_schedule_yield_isr();
}

void t08_permission_and_ipc(void)
{
    size_t               heap0 = mini_os_heap_free_space();
    mini_os_semaphore_t* reap_sem;
    mini_os_timer_t*     reap_tmr;

    test_permission_on_existing_primitives();
    test_topic_pubsub_and_tamper_hook();
    test_zero_copy_mbox_and_ownership();

    /* Block on an event-driven one-shot timer semaphore so idle reaps exited worker TCBs */
    reap_sem = mini_os_binary_semaphore_create("reap_s");
    reap_tmr = mini_os_timer_create("reap_t", reap_timer_cb, reap_sem, 2u, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
    (void)mini_os_timer_start(reap_tmr);
    (void)mini_os_semaphore_take(reap_sem, 50u);
    (void)mini_os_timer_delete(reap_tmr);
    (void)mini_os_semaphore_delete(reap_sem);

    CHECK("phase 08 zero net kernel heap leak across permission, topic, and mbox", mini_os_heap_free_space() == heap0);
}

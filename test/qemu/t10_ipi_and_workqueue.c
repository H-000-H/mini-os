/* Phase 10 tests: SMP IPI mailbox (enum/bitmap/payload) & per-core lock-free workqueue. */
#include "tst.h"

#define WQ_BATCH_N 16u

static uint32_t           s_ipi_hits = 0u;
static mini_os_ipi_op_t   s_ipi_last_op = MINI_OS_IPI_OP_NONE;
static void*              s_ipi_last_data = MINI_OS_NULL;
static mini_os_ipi_msg_t  s_ipi_m1;
static mini_os_ipi_msg_t  s_ipi_m2;

static void ipi_user_handler(mini_os_ipi_op_t op, void* data)
{
    s_ipi_hits++;
    s_ipi_last_op = op;
    s_ipi_last_data = data;
}

static void ipi_msg_cb(mini_os_ipi_op_t op, void* data)
{
    (void)op;
    s_ipi_hits++;
    s_ipi_last_data = data;
}

static uint32_t            s_wq_log[64];
static volatile uint32_t   s_wq_log_len = 0u;
static mini_os_semaphore_t s_wq_done_sem;
static mini_os_work_t      s_wq_nodes[WQ_BATCH_N];
static mini_os_work_t      s_wq_p_low;
static mini_os_work_t      s_wq_p_mid;
static mini_os_work_t      s_wq_p_clamp;
static mini_os_work_t      s_wq_self;
static mini_os_work_t      s_wq_peer;
static mini_os_work_t      s_wq_urgent;
static mini_os_work_t      s_wq_unbound;
static mini_os_work_t      s_wq_ipi_work;
static mini_os_work_handle_t s_wq_self_h = MINI_OS_NULL;
static mini_os_work_handle_t s_wq_peer_h = MINI_OS_NULL;
static mini_os_work_handle_t s_wq_urgent_h = MINI_OS_NULL;
static uint32_t              s_wq_rerun_once = 0u;

static void wq_record_cb(void* arg)
{
    uint32_t tag = (uint32_t)(uintptr_t)arg;

    if (s_wq_log_len < 64u)
        s_wq_log[s_wq_log_len] = tag;
    s_wq_log_len++;
}

static void wq_done_cb(void* arg)
{
    wq_record_cb(arg);
    (void)mini_os_semaphore_give(&s_wq_done_sem);
}

static void wq_rerun_cb(void* arg)
{
    (void)arg;
    wq_record_cb((void*)(uintptr_t)100u);
    if (s_wq_rerun_once == 0u)
    {
        s_wq_rerun_once = 1u;
        (void)mini_os_work_submit(s_wq_peer_h);
        (void)mini_os_work_submit(s_wq_self_h);
        (void)mini_os_work_submit(s_wq_self_h); /* coalesced into single RERUN */
        (void)mini_os_work_submit(s_wq_urgent_h);
    }
    else
    {
        (void)mini_os_semaphore_give(&s_wq_done_sem);
    }
}

void t10_ipi_and_workqueue(void)
{
    const mini_os_ipi_mailbox_t* mbox;
    uint32_t                     i;
    size_t                       heap_before;
    mini_os_err_t                err;

    /* --- 1. IPI Mailbox (enum + atomic bitmap + MPSC payload) --- */
    CHECK("ipi rejects invalid core and OP_NONE",
          mini_os_ipi_send(MINI_OS_CPU_NUM, MINI_OS_IPI_OP_RESCHED) == MINI_OS_ERR_INVAL &&
              mini_os_ipi_send(0u, MINI_OS_IPI_OP_NONE) == MINI_OS_ERR_INVAL &&
              mini_os_ipi_send_msg(0u, MINI_OS_NULL, MINI_OS_FALSE) == MINI_OS_ERR_INVAL &&
              mini_os_ipi_set_handler(MINI_OS_IPI_OP_NONE, ipi_user_handler) == MINI_OS_ERR_INVAL);

    s_ipi_hits = 0u;
    s_ipi_last_op = MINI_OS_IPI_OP_NONE;
    s_ipi_last_data = MINI_OS_NULL;
    CHECK("ipi register USER handler",
          mini_os_ipi_set_handler(MINI_OS_IPI_OP_USER, ipi_user_handler) == MINI_OS_OK &&
              mini_os_ipi_set_handler((mini_os_ipi_op_t)(MINI_OS_IPI_OP_USER + 1u), ipi_user_handler) == MINI_OS_OK);

    err = mini_os_ipi_send(0u, MINI_OS_IPI_OP_USER);
    mbox = mini_os_ipi_mailbox_get(0u);
    CHECK("ipi bitmap-only send invokes handler and drains mask",
          err == MINI_OS_OK && s_ipi_hits == 1u && s_ipi_last_op == MINI_OS_IPI_OP_USER &&
              s_ipi_last_data == MINI_OS_NULL && mbox != MINI_OS_NULL &&
              MINI_OS_ATOMIC_LOAD(&mbox->pending_mask, MINI_OS_ACQUIRE) == 0u);

    s_ipi_m1.op = MINI_OS_IPI_OP_CALL;
    s_ipi_m1.fn = ipi_msg_cb;
    s_ipi_m1.data = (void*)(uintptr_t)0xCAFEu;
    err = mini_os_ipi_send_msg(0u, &s_ipi_m1, MINI_OS_TRUE);
    CHECK("ipi payload msg with explicit fn sets done=1",
          err == MINI_OS_OK && s_ipi_hits == 2u && s_ipi_last_data == (void*)(uintptr_t)0xCAFEu &&
              MINI_OS_ATOMIC_LOAD(&s_ipi_m1.done, MINI_OS_ACQUIRE) == 1u);

    s_ipi_m2.op = (mini_os_ipi_op_t)(MINI_OS_IPI_OP_USER + 1u);
    s_ipi_m2.fn = MINI_OS_NULL; /* fallback to registered op handler */
    s_ipi_m2.data = (void*)(uintptr_t)0xBEEFu;
    err = mini_os_ipi_send_msg(0u, &s_ipi_m2, MINI_OS_TRUE);
    CHECK("ipi payload msg with fn=NULL uses registered op handler",
          err == MINI_OS_OK && s_ipi_hits == 3u && s_ipi_last_op == (mini_os_ipi_op_t)(MINI_OS_IPI_OP_USER + 1u) &&
              s_ipi_last_data == (void*)(uintptr_t)0xBEEFu &&
              MINI_OS_ATOMIC_LOAD(&s_ipi_m2.done, MINI_OS_ACQUIRE) == 1u);

    /* --- 2. Per-core Lock-Free Bottom-Half Workqueue --- */
    CHECK("workqueue rejects NULL/unbound args",
          mini_os_work_bind(MINI_OS_NULL, wq_record_cb, MINI_OS_NULL, 0u) == MINI_OS_NULL &&
              mini_os_work_bind(&s_wq_unbound, MINI_OS_NULL, MINI_OS_NULL, 0u) == MINI_OS_NULL &&
              mini_os_work_submit(MINI_OS_NULL) == MINI_OS_ERR_INVAL &&
              mini_os_work_submit(&s_wq_unbound.tok) == MINI_OS_ERR_INVAL);

    (void)mini_os_binary_semaphore_create_static("wq_done", &s_wq_done_sem);
    mini_os_workqueue_init();
    CHECK("workqueue init and start succeed",
          mini_os_workqueue_inited() != MINI_OS_FALSE && mini_os_workqueue_start() == MINI_OS_OK);

    /* Measure baseline heap after one-time worker spawn. */
    heap_before = mini_os_heap_free_space();

    /* Burst 16 same-priority items under critical section with duplicate submissions -> strict FIFO once each. */
    s_wq_log_len = 0u;
    {
        mini_os_irq_t irq = mini_os_critical_enter();

        for (i = 0u; i < WQ_BATCH_N; i++)
        {
            mini_os_work_fn_t     fn = (i == WQ_BATCH_N - 1u) ? wq_done_cb : wq_record_cb;
            mini_os_work_handle_t h = mini_os_work_bind(&s_wq_nodes[i], fn, (void*)(uintptr_t)(1000u + i), 0u);

            (void)mini_os_work_submit(h);
            (void)mini_os_work_submit(h); /* deduplicated */
        }
        mini_os_critical_exit(irq);
    }
    err = mini_os_semaphore_take(&s_wq_done_sem, 100u);
    {
        int fifo_ok = (err == MINI_OS_OK && s_wq_log_len == WQ_BATCH_N);

        for (i = 0u; fifo_ok && i < WQ_BATCH_N; i++)
        {
            if (s_wq_log[i] != 1000u + i)
                fifo_ok = 0;
        }
        CHECK("workqueue 16 same-prio burst deduplicates and preserves FIFO", fifo_ok);
    }

    /* Priority CLZ descending order + clamp > HIGHEST. */
    s_wq_log_len = 0u;
    {
        mini_os_work_handle_t h_low = mini_os_work_bind(&s_wq_p_low, wq_done_cb, (void*)(uintptr_t)1u, 0u);
        mini_os_work_handle_t h_mid = mini_os_work_bind(&s_wq_p_mid, wq_record_cb, (void*)(uintptr_t)2u, 3u);
        mini_os_work_handle_t h_clamp = mini_os_work_bind_core(&s_wq_p_clamp, wq_record_cb, (void*)(uintptr_t)9u, 200u, MINI_OS_WORK_CORE_ANY);
        mini_os_irq_t         irq = mini_os_critical_enter();

        (void)mini_os_work_submit(h_low);
        (void)mini_os_work_submit(h_mid);
        (void)mini_os_work_submit(h_clamp);
        mini_os_critical_exit(irq);
    }
    err = mini_os_semaphore_take(&s_wq_done_sem, 100u);
    CHECK("workqueue CLZ descending order clamps overflow prio to HIGHEST",
          err == MINI_OS_OK && s_wq_log_len == 3u && s_wq_log[0] == 9u && s_wq_log[1] == 2u && s_wq_log[2] == 1u);

    /* RERUN coalescing + same-level peer + urgent preemption. */
    s_wq_log_len = 0u;
    s_wq_rerun_once = 0u;
    s_wq_self_h = mini_os_work_bind(&s_wq_self, wq_rerun_cb, MINI_OS_NULL, 2u);
    s_wq_peer_h = mini_os_work_bind(&s_wq_peer, wq_record_cb, (void*)(uintptr_t)202u, 2u);
    s_wq_urgent_h = mini_os_work_bind(&s_wq_urgent, wq_record_cb, (void*)(uintptr_t)999u, (mini_os_uint8_t)MINI_OS_WORK_PRIO_HIGHEST);
    (void)mini_os_work_submit(s_wq_self_h);
    err = mini_os_semaphore_take(&s_wq_done_sem, 100u);
    CHECK("workqueue RERUN coalesces resubmits and honors urgent preemption",
          err == MINI_OS_OK && s_wq_log_len == 4u &&
              s_wq_log[0] == 100u && s_wq_log[1] == 999u && s_wq_log[2] == 202u && s_wq_log[3] == 100u);

    /* Manual poll + IPI_OP_WORK wake. */
    s_wq_log_len = 0u;
    {
        mini_os_work_handle_t hw = mini_os_work_bind_core(&s_wq_ipi_work, wq_done_cb, (void*)(uintptr_t)77u, 1u, 0u);

        (void)mini_os_work_submit_core(hw, 0u);
        mini_os_workqueue_poll();
    }
    err = mini_os_semaphore_take(&s_wq_done_sem, 100u);
    CHECK("workqueue poll + submit_core runs item exactly once",
          err == MINI_OS_OK && s_wq_log_len == 1u && s_wq_log[0] == 77u);
    CHECK("ipi MINI_OS_IPI_OP_WORK wakes local workqueue safely",
          mini_os_ipi_send(0u, MINI_OS_IPI_OP_WORK) == MINI_OS_OK);

    /* --- 3. SMP hardware/port hooks & per-core init --- */
    CHECK("smp online mask marks core 0 online and rejects secondary start on core 0",
          mini_os_smp_is_core_online(0u) != MINI_OS_FALSE && mini_os_smp_is_core_online(MINI_OS_CPU_NUM) == MINI_OS_FALSE &&
              (mini_os_smp_online_mask() & 1u) != 0u && mini_os_schedule_start_secondary() != MINI_OS_OK);

    CHECK("smp built-in TICK and MPU_SYNC IPIs drain cleanly",
          mini_os_ipi_send(0u, MINI_OS_IPI_OP_TICK) == MINI_OS_OK &&
              mini_os_ipi_send(0u, MINI_OS_IPI_OP_MPU_SYNC) == MINI_OS_OK &&
              MINI_OS_ATOMIC_LOAD(&mbox->pending_mask, MINI_OS_ACQUIRE) == 0u);

#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    {
        volatile uint32_t* cpacr = (volatile uint32_t*)0xE000ED88u;
        volatile uint32_t* fpccr = (volatile uint32_t*)0xE000EF34u;
        int                fpu_ok = (((*cpacr >> 20) & 0xFu) == 0xFu);

#if MINI_OS_SMP
        if ((*fpccr & (1u << 30)) != 0u) /* FPCCR.LSPEN must be cleared under SMP */
            fpu_ok = 0;
#else
        (void)fpccr;
#endif
        mini_os_fpu_sync();
        CHECK("port fpu init enables CP10/CP11 and configures SMP-safe FPCCR", fpu_ok);
    }
#endif

#if MINI_OS_MPU
    CHECK("per-core mpu reports ready for active core 0",
          mini_os_mpu_is_ready_core(0u) != MINI_OS_FALSE && mini_os_mpu_is_ready_core(MINI_OS_CPU_NUM) == MINI_OS_FALSE);
#endif

#if MINI_OS_STACK_OVERFLOW_CHECK
    {
        volatile mini_os_uint32_t oob_sentinel = 0u;

        mini_os_port_msp_sentinel_register(MINI_OS_CPU_NUM, &oob_sentinel);
        mini_os_stack_overflow_check();
        CHECK("per-core MSP sentinel check passes and ignores OOB core index", oob_sentinel == 0u);
    }
#endif

    (void)mini_os_semaphore_delete_static(&s_wq_done_sem);
    CHECK("phase 10 zero net kernel heap leak across IPI & workqueue bursts",
          mini_os_heap_free_space() == heap_before);
}

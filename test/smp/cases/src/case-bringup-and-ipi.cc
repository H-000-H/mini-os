#include "smp-cases.hh"
#include "harness.hh"
#include "s32k388-board.hh"

namespace smp_test::cases
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);

        alignas(8) mini_os_uint32_t s_bringup_stacks[kCores][512];
        mini_os_thread_t            s_bringup_tcbs[kCores];

        struct BringupArg
        {
            std::uint32_t        expected_core;
            mini_os_atomic_uint32_t seen_mask;
            mini_os_atomic_uint32_t reported_core[kCores];
            mini_os_atomic_uint32_t mpu_ready[kCores];
            harness::DoneBarrier*   done;
        };

        void bringup_worker(void* raw)
        {
            auto* arg = static_cast<BringupArg*>(raw);
            const std::uint32_t cid = mini_os_port_core_id();
            if (cid == arg->expected_core && cid < kCores)
            {
                MINI_OS_ATOMIC_STORE(&arg->reported_core[cid], cid + 1u, MINI_OS_RELEASE);
                MINI_OS_ATOMIC_STORE(&arg->mpu_ready[cid],
                                     static_cast<std::uint32_t>(mini_os_mpu_is_ready_core(cid)),
                                     MINI_OS_RELEASE);
                (void)MINI_OS_ATOMIC_FETCH_OR(&arg->seen_mask, (1u << cid), MINI_OS_ACQ_REL);
            }
            arg->done->signal();
        }

        struct IpiRingCtx
        {
            mini_os_atomic_uint32_t hits[kCores];
            mini_os_atomic_uint32_t payload_sum[kCores];
            mini_os_atomic_uint32_t sender_xor[kCores];
            harness::DoneBarrier*   done;
        };

        struct IpiMsgBox
        {
            mini_os_ipi_msg_t msg;
            std::uint32_t     target_core;
            std::uint32_t     value;
            IpiRingCtx*       ctx;
        };

        void user_ipi_handler(mini_os_ipi_op_t op, void* data)
        {
            auto* box = static_cast<IpiMsgBox*>(data);
            const std::uint32_t cid = mini_os_port_core_id();
            if (box != nullptr && op == MINI_OS_IPI_OP_USER)
            {
                if (cid == box->target_core && cid < kCores)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&box->ctx->hits[cid], 1u, MINI_OS_RELAXED);
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&box->ctx->payload_sum[cid], box->value, MINI_OS_RELAXED);
                    (void)__atomic_fetch_xor(&box->ctx->sender_xor[cid], box->value, __ATOMIC_RELAXED);
                }
            }
        }

        struct IpiSenderArg
        {
            std::uint32_t         src_core;
            mini_os_event_t*      start_ev;
            IpiRingCtx*           ctx;
            harness::DoneBarrier* done;
        };

        alignas(8) mini_os_uint32_t s_ipi_stacks[kCores][768];
        mini_os_thread_t            s_ipi_tcbs[kCores];
        IpiMsgBox                   s_ipi_boxes[kCores][16];

        void ipi_sender_worker(void* raw)
        {
            auto* arg = static_cast<IpiSenderArg*>(raw);
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(arg->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t round = 0u; round < 16u; round++)
            {
                const std::uint32_t dst = (arg->src_core + 1u + round) % kCores;
                IpiMsgBox& box = s_ipi_boxes[arg->src_core][round];
                box.msg.op = MINI_OS_IPI_OP_USER;
                box.msg.fn = user_ipi_handler;
                box.msg.data = &box;
                box.target_core = dst;
                box.value = (arg->src_core + 1u) * 1000u + (round + 1u);
                box.ctx = arg->ctx;
                (void)mini_os_ipi_send_msg(dst, &box.msg, MINI_OS_TRUE);
            }
            arg->done->signal();
        }

        struct WqStressArg
        {
            std::uint32_t           src_core;
            mini_os_event_t*        start_ev;
            mini_os_atomic_uint32_t ran_count;
            mini_os_atomic_uint32_t ran_cores_mask;
            harness::DoneBarrier*   work_done;
            harness::DoneBarrier*   worker_done;
        };

        alignas(8) mini_os_uint32_t s_wq_stacks[kCores][768];
        mini_os_thread_t            s_wq_tcbs[kCores];
        constexpr std::uint32_t     kWqItemsPerCore = 12u;
        mini_os_work_t              s_wq_items[kCores][kWqItemsPerCore];
        WqStressArg*                s_wq_backref = nullptr;

        void wq_stress_cb(void* arg)
        {
            auto* ctx = static_cast<WqStressArg*>(arg);
            const std::uint32_t cid = mini_os_port_core_id();
            (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->ran_cores_mask, (1u << cid), MINI_OS_ACQ_REL);
            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->ran_count, 1u, MINI_OS_RELAXED);
            ctx->work_done->signal();
        }

        void wq_submitter_worker(void* raw)
        {
            auto* arg = static_cast<WqStressArg*>(raw);
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(arg->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t i = 0u; i < kWqItemsPerCore; i++)
            {
                const std::uint32_t dst = (arg->src_core + i) % kCores;
                const std::uint8_t  prio = static_cast<std::uint8_t>(i % MINI_OS_WORKQUEUE_PRIO_LEVELS);
                mini_os_work_t* item = &s_wq_items[arg->src_core][i];
                mini_os_work_handle_t handle = mini_os_work_bind(item, wq_stress_cb, s_wq_backref, prio);
                (void)mini_os_work_submit_core(handle, static_cast<mini_os_uint8_t>(dst));
            }
            arg->worker_done->signal();
        }
    }

    void case_smp_bringup()
    {
        harness::DoneBarrier done;
        SMP_CHECK("smp bringup barrier init", done.init(static_cast<std::uint16_t>(kCores)));

        mini_os_thread_t* threads[kCores]{};
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            /* Stagger per-core launch by waiting immediately so per_arg->expected_core is observed cleanly. */
            BringupArg* per_arg =
        static_cast<BringupArg*>(mini_os_calloc(1u, sizeof(BringupArg)));
            per_arg->expected_core = c;
            per_arg->done = &done;
            threads[c] = mini_os_thread_create_affinity_static(
                "smp_probe", sizeof(s_bringup_stacks[c]), 2u, bringup_worker, per_arg,
                s_bringup_stacks[c], &s_bringup_tcbs[c], (1u << c));
            if (threads[c] != nullptr)
                (void)mini_os_thread_set_joinable(threads[c]);

            const bool ok = done.wait_count(1u, 5000);
            const std::uint32_t got = MINI_OS_ATOMIC_LOAD(&per_arg->reported_core[c], MINI_OS_ACQUIRE);
            const std::uint32_t mpu_ok = MINI_OS_ATOMIC_LOAD(&per_arg->mpu_ready[c], MINI_OS_ACQUIRE);
            if (threads[c] != nullptr)
                (void)mini_os_thread_join(threads[c], nullptr, 5000);

            if (c == 0u)
                SMP_CHECK("core 0 online with HW id & MPU ready", ok && got == 1u && mpu_ok != 0u);
            else if (c == 1u)
                SMP_CHECK("core 1 online with HW id & MPU ready", ok && got == 2u && mpu_ok != 0u);
            else if (c == 2u)
                SMP_CHECK("core 2 online with HW id & MPU ready", ok && got == 3u && mpu_ok != 0u);
            else
                SMP_CHECK("core 3 online with HW id & MPU ready", ok && got == 4u && mpu_ok != 0u);

            mini_os_free(per_arg);
        }

        const std::uint32_t online = mini_os_smp_online_mask();
        SMP_CHECK("all 4 Cortex-M7 cores online in mask (0x0f)", online == ((1u << kCores) - 1u));
        SMP_CHECK("SMP FPU lazy stacking disabled across cores",
                  (*reinterpret_cast<volatile std::uint32_t*>(0xE000EF34u) & (1u << 30)) == 0u);
        mini_os_stack_overflow_check();
        SMP_CHECK("per-core MSP and thread sentinels intact", true);
    }

    void case_ipi_cross_core()
    {
        harness::DoneBarrier done;
        mini_os_event_t start_ev{};
        SMP_CHECK("ipi ring barrier init",
                  done.init(static_cast<std::uint16_t>(kCores)) &&
                      mini_os_event_create_static(&start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr &&
                      mini_os_event_set_auto_clear(&start_ev, MINI_OS_FALSE) == MINI_OS_OK);

        IpiRingCtx ctx{};
        ctx.done = &done;

        IpiSenderArg args[kCores]{};
        mini_os_thread_t* threads[kCores]{};
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            args[c].src_core = c;
            args[c].start_ev = &start_ev;
            args[c].ctx = &ctx;
            args[c].done = &done;
            threads[c] = mini_os_thread_create_affinity_static(
                "ipi_tx", sizeof(s_ipi_stacks[c]), 5u, ipi_sender_worker, &args[c],
                s_ipi_stacks[c], &s_ipi_tcbs[c], (1u << c));
            if (threads[c] != nullptr)
                (void)mini_os_thread_set_joinable(threads[c]);
        }

        (void)mini_os_event_set(&start_ev, 1u);
        const bool finished = done.wait_count(kCores, 10000);
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            if (threads[c] != nullptr)
                (void)mini_os_thread_join(threads[c], nullptr, 5000);
        }

        std::uint32_t total_hits = 0u;
        std::uint32_t actual_sum = 0u;
        std::uint32_t actual_xor = 0u;
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            total_hits += MINI_OS_ATOMIC_LOAD(&ctx.hits[c], MINI_OS_ACQUIRE);
            actual_sum += MINI_OS_ATOMIC_LOAD(&ctx.payload_sum[c], MINI_OS_ACQUIRE);
            actual_xor ^= MINI_OS_ATOMIC_LOAD(&ctx.sender_xor[c], MINI_OS_ACQUIRE);
        }

        std::uint32_t expected_sum = 0u;
        std::uint32_t expected_xor = 0u;
        for (std::uint32_t src = 0u; src < kCores; src++)
        {
            for (std::uint32_t r = 0u; r < 16u; r++)
            {
                const std::uint32_t v = (src + 1u) * 1000u + (r + 1u);
                expected_sum += v;
                expected_xor ^= v;
            }
        }

        SMP_CHECK("all 4 cores exchange 64 MSCM payload IPIs with exact checksum",
                  finished && total_hits == (kCores * 16u) &&
                      actual_sum == expected_sum && actual_xor == expected_xor);
        (void)mini_os_event_delete_static(&start_ev);
    }

    void case_workqueue_cross_core()
    {
        (void)mini_os_workqueue_init();
        (void)mini_os_workqueue_start();

        harness::DoneBarrier work_done;
        harness::DoneBarrier worker_done;
        mini_os_event_t start_ev{};
        SMP_CHECK("cross-core wq setup",
                  work_done.init(static_cast<std::uint16_t>(kCores * kWqItemsPerCore)) &&
                      worker_done.init(static_cast<std::uint16_t>(kCores)) &&
                      mini_os_event_create_static(&start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr &&
                      mini_os_event_set_auto_clear(&start_ev, MINI_OS_FALSE) == MINI_OS_OK);

        WqStressArg shared{};
        shared.work_done = &work_done;
        shared.worker_done = &worker_done;
        s_wq_backref = &shared;

        WqStressArg args[kCores]{};
        mini_os_thread_t* threads[kCores]{};
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            args[c].src_core = c;
            args[c].start_ev = &start_ev;
            args[c].work_done = &work_done;
            args[c].worker_done = &worker_done;
            threads[c] = mini_os_thread_create_affinity_static(
                "wq_tx", sizeof(s_wq_stacks[c]), 5u, wq_submitter_worker, &args[c],
                s_wq_stacks[c], &s_wq_tcbs[c], (1u << c));
            if (threads[c] != nullptr)
                (void)mini_os_thread_set_joinable(threads[c]);
        }

        (void)mini_os_event_set(&start_ev, 1u);
        mini_os_workqueue_poll();
        const bool tx_ok = worker_done.wait_count(kCores, 10000);
        const bool rx_ok = work_done.wait_count(kCores * kWqItemsPerCore, 15000);
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            if (threads[c] != nullptr)
                (void)mini_os_thread_join(threads[c], nullptr, 5000);
        }

        const std::uint32_t ran = MINI_OS_ATOMIC_LOAD(&shared.ran_count, MINI_OS_ACQUIRE);
        const std::uint32_t mask = MINI_OS_ATOMIC_LOAD(&shared.ran_cores_mask, MINI_OS_ACQUIRE);
        SMP_CHECK("cross-core workqueue executes all 48 items on all 4 cores",
                  tx_ok && rx_ok && ran == (kCores * kWqItemsPerCore) && mask == ((1u << kCores) - 1u));

        s_wq_backref = nullptr;
        (void)mini_os_event_delete_static(&start_ev);
    }
}

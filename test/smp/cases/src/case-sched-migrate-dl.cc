#include "smp-cases.hh"
#include "harness.hh"
#include "s32k388-board.hh"

namespace smp_test::cases
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);

        /* --- Subtest A: 20 unpinned threads (pick_core + idle_pull spread) --- */
        constexpr std::uint32_t kPoolThreads = 20u;
        alignas(8) mini_os_uint32_t s_pool_stacks[kPoolThreads][640];
        mini_os_thread_t            s_pool_tcbs[kPoolThreads];

        struct PullPoolCtx
        {
            mini_os_event_t         start_ev{};
            harness::DoneBarrier    done{};
            mini_os_atomic_uint32_t active_cores{0u};
            mini_os_atomic_uint32_t work_sum{0u};
        };

        void pull_pool_worker(void* raw)
        {
            auto* ctx = static_cast<PullPoolCtx*>(raw);
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            std::uint32_t local = 0u;
            for (std::uint32_t r = 0u; r < 80u; r++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);
                for (std::uint32_t spin = 0u; spin < 250u; spin++)
                {
                    local += (spin & 3u);
                    mini_os_pause();
                }
                (void)mini_os_thread_yield();
            }
            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->work_sum, (local > 0u) ? 1u : 0u, MINI_OS_RELAXED);
            ctx->done.signal();
        }

        /* --- Subtest B: Blocked + runnable set_affinity migration ping-pong --- */
        constexpr std::uint32_t kMigHops = 16u;
        alignas(8) mini_os_uint32_t s_mig_stacks[2][768];
        mini_os_thread_t            s_mig_tcbs[2];

        struct MigCtx
        {
            mini_os_semaphore_t     go_sem{};
            mini_os_semaphore_t     ack_sem{};
            mini_os_semaphore_t     live_hit_sem{};
            mini_os_atomic_uint32_t expected_core{0u};
            mini_os_atomic_uint32_t mismatches{0u};
            mini_os_atomic_uint32_t fpu_errors{0u};
            mini_os_atomic_uint32_t live_target_core{3u};
            mini_os_atomic_uint32_t live_stop{0u};
            mini_os_atomic_uint32_t live_signaled{0u};
        };

        void mig_blocked_worker(void* raw)
        {
            auto* ctx = static_cast<MigCtx*>(raw);
            volatile double acc = 1.5;

            for (std::uint32_t hop = 0u; hop < kMigHops; hop++)
            {
                if (mini_os_semaphore_take(&ctx->go_sem, 10000) != MINI_OS_OK)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mismatches, 1u, MINI_OS_RELAXED);
                    break;
                }
                const std::uint32_t want = MINI_OS_ATOMIC_LOAD(&ctx->expected_core, MINI_OS_ACQUIRE);
                const std::uint32_t got = mini_os_port_core_id();
                if (got != want)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mismatches, 1u, MINI_OS_RELAXED);

                acc += 0.25;
                (void)mini_os_semaphore_give(&ctx->ack_sem);
            }

            const double expected = 1.5 + static_cast<double>(kMigHops) * 0.25;
            const double diff = (acc > expected) ? (acc - expected) : (expected - acc);
            if (diff > 1e-6)
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->fpu_errors, 1u, MINI_OS_RELAXED);
        }

        void mig_live_worker(void* raw)
        {
            auto* ctx = static_cast<MigCtx*>(raw);
            while (MINI_OS_ATOMIC_LOAD(&ctx->live_stop, MINI_OS_ACQUIRE) == 0u)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                const std::uint32_t want = MINI_OS_ATOMIC_LOAD(&ctx->live_target_core, MINI_OS_ACQUIRE);
                if (cid == want && MINI_OS_ATOMIC_EXCHANGE(&ctx->live_signaled, 1u, MINI_OS_ACQ_REL) == 0u)
                    (void)mini_os_semaphore_give(&ctx->live_hit_sem);
                (void)mini_os_thread_yield();
            }
        }

        /* --- Subtest C: Per-core SCHED_DEADLINE CBS admission + multi-core EDF --- */
        constexpr std::uint32_t kDlWorkers = 3u;
        constexpr std::uint32_t kDlJobsPerWorker = 6u;
        alignas(8) mini_os_uint32_t s_dl_stacks[4][768];
        mini_os_thread_t            s_dl_tcbs[4];

        struct DlWorkerCtx
        {
            std::uint32_t           expected_core;
            harness::DoneBarrier*   done;
            mini_os_atomic_uint32_t ran_jobs{0u};
            mini_os_atomic_uint32_t core_mismatch{0u};
        };

        void dl_periodic_worker(void* raw)
        {
            auto* ctx = static_cast<DlWorkerCtx*>(raw);
            for (std::uint32_t j = 0u; j < kDlJobsPerWorker; j++)
            {
                if (mini_os_port_core_id() != ctx->expected_core)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->core_mismatch, 1u, MINI_OS_RELAXED);
                volatile std::uint32_t work = 0u;
                for (std::uint32_t i = 0u; i < 64u; i++)
                    work += i;
                (void)work;
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->ran_jobs, 1u, MINI_OS_RELAXED);
                (void)mini_os_deadline_job_finish();
            }
            ctx->done->signal();
        }
    }

    void case_sched_migrate_dl()
    {
        /* Subtest A: Unpinned 20-thread pool distributes & steals work across all 4 cores. */
        {
            auto* ctx = static_cast<PullPoolCtx*>(mini_os_calloc(1u, sizeof(PullPoolCtx)));
            SMP_CHECK("sched pool alloc ctx", ctx != nullptr);
            if (ctx != nullptr)
            {
                const bool ok_init =
                    ctx->done.init(static_cast<std::uint16_t>(kPoolThreads)) &&
                    (mini_os_event_create_static(&ctx->start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr) &&
                    (mini_os_event_set_auto_clear(&ctx->start_ev, MINI_OS_FALSE) == MINI_OS_OK);
                mini_os_thread_t* threads[kPoolThreads]{};
                for (std::uint32_t i = 0u; i < kPoolThreads; i++)
                {
                    threads[i] = mini_os_thread_create_affinity_static(
                        "pull_w", sizeof(s_pool_stacks[i]), 10u, pull_pool_worker, ctx,
                        s_pool_stacks[i], &s_pool_tcbs[i], MINI_OS_CPU_AFFINITY_ALL);
                    if (threads[i] != nullptr)
                        (void)mini_os_thread_set_joinable(threads[i]);
                }
                (void)mini_os_event_set(&ctx->start_ev, 1u);
                const bool ok_done = ctx->done.wait_count(kPoolThreads, 20000);
                for (std::uint32_t i = 0u; i < kPoolThreads; i++)
                {
                    if (threads[i] != nullptr)
                        (void)mini_os_thread_join(threads[i], nullptr, 5000);
                }
                const std::uint32_t cores_hit = MINI_OS_ATOMIC_LOAD(&ctx->active_cores, MINI_OS_ACQUIRE);
                const std::uint32_t work_sum = MINI_OS_ATOMIC_LOAD(&ctx->work_sum, MINI_OS_ACQUIRE);
                SMP_CHECK("20 unpinned threads saturate & idle-pull across all 4 cores",
                          ok_init && ok_done && work_sum == kPoolThreads &&
                              cores_hit == ((1u << kCores) - 1u));
                (void)mini_os_event_delete_static(&ctx->start_ev);
                ctx->done.~DoneBarrier();
                (void)mini_os_free(ctx);
            }
        }

        /* Subtest B: Blocked and live runnable set_affinity ping-pong across cores 0..3. */
        {
            MigCtx ctx{};
            const bool init_ok =
                (mini_os_semaphore_create_static("mig_go", 1u, 0u, &ctx.go_sem) != nullptr) &&
                (mini_os_semaphore_create_static("mig_ack", 1u, 0u, &ctx.ack_sem) != nullptr) &&
                (mini_os_semaphore_create_static("mig_hit", 1u, 0u, &ctx.live_hit_sem) != nullptr);

            mini_os_thread_t* mig_th = mini_os_thread_create_affinity_static(
                "mig_b", sizeof(s_mig_stacks[0]), 4u, mig_blocked_worker, &ctx,
                s_mig_stacks[0], &s_mig_tcbs[0], (1u << 0));
            mini_os_thread_t* live_th = mini_os_thread_create_affinity_static(
                "mig_r", sizeof(s_mig_stacks[1]), 9u, mig_live_worker, &ctx,
                s_mig_stacks[1], &s_mig_tcbs[1], (1u << 1));
            if (mig_th != nullptr)
                (void)mini_os_thread_set_joinable(mig_th);
            if (live_th != nullptr)
                (void)mini_os_thread_set_joinable(live_th);

            bool aff_ok = init_ok && (mig_th != nullptr) && (live_th != nullptr);
            for (std::uint32_t hop = 0u; hop < kMigHops && aff_ok; hop++)
            {
                const std::uint32_t dst = hop % kCores;
                MINI_OS_ATOMIC_STORE(&ctx.expected_core, dst, MINI_OS_RELEASE);
                if (mini_os_thread_set_affinity(mig_th, (1u << dst)) != MINI_OS_OK)
                    aff_ok = false;

                mini_os_uint32_t got_mask = 0u;
                (void)mini_os_thread_get_affinity(mig_th, &got_mask);
                if (got_mask != (1u << dst))
                    aff_ok = false;

                (void)mini_os_semaphore_give(&ctx.go_sem);
                if (mini_os_semaphore_take(&ctx.ack_sem, 10000) != MINI_OS_OK)
                    aff_ok = false;
            }

            /* Migrate live runnable thread from core 1 to core 3 and await event-driven confirmation. */
            MINI_OS_ATOMIC_STORE(&ctx.live_target_core, 3u, MINI_OS_RELEASE);
            const mini_os_err_t live_err = mini_os_thread_set_affinity(live_th, (1u << 3));
            const bool live_hit = (mini_os_semaphore_take(&ctx.live_hit_sem, 10000) == MINI_OS_OK);
            MINI_OS_ATOMIC_STORE(&ctx.live_stop, 1u, MINI_OS_RELEASE);

            if (mig_th != nullptr)
                (void)mini_os_thread_join(mig_th, nullptr, 5000);
            if (live_th != nullptr)
                (void)mini_os_thread_join(live_th, nullptr, 5000);

            SMP_CHECK("set_affinity migrates blocked & runnable threads across cores 0..3 with FPU intact",
                      aff_ok && (live_err == MINI_OS_OK) && live_hit &&
                          (MINI_OS_ATOMIC_LOAD(&ctx.mismatches, MINI_OS_ACQUIRE) == 0u) &&
                          (MINI_OS_ATOMIC_LOAD(&ctx.fpu_errors, MINI_OS_ACQUIRE) == 0u));

            (void)mini_os_semaphore_delete_static(&ctx.live_hit_sem);
            (void)mini_os_semaphore_delete_static(&ctx.ack_sem);
            (void)mini_os_semaphore_delete_static(&ctx.go_sem);
        }

        /* Subtest C: Per-core SCHED_DEADLINE CBS admission control and EDF job completion. */
        {
            harness::DoneBarrier dl_done;
            SMP_CHECK("dl barrier init", dl_done.init(kDlWorkers));

            DlWorkerCtx dl_ctxs[kDlWorkers]{};
            dl_ctxs[0].expected_core = 1u;
            dl_ctxs[0].done = &dl_done;
            dl_ctxs[1].expected_core = 2u;
            dl_ctxs[1].done = &dl_done;
            dl_ctxs[2].expected_core = 2u;
            dl_ctxs[2].done = &dl_done;

            /* Core 1: admit 15/20 = 75%. Second task 5/10 = 50% on Core 1 -> must fail admission. */
            mini_os_thread_t* dl0 = mini_os_deadline_thread_create_affinity_static(
                "dl_c1", sizeof(s_dl_stacks[0]), 20, 20, 15, dl_periodic_worker, &dl_ctxs[0],
                s_dl_stacks[0], &s_dl_tcbs[0], (1u << 1));
            mini_os_thread_t* dl_reject = mini_os_deadline_thread_create_affinity_static(
                "dl_rej", sizeof(s_dl_stacks[3]), 10, 10, 5, dl_periodic_worker, &dl_ctxs[1],
                s_dl_stacks[3], &s_dl_tcbs[3], (1u << 1));
            /* Core 2: admit 5/10 (50%) + 2/8 (25%) = 75% on Core 2 cleanly in parallel. */
            mini_os_thread_t* dl1 = mini_os_deadline_thread_create_affinity_static(
                "dl_c2a", sizeof(s_dl_stacks[1]), 10, 10, 5, dl_periodic_worker, &dl_ctxs[1],
                s_dl_stacks[1], &s_dl_tcbs[1], (1u << 2));
            mini_os_thread_t* dl2 = mini_os_deadline_thread_create_affinity_static(
                "dl_c2b", sizeof(s_dl_stacks[2]), 8, 8, 2, dl_periodic_worker, &dl_ctxs[2],
                s_dl_stacks[2], &s_dl_tcbs[2], (1u << 2));

            if (dl0 != nullptr)
                (void)mini_os_thread_set_joinable(dl0);
            if (dl1 != nullptr)
                (void)mini_os_thread_set_joinable(dl1);
            if (dl2 != nullptr)
                (void)mini_os_thread_set_joinable(dl2);

            const bool dl_ok = dl_done.wait_count(kDlWorkers, 15000);
            if (dl0 != nullptr)
                (void)mini_os_thread_join(dl0, nullptr, 5000);
            if (dl1 != nullptr)
                (void)mini_os_thread_join(dl1, nullptr, 5000);
            if (dl2 != nullptr)
                (void)mini_os_thread_join(dl2, nullptr, 5000);

            mini_os_uint32_t fin0 = 0u, fin1 = 0u, fin2 = 0u;
            mini_os_uint32_t miss0 = 99u, miss1 = 99u, miss2 = 99u;
            if (dl0 != nullptr)
            {
                (void)mini_os_thread_get_dl_finish_count(dl0, &fin0);
                (void)mini_os_thread_get_dl_miss_count(dl0, &miss0);
            }
            if (dl1 != nullptr)
            {
                (void)mini_os_thread_get_dl_finish_count(dl1, &fin1);
                (void)mini_os_thread_get_dl_miss_count(dl1, &miss1);
            }
            if (dl2 != nullptr)
            {
                (void)mini_os_thread_get_dl_finish_count(dl2, &fin2);
                (void)mini_os_thread_get_dl_miss_count(dl2, &miss2);
            }

            SMP_CHECK("per-core SCHED_DEADLINE enforces isolated CBS admission and zero-miss EDF execution",
                      dl0 != nullptr && dl_reject == nullptr && dl1 != nullptr && dl2 != nullptr &&
                          dl_ok &&
                          fin0 == kDlJobsPerWorker && fin1 == kDlJobsPerWorker && fin2 == kDlJobsPerWorker &&
                          miss0 == 0u && miss1 == 0u && miss2 == 0u &&
                          MINI_OS_ATOMIC_LOAD(&dl_ctxs[0].core_mismatch, MINI_OS_ACQUIRE) == 0u &&
                          MINI_OS_ATOMIC_LOAD(&dl_ctxs[1].core_mismatch, MINI_OS_ACQUIRE) == 0u &&
                          MINI_OS_ATOMIC_LOAD(&dl_ctxs[2].core_mismatch, MINI_OS_ACQUIRE) == 0u);
        }

        /* Subtest D: SMP enables uniform default time-slicing automatically across priorities. */
        {
            alignas(8) static mini_os_uint32_t s_rr_stacks[2][512];
            static mini_os_thread_t            s_rr_tcbs[2];

            struct RrCtx
            {
                mini_os_atomic_uint32_t stop{0u};
                mini_os_atomic_uint32_t cnt_a{0u};
                mini_os_atomic_uint32_t cnt_b{0u};
            } rr_ctx{};

            struct RrArg
            {
                RrCtx*                   ctx;
                mini_os_atomic_uint32_t* counter;
            };

            auto rr_worker = [](void* raw)
            {
                auto* arg = static_cast<RrArg*>(raw);
                while (MINI_OS_ATOMIC_LOAD(&arg->ctx->stop, MINI_OS_ACQUIRE) == 0u)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(arg->counter, 1u, MINI_OS_RELAXED);
                    mini_os_pause();
                }
            };

            RrArg arg_a{&rr_ctx, &rr_ctx.cnt_a};
            RrArg arg_b{&rr_ctx, &rr_ctx.cnt_b};

            mini_os_thread_t* rr_a = mini_os_thread_create_affinity_static(
                "smp_rr_a", sizeof(s_rr_stacks[0]), 7u, rr_worker, &arg_a, s_rr_stacks[0], &s_rr_tcbs[0], (1u << 1));
            mini_os_thread_t* rr_b = mini_os_thread_create_affinity_static(
                "smp_rr_b", sizeof(s_rr_stacks[1]), 7u, rr_worker, &arg_b, s_rr_stacks[1], &s_rr_tcbs[1], (1u << 1));
            RrArg             arg_low{&rr_ctx, &rr_ctx.cnt_a};
            mini_os_thread_t* rr_low = mini_os_thread_create_affinity_static(
                "smp_rr_l", sizeof(s_dl_stacks[3]), 15u,
                [](void* raw)
                {
                    auto* arg = static_cast<RrArg*>(raw);
                    while (MINI_OS_ATOMIC_LOAD(&arg->ctx->stop, MINI_OS_ACQUIRE) == 0u)
                        mini_os_pause();
                },
                &arg_low, s_dl_stacks[3], &s_dl_tcbs[3], (1u << 2));

            mini_os_tick_t ts_a = 0;
            mini_os_tick_t ts_b = 0;
            mini_os_tick_t ts_low = 0;
            mini_os_tick_t ts_idle = -1;
            if (rr_a != nullptr)
            {
                (void)mini_os_thread_set_joinable(rr_a);
                (void)mini_os_thread_get_timeslice(rr_a, &ts_a);
            }
            if (rr_b != nullptr)
            {
                (void)mini_os_thread_set_joinable(rr_b);
                (void)mini_os_thread_get_timeslice(rr_b, &ts_b);
            }
            if (rr_low != nullptr)
            {
                (void)mini_os_thread_set_joinable(rr_low);
                (void)mini_os_thread_get_timeslice(rr_low, &ts_low);
            }
            (void)mini_os_thread_get_timeslice(mini_os_thread_get_idle_handle(), &ts_idle);

            mini_os_semaphore_t wait_sem{};
            (void)mini_os_semaphore_create_static("rr_w", 1u, 0u, &wait_sem);
            (void)mini_os_semaphore_take(&wait_sem, 40);
            MINI_OS_ATOMIC_STORE(&rr_ctx.stop, 1u, MINI_OS_RELEASE);

            if (rr_a != nullptr)
                (void)mini_os_thread_join(rr_a, nullptr, 5000);
            if (rr_b != nullptr)
                (void)mini_os_thread_join(rr_b, nullptr, 5000);
            if (rr_low != nullptr)
                (void)mini_os_thread_join(rr_low, nullptr, 5000);
            (void)mini_os_semaphore_delete_static(&wait_sem);

            const std::uint32_t a_runs = MINI_OS_ATOMIC_LOAD(&rr_ctx.cnt_a, MINI_OS_ACQUIRE);
            const std::uint32_t b_runs = MINI_OS_ATOMIC_LOAD(&rr_ctx.cnt_b, MINI_OS_ACQUIRE);

            SMP_CHECK("SMP enables uniform default timeslice and rotates same-priority peers",
                      MINI_OS_TIME_SLICE == 1 &&
                          MINI_OS_DEFAULT_TIME_SLICE > 0 &&
                          ts_a == static_cast<mini_os_tick_t>(MINI_OS_DEFAULT_TIME_SLICE) &&
                          ts_b == static_cast<mini_os_tick_t>(MINI_OS_DEFAULT_TIME_SLICE) &&
                          ts_low == static_cast<mini_os_tick_t>(MINI_OS_DEFAULT_TIME_SLICE) &&
                          ts_idle == 0 &&
                          a_runs > 0u && b_runs > 0u);
        }
    }
}

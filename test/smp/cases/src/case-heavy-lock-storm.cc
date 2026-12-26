#include "smp-cases.hh"
#include "harness.hh"
#include "s32k388-board.hh"

namespace smp_test::cases
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);
        constexpr std::uint32_t kStormThreads = 32u;
        constexpr std::uint32_t kStormIters = 250u;
        constexpr std::uint32_t kStormLocks = 4u;

        alignas(8) mini_os_uint32_t s_storm_stacks[kStormThreads][768];
        mini_os_thread_t            s_storm_tcbs[kStormThreads];

        struct BankState
        {
            mini_os_mutex_t mtx{};
            std::int64_t    balance_a{100000};
            std::int64_t    balance_b{100000};
            std::uint32_t   ops{0};
        };

        struct StormCtx
        {
            BankState               banks[kStormLocks]{};
            mini_os_event_t         start_ev{};
            harness::DoneBarrier    done{};
            mini_os_atomic_uint32_t active_cores{0u};
            mini_os_atomic_uint32_t alloc_failures{0u};
            mini_os_atomic_uint32_t fpu_errors{0u};
            mini_os_atomic_uint32_t lock_errors{0u};
        };

        struct StormWorkerArg
        {
            StormCtx*     ctx;
            std::uint32_t id;
        };

        void storm_worker(void* raw)
        {
            auto* w = static_cast<StormWorkerArg*>(raw);
            StormCtx* ctx = w->ctx;

            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            volatile float acc = static_cast<float>(w->id + 1u) * 0.25f;
            const float expected_step = 0.5f;

            for (std::uint32_t iter = 0u; iter < kStormIters; iter++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                const std::uint32_t b = (w->id + iter) % kStormLocks;
                const std::int64_t  delta = static_cast<std::int64_t>((iter % 17u) + 1u);

                {
                    harness::MutexGuard guard(&ctx->banks[b].mtx);
                    if (!guard.locked())
                    {
                        (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->lock_errors, 1u, MINI_OS_RELAXED);
                    }
                    else
                    {
                        const std::int64_t sum_before = ctx->banks[b].balance_a + ctx->banks[b].balance_b;
                        if (sum_before != 200000)
                            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->lock_errors, 1u, MINI_OS_RELAXED);
                        ctx->banks[b].balance_a += delta;
                        ctx->banks[b].balance_b -= delta;
                        ctx->banks[b].ops++;
                    }
                }

                /* Interleave dual-lock canonical ordering (low bank index -> high bank index). */
                if ((iter & 7u) == 0u)
                {
                    const std::uint32_t lo = iter % kStormLocks;
                    const std::uint32_t hi = (lo + 1u) % kStormLocks;
                    const std::uint32_t first = (lo < hi) ? lo : hi;
                    const std::uint32_t second = (lo < hi) ? hi : lo;
                    harness::MutexGuard g1(&ctx->banks[first].mtx);
                    harness::MutexGuard g2(&ctx->banks[second].mtx);
                    if (!g1.locked() || !g2.locked())
                    {
                        (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->lock_errors, 1u, MINI_OS_RELAXED);
                    }
                    else
                    {
                        ctx->banks[first].balance_a += 10;
                        ctx->banks[first].balance_b -= 10;
                        ctx->banks[second].balance_a -= 10;
                        ctx->banks[second].balance_b += 10;
                    }
                }

                if ((iter & 3u) == 0u)
                {
                    const std::size_t sz = 24u + ((w->id * 19u + iter) % 240u);
                    auto* buf = static_cast<std::uint8_t*>(mini_os_malloc(sz));
                    if (buf == nullptr)
                    {
                        (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->alloc_failures, 1u, MINI_OS_RELAXED);
                    }
                    else
                    {
                        const std::uint8_t tag = static_cast<std::uint8_t>((w->id ^ iter) & 0xFFu);
                        for (std::size_t k = 0u; k < sz; k++)
                            buf[k] = tag;
                        for (std::size_t k = 0u; k < sz; k++)
                        {
                            if (buf[k] != tag)
                            {
                                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->lock_errors, 1u, MINI_OS_RELAXED);
                                break;
                            }
                        }
                        (void)mini_os_free(buf);
                    }
                }

                acc += expected_step;
                if ((iter & 15u) == 0u)
                    (void)mini_os_thread_yield();
            }

            const float expected_final = static_cast<float>(w->id + 1u) * 0.25f +
                                         static_cast<float>(kStormIters) * expected_step;
            const float diff = (acc > expected_final) ? (acc - expected_final) : (expected_final - acc);
            if (diff > 0.01f)
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->fpu_errors, 1u, MINI_OS_RELAXED);

            ctx->done.signal();
        }

        /* Cross-core PI chain context */
        alignas(8) mini_os_uint32_t s_pi_stacks[4][768];
        mini_os_thread_t            s_pi_tcbs[4];

        struct PiChainCtx
        {
            mini_os_mutex_t*        m1;
            mini_os_mutex_t*        m2;
            mini_os_semaphore_t*    low_locked_m1;
            mini_os_semaphore_t*    mid_locked_m2;
            mini_os_semaphore_t*    release_low;
            mini_os_thread_t*       low_th;
            mini_os_thread_t*       mid_th;
            mini_os_atomic_uint32_t high_prio_observed;
            mini_os_atomic_uint32_t timeout_ret;
            harness::DoneBarrier*   done;
        };

        void pi_low_worker(void* raw)
        {
            auto* ctx = static_cast<PiChainCtx*>(raw);
            (void)mini_os_mutex_lock(ctx->m1, MINI_OS_WAIT_FOREVER);
            (void)mini_os_semaphore_give(ctx->low_locked_m1);
            (void)mini_os_semaphore_take(ctx->release_low, MINI_OS_WAIT_FOREVER);

            mini_os_uint8_t boosted = 99u;
            (void)mini_os_thread_get_priority(mini_os_thread_get_current(), &boosted);
            MINI_OS_ATOMIC_STORE(&ctx->high_prio_observed, boosted, MINI_OS_RELEASE);

            (void)mini_os_mutex_unlock(ctx->m1);
            ctx->done->signal();
        }

        void pi_mid_worker(void* raw)
        {
            auto* ctx = static_cast<PiChainCtx*>(raw);
            (void)mini_os_semaphore_take(ctx->low_locked_m1, MINI_OS_WAIT_FOREVER);
            (void)mini_os_mutex_lock(ctx->m2, MINI_OS_WAIT_FOREVER);
            (void)mini_os_semaphore_give(ctx->mid_locked_m2);

            (void)mini_os_mutex_lock(ctx->m1, MINI_OS_WAIT_FOREVER);
            (void)mini_os_mutex_unlock(ctx->m1);
            (void)mini_os_mutex_unlock(ctx->m2);
            ctx->done->signal();
        }

        void pi_high_worker(void* raw)
        {
            auto* ctx = static_cast<PiChainCtx*>(raw);
            (void)mini_os_semaphore_take(ctx->mid_locked_m2, MINI_OS_WAIT_FOREVER);
            const mini_os_err_t err = mini_os_mutex_lock(ctx->m2, 30);
            MINI_OS_ATOMIC_STORE(&ctx->timeout_ret, static_cast<std::uint32_t>(err), MINI_OS_RELEASE);
            ctx->done->signal();
        }

        /* Cross-core immediate preemption test: READY holder pinned on core 1 behind a timeslice=0 hog. */
        alignas(8) mini_os_uint32_t s_pi_preempt_stacks[3][768];
        mini_os_thread_t            s_pi_preempt_tcbs[3];

        struct PiPreemptCtx
        {
            mini_os_mutex_t         mtx{};
            mini_os_semaphore_t     hog_armed_sem{};
            mini_os_semaphore_t     holder_ready_sem{};
            mini_os_semaphore_t     hog_running_sem{};
            mini_os_atomic_uint32_t stop_hog{0u};
            mini_os_atomic_uint32_t hog_spins{0u};
            mini_os_atomic_uint32_t holder_ran{0u};
            mini_os_atomic_uint32_t boosted_prio{99u};
            mini_os_atomic_uint32_t pre_holder_ran{99u};
            mini_os_atomic_uint32_t pre_spins{0u};
            mini_os_atomic_uint32_t lock_err{999u};
            mini_os_atomic_uint32_t lock_ticks{999u};
            harness::DoneBarrier    done{};
        };

        void pi_preempt_hog_worker(void* raw)
        {
            auto* ctx = static_cast<PiPreemptCtx*>(raw);
            (void)mini_os_thread_set_timeslice(mini_os_thread_get_current(), 0u);
            (void)mini_os_semaphore_give(&ctx->hog_armed_sem);
            (void)mini_os_semaphore_take(&ctx->holder_ready_sem, MINI_OS_WAIT_FOREVER);

            /* Holder is now READY at prio 14 underneath us (prio 10, timeslice 0) on core 1. */
            (void)mini_os_semaphore_give(&ctx->hog_running_sem);
            while (MINI_OS_ATOMIC_LOAD(&ctx->stop_hog, MINI_OS_ACQUIRE) == 0u)
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->hog_spins, 1u, MINI_OS_RELAXED);

            ctx->done.signal();
        }

        void pi_preempt_holder_worker(void* raw)
        {
            auto* ctx = static_cast<PiPreemptCtx*>(raw);
            (void)mini_os_mutex_lock(&ctx->mtx, MINI_OS_WAIT_FOREVER);
            /* Giving holder_ready_sem wakes higher-prio hog on core 1 and preempts us to READY. */
            (void)mini_os_semaphore_give(&ctx->holder_ready_sem);

            mini_os_uint8_t prio = 99u;
            (void)mini_os_thread_get_priority(mini_os_thread_get_current(), &prio);
            MINI_OS_ATOMIC_STORE(&ctx->boosted_prio, prio, MINI_OS_RELEASE);
            MINI_OS_ATOMIC_STORE(&ctx->holder_ran, 1u, MINI_OS_RELEASE);
            (void)mini_os_mutex_unlock(&ctx->mtx);
            ctx->done.signal();
        }

        void pi_preempt_booster_worker(void* raw)
        {
            auto* ctx = static_cast<PiPreemptCtx*>(raw);
            (void)mini_os_semaphore_take(&ctx->hog_running_sem, 5000);
            /* Wait to a fresh tick edge so hog saturates core 1 across ticks before we boost. */
            (void)mini_os_thread_delay_tick(1);

            const std::uint32_t spins = MINI_OS_ATOMIC_LOAD(&ctx->hog_spins, MINI_OS_ACQUIRE);
            const std::uint32_t ran_before = MINI_OS_ATOMIC_LOAD(&ctx->holder_ran, MINI_OS_ACQUIRE);
            MINI_OS_ATOMIC_STORE(&ctx->pre_spins, spins, MINI_OS_RELEASE);
            MINI_OS_ATOMIC_STORE(&ctx->pre_holder_ran, ran_before, MINI_OS_RELEASE);

            const mini_os_tick_t t0 = harness::now_tick();
            const mini_os_err_t  err = mini_os_mutex_lock(&ctx->mtx, 50);
            const mini_os_tick_t t1 = harness::now_tick();
            if (err == MINI_OS_OK)
                (void)mini_os_mutex_unlock(&ctx->mtx);

            MINI_OS_ATOMIC_STORE(&ctx->lock_err, static_cast<std::uint32_t>(err), MINI_OS_RELEASE);
            MINI_OS_ATOMIC_STORE(&ctx->lock_ticks, static_cast<std::uint32_t>(t1 - t0), MINI_OS_RELEASE);
            MINI_OS_ATOMIC_STORE(&ctx->stop_hog, 1u, MINI_OS_RELEASE);
            ctx->done.signal();
        }

        void run_pi_remote_preempt_check()
        {
            auto* ctx = static_cast<PiPreemptCtx*>(mini_os_calloc(1u, sizeof(PiPreemptCtx)));
            SMP_CHECK("pi remote preempt alloc ctx", ctx != nullptr);
            if (ctx == nullptr)
                return;

            MINI_OS_ATOMIC_STORE(&ctx->boosted_prio, 99u, MINI_OS_RELAXED);
            MINI_OS_ATOMIC_STORE(&ctx->pre_holder_ran, 99u, MINI_OS_RELAXED);
            MINI_OS_ATOMIC_STORE(&ctx->lock_err, 999u, MINI_OS_RELAXED);
            MINI_OS_ATOMIC_STORE(&ctx->lock_ticks, 999u, MINI_OS_RELAXED);

            const bool init_ok =
                (mini_os_mutex_create_static(&ctx->mtx, "pi_pre") != nullptr) &&
                (mini_os_semaphore_create_static("pi_ha", 1u, 0u, &ctx->hog_armed_sem) != nullptr) &&
                (mini_os_semaphore_create_static("pi_hr", 1u, 0u, &ctx->holder_ready_sem) != nullptr) &&
                (mini_os_semaphore_create_static("pi_hg", 1u, 0u, &ctx->hog_running_sem) != nullptr) &&
                ctx->done.init(3u);
            SMP_CHECK("pi remote preempt setup", init_ok);

            mini_os_thread_t* t_hog = mini_os_thread_create_affinity_static(
                "pi_hog", sizeof(s_pi_preempt_stacks[0]), 10u, pi_preempt_hog_worker, ctx,
                s_pi_preempt_stacks[0], &s_pi_preempt_tcbs[0], (1u << 1));
            if (t_hog != nullptr)
                (void)mini_os_thread_set_joinable(t_hog);
            (void)mini_os_semaphore_take(&ctx->hog_armed_sem, 5000);

            mini_os_thread_t* t_holder = mini_os_thread_create_affinity_static(
                "pi_hold", sizeof(s_pi_preempt_stacks[1]), 14u, pi_preempt_holder_worker, ctx,
                s_pi_preempt_stacks[1], &s_pi_preempt_tcbs[1], (1u << 1));
            mini_os_thread_t* t_boost = mini_os_thread_create_affinity_static(
                "pi_bst", sizeof(s_pi_preempt_stacks[2]), 3u, pi_preempt_booster_worker, ctx,
                s_pi_preempt_stacks[2], &s_pi_preempt_tcbs[2], (1u << 3));
            if (t_holder != nullptr)
                (void)mini_os_thread_set_joinable(t_holder);
            if (t_boost != nullptr)
                (void)mini_os_thread_set_joinable(t_boost);

            const bool ok_done = ctx->done.wait_count(3u, 5000);
            if (!ok_done)
                MINI_OS_ATOMIC_STORE(&ctx->stop_hog, 1u, MINI_OS_RELEASE);

            if (t_hog != nullptr)
                (void)mini_os_thread_join(t_hog, nullptr, 5000);
            if (t_holder != nullptr)
                (void)mini_os_thread_join(t_holder, nullptr, 5000);
            if (t_boost != nullptr)
                (void)mini_os_thread_join(t_boost, nullptr, 5000);

            SMP_CHECK("cross-core PI immediately preempts READY holder on remote core via IPI",
                      ok_done &&
                          MINI_OS_ATOMIC_LOAD(&ctx->pre_spins, MINI_OS_ACQUIRE) > 0u &&
                          MINI_OS_ATOMIC_LOAD(&ctx->pre_holder_ran, MINI_OS_ACQUIRE) == 0u &&
                          MINI_OS_ATOMIC_LOAD(&ctx->holder_ran, MINI_OS_ACQUIRE) == 1u &&
                          MINI_OS_ATOMIC_LOAD(&ctx->boosted_prio, MINI_OS_ACQUIRE) == 3u &&
                          MINI_OS_ATOMIC_LOAD(&ctx->lock_err, MINI_OS_ACQUIRE) == static_cast<std::uint32_t>(MINI_OS_OK) &&
                          MINI_OS_ATOMIC_LOAD(&ctx->lock_ticks, MINI_OS_ACQUIRE) == 0u);

            (void)mini_os_semaphore_delete_static(&ctx->hog_running_sem);
            (void)mini_os_semaphore_delete_static(&ctx->holder_ready_sem);
            (void)mini_os_semaphore_delete_static(&ctx->hog_armed_sem);
            (void)mini_os_mutex_delete_static(&ctx->mtx);
            ctx->done.~DoneBarrier();
            (void)mini_os_free(ctx);
        }
    }

    void case_thread_storm_locks()
    {
        auto* ctx = static_cast<StormCtx*>(mini_os_calloc(1u, sizeof(StormCtx)));
        SMP_CHECK("32-thread storm alloc ctx", ctx != nullptr);
        if (ctx == nullptr)
            return;

        bool init_ok = ctx->done.init(static_cast<std::uint16_t>(kStormThreads)) &&
                       (mini_os_event_create_static(&ctx->start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr) &&
                       (mini_os_event_set_auto_clear(&ctx->start_ev, MINI_OS_FALSE) == MINI_OS_OK);
        for (std::uint32_t i = 0u; i < kStormLocks && init_ok; i++)
        {
            ctx->banks[i].balance_a = 100000;
            ctx->banks[i].balance_b = 100000;
            init_ok = (mini_os_mutex_create_static(&ctx->banks[i].mtx, "storm") != nullptr);
        }
        SMP_CHECK("32-thread storm init", init_ok);

        StormWorkerArg wargs[kStormThreads]{};
        mini_os_thread_t* threads[kStormThreads]{};
        for (std::uint32_t i = 0u; i < kStormThreads; i++)
        {
            wargs[i].ctx = ctx;
            wargs[i].id = i;
            const std::uint8_t  prio = static_cast<std::uint8_t>(4u + (i % 6u));
            const std::uint32_t mask = (i < 16u) ? (1u << (i % kCores)) : MINI_OS_CPU_AFFINITY_ALL;
            threads[i] = mini_os_thread_create_affinity_static(
                "storm", sizeof(s_storm_stacks[i]), prio, storm_worker, &wargs[i],
                s_storm_stacks[i], &s_storm_tcbs[i], mask);
            if (threads[i] != nullptr)
                (void)mini_os_thread_set_joinable(threads[i]);
        }

        (void)mini_os_event_set(&ctx->start_ev, 1u);
        const bool ok = ctx->done.wait_count(kStormThreads, 30000);
        for (std::uint32_t i = 0u; i < kStormThreads; i++)
        {
            if (threads[i] != nullptr)
                (void)mini_os_thread_join(threads[i], nullptr, 5000);
        }

        std::uint32_t total_ops = 0u;
        bool          bank_ok = true;
        for (std::uint32_t i = 0u; i < kStormLocks; i++)
        {
            if ((ctx->banks[i].balance_a + ctx->banks[i].balance_b) != 200000)
                bank_ok = false;
            total_ops += ctx->banks[i].ops;
        }

        const std::uint32_t cores_hit = MINI_OS_ATOMIC_LOAD(&ctx->active_cores, MINI_OS_ACQUIRE);
        SMP_CHECK("32 concurrent threads across 4 cores finish 8000 locked ops without corruption or FPU drift",
                  ok && bank_ok &&
                      total_ops == (kStormThreads * kStormIters) &&
                      MINI_OS_ATOMIC_LOAD(&ctx->lock_errors, MINI_OS_ACQUIRE) == 0u &&
                      MINI_OS_ATOMIC_LOAD(&ctx->alloc_failures, MINI_OS_ACQUIRE) == 0u &&
                      MINI_OS_ATOMIC_LOAD(&ctx->fpu_errors, MINI_OS_ACQUIRE) == 0u &&
                      cores_hit == ((1u << kCores) - 1u));

        for (std::uint32_t i = 0u; i < kStormLocks; i++)
            (void)mini_os_mutex_delete_static(&ctx->banks[i].mtx);
        (void)mini_os_event_delete_static(&ctx->start_ev);
        ctx->done.~DoneBarrier();
        (void)mini_os_free(ctx);
    }

    void case_mutex_pi_chain_smp()
    {
        mini_os_mutex_t     m1{};
        mini_os_mutex_t     m2{};
        mini_os_semaphore_t low_locked_m1{};
        mini_os_semaphore_t mid_locked_m2{};
        mini_os_semaphore_t release_low{};
        harness::DoneBarrier done;

        SMP_CHECK("pi chain setup",
                  mini_os_mutex_create_static(&m1, "pi_m1") != nullptr &&
                      mini_os_mutex_create_static(&m2, "pi_m2") != nullptr &&
                      mini_os_semaphore_create_static("pi_s1", 1u, 0u, &low_locked_m1) != nullptr &&
                      mini_os_semaphore_create_static("pi_s2", 1u, 0u, &mid_locked_m2) != nullptr &&
                      mini_os_semaphore_create_static("pi_rel", 1u, 0u, &release_low) != nullptr &&
                      done.init(3u));

        PiChainCtx ctx{};
        ctx.m1 = &m1;
        ctx.m2 = &m2;
        ctx.low_locked_m1 = &low_locked_m1;
        ctx.mid_locked_m2 = &mid_locked_m2;
        ctx.release_low = &release_low;
        ctx.done = &done;

        mini_os_thread_t* t_low = mini_os_thread_create_affinity_static(
            "pi_low", sizeof(s_pi_stacks[0]), 12u, pi_low_worker, &ctx,
            s_pi_stacks[0], &s_pi_tcbs[0], (1u << 1));
        mini_os_thread_t* t_mid = mini_os_thread_create_affinity_static(
            "pi_mid", sizeof(s_pi_stacks[1]), 9u, pi_mid_worker, &ctx,
            s_pi_stacks[1], &s_pi_tcbs[1], (1u << 2));
        mini_os_thread_t* t_high = mini_os_thread_create_affinity_static(
            "pi_hi", sizeof(s_pi_stacks[2]), 3u, pi_high_worker, &ctx,
            s_pi_stacks[2], &s_pi_tcbs[2], (1u << 3));

        ctx.low_th = t_low;
        ctx.mid_th = t_mid;
        (void)mini_os_thread_set_joinable(t_low);
        (void)mini_os_thread_set_joinable(t_mid);
        (void)mini_os_thread_set_joinable(t_high);

        /* Wait for t_high to time out while holding the transitive M2->M1 boost, then check boost restore. */
        const bool ok_wait = done.wait_count(1u, 5000);
        const std::uint32_t to_ret = MINI_OS_ATOMIC_LOAD(&ctx.timeout_ret, MINI_OS_ACQUIRE);

        mini_os_uint8_t low_prio_during_boost = 99u;
        mini_os_uint8_t mid_prio_after_timeout = 99u;
        /* While t_high was parked, both mid and low rose to prio 3; after t_high timed out, mid dropped to 9 and low dropped to 9. */
        (void)mini_os_thread_get_priority(t_mid, &mid_prio_after_timeout);

        (void)mini_os_semaphore_give(&release_low);
        const bool ok_all = done.wait_count(2u, 5000);

        mini_os_uint8_t low_restored = 0u;
        mini_os_uint8_t mid_restored = 0u;
        (void)mini_os_thread_get_priority(t_low, &low_restored);
        (void)mini_os_thread_get_priority(t_mid, &mid_restored);
        low_prio_during_boost = static_cast<mini_os_uint8_t>(MINI_OS_ATOMIC_LOAD(&ctx.high_prio_observed, MINI_OS_ACQUIRE));

        (void)mini_os_thread_join(t_low, nullptr, 5000);
        (void)mini_os_thread_join(t_mid, nullptr, 5000);
        (void)mini_os_thread_join(t_high, nullptr, 5000);

        SMP_CHECK("cross-core PI boosts holder on core 1 across M2->M1 and restores on timeout/unlock",
                  ok_wait && ok_all &&
                      to_ret == static_cast<std::uint32_t>(MINI_OS_ERR_TIMEOUT) &&
                      low_prio_during_boost == 9u &&
                      mid_prio_after_timeout == 9u &&
                      low_restored == 12u &&
                      mid_restored == 9u);

        (void)mini_os_semaphore_delete_static(&release_low);
        (void)mini_os_semaphore_delete_static(&mid_locked_m2);
        (void)mini_os_semaphore_delete_static(&low_locked_m1);
        (void)mini_os_mutex_delete_static(&m2);
        (void)mini_os_mutex_delete_static(&m1);

        run_pi_remote_preempt_check();
    }
}

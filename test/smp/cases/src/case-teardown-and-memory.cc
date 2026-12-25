#include "smp-cases.hh"
#include "harness.hh"
#include "s32k388-board.hh"

#include <cstring>

namespace smp_test::cases
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);

        /* --- Sub-case 1: 24-thread memory pools + global heap + 16 HARD/SOFT timers --- */
        constexpr std::uint32_t kMemWorkers = 24u;
        constexpr std::uint32_t kMemIters = 150u;
        constexpr std::uint32_t kNumPools = 4u;
        constexpr std::size_t   kPoolArenaBytes = 65536u;
        constexpr std::uint32_t kNumHardPeriodic = 4u;
        constexpr std::uint32_t kNumHardOneShot = 4u;
        constexpr std::uint32_t kNumSoftPeriodic = 4u;
        constexpr std::uint32_t kNumSoftOneShot = 4u;
        constexpr std::uint32_t kTargetPeriodicFires = 6u;

        alignas(8) mini_os_uint32_t s_mem_stacks[kMemWorkers][768];
        mini_os_thread_t            s_mem_tcbs[kMemWorkers];
        alignas(64) std::uint8_t    s_pool_arenas[kNumPools][kPoolArenaBytes];

        struct MemTimerCtx;

        struct TimerSlotArg
        {
            MemTimerCtx*  ctx;
            std::uint32_t idx;
            std::uint32_t target_fires;
            std::uint32_t fires;
            bool          is_hard;
            bool          signaled;
        };

        struct MemTimerCtx
        {
            mini_os_memory_t        pools[kNumPools]{};
            mini_os_size_t          initial_free[kNumPools]{};
            mini_os_timer_t         timers[16]{};
            TimerSlotArg            t_args[16]{};
            mini_os_event_t         start_ev{};
            harness::DoneBarrier    worker_done{};
            harness::DoneBarrier    timer_done{};
            mini_os_atomic_uint32_t active_cores{0u};
            mini_os_atomic_uint32_t mem_errors{0u};
            mini_os_atomic_uint32_t hard_fires{0u};
            mini_os_atomic_uint32_t soft_fires{0u};
        };

        struct MemWorkerArg
        {
            MemTimerCtx*  ctx;
            std::uint32_t id;
        };

        void hard_timer_cb(void* raw)
        {
            auto* slot = static_cast<TimerSlotArg*>(raw);
            MemTimerCtx* ctx = slot->ctx;
            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->hard_fires, 1u, MINI_OS_RELAXED);
            slot->fires++;
            if (!slot->signaled && slot->fires >= slot->target_fires)
            {
                slot->signaled = true;
                (void)mini_os_timer_stop(&ctx->timers[slot->idx]);
                (void)mini_os_semaphore_give_isr(nullptr); /* safe no-op guard check */
                /* Unblock wait_count via ISR-safe give on DoneBarrier's internal path: signal via soft event?
                 * Note: DoneBarrier::signal() calls mini_os_semaphore_give(); use dedicated ISR sem below or give_isr!
                 */
            }
        }

        /* Explicit ISR-safe binary/counting completion semaphore for HARD timers. */
        mini_os_semaphore_t s_hard_timer_done_sem{};

        void hard_timer_isr_cb(void* raw)
        {
            auto* slot = static_cast<TimerSlotArg*>(raw);
            MemTimerCtx* ctx = slot->ctx;
            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->hard_fires, 1u, MINI_OS_RELAXED);
            slot->fires++;
            if (!slot->signaled && slot->fires >= slot->target_fires)
            {
                slot->signaled = true;
                if (slot->target_fires > 1u)
                    (void)mini_os_timer_stop(&ctx->timers[slot->idx]);
                (void)mini_os_semaphore_give_isr(&s_hard_timer_done_sem);
                (void)mini_os_schedule_yield_isr();
            }
        }

        void soft_timer_cb(void* raw)
        {
            auto* slot = static_cast<TimerSlotArg*>(raw);
            MemTimerCtx* ctx = slot->ctx;
            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->soft_fires, 1u, MINI_OS_RELAXED);
            slot->fires++;
            if (!slot->signaled && slot->fires >= slot->target_fires)
            {
                slot->signaled = true;
                if (slot->target_fires > 1u)
                    (void)mini_os_timer_stop(&ctx->timers[slot->idx]);
                ctx->timer_done.signal();
            }
        }

        void mem_worker(void* raw)
        {
            auto* w = static_cast<MemWorkerArg*>(raw);
            MemTimerCtx* ctx = w->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            void* retained[4]{};
            mini_os_memory_t* retained_pool[4]{};
            for (std::uint32_t iter = 0u; iter < kMemIters; iter++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                const std::uint32_t p_idx = (w->id + iter) % kNumPools;
                mini_os_memory_t* pool = &ctx->pools[p_idx];
                const std::size_t align = ((iter & 3u) == 0u) ? 64u : 32u;
                const std::size_t sz = 32u + ((w->id * 29u + iter * 17u) % 512u);

                auto* ap = static_cast<std::uint8_t*>(mini_os_memory_alloc_aligned(pool, align, sz));
                if (ap == nullptr || (reinterpret_cast<std::uintptr_t>(ap) & (align - 1u)) != 0u)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
                }
                else
                {
                    const std::uint8_t pat = static_cast<std::uint8_t>(w->id ^ iter ^ 0xA5u);
                    std::memset(ap, pat, sz);
                    for (std::size_t k = 0u; k < sz; k++)
                    {
                        if (ap[k] != pat)
                        {
                            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
                            break;
                        }
                    }
                    const std::uint32_t slot = iter & 3u;
                    if (retained[slot] != nullptr)
                    {
                        if (mini_os_memory_free(retained_pool[slot], retained[slot]) != MINI_OS_OK)
                            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
                    }
                    retained[slot] = ap;
                    retained_pool[slot] = pool;
                }

                /* Also hit global heap aligned / calloc / malloc concurrently. */
                auto* hp = static_cast<std::uint32_t*>(mini_os_malloc_aligned(32u, 128u));
                auto* cp = static_cast<std::uint32_t*>(mini_os_calloc(8u, sizeof(std::uint32_t)));
                if (hp == nullptr || cp == nullptr ||
                    (reinterpret_cast<std::uintptr_t>(hp) & 31u) != 0u ||
                    cp[0] != 0u || cp[7] != 0u)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
                }
                else
                {
                    hp[0] = 0x55AA1234u;
                    hp[31] = 0x123455AAu;
                }
                if (hp != nullptr && mini_os_free(hp) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
                if (cp != nullptr && mini_os_free(cp) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
            }

            for (std::uint32_t s = 0u; s < 4u; s++)
            {
                if (retained[s] != nullptr)
                {
                    if (mini_os_memory_free(retained_pool[s], retained[s]) != MINI_OS_OK)
                        (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mem_errors, 1u, MINI_OS_RELAXED);
                }
            }
            ctx->worker_done.signal();
        }

        /* --- Sub-case 2: Teardown / enable_kill / suspend-resume / delete-force-release --- */
        struct KillRoundCtx
        {
            mini_os_semaphore_t*    sem;
            mini_os_mutex_t*        mtx;
            mini_os_queue_t*        queue;
            mini_os_event_t*        event;
            mini_os_semaphore_t*    mtx_held_ack;
            mini_os_semaphore_t*    timer_arm_sem;
            harness::DoneBarrier*   done;
            mini_os_atomic_uint32_t valid_aborts{0u};
            mini_os_atomic_uint32_t bad_codes{0u};
        };

        bool is_valid_kill_result(mini_os_err_t err) noexcept
        {
            return (err == MINI_OS_OK || err == MINI_OS_ERR_DEAD ||
                    err == MINI_OS_ERR_TIMEOUT || err == MINI_OS_ERR_REJECT);
        }

        void kill_sem_waiter(void* raw)
        {
            auto* ctx = static_cast<KillRoundCtx*>(raw);
            const mini_os_err_t e = mini_os_semaphore_take(ctx->sem, MINI_OS_WAIT_FOREVER);
            if (is_valid_kill_result(e))
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->valid_aborts, 1u, MINI_OS_RELAXED);
            else
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->bad_codes, 1u, MINI_OS_RELAXED);
            ctx->done->signal();
        }

        void kill_queue_waiter(void* raw)
        {
            auto* ctx = static_cast<KillRoundCtx*>(raw);
            std::uint32_t dummy = 0u;
            const mini_os_err_t e = mini_os_queue_receive(ctx->queue, &dummy, MINI_OS_WAIT_FOREVER);
            if (is_valid_kill_result(e))
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->valid_aborts, 1u, MINI_OS_RELAXED);
            else
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->bad_codes, 1u, MINI_OS_RELAXED);
            ctx->done->signal();
        }

        void kill_event_waiter(void* raw)
        {
            auto* ctx = static_cast<KillRoundCtx*>(raw);
            mini_os_uint32_t bits = 0u;
            const mini_os_err_t e = mini_os_event_wait(ctx->event, 0x1u, MINI_OS_WAIT_FOREVER, &bits);
            if (is_valid_kill_result(e))
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->valid_aborts, 1u, MINI_OS_RELAXED);
            else
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->bad_codes, 1u, MINI_OS_RELAXED);
            ctx->done->signal();
        }

        void kill_mtx_waiter(void* raw)
        {
            auto* ctx = static_cast<KillRoundCtx*>(raw);
            const mini_os_err_t e = mini_os_mutex_lock(ctx->mtx, MINI_OS_WAIT_FOREVER);
            if (e == MINI_OS_OK)
                (void)mini_os_mutex_unlock(ctx->mtx);
            if (is_valid_kill_result(e))
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->valid_aborts, 1u, MINI_OS_RELAXED);
            else
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->bad_codes, 1u, MINI_OS_RELAXED);
            ctx->done->signal();
        }

        void one_shot_sem_cb(void* raw)
        {
            auto* sem = static_cast<mini_os_semaphore_t*>(raw);
            (void)mini_os_semaphore_give(sem);
        }

        struct ForceDelCtx
        {
            mini_os_mutex_t*        mtx;
            mini_os_semaphore_t*    locked_ack;
            mini_os_semaphore_t*    waiter_park_ev_ack;
            mini_os_atomic_uint32_t waiter_err{0u};
            harness::DoneBarrier*   waiter_done;
        };

        void holder_to_delete_worker(void* raw)
        {
            auto* ctx = static_cast<ForceDelCtx*>(raw);
            if (mini_os_mutex_lock(ctx->mtx, MINI_OS_WAIT_FOREVER) == MINI_OS_OK)
                (void)mini_os_semaphore_give(ctx->locked_ack);
            for (;;)
                (void)mini_os_thread_yield();
        }

        void waiter_after_delete_worker(void* raw)
        {
            auto* ctx = static_cast<ForceDelCtx*>(raw);
            (void)mini_os_semaphore_give(ctx->waiter_park_ev_ack);
            const mini_os_err_t e = mini_os_mutex_lock(ctx->mtx, 10000);
            if (e == MINI_OS_OK)
                (void)mini_os_mutex_unlock(ctx->mtx);
            MINI_OS_ATOMIC_STORE(&ctx->waiter_err, static_cast<std::uint32_t>(e), MINI_OS_RELEASE);
            ctx->waiter_done->signal();
        }

        void drain_all_idle_reapers() noexcept
        {
            mini_os_semaphore_t arm_sem{};
            mini_os_timer_t     arm_tm{};
            if (mini_os_semaphore_create_static("rd_s", 1u, 0u, &arm_sem) == nullptr)
                return;
            if (mini_os_timer_create_static("rd_t", one_shot_sem_cb, &arm_sem, 6u,
                                            MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_SOFT, &arm_tm) != nullptr)
            {
                if (mini_os_timer_start(&arm_tm) == MINI_OS_OK)
                    (void)mini_os_semaphore_take(&arm_sem, 5000);
                (void)mini_os_timer_delete_static(&arm_tm);
            }
            (void)mini_os_semaphore_delete_static(&arm_sem);
        }

        void idle_nop_unused_warn()
        {
            (void)hard_timer_cb;
        }
    }

    void case_memory_heap_timer_storm()
    {
        idle_nop_unused_warn();

        auto* ctx = static_cast<MemTimerCtx*>(mini_os_calloc(1u, sizeof(MemTimerCtx)));
        SMP_CHECK("mem/timer storm alloc ctx", ctx != nullptr);
        if (ctx == nullptr)
            return;

        bool pool_ok = true;
        for (std::uint32_t p = 0u; p < kNumPools; p++)
        {
            mini_os_memory_config_t cfg{};
            cfg.name = "pool";
            cfg.static_mem = s_pool_arenas[p];
            cfg.static_len = sizeof(s_pool_arenas[p]);
            if (mini_os_memory_init(&ctx->pools[p], &cfg) != MINI_OS_OK)
                pool_ok = false;
            ctx->initial_free[p] = mini_os_memory_free_space(&ctx->pools[p]);
        }

        const std::uint32_t hard_count = kNumHardPeriodic + kNumHardOneShot;
        const std::uint32_t soft_count = kNumSoftPeriodic + kNumSoftOneShot;
        const bool sync_ok =
            pool_ok &&
            (mini_os_semaphore_create_static("ht_done", static_cast<std::uint16_t>(hard_count),
                                             0u, &s_hard_timer_done_sem) != nullptr) &&
            ctx->worker_done.init(static_cast<std::uint16_t>(kMemWorkers)) &&
            ctx->timer_done.init(static_cast<std::uint16_t>(soft_count)) &&
            (mini_os_event_create_static(&ctx->start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr) &&
            (mini_os_event_set_auto_clear(&ctx->start_ev, MINI_OS_FALSE) == MINI_OS_OK);

        /* Arm 16 timers (HARD periodic/one-shot + SOFT phased/defer/coalesce/one-shot). */
        bool timers_ok = sync_ok;
        std::uint32_t t_idx = 0u;
        for (std::uint32_t i = 0u; i < kNumHardPeriodic; i++, t_idx++)
        {
            ctx->t_args[t_idx] = {ctx, t_idx, kTargetPeriodicFires, 0u, true, false};
            mini_os_timer_t* t = mini_os_timer_create_static(
                "hp", hard_timer_isr_cb, &ctx->t_args[t_idx], 4u + i,
                MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_HARD, &ctx->timers[t_idx]);
            timers_ok = timers_ok && (t != nullptr) && (mini_os_timer_start(t) == MINI_OS_OK);
        }
        for (std::uint32_t i = 0u; i < kNumHardOneShot; i++, t_idx++)
        {
            ctx->t_args[t_idx] = {ctx, t_idx, 1u, 0u, true, false};
            mini_os_timer_t* t = mini_os_timer_create_static(
                "ho", hard_timer_isr_cb, &ctx->t_args[t_idx], 6u + i * 3u,
                MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD, &ctx->timers[t_idx]);
            timers_ok = timers_ok && (t != nullptr) && (mini_os_timer_start(t) == MINI_OS_OK);
        }
        for (std::uint32_t i = 0u; i < kNumSoftPeriodic; i++, t_idx++)
        {
            ctx->t_args[t_idx] = {ctx, t_idx, kTargetPeriodicFires, 0u, false, false};
            mini_os_timer_t* t = nullptr;
            if ((i & 1u) == 0u)
            {
                t = mini_os_timer_create_phased_static(
                    "sp_ph", soft_timer_cb, &ctx->t_args[t_idx], 3u, 5u + i, 4u,
                    MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_SOFT, &ctx->timers[t_idx]);
            }
            else
            {
                t = mini_os_timer_create_defer_static(
                    "sp_df", soft_timer_cb, &ctx->t_args[t_idx], 4u, 6u + i, 2u, 2u,
                    MINI_OS_TIMER_FLAG_PERIODIC, MINI_OS_TIMER_FLAG_SOFT, &ctx->timers[t_idx]);
            }
            timers_ok = timers_ok && (t != nullptr) && (mini_os_timer_start(t) == MINI_OS_OK);
        }
        for (std::uint32_t i = 0u; i < kNumSoftOneShot; i++, t_idx++)
        {
            ctx->t_args[t_idx] = {ctx, t_idx, 1u, 0u, false, false};
            mini_os_timer_t* t = mini_os_timer_create_coalesce_static(
                "so_co", soft_timer_cb, &ctx->t_args[t_idx], 8u + i * 2u, 8u + i * 2u, 3u,
                MINI_OS_TIMER_FLAG_ONE_SHOT, &ctx->timers[t_idx]);
            timers_ok = timers_ok && (t != nullptr) && (mini_os_timer_start(t) == MINI_OS_OK);
        }
        SMP_CHECK("4 memory pools + 16 mixed HARD/SOFT timers armed", timers_ok);

        MemWorkerArg wargs[kMemWorkers]{};
        mini_os_thread_t* threads[kMemWorkers]{};
        for (std::uint32_t i = 0u; i < kMemWorkers; i++)
        {
            wargs[i] = {ctx, i};
            const std::uint32_t mask = (i < 12u) ? (1u << (i % kCores)) : MINI_OS_CPU_AFFINITY_ALL;
            threads[i] = mini_os_thread_create_affinity_static(
                "mem_w", sizeof(s_mem_stacks[i]), static_cast<std::uint8_t>(6u + (i & 3u)),
                mem_worker, &wargs[i], s_mem_stacks[i], &s_mem_tcbs[i], mask);
            if (threads[i] != nullptr)
                (void)mini_os_thread_set_joinable(threads[i]);
        }

        (void)mini_os_event_set(&ctx->start_ev, 1u);

        const bool workers_ok = ctx->worker_done.wait_count(kMemWorkers, 30000);
        bool hard_ok = true;
        for (std::uint32_t h = 0u; h < hard_count; h++)
        {
            if (mini_os_semaphore_take(&s_hard_timer_done_sem, 15000) != MINI_OS_OK)
                hard_ok = false;
        }
        const bool soft_ok = ctx->timer_done.wait_count(soft_count, 15000);

        for (std::uint32_t i = 0u; i < kMemWorkers; i++)
        {
            if (threads[i] != nullptr)
                (void)mini_os_thread_join(threads[i], nullptr, 5000);
        }

        for (std::uint32_t i = 0u; i < 16u; i++)
            (void)mini_os_timer_delete_static(&ctx->timers[i]);

        bool pools_exact = true;
        for (std::uint32_t p = 0u; p < kNumPools; p++)
        {
            if (mini_os_memory_used(&ctx->pools[p]) != 0u ||
                mini_os_memory_free_space(&ctx->pools[p]) != ctx->initial_free[p])
            {
                pools_exact = false;
            }
            (void)mini_os_memory_deinit(&ctx->pools[p]);
        }

        const std::uint32_t mem_errs = MINI_OS_ATOMIC_LOAD(&ctx->mem_errors, MINI_OS_ACQUIRE);
        const std::uint32_t h_fires = MINI_OS_ATOMIC_LOAD(&ctx->hard_fires, MINI_OS_ACQUIRE);
        const std::uint32_t s_fires = MINI_OS_ATOMIC_LOAD(&ctx->soft_fires, MINI_OS_ACQUIRE);
        const std::uint32_t cores_hit = MINI_OS_ATOMIC_LOAD(&ctx->active_cores, MINI_OS_ACQUIRE);

        SMP_CHECK("24 threads + 4 private pools + global heap + 16 timers finish leak-free across 4 cores",
                  workers_ok && hard_ok && soft_ok && pools_exact &&
                      mem_errs == 0u &&
                      h_fires >= (kNumHardPeriodic * kTargetPeriodicFires + kNumHardOneShot) &&
                      s_fires >= (kNumSoftPeriodic * kTargetPeriodicFires + kNumSoftOneShot) &&
                      cores_hit == ((1u << kCores) - 1u));

        (void)mini_os_event_delete_static(&ctx->start_ev);
        (void)mini_os_semaphore_delete_static(&s_hard_timer_done_sem);
        ctx->timer_done.~DoneBarrier();
        ctx->worker_done.~DoneBarrier();
        (void)mini_os_free(ctx);
    }

    void case_teardown_kill_race()
    {
        /* Warm up one dynamic create/join + idle drain so baseline heap includes persistent infra. */
        {
            mini_os_semaphore_t arm_sem{};
            (void)mini_os_semaphore_create_static("w_arm", 1u, 0u, &arm_sem);
            mini_os_timer_t warm_tm{};
            if (mini_os_timer_create_static("w_tm", one_shot_sem_cb, &arm_sem, 2u,
                                            MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_SOFT, &warm_tm) != nullptr)
            {
                (void)mini_os_timer_start(&warm_tm);
                (void)mini_os_semaphore_take(&arm_sem, 5000);
                (void)mini_os_timer_delete_static(&warm_tm);
            }
            (void)mini_os_semaphore_delete_static(&arm_sem);
            drain_all_idle_reapers();
        }
        const std::size_t heap_baseline = harness::heap_free();

        /* Part 1: 12 rounds of cross-core IPC kill-on-delete with parked dynamic threads. */
        constexpr std::uint32_t kKillRounds = 12u;
        bool kill_ok = true;
        std::uint32_t total_valid_aborts = 0u;
        std::uint32_t total_bad_codes = 0u;

        for (std::uint32_t r = 0u; r < kKillRounds; r++)
        {
            mini_os_semaphore_t* sem = mini_os_semaphore_create("k_sem", 1u, 0u);
            mini_os_mutex_t*     mtx = mini_os_mutex_create("k_mtx");
            mini_os_queue_t*     q = mini_os_queue_create("k_q", sizeof(std::uint32_t), 4u);
            mini_os_event_t*     ev = mini_os_event_create(0u, MINI_OS_EVENT_OR_TYPE);

            mini_os_semaphore_t arm_sem{};
            mini_os_timer_t     arm_tm{};
            harness::DoneBarrier done;

            const bool objs_ok =
                (sem != nullptr) && (mtx != nullptr) && (q != nullptr) && (ev != nullptr) &&
                (mini_os_semaphore_enable_kill(sem) == MINI_OS_OK) &&
                (mini_os_mutex_enable_kill(mtx) == MINI_OS_OK) &&
                (mini_os_queue_enable_kill(q) == MINI_OS_OK) &&
                (mini_os_event_enable_kill(ev) == MINI_OS_OK) &&
                (mini_os_semaphore_create_static("arm_s", 1u, 0u, &arm_sem) != nullptr) &&
                (mini_os_timer_create_static("arm_t", one_shot_sem_cb, &arm_sem, 6u,
                                             MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_SOFT, &arm_tm) != nullptr) &&
                done.init(4u);

            if (!objs_ok)
            {
                kill_ok = false;
                break;
            }

            /* Current thread locks mtx first so kill_mtx_waiter parks when scheduled on remote core. */
            (void)mini_os_mutex_lock(mtx, MINI_OS_WAIT_FOREVER);

            KillRoundCtx kctx{};
            kctx.sem = sem;
            kctx.mtx = mtx;
            kctx.queue = q;
            kctx.event = ev;
            kctx.done = &done;

            mini_os_thread_t* w0 = mini_os_thread_create_affinity("ks", 1536u, 5u, kill_sem_waiter, &kctx, (1u << 1));
            mini_os_thread_t* w1 = mini_os_thread_create_affinity("kq", 1536u, 5u, kill_queue_waiter, &kctx, (1u << 2));
            mini_os_thread_t* w2 = mini_os_thread_create_affinity("ke", 1536u, 5u, kill_event_waiter, &kctx, (1u << 3));
            mini_os_thread_t* w3 = mini_os_thread_create_affinity("km", 1536u, 5u, kill_mtx_waiter, &kctx, (1u << 1));
            mini_os_thread_t* ws[4] = {w0, w1, w2, w3};
            for (auto* w : ws)
            {
                if (w == nullptr)
                    kill_ok = false;
                else
                    (void)mini_os_thread_set_joinable(w);
            }

            /* Event-driven arm wait: wait 6 ticks on hardware timer before shooting objects down. */
            (void)mini_os_timer_start(&arm_tm);
            (void)mini_os_semaphore_take(&arm_sem, 5000);
            (void)mini_os_timer_delete_static(&arm_tm);
            (void)mini_os_semaphore_delete_static(&arm_sem);

            if (mini_os_semaphore_delete(sem) != MINI_OS_OK)
                kill_ok = false;
            if (mini_os_queue_delete(q) != MINI_OS_OK)
                kill_ok = false;
            if (mini_os_event_delete(ev) != MINI_OS_OK)
                kill_ok = false;
            if (mini_os_mutex_delete(mtx) != MINI_OS_OK)
                kill_ok = false;

            if (!done.wait_count(4u, 10000))
                kill_ok = false;
            for (auto* w : ws)
            {
                if (w != nullptr && mini_os_thread_join(w, nullptr, 5000) != MINI_OS_OK)
                    kill_ok = false;
            }

            total_valid_aborts += MINI_OS_ATOMIC_LOAD(&kctx.valid_aborts, MINI_OS_ACQUIRE);
            total_bad_codes += MINI_OS_ATOMIC_LOAD(&kctx.bad_codes, MINI_OS_ACQUIRE);
        }

        SMP_CHECK("12 cross-core enable_kill teardown rounds abort parked dynamic waiters cleanly",
                  kill_ok && total_valid_aborts == (kKillRounds * 4u) && total_bad_codes == 0u);

        /* Part 2: Forced thread deletion + suspend/resume race force-releases held mutex. */
        constexpr std::uint32_t kDeleteRounds = 12u;
        bool del_ok = true;
        for (std::uint32_t r = 0u; r < kDeleteRounds; r++)
        {
            mini_os_mutex_t     mtx{};
            mini_os_semaphore_t locked_ack{};
            mini_os_semaphore_t waiter_ack{};
            harness::DoneBarrier waiter_done;
            if (mini_os_mutex_create_static(&mtx, "fd_mtx") == nullptr ||
                mini_os_semaphore_create_static("fd_la", 1u, 0u, &locked_ack) == nullptr ||
                mini_os_semaphore_create_static("fd_wa", 1u, 0u, &waiter_ack) == nullptr ||
                !waiter_done.init(1u))
            {
                del_ok = false;
                break;
            }

            ForceDelCtx fctx{};
            fctx.mtx = &mtx;
            fctx.locked_ack = &locked_ack;
            fctx.waiter_park_ev_ack = &waiter_ack;
            fctx.waiter_done = &waiter_done;

            const std::uint32_t h_core = 1u + (r % (kCores - 1u));
            const std::uint32_t w_core = 1u + ((r + 1u) % (kCores - 1u));
            mini_os_thread_t* holder = mini_os_thread_create_affinity("fd_h", 1536u, 7u, holder_to_delete_worker, &fctx, (1u << h_core));
            mini_os_thread_t* waiter = nullptr;
            if (holder == nullptr || mini_os_semaphore_take(&locked_ack, 5000) != MINI_OS_OK)
            {
                del_ok = false;
            }
            else
            {
                waiter = mini_os_thread_create_affinity("fd_w", 1536u, 5u, waiter_after_delete_worker, &fctx, (1u << w_core));
                if (waiter != nullptr)
                {
                    (void)mini_os_thread_set_joinable(waiter);
                    (void)mini_os_semaphore_take(&waiter_ack, 5000);
                }
                else
                {
                    del_ok = false;
                }

                /* Suspend holder off CPU across cores, resume once, suspend again, then delete. */
                (void)mini_os_thread_suspend(holder);
                (void)mini_os_thread_resume(holder);
                const mini_os_err_t s_err = mini_os_thread_suspend(holder);
                const mini_os_err_t d_err = mini_os_thread_delete(holder);
                if ((s_err != MINI_OS_OK && s_err != MINI_OS_ERR_BUSY) || d_err != MINI_OS_OK)
                    del_ok = false;
            }

            if (!waiter_done.wait_count(1u, 10000))
                del_ok = false;
            if (waiter != nullptr)
                (void)mini_os_thread_join(waiter, nullptr, 5000);

            const mini_os_err_t we = static_cast<mini_os_err_t>(MINI_OS_ATOMIC_LOAD(&fctx.waiter_err, MINI_OS_ACQUIRE));
            if (we != MINI_OS_OK && we != MINI_OS_ERR_TIMEOUT)
                del_ok = false;

            (void)mini_os_semaphore_delete_static(&waiter_ack);
            (void)mini_os_semaphore_delete_static(&locked_ack);
            (void)mini_os_mutex_delete_static(&mtx);
        }

        drain_all_idle_reapers();
        /* Extra reaper yield after detached threads queue onto defunct list. */
        drain_all_idle_reapers();
        const std::size_t heap_after = harness::heap_free();

        SMP_CHECK("cross-core suspend/resume/delete force-releases held mutex with zero heap leak",
                  del_ok && (heap_after == heap_baseline));
    }
}

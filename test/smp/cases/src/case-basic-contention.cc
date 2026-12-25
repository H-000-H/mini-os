#include "smp-cases.hh"
#include "harness.hh"
#include "s32k388-board.hh"

namespace smp_test::cases
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);

        alignas(8) mini_os_uint32_t s_spin_stacks[4][768];
        mini_os_thread_t            s_spin_tcbs[4];

        struct SpinBasicCtx
        {
            mini_os_spinlock_t*     lock;
            mini_os_smp_lock_t*     hier_lock;
            mini_os_event_t*        start_ev;
            harness::DoneBarrier*   done;
            std::uint32_t           field_a;
            std::uint32_t           field_b;
            std::uint32_t           mismatch_count;
            mini_os_atomic_uint32_t core_mask;
        };

        void spin_basic_worker(void* raw)
        {
            auto* ctx = static_cast<SpinBasicCtx*>(raw);
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            const std::uint32_t cid = mini_os_port_core_id();
            (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->core_mask, (1u << cid), MINI_OS_ACQ_REL);

            for (std::uint32_t i = 0u; i < 600u; i++)
            {
                if (mini_os_spinlock_lock(ctx->lock) == MINI_OS_OK)
                {
                    if (ctx->field_a + ctx->field_b != 0xA5A5A5A5u)
                        ctx->mismatch_count++;
                    ctx->field_a += 13u;
                    ctx->field_b -= 13u;
                    if (ctx->field_a + ctx->field_b != 0xA5A5A5A5u)
                        ctx->mismatch_count++;
                    (void)mini_os_spinlock_unlock(ctx->lock);
                }

                const mini_os_irq_t irq = mini_os_lock_enter(ctx->hier_lock);
                const mini_os_irq_t irq_nest = mini_os_lock_enter(ctx->hier_lock);
                ctx->field_a ^= 0x11111111u;
                ctx->field_b = 0xA5A5A5A5u - ctx->field_a;
                mini_os_lock_exit(ctx->hier_lock, irq_nest);
                mini_os_lock_exit(ctx->hier_lock, irq);
            }
            ctx->done->signal();
        }

        alignas(8) mini_os_uint32_t s_mbasic_stacks[4][768];
        mini_os_thread_t            s_mbasic_tcbs[4];

        struct MutexBasicCtx
        {
            mini_os_mutex_t*        mtx;
            mini_os_mutex_t*        rec_mtx;
            mini_os_event_t*        start_ev;
            harness::DoneBarrier*   done;
            std::uint32_t           shared_val;
            std::uint32_t           check_sum;
            std::uint32_t           errors;
            mini_os_atomic_uint32_t core_mask;
        };

        void mutex_basic_worker(void* raw)
        {
            auto* ctx = static_cast<MutexBasicCtx*>(raw);
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            const std::uint32_t cid = mini_os_port_core_id();
            (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->core_mask, (1u << cid), MINI_OS_ACQ_REL);

            for (std::uint32_t i = 0u; i < 400u; i++)
            {
                if (mini_os_mutex_lock(ctx->mtx, MINI_OS_WAIT_FOREVER) != MINI_OS_OK)
                {
                    ctx->errors++;
                    continue;
                }
                const std::uint32_t before = ctx->shared_val;
                ctx->shared_val = before + 1u;
                ctx->check_sum += 7u;
                if (ctx->shared_val * 7u != ctx->check_sum)
                    ctx->errors++;
                if (mini_os_mutex_unlock(ctx->mtx) != MINI_OS_OK)
                    ctx->errors++;

                if ((i & 3u) == 0u)
                {
                    if (mini_os_mutex_lock(ctx->rec_mtx, MINI_OS_WAIT_FOREVER) == MINI_OS_OK)
                    {
                        if (mini_os_mutex_lock(ctx->rec_mtx, 0) != MINI_OS_OK)
                            ctx->errors++;
                        (void)mini_os_mutex_unlock(ctx->rec_mtx);
                        (void)mini_os_mutex_unlock(ctx->rec_mtx);
                    }
                    else
                    {
                        ctx->errors++;
                    }
                }
            }
            ctx->done->signal();
        }
    }

    void case_spinlock_basic()
    {
        mini_os_spinlock_t lock{};
        mini_os_smp_lock_t hier_lock = MINI_OS_SMP_LOCK_INIT;
        mini_os_event_t    start_ev{};
        harness::DoneBarrier done;

        (void)mini_os_spinlock_init(&lock);
        mini_os_lock_init(&hier_lock);

        mini_os_bool_t is_locked = MINI_OS_TRUE;
        const bool unified_reentrant_ok =
            (mini_os_spinlock_unlock(&lock) == MINI_OS_ERR_INVAL) &&
            (mini_os_spinlock_lock(&lock) == MINI_OS_OK) &&
            (mini_os_spinlock_lock(&lock) == MINI_OS_OK) &&
            (mini_os_spinlock_is_locked(&lock, &is_locked) == MINI_OS_OK) && (is_locked == MINI_OS_TRUE) &&
            (mini_os_spinlock_unlock(&lock) == MINI_OS_OK) &&
            (mini_os_spinlock_unlock(&lock) == MINI_OS_OK) &&
            (mini_os_spinlock_is_locked(&lock, &is_locked) == MINI_OS_OK) && (is_locked == MINI_OS_FALSE);

        SMP_CHECK("spinlock basic setup",
                  unified_reentrant_ok &&
                      mini_os_event_create_static(&start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr &&
                      mini_os_event_set_auto_clear(&start_ev, MINI_OS_FALSE) == MINI_OS_OK &&
                      done.init(static_cast<std::uint16_t>(kCores)));

        SpinBasicCtx ctx{};
        ctx.lock = &lock;
        ctx.hier_lock = &hier_lock;
        ctx.start_ev = &start_ev;
        ctx.done = &done;
        ctx.field_a = 0x12345678u;
        ctx.field_b = 0xA5A5A5A5u - ctx.field_a;

        mini_os_thread_t* threads[kCores]{};
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            threads[c] = mini_os_thread_create_affinity_static(
                "spin_b", sizeof(s_spin_stacks[c]), 6u, spin_basic_worker, &ctx,
                s_spin_stacks[c], &s_spin_tcbs[c], (1u << c));
            if (threads[c] != nullptr)
                (void)mini_os_thread_set_joinable(threads[c]);
        }

        (void)mini_os_event_set(&start_ev, 1u);
        const bool ok = done.wait_count(kCores, 15000);
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            if (threads[c] != nullptr)
                (void)mini_os_thread_join(threads[c], nullptr, 5000);
        }

        const std::uint32_t mask = MINI_OS_ATOMIC_LOAD(&ctx.core_mask, MINI_OS_ACQUIRE);
        SMP_CHECK("spinlock 4-core conflict maintains zero invariant violations",
                  ok && ctx.mismatch_count == 0u &&
                      (ctx.field_a + ctx.field_b) == 0xA5A5A5A5u &&
                      mask == ((1u << kCores) - 1u));

        (void)mini_os_event_delete_static(&start_ev);
    }

    void case_mutex_basic_race()
    {
        mini_os_mutex_t    mtx{};
        mini_os_mutex_t    rec_mtx{};
        mini_os_event_t    start_ev{};
        harness::DoneBarrier done;

        SMP_CHECK("mutex basic race setup",
                  mini_os_mutex_create_static(&mtx, "bmtx") != nullptr &&
                      mini_os_mutex_recursive_create_static("rmtx", &rec_mtx) != nullptr &&
                      mini_os_event_create_static(&start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr &&
                      mini_os_event_set_auto_clear(&start_ev, MINI_OS_FALSE) == MINI_OS_OK &&
                      done.init(static_cast<std::uint16_t>(kCores)));

        MutexBasicCtx ctx{};
        ctx.mtx = &mtx;
        ctx.rec_mtx = &rec_mtx;
        ctx.start_ev = &start_ev;
        ctx.done = &done;

        mini_os_thread_t* threads[kCores]{};
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            threads[c] = mini_os_thread_create_affinity_static(
                "mbasic", sizeof(s_mbasic_stacks[c]), 6u, mutex_basic_worker, &ctx,
                s_mbasic_stacks[c], &s_mbasic_tcbs[c], (1u << c));
            if (threads[c] != nullptr)
                (void)mini_os_thread_set_joinable(threads[c]);
        }

        (void)mini_os_event_set(&start_ev, 1u);
        const bool ok = done.wait_count(kCores, 15000);
        for (std::uint32_t c = 0u; c < kCores; c++)
        {
            if (threads[c] != nullptr)
                (void)mini_os_thread_join(threads[c], nullptr, 5000);
        }

        const std::uint32_t mask = MINI_OS_ATOMIC_LOAD(&ctx.core_mask, MINI_OS_ACQUIRE);
        SMP_CHECK("mutex + recursive mutex 4-core race exact count & zero errors",
                  ok && ctx.errors == 0u &&
                      ctx.shared_val == (kCores * 400u) &&
                      ctx.check_sum == (ctx.shared_val * 7u) &&
                      mask == ((1u << kCores) - 1u));

        (void)mini_os_event_delete_static(&start_ev);
        (void)mini_os_mutex_delete_static(&rec_mtx);
        (void)mini_os_mutex_delete_static(&mtx);
    }
}

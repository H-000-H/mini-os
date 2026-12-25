#include "app-runner.hh"
#include "case-registry.hh"
#include "harness.hh"
#include "log.hh"
#include "s32k388-board.hh"

#include "redef.h"
#include "schedule.h"
#include "thread.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#ifndef TEST_CASES
#define TEST_CASES ""
#endif

namespace smp_test::app
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);

        alignas(8) mini_os_uint32_t s_sync_stacks[MINI_OS_CPU_NUM][512];
        mini_os_thread_t            s_sync_tcbs[MINI_OS_CPU_NUM];

        void secondary_sync_worker(void* raw)
        {
            auto* barrier = static_cast<harness::DoneBarrier*>(raw);
            barrier->signal();
        }

        void wait_for_secondary_cores() noexcept
        {
            if (kCores <= 1u)
                return;

            harness::DoneBarrier ready_barrier;
            if (!ready_barrier.init(static_cast<std::uint16_t>(kCores - 1u)))
                return;

            mini_os_thread_t* threads[MINI_OS_CPU_NUM]{};
            for (std::uint32_t c = 1u; c < kCores; c++)
            {
                threads[c] = mini_os_thread_create_affinity_static(
                    "sync_c", sizeof(s_sync_stacks[c]), 1u, secondary_sync_worker, &ready_barrier,
                    s_sync_stacks[c], &s_sync_tcbs[c], (1u << c));
                if (threads[c] != nullptr)
                    (void)mini_os_thread_set_joinable(threads[c]);
            }

            (void)ready_barrier.wait_count(kCores - 1u, 10000);
            for (std::uint32_t c = 1u; c < kCores; c++)
            {
                if (threads[c] != nullptr)
                    (void)mini_os_thread_join(threads[c], nullptr, 5000);
            }
        }

        bool is_delim(char c) noexcept
        {
            return (c == ',' || c == ';' || c == ' ');
        }

        bool case_selected(const char* name) noexcept
        {
            const char* sel = TEST_CASES;
            if (sel == nullptr || sel[0] == '\0')
                return true;

            const std::size_t name_len = std::strlen(name);
            const char*       p = sel;
            while (*p != '\0')
            {
                while (*p != '\0' && is_delim(*p))
                    p++;
                if (*p == '\0')
                    break;
                const char* start = p;
                while (*p != '\0' && !is_delim(*p))
                    p++;
                const std::size_t tok_len = static_cast<std::size_t>(p - start);
                if (tok_len == name_len && std::memcmp(start, name, name_len) == 0)
                    return true;
            }
            return false;
        }
    }

    void run_suite() noexcept
    {
        wait_for_secondary_cores();
        harness::reset_stats();

        const std::uint32_t t0 = harness::now_tick();
        const char*         sel = TEST_CASES;

        log::writef("\n=== mini-os SMP test suite (Renode nxp-s32k388, %lu x Cortex-M7) ===\n",
                    static_cast<unsigned long>(kCores));
        log::writef("cases: %s\n", (sel[0] != '\0') ? sel : "all");

        std::size_t             count = 0u;
        const cases::CaseEntry* table = cases::case_table(count);
        for (std::size_t i = 0u; i < count; i++)
        {
            const cases::CaseEntry& entry = table[i];
            if (case_selected(entry.name))
            {
                log::writef("\n== %s: %s\n", entry.name, entry.summary);
                entry.run();
            }
            else
            {
                log::writef("-- skipped (%s)\n", entry.name);
            }
        }

#if MINI_OS_STACK_OVERFLOW_CHECK
        mini_os_stack_overflow_check();
#endif
        const harness::ResultSummary summary = harness::stats();
        const std::uint32_t          elapsed = harness::now_tick() - t0;
        log::writef("\nRESULT: %lu pass, %lu fail (%lu ticks)\n",
                    static_cast<unsigned long>(summary.pass),
                    static_cast<unsigned long>(summary.fail),
                    static_cast<unsigned long>(elapsed));

        board::signal_exit(summary.fail);
    }
}

#pragma once

#include "log.hh"

#include "event.h"
#include "mbox.h"
#include "memory.h"
#include "mini_config.h"
#include "mpu.h"
#include "mutex.h"
#include "permission.h"
#include "port.h"
#include "queue.h"
#include "redef.h"
#include "schedule.h"
#include "semaphore.h"
#include "spinlock.h"
#include "thread.h"
#include "timer.h"
#include "topic.h"
#include "workqueue.h"

#include <cstddef>
#include <cstdint>

namespace smp_test::harness
{
    struct ResultSummary
    {
        std::uint32_t pass;
        std::uint32_t fail;
    };

    void          reset_stats() noexcept;
    ResultSummary stats() noexcept;
    void          check(bool cond, const char* name, const char* file, int line) noexcept;

    std::uint32_t now_tick() noexcept;
    std::size_t   heap_free() noexcept;

    class DoneBarrier final
    {
    public:
        DoneBarrier() noexcept = default;
        ~DoneBarrier() noexcept;

        DoneBarrier(const DoneBarrier&) = delete;
        DoneBarrier& operator=(const DoneBarrier&) = delete;

        bool init(std::uint16_t max_signals) noexcept;
        void signal() noexcept;
        bool wait_count(std::uint32_t count, mini_os_tick_t timeout_tick = 15000) noexcept;

    private:
        mini_os_semaphore_t m_sem{};
        bool                m_ready{false};
    };

    class MutexGuard final
    {
    public:
        explicit MutexGuard(mini_os_mutex_t* mtx, mini_os_tick_t timeout_tick = MINI_OS_WAIT_FOREVER) noexcept
            : m_mtx(mtx)
            , m_locked(mtx != nullptr && mini_os_mutex_lock(mtx, timeout_tick) == MINI_OS_OK)
        {
        }

        ~MutexGuard() noexcept
        {
            if (m_locked && m_mtx != nullptr)
                (void)mini_os_mutex_unlock(m_mtx);
        }

        MutexGuard(const MutexGuard&) = delete;
        MutexGuard& operator=(const MutexGuard&) = delete;

        bool locked() const noexcept { return m_locked; }

    private:
        mini_os_mutex_t* m_mtx{nullptr};
        bool             m_locked{false};
    };
}

#define SMP_CHECK(name, cond) \
    ::smp_test::harness::check(static_cast<bool>(cond), (name), __FILE__, __LINE__)

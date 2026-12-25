#include "harness.hh"

namespace smp_test::harness
{
    namespace
    {
        mini_os_atomic_uint32_t s_pass = 0u;
        mini_os_atomic_uint32_t s_fail = 0u;
    }

    void reset_stats() noexcept
    {
        MINI_OS_ATOMIC_STORE(&s_pass, 0u, MINI_OS_SEQ_CST);
        MINI_OS_ATOMIC_STORE(&s_fail, 0u, MINI_OS_SEQ_CST);
    }

    ResultSummary stats() noexcept
    {
        ResultSummary out{};
        out.pass = MINI_OS_ATOMIC_LOAD(&s_pass, MINI_OS_ACQUIRE);
        out.fail = MINI_OS_ATOMIC_LOAD(&s_fail, MINI_OS_ACQUIRE);
        return out;
    }

    void check(bool cond, const char* name, const char* file, int line) noexcept
    {
        if (cond)
        {
            (void)MINI_OS_ATOMIC_ADD_FETCH(&s_pass, 1u, MINI_OS_RELAXED);
            log::check_ok(name);
        }
        else
        {
            (void)MINI_OS_ATOMIC_ADD_FETCH(&s_fail, 1u, MINI_OS_RELAXED);
            log::check_fail(name, file, line);
        }
    }

    std::uint32_t now_tick() noexcept
    {
        mini_os_tick_t t = 0;
        (void)mini_os_get_tick(&t);
        return static_cast<std::uint32_t>(t);
    }

    std::size_t heap_free() noexcept
    {
        return static_cast<std::size_t>(mini_os_heap_free_space());
    }

    DoneBarrier::~DoneBarrier() noexcept
    {
        if (m_ready)
        {
            (void)mini_os_semaphore_delete_static(&m_sem);
            m_ready = false;
        }
    }

    bool DoneBarrier::init(std::uint16_t max_signals) noexcept
    {
        if (m_ready)
            return false;
        m_ready = (mini_os_semaphore_create_static("smp_done", max_signals, 0u, &m_sem) != nullptr);
        return m_ready;
    }

    void DoneBarrier::signal() noexcept
    {
        if (m_ready)
            (void)mini_os_semaphore_give(&m_sem);
    }

    bool DoneBarrier::wait_count(std::uint32_t count, mini_os_tick_t timeout_tick) noexcept
    {
        if (!m_ready)
            return false;
        for (std::uint32_t i = 0u; i < count; i++)
        {
            if (mini_os_semaphore_take(&m_sem, timeout_tick) != MINI_OS_OK)
                return false;
        }
        return true;
    }
}

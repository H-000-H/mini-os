#include "log.hh"
#include "s32k388-board.hh"

#include "redef.h"

#include <cstdarg>
#include <cstdio>

namespace smp_test::log
{
    namespace
    {
        mini_os_smp_lock_t s_log_lock = MINI_OS_SMP_LOCK_INIT;
    }

    void writef(const char* fmt, ...) noexcept
    {
        char buf[256];
        va_list ap;

        va_start(ap, fmt);
        const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);

        if (n <= 0)
            return;
        const std::size_t len = (static_cast<std::size_t>(n) < sizeof(buf)) ? static_cast<std::size_t>(n) : (sizeof(buf) - 1u);

        const mini_os_irq_t irq = mini_os_lock_enter(&s_log_lock);
        board::raw_write(buf, len);
        mini_os_lock_exit(&s_log_lock, irq);
    }

    void check_ok(const char* name) noexcept
    {
        writef("  [ok]   %s\n", name);
    }

    void check_fail(const char* name, const char* file, int line) noexcept
    {
        writef("  [FAIL] %s (%s:%d)\n", name, file, line);
    }
}

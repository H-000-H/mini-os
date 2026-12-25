#pragma once

#include <cstdint>

namespace smp_test::log
{
    void writef(const char* fmt, ...) noexcept __attribute__((format(printf, 1, 2)));
    void check_ok(const char* name) noexcept;
    void check_fail(const char* name, const char* file, int line) noexcept;
}

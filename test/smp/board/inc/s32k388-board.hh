#pragma once

#include <cstddef>
#include <cstdint>

namespace smp_test::board
{
    void          init_uart() noexcept;
    void          release_secondary_cores() noexcept;
    void          raw_write(const char* data, std::size_t len) noexcept;
    void          raw_puts(const char* text) noexcept;
    void          signal_exit(std::uint32_t fail_count) noexcept;
    std::uint32_t ccr() noexcept;
    std::uint32_t cpacr() noexcept;
    std::uint32_t active_core_target() noexcept;
}

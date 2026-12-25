#pragma once

#include <cstddef>

namespace smp_test::cases
{
    struct CaseEntry
    {
        const char* name;
        const char* summary;
        void (*run)();
    };

    const CaseEntry* case_table(std::size_t& out_count) noexcept;
}

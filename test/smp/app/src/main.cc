#include "app-runner.hh"
#include "s32k388-board.hh"

#include "port.h"
#include "schedule.h"
#include "thread.h"

namespace
{
    alignas(8) mini_os_uint32_t s_runner_stack[1536];
    mini_os_thread_t            s_runner_tcb;

    void runner_entry(void* param)
    {
        (void)param;
        smp_test::app::run_suite();
        for (;;)
            mini_os_wfi();
    }
}

extern "C" int main(void)
{
    if (mini_os_cpu_probe() != MINI_OS_OK)
    {
        smp_test::board::raw_puts("ERROR: CPU probe failed\n");
        smp_test::board::signal_exit(1u);
        return 1;
    }

    (void)mini_os_schedule_init();
    mini_os_thread_idle_create();
    smp_test::board::release_secondary_cores();

    (void)mini_os_thread_create_affinity_static(
        "runner", sizeof(s_runner_stack), 4u, runner_entry, nullptr,
        s_runner_stack, &s_runner_tcb, (1u << 0));

    (void)mini_os_systick_init(0u);
    (void)mini_os_schedule_start();
    return 0;
}

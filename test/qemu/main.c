/* Kernel test runner: boots mini-os and executes modular subsystem test phases. */
#include "tst.h"

int g_pass;
int g_fail;

#ifndef TEST_PHASES
#define TEST_PHASES ""
#endif

typedef struct
{
    const char* name;
    void (*run)(void);
} test_phase_t;

static const test_phase_t k_phases[] = {
    {"port, cache, spinlock & memory", t00_port_and_memory},
    {"thread lifecycle & scheduler", t01_thread_and_sched},
    {"time wheel, EDF & SCHED_DEADLINE", t02_time_and_deadline},
    {"counting & binary semaphore", t03_semaphore},
    {"mutex & priority inheritance", t04_mutex},
    {"message queue", t05_queue},
    {"event bitmap", t06_event},
    {"timer & concurrency stress", t07_timer_and_stress},
    {"permission whitelist, topic pub-sub & zero-copy mbox", t08_permission_and_ipc},
    {"hardware MPU sandbox, SVC gate & MemManage isolation", t09_mpu_isolation},
    {"SMP IPI mailbox & per-core lock-free workqueue", t10_ipi_and_workqueue},
};

static int is_delim(char c) { return c == ',' || c == ';' || c == ' '; }

static int phase_selected(unsigned idx)
{
    const char* sel = TEST_PHASES;
    char        code[3];
    const char* p;

    if (sel[0] == '\0')
        return 1;

    code[0] = (char)('0' + (idx / 10u) % 10u);
    code[1] = (char)('0' + (idx % 10u));
    code[2] = '\0';

    for (p = sel; (p = strstr(p, code)) != NULL; p += 2)
    {
        if ((p == sel || is_delim(p[-1])) && (p[2] == '\0' || is_delim(p[2])))
            return 1;
    }
    return 0;
}

static void runner(void* param)
{
    const unsigned count = (unsigned)(sizeof(k_phases) / sizeof(k_phases[0]));
    uint32_t       t0 = tst_now_tick();

    (void)param;
    printf("\n=== mini-os kernel test suite (QEMU mps2-an500, Cortex-M7) ===\n");
    printf("phases: %s\n", TEST_PHASES[0] ? TEST_PHASES : "all");

    for (unsigned i = 0; i < count; i++)
    {
        if (phase_selected(i))
        {
            printf("\n== [%02u] %s\n", i, k_phases[i].name);
            k_phases[i].run();
        }
        else
        {
            printf("-- [%02u] skipped (%s)\n", i, k_phases[i].name);
        }
    }

    printf("\nRESULT: %d pass, %d fail (%u ticks)\n",
           g_pass, g_fail, (unsigned)(tst_now_tick() - t0));

    /* Exit QEMU cleanly via ARM semihosting SYS_EXIT (0x18). */
    {
        register uint32_t r0 __asm("r0") = 0x18u;
        register uint32_t r1 __asm("r1") = (g_fail == 0) ? 0x20026u : 1u;
        __asm volatile("bkpt #0xab" : : "r"(r0), "r"(r1) : "memory");
    }
    for (;;)
        (void)mini_os_thread_delay_ms(1000U);
}

int main(void)
{
    (void)mini_os_schedule_init();
    mini_os_thread_idle_create();
    (void)mini_os_thread_create("runner", 3072U, 4U, runner, NULL);
    (void)mini_os_systick_init(0U);
    (void)mini_os_schedule_start();
    return 0;
}

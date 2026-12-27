/**
 * @copyright SPDX-License-Identifier: Apache-2.0
 * @file port.c
 * @brief Cortex-M port C support: FPU init, CPUID check, MSP sentinel, and SVC dispatch
 * @author H-000-H
 */
#include "port.h"

#include "ipi.h"
#include "minierr.h"
#include "mini_config.h"
#if MINI_OS_MPU
#include "mpu.h"
#endif
#include "redef.h"
#include "schedule.h"

/* Accessed directly from svc_handler in port.S */
svc_call_back g_svc_cb = NULL;
void* g_svc_arg = NULL;

/* SCB->CPUID (0xE000ED00) part-number field bits[15:4] */
#define MINI_OS_SCB_CPUID 0xE000ED00U
#define MINI_OS_CPUID_PARTNO_SHIFT 4
#define MINI_OS_CPUID_PARTNO_MASK 0xFFFU
#define MINI_OS_CPUID_PARTNO_M0 0xC20U
#define MINI_OS_CPUID_PARTNO_M0P 0xC60U
#define MINI_OS_CPUID_PARTNO_M3 0xC23U
#define MINI_OS_CPUID_PARTNO_M4 0xC24U
#define MINI_OS_CPUID_PARTNO_M7 0xC27U

#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
#define MINI_OS_CPACR 0xE000ED88U
#define MINI_OS_CPACR_FPU_MASK (0xFU << 20) /* CP10/CP11 full access */
#define MINI_OS_FPU_FPCCR 0xE000EF34U
#define MINI_OS_FPU_FPCCR_ASPEN (1U << 31)
#define MINI_OS_FPU_FPCCR_LSPEN (1U << 30)
#define MINI_OS_FPU_FPCCR_LSPACT (1U << 0)

void mini_os_port_fpu_init(void)
{
    volatile mini_os_uint32_t* cpacr = (volatile mini_os_uint32_t*)MINI_OS_CPACR;

    *cpacr |= MINI_OS_CPACR_FPU_MASK;
    mini_os_barrier();
#if MINI_OS_SMP
    {
        volatile mini_os_uint32_t* fpccr = (volatile mini_os_uint32_t*)MINI_OS_FPU_FPCCR;

        /* Disable FPU lazy stacking in SMP so s0-s15 are always materialized on PSP before cross-core migration. */
        *fpccr = (*fpccr | MINI_OS_FPU_FPCCR_ASPEN) & ~MINI_OS_FPU_FPCCR_LSPEN;
        mini_os_barrier();
        if ((*fpccr & MINI_OS_FPU_FPCCR_LSPACT) != 0u)
            mini_os_fpu_sync();
    }
#endif
}

/* Pre-main constructor: enable FPU before any FP instruction or context switch runs. */
MINI_OS_CONSTRUCTOR(MINI_OS_FPU_ENABLE_CONSTRUCTOR)
static void mini_os_fpu_enable_ctor(void) { mini_os_port_fpu_init(); }
#endif /* MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU */

mini_os_err_t mini_os_cpu_probe(void)
{
    volatile mini_os_uint32_t* cpuid = (volatile mini_os_uint32_t*)MINI_OS_SCB_CPUID;
    mini_os_uint32_t           partno = (*cpuid >> MINI_OS_CPUID_PARTNO_SHIFT) & MINI_OS_CPUID_PARTNO_MASK;

#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    if (partno != MINI_OS_CPUID_PARTNO_M0 && partno != MINI_OS_CPUID_PARTNO_M0P)
#elif MINI_OS_ARCH == MINI_OS_ARCH_M3
    if (partno != MINI_OS_CPUID_PARTNO_M3)
#elif MINI_OS_ARCH == MINI_OS_ARCH_M4
    if (partno != MINI_OS_CPUID_PARTNO_M4)
#elif MINI_OS_ARCH == MINI_OS_ARCH_M7
    if (partno != MINI_OS_CPUID_PARTNO_M7)
#else
#error "mini-os: unsupported MINI_OS_ARCH value in mini_os_cpu_probe"
#endif
        return MINI_OS_ERR_NOTSUPP;
    return MINI_OS_OK;
}

/* Pre-main fail-fast guard: halt before mismatched port assembly can corrupt stacks. */
MINI_OS_CONSTRUCTOR(MINI_OS_CPU_PROBE_CONSTRUCTOR)
static void mini_os_cpu_probe_ctor(void)
{
    if (mini_os_cpu_probe() != MINI_OS_OK)
    {
        for (;;)
        {
        }
    }
}

#if MINI_OS_STACK_OVERFLOW_CHECK
/* Core 0 MSP stack `[__mini_os_heap_end, _estack)` grows down; `__mini_os_heap_end` is hit first. */
extern char __mini_os_heap_end[];
extern void mini_os_thread_stacks_check(void);

static volatile mini_os_uint32_t* s_msp_sentinels[MINI_OS_CPU_NUM] = {0};

void mini_os_port_msp_sentinel_register(mini_os_uint32_t core_id, volatile mini_os_uint32_t* stack_bottom)
{
    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM || stack_bottom == MINI_OS_NULL)
        return;
    *stack_bottom = MINI_OS_STACK_MAGIC;
    s_msp_sentinels[core_id] = stack_bottom;
    mini_os_port_smp_cache_sync((const void*)(mini_os_size_t)stack_bottom, sizeof(mini_os_uint32_t), MINI_OS_TRUE);
}

MINI_OS_CONSTRUCTOR(MINI_OS_STACK_SENTINEL_CONSTRUCTOR)
static void mini_os_stack_sentinel_ctor(void) { mini_os_port_msp_sentinel_register(0u, (volatile mini_os_uint32_t*)(void*)__mini_os_heap_end); }

void mini_os_stack_overflow_check(void)
{
    mini_os_uint32_t           core = mini_os_port_core_id();
    volatile mini_os_uint32_t* sentinel = (core < (mini_os_uint32_t)MINI_OS_CPU_NUM) ? s_msp_sentinels[core] : MINI_OS_NULL;

    if (sentinel != MINI_OS_NULL && *sentinel != MINI_OS_STACK_MAGIC)
        mini_os_smp_panic_halt();
    mini_os_thread_stacks_check();
}
#endif /* MINI_OS_STACK_OVERFLOW_CHECK */

void mini_os_svc_set_callback(svc_call_back cb, void* arg)
{
    mini_os_irq_t irq = mini_os_irq_save();

    g_svc_cb = cb;
    g_svc_arg = arg;
    mini_os_barrier();
    mini_os_irq_restore(irq);
}

mini_os_uint8_t mini_os_svc_get_num(mini_os_uint32_t* frame)
{
    mini_os_uint32_t pc = frame[6];                       /* Stacked PC = instruction after 2-byte Thumb SVC */
    mini_os_uint8_t  num = *((mini_os_uint8_t*)(pc - 2)); /* Little-endian 0xDFxx: [pc-2] = imm8, [pc-1] = 0xDF */
    return num;
}

void mini_os_svc_dispatch(mini_os_uint32_t* frame, svc_call_back cb, void* arg)
{
    if (cb != NULL)
        cb(frame, arg);
}

MINI_OS_WEAK mini_os_uint32_t mini_os_port_core_id(void)
{
    return 0u;
}

MINI_OS_WEAK void mini_os_port_ipi_trigger(mini_os_uint32_t core_id)
{
    if (core_id == mini_os_port_core_id())
        mini_os_ipi_handler();
}

void mini_os_port_ipi_yield(mini_os_uint32_t core_id)
{
    if (core_id == mini_os_port_core_id())
    {
        mini_os_yield_trigger();
        return;
    }
    (void)mini_os_ipi_send(core_id, MINI_OS_IPI_OP_RESCHED);
}

MINI_OS_WEAK void mini_os_port_secondary_cpu_init(void)
{
    if (mini_os_cpu_probe() != MINI_OS_OK)
        mini_os_smp_panic_halt();
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    mini_os_port_fpu_init();
#endif
#if MINI_OS_MPU
    (void)mini_os_mpu_init();
#endif
}

#if MINI_OS_MEM_TRACE
/* Capture caller return PCs from current stack for memory leak diagnostics. */
mini_os_uint32_t mini_os_port_backtrace(mini_os_size_t* frames, mini_os_uint32_t max_frames, mini_os_size_t first_caller)
{
    mini_os_uint32_t       count = 0u;
    mini_os_size_t         sp;
    mini_os_size_t         stack_hi;
    const mini_os_uint32_t* p;
    mini_os_uint32_t       scanned = 0u;
    mini_os_size_t         prev = first_caller;

    if (frames == MINI_OS_NULL || max_frames == 0u)
        return 0u;
    frames[0] = first_caller;
    count = 1u;
    if (max_frames == 1u || first_caller == 0u)
        return count;

    sp = mini_os_port_sp_get();
    stack_hi = (sp + 256u);
    {
        mini_os_size_t page_end = (sp & ~(mini_os_size_t)0x3FFu) + 1024u;

        if (stack_hi > page_end)
            stack_hi = page_end;
    }
    if (mini_os_port_in_isr() == MINI_OS_FALSE)
    {
        mini_os_thread_t* cur = mini_os_current_thread;

        if (cur != MINI_OS_NULL && cur->stack_addr != MINI_OS_NULL)
        {
            mini_os_size_t s_lo = (mini_os_size_t)cur->stack_addr;
            mini_os_size_t s_hi = s_lo + (mini_os_size_t)cur->stack_size;

            if (sp >= s_lo && sp < s_hi)
                stack_hi = s_hi;
        }
    }

    for (p = (const mini_os_uint32_t*)sp; (mini_os_size_t)p < stack_hi && scanned < 48u && count < max_frames; p++, scanned++)
    {
        mini_os_size_t w = (mini_os_size_t)*p;

        if ((w & 1u) == 0u || w == prev)
            continue;
#if MINI_OS_MEM_TRACE_FLASH_SIZE > 0u
        {
            mini_os_size_t          pc = w & ~(mini_os_size_t)1u;
            mini_os_size_t          fbase = (mini_os_size_t)MINI_OS_MPU_FLASH_BASE;
            mini_os_size_t          fend = fbase + (mini_os_size_t)MINI_OS_MEM_TRACE_FLASH_SIZE;
            const mini_os_uint16_t* hw;
            mini_os_bool_t          is_call;

            if (pc < fbase + 4u || pc > fend)
                continue;
            hw = (const mini_os_uint16_t*)pc;
            is_call = (((hw[-2] & 0xF800u) == 0xF000u && (hw[-1] & 0xD000u) == 0xD000u) ||
                       ((hw[-1] & 0xFF80u) == 0x4780u))
                          ? MINI_OS_TRUE
                          : MINI_OS_FALSE;
            if (is_call == MINI_OS_FALSE)
                continue;
        }
#else
        /* Zero-BusFault mode without explicit flash span: stay inside caller's 64 KiB code window without flash deref. */
        if (((w ^ first_caller) & ~(mini_os_size_t)0xFFFFu) != 0u || w < 0x100u)
            continue;
#endif
        frames[count++] = w;
        prev = w;
    }
    return count;
}
#endif /* MINI_OS_MEM_TRACE */

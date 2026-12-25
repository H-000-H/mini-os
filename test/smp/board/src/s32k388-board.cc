#include "s32k388-board.hh"

#include "mini_config.h"
#include "port.h"
#include "redef.h"
#include "schedule.h"
#if MINI_OS_MPU
#include "mpu.h"
#endif

#include <cstddef>
#include <cstdint>

namespace
{
    inline constexpr std::uint32_t kFlashBaseAddr = 0x00400000u;
    inline constexpr std::uint32_t kExitMagicAddr = 0x30FFFFFCu;
    inline constexpr std::uint32_t kExitMagicTag  = 0xDEAD0000u;

    inline constexpr std::uint32_t kScbVtorAddr   = 0xE000ED08u;
    inline constexpr std::uint32_t kScbCcrAddr    = 0xE000ED14u;
    inline constexpr std::uint32_t kScbCfsrAddr   = 0xE000ED28u;
    inline constexpr std::uint32_t kScbHfsrAddr   = 0xE000ED2Cu;
    inline constexpr std::uint32_t kScbMmfarAddr  = 0xE000ED34u;
    inline constexpr std::uint32_t kScbBfarAddr   = 0xE000ED38u;
    inline constexpr std::uint32_t kScbCpacrAddr  = 0xE000ED88u;

    inline constexpr std::uint32_t kNvicIser0Addr = 0xE000E100u;
    inline constexpr std::uint32_t kNvicIcpr0Addr = 0xE000E280u;

    inline constexpr std::uint32_t kMscmBaseAddr  = 0x40260000u;
    inline constexpr std::uint32_t kMscmCpxNumOff = 0x004u;
    inline constexpr std::uint32_t kMscmIrcpBase  = 0x200u;

    inline constexpr std::uint32_t kMcMeBaseAddr  = 0x402DC000u;
    inline constexpr std::uint32_t kMcMeCtlKeyOff = 0x000u;
    inline constexpr std::uint32_t kMcMePrtn0CoreBase = 0x140u;

    inline constexpr std::uint32_t kLpuart2Base   = 0x40330000u;
    inline constexpr std::uint32_t kLpuartStatOff = 0x014u;
    inline constexpr std::uint32_t kLpuartCtrlOff = 0x018u;
    inline constexpr std::uint32_t kLpuartDataOff = 0x01Cu;
    inline constexpr std::uint32_t kLpuartStatTdre = (1u << 23);
    inline constexpr std::uint32_t kLpuartCtrlTeRe = (1u << 19) | (1u << 18);

    inline constexpr std::uint32_t kSecMspWords   = 2048u; /* 8 KB MSP per secondary core */
    inline constexpr std::uint8_t  kMcMeCoreSlot[4] = {0u, 1u, 4u, 3u};

    inline volatile std::uint32_t& reg32(std::uint32_t addr) noexcept
    {
        return *reinterpret_cast<volatile std::uint32_t*>(addr);
    }

    mini_os_smp_lock_t s_uart_lock = MINI_OS_SMP_LOCK_INIT;
    mini_os_smp_lock_t s_sbrk_lock = MINI_OS_SMP_LOCK_INIT;

    alignas(8) std::uint8_t s_sbrk_arena[65536];
    std::size_t             s_sbrk_used = 0u;

    alignas(8) std::uint32_t s_secondary_msp[MINI_OS_CPU_NUM][kSecMspWords];

    void uart_putc_unlocked(char c) noexcept
    {
        for (int i = 0; i < 1000; i++)
        {
            if ((reg32(kLpuart2Base + kLpuartStatOff) & kLpuartStatTdre) != 0u)
                break;
            mini_os_pause();
        }
        reg32(kLpuart2Base + kLpuartDataOff) = static_cast<std::uint32_t>(static_cast<std::uint8_t>(c));
    }

    void raw_str_unlocked(const char* s) noexcept
    {
        while (*s != '\0')
        {
            if (*s == '\n')
                uart_putc_unlocked('\r');
            uart_putc_unlocked(*s++);
        }
    }

    void raw_hex_unlocked(std::uint32_t v) noexcept
    {
        static constexpr char kHex[] = "0123456789abcdef";
        raw_str_unlocked("0x");
        for (int shift = 28; shift >= 0; shift -= 4)
            uart_putc_unlocked(kHex[(v >> shift) & 0xFu]);
    }

    void board_cpu_setup() noexcept
    {
        reg32(kScbCpacrAddr) |= (0xFu << 20);
        mini_os_barrier();
        reg32(kScbCcrAddr) &= ~(1u << 3);
        reg32(kScbCcrAddr) |= (1u << 16) | (1u << 17);
        mini_os_barrier();
    }

    void board_ipi_irq_init() noexcept
    {
        const mini_os_uint32_t ipi_prio = (1u << MINI_OS_NVIC_PRIO_BITS) - 2u;

        for (mini_os_uint32_t irq = 0u; irq < 4u; irq++)
            (void)mini_os_nvic_set_priority(irq, ipi_prio);

        reg32(kNvicIcpr0Addr) = 0x0Fu;
        reg32(kNvicIser0Addr) = 0x0Fu;
        mini_os_barrier();
    }

    void handle_mscm_ipi(std::uint32_t src_core) noexcept
    {
        const std::uint32_t self = mini_os_port_core_id();

        if (self < static_cast<std::uint32_t>(MINI_OS_CPU_NUM) && src_core < 4u)
        {
            const std::uint32_t isr_addr = kMscmBaseAddr + kMscmIrcpBase + 0x20u * self + 0x8u * src_core;
            reg32(isr_addr) = 1u;
            mini_os_barrier();
        }
        mini_os_ipi_handler();
    }
}

extern "C"
{
    extern std::uint32_t _sidata;
    extern std::uint32_t _sdata;
    extern std::uint32_t _edata;
    extern std::uint32_t _sbss;
    extern std::uint32_t _ebss;
    extern std::uint32_t _estack;

    extern int  main(void);
    extern void __libc_init_array(void);

    void _init(void) {}
    void _fini(void) {}

    void mscm_ipi0_irqhandler(void) { handle_mscm_ipi(0u); }
    void mscm_ipi1_irqhandler(void) { handle_mscm_ipi(1u); }
    void mscm_ipi2_irqhandler(void) { handle_mscm_ipi(2u); }
    void mscm_ipi3_irqhandler(void) { handle_mscm_ipi(3u); }

    int _write(int fd, const char* buf, int len)
    {
        (void)fd;
        if (buf == nullptr || len <= 0)
            return 0;
        smp_test::board::raw_write(buf, static_cast<std::size_t>(len));
        return len;
    }

    void* _sbrk(ptrdiff_t incr)
    {
        const mini_os_irq_t irq = mini_os_lock_enter(&s_sbrk_lock);

        if (incr < 0 || static_cast<std::size_t>(incr) > (sizeof(s_sbrk_arena) - s_sbrk_used))
        {
            mini_os_lock_exit(&s_sbrk_lock, irq);
            return reinterpret_cast<void*>(-1);
        }
        void* ptr = &s_sbrk_arena[s_sbrk_used];
        s_sbrk_used += static_cast<std::size_t>(incr);
        mini_os_lock_exit(&s_sbrk_lock, irq);
        return ptr;
    }

    int _read(int fd, char* buf, int len) { (void)fd; (void)buf; (void)len; return -1; }
    int _close(int fd) { (void)fd; return -1; }
    int _lseek(int fd, int off, int whence) { (void)fd; (void)off; (void)whence; return -1; }
    int _fstat(int fd, void* st) { (void)fd; (void)st; return 0; }
    int _isatty(int fd) { (void)fd; return 1; }
    int _getpid(void) { return 1; }
    int _kill(int pid, int sig) { (void)pid; (void)sig; return -1; }

    void Fault_Handler(void)
    {
        const std::uint32_t core = mini_os_port_core_id();
        const mini_os_irq_t irq = mini_os_lock_enter(&s_uart_lock);

        raw_str_unlocked("\n[FAULT] core=");
        raw_hex_unlocked(core);
        raw_str_unlocked(" cfsr=");
        raw_hex_unlocked(reg32(kScbCfsrAddr));
        raw_str_unlocked(" hfsr=");
        raw_hex_unlocked(reg32(kScbHfsrAddr));
        raw_str_unlocked(" mmar=");
        raw_hex_unlocked(reg32(kScbMmfarAddr));
        raw_str_unlocked(" bfar=");
        raw_hex_unlocked(reg32(kScbBfarAddr));
        raw_str_unlocked("\n");
        mini_os_lock_exit(&s_uart_lock, irq);

        smp_test::board::signal_exit(1u);
        mini_os_smp_panic_halt();
    }

    mini_os_uint32_t mini_os_port_core_id(void)
    {
        return reg32(kMscmBaseAddr + kMscmCpxNumOff) & 0xFFu;
    }

    void mini_os_port_ipi_trigger(mini_os_uint32_t core_id)
    {
        const mini_os_uint32_t self = mini_os_port_core_id();

        if (core_id == self)
        {
            mini_os_ipi_handler();
            return;
        }
        if (core_id >= static_cast<mini_os_uint32_t>(MINI_OS_CPU_NUM) || self >= 4u)
            return;

        const std::uint32_t igr_addr = kMscmBaseAddr + kMscmIrcpBase + 0x20u * core_id + 0x8u * self + 0x4u;
        reg32(igr_addr) = 1u;
        mini_os_barrier();
    }

    void mini_os_port_secondary_cpu_init(void)
    {
        if (mini_os_cpu_probe() != MINI_OS_OK)
            mini_os_smp_panic_halt();
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
        mini_os_port_fpu_init();
#endif
        board_ipi_irq_init();
#if MINI_OS_MPU
        (void)mini_os_mpu_init();
#endif
    }

    void Reset_Handler(void);
    void Reset_Secondary_Handler(void);

    typedef void (*vec_fn_t)(void);

    __attribute__((section(".isr_vector"), used))
    const vec_fn_t g_vectors[20] = {
        reinterpret_cast<vec_fn_t>(&_estack),
        Reset_Handler,
        Fault_Handler,
        Fault_Handler,
#if MINI_OS_MPU
        reinterpret_cast<vec_fn_t>(memmanage_handler),
#else
        Fault_Handler,
#endif
        Fault_Handler,
        Fault_Handler,
        nullptr, nullptr, nullptr, nullptr,
        reinterpret_cast<vec_fn_t>(svc_handler),
        Fault_Handler,
        nullptr,
        reinterpret_cast<vec_fn_t>(pendsv_handler),
        reinterpret_cast<vec_fn_t>(mini_os_systick_handler),
        mscm_ipi0_irqhandler,
        mscm_ipi1_irqhandler,
        mscm_ipi2_irqhandler,
        mscm_ipi3_irqhandler,
    };

    struct alignas(128) SecondaryVectorTable
    {
        vec_fn_t entries[20];
    };

    const SecondaryVectorTable g_secondary_vectors[4] = {
        {{
            reinterpret_cast<vec_fn_t>(&s_secondary_msp[0][kSecMspWords]),
            Reset_Secondary_Handler,
            Fault_Handler, Fault_Handler,
#if MINI_OS_MPU
            reinterpret_cast<vec_fn_t>(memmanage_handler),
#else
            Fault_Handler,
#endif
            Fault_Handler, Fault_Handler, nullptr, nullptr, nullptr, nullptr,
            reinterpret_cast<vec_fn_t>(svc_handler), Fault_Handler, nullptr,
            reinterpret_cast<vec_fn_t>(pendsv_handler),
            reinterpret_cast<vec_fn_t>(mini_os_systick_handler),
            mscm_ipi0_irqhandler, mscm_ipi1_irqhandler, mscm_ipi2_irqhandler, mscm_ipi3_irqhandler,
        }},
        {{
            reinterpret_cast<vec_fn_t>(&s_secondary_msp[1][kSecMspWords]),
            Reset_Secondary_Handler,
            Fault_Handler, Fault_Handler,
#if MINI_OS_MPU
            reinterpret_cast<vec_fn_t>(memmanage_handler),
#else
            Fault_Handler,
#endif
            Fault_Handler, Fault_Handler, nullptr, nullptr, nullptr, nullptr,
            reinterpret_cast<vec_fn_t>(svc_handler), Fault_Handler, nullptr,
            reinterpret_cast<vec_fn_t>(pendsv_handler),
            reinterpret_cast<vec_fn_t>(mini_os_systick_handler),
            mscm_ipi0_irqhandler, mscm_ipi1_irqhandler, mscm_ipi2_irqhandler, mscm_ipi3_irqhandler,
        }},
        {{
            reinterpret_cast<vec_fn_t>(&s_secondary_msp[2][kSecMspWords]),
            Reset_Secondary_Handler,
            Fault_Handler, Fault_Handler,
#if MINI_OS_MPU
            reinterpret_cast<vec_fn_t>(memmanage_handler),
#else
            Fault_Handler,
#endif
            Fault_Handler, Fault_Handler, nullptr, nullptr, nullptr, nullptr,
            reinterpret_cast<vec_fn_t>(svc_handler), Fault_Handler, nullptr,
            reinterpret_cast<vec_fn_t>(pendsv_handler),
            reinterpret_cast<vec_fn_t>(mini_os_systick_handler),
            mscm_ipi0_irqhandler, mscm_ipi1_irqhandler, mscm_ipi2_irqhandler, mscm_ipi3_irqhandler,
        }},
        {{
            reinterpret_cast<vec_fn_t>(&s_secondary_msp[3][kSecMspWords]),
            Reset_Secondary_Handler,
            Fault_Handler, Fault_Handler,
#if MINI_OS_MPU
            reinterpret_cast<vec_fn_t>(memmanage_handler),
#else
            Fault_Handler,
#endif
            Fault_Handler, Fault_Handler, nullptr, nullptr, nullptr, nullptr,
            reinterpret_cast<vec_fn_t>(svc_handler), Fault_Handler, nullptr,
            reinterpret_cast<vec_fn_t>(pendsv_handler),
            reinterpret_cast<vec_fn_t>(mini_os_systick_handler),
            mscm_ipi0_irqhandler, mscm_ipi1_irqhandler, mscm_ipi2_irqhandler, mscm_ipi3_irqhandler,
        }},
    };

    void Reset_Handler(void)
    {
        reg32(kScbVtorAddr) = kFlashBaseAddr;
        mini_os_barrier();

        std::uint32_t* src = &_sidata;
        std::uint32_t* dst = &_sdata;
        while (dst < &_edata)
            *dst++ = *src++;
        for (dst = &_sbss; dst < &_ebss; dst++)
            *dst = 0u;

        board_cpu_setup();
        smp_test::board::init_uart();
        __libc_init_array();
        board_ipi_irq_init();

        (void)main();
        smp_test::board::signal_exit(1u);
        for (;;)
            mini_os_wfi();
    }

    void Reset_Secondary_Handler(void)
    {
        mini_os_irq_disable();
        const mini_os_uint32_t core = mini_os_port_core_id();
        if (core == 0u || core >= static_cast<mini_os_uint32_t>(MINI_OS_CPU_NUM))
        {
            for (;;)
                mini_os_wfi();
        }
        reg32(kScbVtorAddr) = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&g_secondary_vectors[core].entries[0]));
        mini_os_barrier();

        board_cpu_setup();
        (void)mini_os_schedule_start_secondary();
        for (;;)
            mini_os_wfi();
    }
}

namespace smp_test::board
{
    void init_uart() noexcept
    {
        reg32(kLpuart2Base + kLpuartCtrlOff) |= kLpuartCtrlTeRe;
        mini_os_barrier();
    }

    void release_secondary_cores() noexcept
    {
        for (mini_os_uint32_t c = 1u; c < static_cast<mini_os_uint32_t>(MINI_OS_CPU_NUM); c++)
        {
            const std::uint32_t mc_slot = kMcMeCoreSlot[c];
            const std::uint32_t core_base = kMcMePrtn0CoreBase + 0x20u * mc_slot;

#if MINI_OS_STACK_OVERFLOW_CHECK
            mini_os_port_msp_sentinel_register(
                c, reinterpret_cast<volatile mini_os_uint32_t*>(&s_secondary_msp[c][0]));
#endif
            reg32(kMcMeBaseAddr + core_base + 0x0Cu) =
                static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&g_secondary_vectors[c].entries[0]));
            reg32(kMcMeBaseAddr + core_base + 0x00u) = 1u;
            reg32(kMcMeBaseAddr + core_base + 0x04u) = 1u;
            mini_os_barrier();
            reg32(kMcMeBaseAddr + kMcMeCtlKeyOff) = 0x00005AF0u;
            reg32(kMcMeBaseAddr + kMcMeCtlKeyOff) = 0x0000A50Fu;
            mini_os_barrier();
        }
    }

    void raw_write(const char* data, std::size_t len) noexcept
    {
        if (data == nullptr || len == 0u)
            return;
        const mini_os_irq_t irq = mini_os_lock_enter(&s_uart_lock);
        for (std::size_t i = 0u; i < len; i++)
        {
            if (data[i] == '\n')
                uart_putc_unlocked('\r');
            uart_putc_unlocked(data[i]);
        }
        mini_os_lock_exit(&s_uart_lock, irq);
    }

    void raw_puts(const char* text) noexcept
    {
        if (text == nullptr)
            return;
        const mini_os_irq_t irq = mini_os_lock_enter(&s_uart_lock);
        raw_str_unlocked(text);
        mini_os_lock_exit(&s_uart_lock, irq);
    }

    void signal_exit(std::uint32_t fail_count) noexcept
    {
        mini_os_barrier();
        reg32(kExitMagicAddr) = kExitMagicTag | (fail_count & 0xFFFFu);
        mini_os_barrier();
    }

    std::uint32_t ccr() noexcept { return reg32(kScbCcrAddr); }
    std::uint32_t cpacr() noexcept { return reg32(kScbCpacrAddr); }
    std::uint32_t active_core_target() noexcept { return static_cast<std::uint32_t>(MINI_OS_CPU_NUM); }
}

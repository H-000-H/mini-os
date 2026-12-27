@ SPDX-License-Identifier: Apache-2.0
@ file port.S
@ Cortex-M port: IRQ masking, PendSV context switch, first-thread launch, SVC, and M7 cache ops.
@ Saved thread frame (low -> high, matching mini_os_thread_stack_init):
@   [FPU build: fp_flag, r4-r11, (optional s16-s31)] / [non-FPU: r4-r11],
@   followed by hardware exception frame: r0-r3, r12, lr, pc, xpsr.
#include "mini_config.h"
    @ Reject unknown MINI_OS_ARCH early so #else branches can safely assume M3/M4/M7.
#if (MINI_OS_ARCH != MINI_OS_ARCH_M0) && (MINI_OS_ARCH != MINI_OS_ARCH_M3) && \
    (MINI_OS_ARCH != MINI_OS_ARCH_M4) && (MINI_OS_ARCH != MINI_OS_ARCH_M7)
#error "mini-os port.S: unsupported MINI_OS_ARCH value (expected 0=M0, 1=M3, 2=M4, 3=M7)"
#endif
    .syntax unified
    .thumb

    .extern mini_os_current_threads
#if MINI_OS_SMP
    .extern mini_os_port_core_id
    .extern mini_os_schedule_switch_core
#endif
    .extern mini_os_schedule_switch
    .extern g_svc_cb
    .extern g_svc_arg
    .extern mini_os_svc_dispatch
    .extern mini_os_yield_trigger
#if MINI_OS_MPU
    .extern mini_os_mpu_memmanage_c
    .extern mini_os_mpu_svc_allow
    .extern mini_os_syscall_c
    .weak   Fault_Handler
#endif
    @ Must match minierr.h (not included directly due to C typedefs in redef.h).
    .equ    MINI_OS_ASM_OK,                 0
    .equ    MINI_OS_ASM_ERR_INVAL,          -1
    .equ    MINI_OS_EXC_RETURN_THREAD_PSP, 0xFFFFFFFD  @ Return to Thread mode using PSP
    .equ    NVIC_ICSR,                      0xE000ED04
    .equ    NVIC_PENDSVSET,                 (1u<<28)
    .equ    NVIC_PENDSVCLR,                 (1u<<27)
    .equ    NVIC_IPR0,                      0xE000E400  @ 1 priority byte per IRQ
    .equ    SYSTICK_CTRL,                   0xE000E010
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    @ Force single-precision VFPv4 so s16-s31 encodings assemble identically on M4 and M7.
    .fpu  fpv4-sp-d16
#endif
    .text

@ Shared IRQ mask macros: BASEPRI (M3/M4/M7 when configured) or PRIMASK (default / M0).
.macro irq_mask_enter tmp
#if MINI_OS_IRQ_USE_BASEPRI
    ldr     \tmp, =MINI_OS_IRQ_BASEPRI_THRESHOLD
    msr     basepri, \tmp
#else
    cpsid   i
#endif
.endm

.macro irq_mask_exit tmp
#if MINI_OS_IRQ_USE_BASEPRI
    movs    \tmp, #0                @ BASEPRI = 0 unmasks all priorities
    msr     basepri, \tmp
#else
    cpsie   i
#endif
.endm

@ Restore thread state from r0 (thread->sp) onto PSP; leaves FPU flag in r3 when FPU active.
.macro restore_thread_ctx
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    ldmia   r0!, {r4-r7}            @ r8-r11 slot first, then r4-r7
    mov     r8, r4
    mov     r9, r5
    mov     r10, r6
    mov     r11, r7
    ldmia   r0!, {r4-r7}
#else
#if MINI_OS_MPU
    ldmia   r0!, {r3}               @ Restore saved CONTROL (preserve SPSEL=1, mask out FPCA)
    and     r3, r3, #3
    orr     r3, r3, #2
    msr     control, r3
    isb
#endif
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    ldmia   r0!, {r3}               @ r3 = saved FP flag (0 = basic, 1 = extended FP frame)
    cmp     r3, #0
    it      ne
    vldmiane r0!, {s16-s31}
#endif
    ldmia   r0!, {r4-r11}
#endif
    msr     psp, r0
    isb
.endm

@ Interrupt masking entry points.
    .global mini_os_irq_disable
    .thumb_func
    .type mini_os_irq_disable, %function
mini_os_irq_disable:
    irq_mask_enter r0
    bx      lr

    .global mini_os_irq_enable
    .thumb_func
    .type mini_os_irq_enable, %function
mini_os_irq_enable:
    irq_mask_exit r0
    bx      lr

    .global mini_os_irq_save
    .thumb_func
    .type mini_os_irq_save, %function
mini_os_irq_save:
#if MINI_OS_IRQ_USE_BASEPRI
    mrs     r0, basepri
    ldr     r1, =MINI_OS_IRQ_BASEPRI_THRESHOLD
    msr     basepri, r1
#else
    mrs     r0, primask
    cpsid   i
#endif
    bx      lr

    .global mini_os_irq_restore
    .thumb_func
    .type mini_os_irq_restore, %function
mini_os_irq_restore:
#if MINI_OS_IRQ_USE_BASEPRI
    msr     basepri, r0
#else
    msr     primask, r0
#endif
    bx      lr

    .global mini_os_primask_save
    .thumb_func
    .type mini_os_primask_save, %function
mini_os_primask_save:
    mrs     r0, primask
    cpsid   i
    bx      lr

    .global mini_os_primask_restore
    .thumb_func
    .type mini_os_primask_restore, %function
mini_os_primask_restore:
    msr     primask, r0
    isb
    bx      lr

@ PendSV context switch
    .global pendsv_handler
    .thumb_func
    .type pendsv_handler, %function
pendsv_handler:
    irq_mask_enter r0
    mrs     r0, psp

#if MINI_OS_SMP
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    mov     r3, lr
    push    {r0, r3}
    bl      mini_os_port_core_id
    lsls    r0, r0, #2
    ldr     r2, =mini_os_current_threads
    adds    r2, r2, r0
    pop     {r0, r3}
    mov     lr, r3
#else
    push    {r0, lr}
    bl      mini_os_port_core_id
    lsls    r0, r0, #2
    ldr     r2, =mini_os_current_threads
    adds    r2, r2, r0
    pop     {r0, lr}
#endif
#else
    ldr     r2, =mini_os_current_threads
#endif
    ldr     r1, [r2]

    cmp     r1, #0
    beq     .Lskip_save             @ NULL current thread (first switch from bootstrap): skip save

#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    @ ARMv6-M 16-bit STMIA/LDMIA only address r0-r7; write r4-r7 to high slot, r8-r11 to low slot
    @ so restore_thread_ctx pops [r8-r11, r4-r7] in exact order.
    subs    r0, r0, #16
    stmia   r0!, {r4-r7}
    subs    r0, r0, #32
    mov     r4, r8
    mov     r5, r9
    mov     r6, r10
    mov     r7, r11
    stmia   r0!, {r4-r7}
    subs    r0, r0, #16
#else
    stmdb   r0!, {r4-r11}
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    @ EXC_RETURN bit 4 == 0 indicates active FP context: push s16-s31 and a 1/0 flag word.
    movs    r3, #0
    tst     lr, #0x10
    itt     eq
    vstmdbeq r0!, {s16-s31}
    moveq   r3, #1
    stmdb   r0!, {r3}
#endif
#if MINI_OS_MPU
    mrs     r3, control
    stmdb   r0!, {r3}
#endif
#endif
    str     r0, [r1]                @ current->sp = r0

.Lskip_save:
#if MINI_OS_SMP
    @ Recover core_id from r2 = &mini_os_current_threads[core_id] to avoid a second core_id lookup in C.
    ldr     r0, =mini_os_current_threads
    subs    r0, r2, r0
    lsrs    r0, r0, #2
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    mov     r3, lr
    push    {r2, r3}
    bl      mini_os_schedule_switch_core
    pop     {r2, r3}
    mov     lr, r3
#else
    push    {r2, lr}
    bl      mini_os_schedule_switch_core
    pop     {r2, lr}
#endif
#else
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    @ ARMv6-M POP cannot write LR; stage EXC_RETURN in r3 across C call.
    mov     r3, lr
    push    {r2, r3}
    bl      mini_os_schedule_switch
    pop     {r2, r3}
    mov     lr, r3
#else
    push    {r2, lr}
    bl      mini_os_schedule_switch
    pop     {r2, lr}
#endif
#endif

    ldr     r1, [r2]
    ldr     r0, [r1]                @ r0 = next->sp

    restore_thread_ctx

#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    orr     lr, lr, #0x10           @ EXC_RETURN bit 4: 1 = basic frame, 0 = extended FP frame
    cmp     r3, #0
    it      ne
    bicne   lr, lr, #0x10
#endif
    @ Force EXC_RETURN bit 2 = 1 (Thread/PSP). Bootstrap enters PendSV from MSP
    @ while PSP holds the 0 sentinel; this transitions to PSP on first return.
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    mov     r0, lr
    movs    r1, #4
    orrs    r0, r1
    mov     lr, r0
#else
    orr     lr, lr, #4
#endif
    irq_mask_exit r0
    bx      lr

@ Launch the first thread via fake exception return onto PSP.
    .global mini_os_start_first_thread
    .thumb_func
    .type mini_os_start_first_thread, %function
mini_os_start_first_thread:
#if MINI_OS_SMP
    bl      mini_os_port_core_id
    lsls    r0, r0, #2
    ldr     r2, =mini_os_current_threads
    adds    r2, r2, r0
#else
    ldr     r2, =mini_os_current_threads
#endif
    ldr     r0, [r2]
    ldr     r0, [r0]

    restore_thread_ctx

#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    @ ARMv6-M lacks literal load to high regs; synthesize Thread/PSP EXC_RETURN in r0.
    movs    r0, #4
    rsbs    r0, r0, #0
    cpsie   i
    bx      r0
#else
    ldr     lr, =MINI_OS_EXC_RETURN_THREAD_PSP
#if MINI_OS_IRQ_USE_BASEPRI
    movs    r0, #0
    msr     basepri, r0
#endif
    cpsie   i
    bx      lr
#endif

@ PendSV trigger / cancel and CPU barriers
    .global mini_os_yield_trigger
    .thumb_func
    .type mini_os_yield_trigger, %function
mini_os_yield_trigger:
    ldr     r0, =NVIC_ICSR
    ldr     r1, =NVIC_PENDSVSET
    str     r1, [r0]
    dsb
    isb
    movs    r0, #0
    bx      lr

    .global mini_os_cancel_pendsv
    .thumb_func
    .type mini_os_cancel_pendsv, %function
mini_os_cancel_pendsv:
    ldr     r0, =NVIC_ICSR
    ldr     r1, =NVIC_PENDSVCLR
    str     r1, [r0]
    dsb
    isb
    movs    r0, #0
    bx      lr

    .global mini_os_barrier
    .thumb_func
    .type mini_os_barrier, %function
mini_os_barrier:
    dsb
    isb
    bx      lr

    .global mini_os_wfe
    .thumb_func
    .type mini_os_wfe, %function
mini_os_wfe:
    wfe
    bx      lr

    .global mini_os_sev
    .thumb_func
    .type mini_os_sev, %function
mini_os_sev:
    sev
    bx      lr

    .global mini_os_wfi
    .thumb_func
    .type mini_os_wfi, %function
mini_os_wfi:
    wfi
    bx      lr

    .global mini_os_sleep_wfi
    .thumb_func
    .type mini_os_sleep_wfi, %function
mini_os_sleep_wfi:
    dsb
    wfi
    isb
    bx      lr

    .global mini_os_pause
    .thumb_func
    .type mini_os_pause, %function
mini_os_pause:
    yield
    bx      lr

#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    .global mini_os_fpu_sync
    .thumb_func
    .type mini_os_fpu_sync, %function
mini_os_fpu_sync:
    vmrs    r0, fpscr
    dsb
    isb
    bx      lr
#endif

@ Set NVIC IRQ priority using 32-bit aligned word RMW (ARMv6-M forbids byte writes on NVIC_IPR).
    .global mini_os_nvic_set_priority
    .thumb_func
    .type mini_os_nvic_set_priority, %function
mini_os_nvic_set_priority:
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    cmp     r0, #32
#else
    cmp     r0, #240
#endif
    bhs     .Lnvic_inval
    cmp     r1, #(1 << MINI_OS_NVIC_PRIO_BITS)
    bhs     .Lnvic_inval
    push    {r4, lr}
    lsrs    r2, r0, #2
    lsls    r2, r2, #2
    ldr     r3, =NVIC_IPR0
    adds    r2, r2, r3
    movs    r3, #3
    ands    r0, r0, r3
    lsls    r0, r0, #3
    lsls    r1, r1, #(8 - MINI_OS_NVIC_PRIO_BITS)
    movs    r3, #0xFF
    ands    r1, r1, r3
    lsls    r1, r1, r0
    lsls    r3, r3, r0
    mrs     r4, primask
    cpsid   i
    ldr     r0, [r2]
    bics    r0, r0, r3
    orrs    r0, r0, r1
    str     r0, [r2]
    msr     primask, r4
    dsb
    isb
    movs    r0, #0
    pop     {r4, pc}
.Lnvic_inval:
    ldr     r0, =MINI_OS_ASM_ERR_INVAL
    bx      lr

    .global mini_os_psp_set
    .thumb_func
    .type mini_os_psp_set, %function
mini_os_psp_set:
    msr     psp, r0
    bx      lr

    .global mini_os_control_get
    .thumb_func
    .type mini_os_control_get, %function
mini_os_control_get:
    mrs     r0, control
    bx      lr

    .global mini_os_set_control
    .thumb_func
    .type mini_os_set_control, %function
mini_os_set_control:
    msr     control, r0
    isb
    bx      lr

    .global mini_os_port_in_isr
    .thumb_func
    .type mini_os_port_in_isr, %function
mini_os_port_in_isr:
    mrs     r0, ipsr
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    cmp     r0, #0
    beq     .Lnot_in_isr
    movs    r0, #1
    bx      lr
.Lnot_in_isr:
    movs    r0, #0
    bx      lr
#else
    cmp     r0, #0
    it      ne
    movne   r0, #1
    bx      lr
#endif

#if MINI_OS_MPU
    .global mini_os_svc_raise_privilege
    .thumb_func
    .type mini_os_svc_raise_privilege, %function
mini_os_svc_raise_privilege:
    svc     #MINI_OS_SVC_RAISE_PRIVILEGE
    bx      lr

    @ Controlled syscall trampoline residing in `.mini_os_syscalls`.
    @ Elevates at exact stacked PC (`mini_os_svc_gate_ret_pc`), invokes `mini_os_syscall_c`,
    @ and drops unconditionally back to `CONTROL.nPRIV = 1` before popping caller LR/PC.
    .section .mini_os_syscalls, "ax", %progbits
    .align  2
    .global mini_os_syscall
    .thumb_func
    .type mini_os_syscall, %function
mini_os_syscall:
    mrs     r12, control
    tst     r12, #1
    bne     .Lsys_unpriv
    b       mini_os_syscall_c
.Lsys_unpriv:
    push    {r4, lr}
    ldr     r4, [sp, #8]
    sub     sp, sp, #8
    str     r4, [sp, #0]
    svc     #MINI_OS_SVC_RAISE_PRIVILEGE
    .global mini_os_svc_gate_ret_pc
mini_os_svc_gate_ret_pc:
    bl      mini_os_syscall_c
    add     sp, sp, #8
    movs    r3, #MINI_OS_CONTROL_REGISTER_PSP_USER
    msr     control, r3
    isb
    pop     {r4, pc}
    .size   mini_os_syscall, . - mini_os_syscall
    .text
#endif

@ SVC entry: fast-path privilege elevation ONLY at exact `mini_os_svc_gate_ret_pc` on valid PSP;
@ falls back to g_svc_cb / mini_os_svc_dispatch for custom SVC numbers.
    .global svc_handler
    .thumb_func
    .type svc_handler, %function
svc_handler:
#if MINI_OS_ARCH == MINI_OS_ARCH_M0
    @ ARMv6-M lacks immediate TST; shift EXC_RETURN bit 2 into carry (1 = PSP, 0 = MSP).
    mov     r0, lr
    lsls    r0, r0, #29
    bcc     .Luse_msp
#else
    tst     lr, #4                  @ EXC_RETURN bit 2: 1 = PSP, 0 = MSP
    beq     .Luse_msp
#endif
    mrs     r0, psp
    b       .Lsvc_done
.Luse_msp:
    mrs     r0, msp
.Lsvc_done:
#if MINI_OS_MPU
    ldr     r1, [r0, #24]           @ stacked PC
    ldrb    r2, [r1, #-2]           @ Thumb SVC imm8 byte
    cmp     r2, #MINI_OS_SVC_RAISE_PRIVILEGE
    bne     .Lsvc_slow
    tst     lr, #4                  @ Require Thread PSP origin
    beq     .Lsvc_deny
    bic     r1, r1, #1
    ldr     r2, =mini_os_svc_gate_ret_pc
    bic     r2, r2, #1
    cmp     r1, r2
    bne     .Lsvc_deny
    push    {r0, lr}
    bl      mini_os_mpu_svc_allow
    mov     r1, r0
    pop     {r0, lr}
    cmp     r1, #0
    beq     .Lsvc_deny
    movs    r1, #MINI_OS_CONTROL_REGISTER_PSP_PRIVILEGE
    msr     control, r1
    isb
.Lsvc_deny:
    bx      lr
.Lsvc_slow:
#endif
    ldr     r1, =g_svc_cb
    ldr     r1, [r1]
    ldr     r2, =g_svc_arg
    ldr     r2, [r2]
    push    {r1, lr}                @ Preserve EXC_RETURN across bl (even reg count keeps 8B align)
    bl      mini_os_svc_dispatch
    pop     {r1, pc}                @ Load EXC_RETURN into PC to return from exception

    .global mini_os_port_sp_get
    .thumb_func
    .type mini_os_port_sp_get, %function
mini_os_port_sp_get:
    mov     r0, sp
    bx      lr

#if MINI_OS_MPU
@ MemManage exception handler: isolates unprivileged thread MPU faults without crashing kernel.
    .global memmanage_handler
    .thumb_func
    .type memmanage_handler, %function
memmanage_handler:
    tst     lr, #4                  @ EXC_RETURN bit 2: 1 = PSP, 0 = MSP
    beq     .Lmm_use_msp
    mrs     r0, psp
    b       .Lmm_call
.Lmm_use_msp:
    mrs     r0, msp
.Lmm_call:
    mov     r1, lr
    push    {r1, lr}
    bl      mini_os_mpu_memmanage_c
    cmp     r0, #0
    beq     .Lmm_escalate
    pop     {r1, pc}
.Lmm_escalate:
    pop     {r1, lr}
    ldr     r0, =Fault_Handler
    cmp     r0, #0
    beq     .Lmm_halt
    bx      r0
.Lmm_halt:
    b       .Lmm_halt
#endif

@ Cortex-M7 L1 cache maintenance (32-byte lines; CMSIS / RT-Thread / Zephyr sequences).
#if MINI_OS_ARCH == MINI_OS_ARCH_M7
    .equ    SCB_CCR,              0xE000ED14
    .equ    SCB_CCSIDR,           0xE000ED80
    .equ    SCB_CSSELR,           0xE000ED84
    .equ    SCB_ICIALLU,          0xE000EF50  @ I-cache invalidate all to PoU
    .equ    SCB_ICIMVAU,          0xE000EF58  @ I-cache invalidate by MVA to PoU
    .equ    SCB_DCIMVAC,          0xE000EF5C  @ D-cache invalidate by MVA to PoC
    .equ    SCB_DCISW,            0xE000EF60  @ D-cache invalidate by set/way
    .equ    SCB_DCCMVAC,          0xE000EF68  @ D-cache clean by MVA to PoC
    .equ    SCB_DCCIMVAC,         0xE000EF70  @ D-cache clean + invalidate by MVA to PoC
    .equ    SCB_DCCISW,           0xE000EF74  @ D-cache clean + invalidate by set/way
    .equ    MINI_OS_CACHE_LINE_BYTES, 32

    .global mini_os_icache_enable
    .thumb_func
    .type mini_os_icache_enable, %function
mini_os_icache_enable:
    dsb
    isb
    ldr     r0, =SCB_ICIALLU
    movs    r1, #0
    str     r1, [r0]
    dsb
    isb
    ldr     r0, =SCB_CCR
    ldr     r1, [r0]
    movs    r2, #1
    lsl     r2, r2, #17             @ CCR.IC (bit 17)
    orr     r1, r1, r2
    str     r1, [r0]
    dsb
    isb
    bx      lr

    .global mini_os_icache_disable
    .thumb_func
    .type mini_os_icache_disable, %function
mini_os_icache_disable:
    dsb
    isb
    ldr     r0, =SCB_CCR
    ldr     r1, [r0]
    movs    r2, #1
    lsl     r2, r2, #17             @ CCR.IC (bit 17)
    bics    r1, r1, r2
    str     r1, [r0]
    dsb
    isb
    bx      lr

@ Maintain cache lines covering [r0, r0 + r1) via SCB register in r3.
.macro cache_maint_by_addr_r3
    cbz     r1, 2f
    bic     r2, r0, #(MINI_OS_CACHE_LINE_BYTES - 1) @ Align start down to cache line
    subs    r0, r0, r2
    adds    r1, r1, r0
    dsb
1:
    cmp     r1, #0
    ble     3f
    str     r2, [r3]
    add     r2, r2, #MINI_OS_CACHE_LINE_BYTES
    sub     r1, r1, #MINI_OS_CACHE_LINE_BYTES
    b       1b
3:
    dsb
    isb
2:
.endm

    .global mini_os_icache_invalidate_by_addr
    .thumb_func
    .type mini_os_icache_invalidate_by_addr, %function
mini_os_icache_invalidate_by_addr:
    ldr     r3, =SCB_ICIMVAU
    cache_maint_by_addr_r3
    bx      lr

@ Iterate all L1 D-cache sets/ways and write set/way command to register in \reg (DCISW or DCCISW).
@ Uses only caller-saved r0-r3 and r12 (stackless, LR untouched: safe across DCISW/DCCISW).
.macro dcache_maint_all reg
    ldr     r0, =SCB_CSSELR
    movs    r1, #0
    str     r1, [r0]                @ Select L1 D-cache
    dsb
    ldr     r0, =SCB_CCSIDR
    ldr     r0, [r0]
    ubfx    r1, r0, #13, #15        @ NumSets - 1
    ubfx    r2, r0, #3, #10         @ Associativity (ways - 1)
1:
    mov     r0, r2
2:
    lsl     r12, r1, #5             @ Set[13:5]
    orr     r12, r12, r0, lsl #30   @ Way[31:30] | Set[13:5]
    str     r12, [\reg]
    subs    r0, r0, #1
    bpl     2b
    subs    r1, r1, #1
    bpl     1b
    dsb
.endm

    .global mini_os_dcache_enable
    .thumb_func
    .type mini_os_dcache_enable, %function
mini_os_dcache_enable:
    ldr     r0, =SCB_CCR
    ldr     r1, [r0]
    tst     r1, #(1 << 16)          @ Already enabled: skip DCISW so live dirty lines are kept
    bne     .Ldcache_en_done
    dsb
    isb
    ldr     r3, =SCB_DCISW
    dcache_maint_all r3             @ Invalidate all lines before enabling
    ldr     r0, =SCB_CCR
    ldr     r1, [r0]
    orr     r1, r1, #(1 << 16)      @ CCR.DC (bit 16)
    str     r1, [r0]
    dsb
    isb
.Ldcache_en_done:
    bx      lr

    .global mini_os_dcache_disable
    .thumb_func
    .type mini_os_dcache_disable, %function
mini_os_dcache_disable:
    dsb
    ldr     r0, =SCB_CCR
    ldr     r1, [r0]
    bic     r1, r1, #(1 << 16)      @ CCR.DC (bit 16)
    str     r1, [r0]
    dsb
    ldr     r3, =SCB_DCCISW
    dcache_maint_all r3             @ Clean + invalidate dirty lines after disabling
    isb
    bx      lr

    .global mini_os_dcache_ops
    .thumb_func
    .type mini_os_dcache_ops, %function
mini_os_dcache_ops:
    and     r3, r2, #(MINI_OS_CACHE_FLUSH | MINI_OS_CACHE_INVALIDATE)
    cmp     r3, #(MINI_OS_CACHE_FLUSH | MINI_OS_CACHE_INVALIDATE)
    bne     .Ldcache_ops_single
    ldr     r3, =SCB_DCCIMVAC
    b       .Ldcache_ops_run
.Ldcache_ops_single:
    tst     r2, #MINI_OS_CACHE_FLUSH
    bne     .Ldcache_ops_flush
    tst     r2, #MINI_OS_CACHE_INVALIDATE
    bne     .Ldcache_ops_inv
    ldr     r0, =MINI_OS_ASM_ERR_INVAL
    bx      lr
.Ldcache_ops_flush:
    ldr     r3, =SCB_DCCMVAC
    b       .Ldcache_ops_run
.Ldcache_ops_inv:
    ldr     r3, =SCB_DCIMVAC
.Ldcache_ops_run:
    cache_maint_by_addr_r3
    movs    r0, #0
    bx      lr
#endif /* MINI_OS_ARCH == MINI_OS_ARCH_M7 */

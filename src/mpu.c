/**
 * @file mpu.c
 * @author H-000-H
 * @brief ARMv7-M hardware MPU driver, `.mini_os_syscalls` privilege gate, and MemManage isolation.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#include <mpu.h>

#if MINI_OS_MPU

#include "critical_internal.h"
#include "minierr.h"
#include <event.h>
#include <mbox.h>
#include <mini_config.h>
#include <mutex.h>
#include <permission.h>
#include <port.h>
#include <queue.h>
#include <redef.h>
#include <schedule.h>
#include <semaphore.h>
#include <thread.h>
#include <topic.h>

/* ARMv7-M System Control Block & MPU registers */
#define MINI_OS_SCB_SHCSR (*(volatile mini_os_uint32_t*)0xE000ED24u)
#define MINI_OS_SCB_CFSR (*(volatile mini_os_uint32_t*)0xE000ED28u)
#define MINI_OS_SCB_MMFAR (*(volatile mini_os_uint32_t*)0xE000ED34u)
#define MINI_OS_SCB_SHCSR_MEMFAULTENA (1u << 16)

#define MINI_OS_MPU_TYPE (*(volatile mini_os_uint32_t*)0xE000ED90u)
#define MINI_OS_MPU_CTRL (*(volatile mini_os_uint32_t*)0xE000ED94u)
#define MINI_OS_MPU_RNR (*(volatile mini_os_uint32_t*)0xE000ED98u)
#define MINI_OS_MPU_RBAR (*(volatile mini_os_uint32_t*)0xE000ED9Cu)
#define MINI_OS_MPU_RASR (*(volatile mini_os_uint32_t*)0xE000EDA0u)

#define MINI_OS_MPU_CTRL_ENABLE (1u << 0)
#define MINI_OS_MPU_CTRL_PRIVDEFENA (1u << 2)

#define MINI_OS_MPU_RASR_ENABLE (1u << 0)
#define MINI_OS_MPU_RASR_XN (1u << 28)
#define MINI_OS_MPU_RASR_AP_PRIV_RW (1u << 24)
#define MINI_OS_MPU_RASR_AP_UNPRIV_RO (2u << 24)
#define MINI_OS_MPU_RASR_AP_FULL_RW (3u << 24)
#define MINI_OS_MPU_RASR_ATTR_RAM ((1u << 17) | (1u << 16)) /* C=1, B=1, S=0 (normal WBWA RAM) */
#define MINI_OS_MPU_RASR_ATTR_FLASH (1u << 17)              /* C=1, B=0 (Flash RX) */

static mini_os_mpu_fault_hook_t s_fault_hook = MINI_OS_NULL;
static void*                    s_fault_context = MINI_OS_NULL;
static mini_os_mpu_region_t     s_shared_region;
static mini_os_bool_t           s_mpu_ready[MINI_OS_CPU_NUM] = {0};

#if MINI_OS_SMP
static void mini_os_mpu_sync_remote_core(mini_os_uint32_t remote_core)
{
    mini_os_uint32_t self = mini_os_cpu_id();

    if (remote_core >= (mini_os_uint32_t)MINI_OS_CPU_NUM || remote_core == self || mini_os_smp_is_core_online(remote_core) == MINI_OS_FALSE)
        return;
    (void)mini_os_ipi_send(remote_core, MINI_OS_IPI_OP_MPU_SYNC);
}

static void mini_os_mpu_broadcast_sync(void)
{
    mini_os_uint32_t self = mini_os_cpu_id();
    mini_os_uint32_t mask = mini_os_smp_online_mask();
    mini_os_uint32_t c;

    for (c = 0u; c < (mini_os_uint32_t)MINI_OS_CPU_NUM; c++)
    {
        if (c != self && (mask & (1u << c)) != 0u)
            mini_os_mpu_sync_remote_core(c);
    }
}
#endif

/* Pre-main auto-init so MPU and MemManage are live before first unprivileged thread starts. */
MINI_OS_CONSTRUCTOR(MINI_OS_STACK_SENTINEL_CONSTRUCTOR)
static void mini_os_mpu_auto_init_ctor(void) { (void)mini_os_mpu_init(); }

mini_os_size_t mini_os_mpu_align_size(mini_os_size_t size)
{
    mini_os_size_t pow2 = 32u;

    while (pow2 < size && pow2 < 0x80000000u)
        pow2 <<= 1u;
    return pow2;
}

mini_os_err_t mini_os_mpu_encode_region(const void* base, mini_os_size_t size, mini_os_uint8_t perm, mini_os_bool_t executable, mini_os_mpu_region_t* out_region)
{
    mini_os_uint32_t size_bits;
    mini_os_uint32_t ap;
    mini_os_uint32_t attr;
    mini_os_uint32_t xn;

    if (base == MINI_OS_NULL || out_region == MINI_OS_NULL || size < 32u || (size & (size - 1u)) != 0u)
        return MINI_OS_ERR_INVAL;
    if (((mini_os_size_t)base & (size - 1u)) != 0u)
        return MINI_OS_ERR_INVAL;
    if ((perm & (MINI_OS_PERM_READ | MINI_OS_PERM_WRITE)) == 0u)
        return MINI_OS_ERR_INVAL;

    size_bits = (mini_os_uint32_t)MINI_OS_CTZ((mini_os_uint32_t)size) - 1u;
    if ((perm & MINI_OS_PERM_WRITE) != 0u)
        ap = MINI_OS_MPU_RASR_AP_FULL_RW;
    else
        ap = MINI_OS_MPU_RASR_AP_UNPRIV_RO;

    attr = (executable != MINI_OS_FALSE) ? MINI_OS_MPU_RASR_ATTR_FLASH : MINI_OS_MPU_RASR_ATTR_RAM;
    xn = (executable != MINI_OS_FALSE) ? 0u : MINI_OS_MPU_RASR_XN;

    out_region->rbar = ((mini_os_uint32_t)(mini_os_size_t)base) & ~0x1Fu;
    out_region->rasr = MINI_OS_MPU_RASR_ENABLE | (size_bits << 1u) | ap | attr | xn;
    out_region->base = base;
    out_region->size = size;
    out_region->perm = perm;
    out_region->in_use = MINI_OS_TRUE;
    return MINI_OS_OK;
}

static void mini_os_mpu_write_hw_slot(mini_os_uint32_t slot, mini_os_uint32_t rbar, mini_os_uint32_t rasr)
{
    MINI_OS_MPU_RNR = slot;
    MINI_OS_MPU_RASR = 0u;
    MINI_OS_MPU_RBAR = rbar;
    MINI_OS_MPU_RASR = rasr;
}

mini_os_err_t mini_os_mpu_init(void)
{
    mini_os_uint32_t dregion = (MINI_OS_MPU_TYPE >> 8u) & 0xFFu;
    mini_os_uint32_t i;
    mini_os_irq_t    irq;

    if (dregion < 8u)
        return MINI_OS_ERR_NOTSUPP;

    irq = mini_os_mpu_lock_enter();
    MINI_OS_MPU_CTRL = 0u;
    for (i = 0u; i < 8u; i++)
        mini_os_mpu_write_hw_slot(i, 0u, 0u);

    /* Region 0: Flash code + rodata -> Unprivileged RO + Executable */
    {
        mini_os_uint32_t size_bits = (mini_os_uint32_t)MINI_OS_CTZ((mini_os_uint32_t)MINI_OS_MPU_FLASH_SIZE) - 1u;

        mini_os_mpu_write_hw_slot(0u, (mini_os_uint32_t)MINI_OS_MPU_FLASH_BASE & ~0x1Fu, MINI_OS_MPU_RASR_ENABLE | (size_bits << 1u) | MINI_OS_MPU_RASR_AP_UNPRIV_RO | MINI_OS_MPU_RASR_ATTR_FLASH);
    }
    if (s_shared_region.in_use != MINI_OS_FALSE)
    {
        mini_os_port_smp_cache_sync(&s_shared_region, sizeof(s_shared_region), MINI_OS_FALSE);
        mini_os_mpu_write_hw_slot(1u, s_shared_region.rbar, s_shared_region.rasr);
    }

    MINI_OS_SCB_SHCSR |= MINI_OS_SCB_SHCSR_MEMFAULTENA;
    MINI_OS_MPU_CTRL = MINI_OS_MPU_CTRL_ENABLE | MINI_OS_MPU_CTRL_PRIVDEFENA;
    mini_os_barrier();
    s_mpu_ready[mini_os_cpu_id()] = MINI_OS_TRUE;
    mini_os_mpu_lock_exit(irq);
    return MINI_OS_OK;
}

mini_os_bool_t mini_os_mpu_is_ready_core(mini_os_uint32_t core_id)
{
    if (core_id >= (mini_os_uint32_t)MINI_OS_CPU_NUM)
        return MINI_OS_FALSE;
    return s_mpu_ready[core_id];
}

void mini_os_mpu_sync_local(void)
{
    mini_os_uint32_t  core = mini_os_cpu_id();
    mini_os_thread_t* current;

    if (s_mpu_ready[core] == MINI_OS_FALSE)
        return;
    mini_os_port_smp_cache_sync(&s_shared_region, sizeof(s_shared_region), MINI_OS_FALSE);
    if (s_shared_region.in_use != MINI_OS_FALSE)
        mini_os_mpu_write_hw_slot(1u, s_shared_region.rbar, s_shared_region.rasr);
    else
        mini_os_mpu_write_hw_slot(1u, 0u, 0u);

    current = mini_os_thread_get_current();
    if (current != MINI_OS_NULL && current->is_unprivileged != MINI_OS_FALSE)
    {
        mini_os_port_smp_cache_sync(current->mpu_regions, sizeof(current->mpu_regions), MINI_OS_FALSE);
        mini_os_mpu_switch_thread(current);
    }
    else
        mini_os_barrier();
}

mini_os_err_t mini_os_mpu_set_shared_region(const void* base, mini_os_size_t size, mini_os_uint8_t perm)
{
    mini_os_mpu_region_t reg;
    mini_os_err_t        err;
    mini_os_irq_t        irq;

    if (base == MINI_OS_NULL && size == 0u)
    {
        irq = mini_os_mpu_lock_enter();
        MINI_OS_MEMSET(&s_shared_region, 0, sizeof(s_shared_region));
        if (s_mpu_ready[mini_os_cpu_id()] != MINI_OS_FALSE)
            mini_os_mpu_write_hw_slot(1u, 0u, 0u);
        mini_os_barrier();
        mini_os_port_smp_cache_sync(&s_shared_region, sizeof(s_shared_region), MINI_OS_TRUE);
        mini_os_mpu_lock_exit(irq);
#if MINI_OS_SMP
        mini_os_mpu_broadcast_sync();
#endif
        return MINI_OS_OK;
    }

    err = mini_os_mpu_encode_region(base, size, perm, MINI_OS_FALSE, &reg);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_mpu_lock_enter();
    s_shared_region = reg;
    if (s_mpu_ready[mini_os_cpu_id()] != MINI_OS_FALSE)
        mini_os_mpu_write_hw_slot(1u, reg.rbar, reg.rasr);
    mini_os_barrier();
    mini_os_port_smp_cache_sync(&s_shared_region, sizeof(s_shared_region), MINI_OS_TRUE);
    mini_os_mpu_lock_exit(irq);
#if MINI_OS_SMP
    mini_os_mpu_broadcast_sync();
#endif
    return MINI_OS_OK;
}

mini_os_err_t mini_os_mpu_set_fault_hook(mini_os_mpu_fault_hook_t hook, void* context)
{
    mini_os_irq_t irq = mini_os_mpu_lock_enter();

    s_fault_hook = hook;
    s_fault_context = (hook != MINI_OS_NULL) ? context : MINI_OS_NULL;
    mini_os_mpu_lock_exit(irq);
    return MINI_OS_OK;
}

void mini_os_mpu_switch_thread(struct mini_os_thread* thread)
{
    mini_os_uint32_t i;

    if (s_mpu_ready[mini_os_cpu_id()] == MINI_OS_FALSE || thread == MINI_OS_NULL)
        return;

    if (thread->is_unprivileged == MINI_OS_FALSE)
        return; /* Privileged threads rely on PRIVDEFENA; no slot reload needed */

    mini_os_mpu_write_hw_slot(2u, thread->mpu_stack_rbar, thread->mpu_stack_rasr);
    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_MPU_REGION_SLOTS; i++)
        if (thread->mpu_regions[i].in_use != MINI_OS_FALSE)
            mini_os_mpu_write_hw_slot(3u + i, thread->mpu_regions[i].rbar, thread->mpu_regions[i].rasr);
        else
            mini_os_mpu_write_hw_slot(3u + i, 0u, 0u);
    mini_os_barrier();
}

/* Commit modified MPU slot to local hardware (if current), sync cache, unlock, and shoot down remote core if active. */
static void mini_os_mpu_commit_slot_unlock(struct mini_os_thread* thread, mini_os_uint32_t slot, mini_os_uint32_t rbar, mini_os_uint32_t rasr, mini_os_irq_t irq)
{
#if MINI_OS_SMP
    mini_os_uint32_t remote = (mini_os_uint32_t)MINI_OS_CPU_NUM;
#endif
    mini_os_bool_t is_cur = (thread == mini_os_thread_get_current()) ? MINI_OS_TRUE : MINI_OS_FALSE;

    if (thread->is_unprivileged != MINI_OS_FALSE)
    {
        if (is_cur != MINI_OS_FALSE && s_mpu_ready[mini_os_cpu_id()] != MINI_OS_FALSE)
            mini_os_mpu_write_hw_slot(3u + slot, rbar, rasr);
        mini_os_barrier();
    }
    mini_os_port_smp_cache_sync(thread->mpu_regions, sizeof(thread->mpu_regions), MINI_OS_TRUE);
#if MINI_OS_SMP
    if (is_cur == MINI_OS_FALSE && thread->is_unprivileged != MINI_OS_FALSE && MINI_OS_ATOMIC_LOAD(&thread->on_cpu, MINI_OS_ACQUIRE) != MINI_OS_FALSE)
        remote = (mini_os_uint32_t)thread->core_id;
#endif
    mini_os_mpu_lock_exit(irq);
#if MINI_OS_SMP
    mini_os_mpu_sync_remote_core(remote);
#endif
}

mini_os_err_t mini_os_mpu_thread_grant(struct mini_os_thread* thread, const void* base, mini_os_size_t size, mini_os_uint8_t perm)
{
    mini_os_mpu_region_t reg;
    mini_os_err_t        err;
    mini_os_uint32_t     i;
    mini_os_int32_t      match_idx = -1;
    mini_os_int32_t      free_idx = -1;
    mini_os_irq_t        irq;

    if (thread == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    err = mini_os_mpu_encode_region(base, size, perm, MINI_OS_FALSE, &reg);
    if (err != MINI_OS_OK)
        return err;

    irq = mini_os_mpu_lock_enter();
    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_MPU_REGION_SLOTS; i++)
    {
        if (thread->mpu_regions[i].in_use != MINI_OS_FALSE && thread->mpu_regions[i].base == base && thread->mpu_regions[i].size == size)
        {
            match_idx = (mini_os_int32_t)i;
            break;
        }
        if (thread->mpu_regions[i].in_use == MINI_OS_FALSE && free_idx < 0)
            free_idx = (mini_os_int32_t)i;
    }
    if (match_idx < 0)
        match_idx = free_idx;
    if (match_idx < 0)
    {
        mini_os_mpu_lock_exit(irq);
        return MINI_OS_ERR_NOSPC;
    }
    i = (mini_os_uint32_t)match_idx;
    thread->mpu_regions[i].rbar = reg.rbar;
    thread->mpu_regions[i].rasr = reg.rasr;
    thread->mpu_regions[i].base = reg.base;
    thread->mpu_regions[i].size = reg.size;
    thread->mpu_regions[i].perm = reg.perm;
    thread->mpu_regions[i].in_use = MINI_OS_TRUE;
    mini_os_mpu_commit_slot_unlock(thread, i, reg.rbar, reg.rasr, irq);
    return MINI_OS_OK;
}

void mini_os_mpu_thread_revoke(struct mini_os_thread* thread, const void* base, mini_os_size_t size)
{
    mini_os_uint32_t i;
    mini_os_irq_t    irq;

    if (thread == MINI_OS_NULL || base == MINI_OS_NULL)
        return;

    irq = mini_os_mpu_lock_enter();
    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_MPU_REGION_SLOTS; i++)
    {
        if (thread->mpu_regions[i].in_use != MINI_OS_FALSE && thread->mpu_regions[i].base == base && (size == 0u || thread->mpu_regions[i].size == size))
        {
            MINI_OS_MEMSET(&thread->mpu_regions[i], 0, sizeof(thread->mpu_regions[i]));
            mini_os_mpu_commit_slot_unlock(thread, i, 0u, 0u, irq);
            return;
        }
    }
    mini_os_mpu_lock_exit(irq);
}

void mini_os_mpu_window_open_current(const void* base, mini_os_size_t size, mini_os_uint8_t perm)
{
    mini_os_thread_t* current = mini_os_thread_get_current();

    if (current != MINI_OS_NULL && current->is_unprivileged != MINI_OS_FALSE)
        (void)mini_os_mpu_thread_grant(current, base, size, perm);
}

void mini_os_mpu_window_close_current(const void* base, mini_os_size_t size)
{
    mini_os_thread_t* current = mini_os_thread_get_current();

    if (current != MINI_OS_NULL && current->is_unprivileged != MINI_OS_FALSE)
        mini_os_mpu_thread_revoke(current, base, size);
}

static mini_os_bool_t mini_os_range_contains(const void* region_base, mini_os_size_t region_size, const void* ptr, mini_os_size_t len)
{
    mini_os_size_t r_start = (mini_os_size_t)region_base;
    mini_os_size_t r_end = r_start + region_size;
    mini_os_size_t p_start = (mini_os_size_t)ptr;
    mini_os_size_t p_end = p_start + len;

    if (len == 0u || region_size == 0u || p_end < p_start || r_end < r_start)
        return MINI_OS_FALSE;
    return (p_start >= r_start && p_end <= r_end) ? MINI_OS_TRUE : MINI_OS_FALSE;
}

mini_os_bool_t mini_os_mpu_ptr_accessible(const struct mini_os_thread* thread, const void* ptr, mini_os_size_t size, mini_os_bool_t write)
{
    mini_os_uint32_t i;

    if (thread == MINI_OS_NULL || ptr == MINI_OS_NULL || size == 0u)
        return MINI_OS_FALSE;
    if (thread->is_unprivileged == MINI_OS_FALSE)
        return MINI_OS_TRUE;

    /* 1. Thread's own PSP stack is always RW */
    if (mini_os_range_contains(thread->stack_addr, thread->stack_size, ptr, size) != MINI_OS_FALSE)
        return MINI_OS_TRUE;

    /* 2. Flash .rodata / code window is always RO (never writable) */
    if (write == MINI_OS_FALSE &&
        mini_os_range_contains((const void*)(mini_os_size_t)MINI_OS_MPU_FLASH_BASE, (mini_os_size_t)MINI_OS_MPU_FLASH_SIZE, ptr, size) != MINI_OS_FALSE)
        return MINI_OS_TRUE;

    /* 3. Optional shared Region 1 */
    if (s_shared_region.in_use != MINI_OS_FALSE && mini_os_range_contains(s_shared_region.base, s_shared_region.size, ptr, size) != MINI_OS_FALSE)
    {
        if (write == MINI_OS_FALSE || (s_shared_region.perm & MINI_OS_PERM_WRITE) != 0u)
            return MINI_OS_TRUE;
    }

    /* 4. Per-thread dynamic MPU slots (Regions 3..7) */
    for (i = 0u; i < (mini_os_uint32_t)MINI_OS_MPU_REGION_SLOTS; i++)
    {
        if (thread->mpu_regions[i].in_use != MINI_OS_FALSE && mini_os_range_contains(thread->mpu_regions[i].base, thread->mpu_regions[i].size, ptr, size) != MINI_OS_FALSE)
        {
            if (write == MINI_OS_FALSE || (thread->mpu_regions[i].perm & MINI_OS_PERM_WRITE) != 0u)
                return MINI_OS_TRUE;
        }
    }
    return MINI_OS_FALSE;
}

mini_os_uint32_t mini_os_mpu_svc_allow(const void* psp)
{
    const mini_os_thread_t* self = mini_os_thread_get_current();
    mini_os_size_t          sp = (mini_os_size_t)psp;
    mini_os_size_t          base;
    mini_os_size_t          top;

    if (self == MINI_OS_NULL || self->is_unprivileged == MINI_OS_FALSE || self->stack_addr == MINI_OS_NULL || self->stack_size < 160u)
        return 0u;
    base = (mini_os_size_t)self->stack_addr + 128u;
    top = (mini_os_size_t)self->stack_addr + self->stack_size;
    return (sp >= base && sp <= top - 32u) ? 1u : 0u;
}

mini_os_uint32_t mini_os_mpu_memmanage_c(mini_os_uint32_t* frame, mini_os_uint32_t exc_return)
{
    mini_os_thread_t*        current = mini_os_thread_get_current();
    mini_os_uint32_t         cfsr = MINI_OS_SCB_CFSR;
    mini_os_uint32_t         mmfsr = cfsr & 0xFFu;
    mini_os_uint32_t         mmfar = MINI_OS_SCB_MMFAR;
    mini_os_uint32_t         pc = (frame != MINI_OS_NULL) ? frame[6] : 0u;
    mini_os_mpu_fault_hook_t hook;
    void*                    ctx;

    /* Only isolate faults originating from genuinely unprivileged Thread/PSP execution. */
    if (current == MINI_OS_NULL || current->is_unprivileged == MINI_OS_FALSE || (exc_return & 0x4u) == 0u || (mini_os_control_get() & 1u) == 0u)
        return 0u;

    /* Clear sticky MMFSR fault bits (write-1-to-clear). */
    MINI_OS_SCB_CFSR = mmfsr;
    hook = s_fault_hook;
    ctx = s_fault_context;
    if (hook != MINI_OS_NULL)
        hook(current, mmfar, mmfsr, pc, ctx);

    mini_os_thread_fault_terminate(current);
    return 1u;
}

/* Reject forged, misaligned, type-mismatched, or user-accessible kernel handles. */
static mini_os_bool_t mini_os_mpu_sram_kernel_ptr(const mini_os_thread_t* self, const void* ptr, mini_os_size_t size)
{
    mini_os_size_t start = (mini_os_size_t)ptr;
    mini_os_size_t end = start + size;

    if (ptr == MINI_OS_NULL || size == 0u || (start & 3u) != 0u || end < start)
        return MINI_OS_FALSE;
    if (start < 0x20000000u || end > 0x40000000u)
        return MINI_OS_FALSE;
    if (self != MINI_OS_NULL && self->is_unprivileged != MINI_OS_FALSE && mini_os_mpu_ptr_accessible(self, ptr, size, MINI_OS_FALSE) != MINI_OS_FALSE)
        return MINI_OS_FALSE;
    return MINI_OS_TRUE;
}

static mini_os_bool_t mini_os_mpu_obj_valid(const mini_os_thread_t* self, const void* ptr, mini_os_size_t size, const mini_os_obj_t* obj, mini_os_uint32_t expected_magic)
{
    if (mini_os_mpu_sram_kernel_ptr(self, ptr, size) == MINI_OS_FALSE)
        return MINI_OS_FALSE;
    if (obj == MINI_OS_NULL || obj->obj_magic != expected_magic)
        return MINI_OS_FALSE;
    return MINI_OS_TRUE;
}

static mini_os_bool_t mini_os_mpu_thread_valid(const mini_os_thread_t* self, const mini_os_thread_t* target)
{
    if (mini_os_mpu_sram_kernel_ptr(self, target, sizeof(mini_os_thread_t)) == MINI_OS_FALSE)
        return MINI_OS_FALSE;
    if (target->thread_magic != MINI_OS_THREAD_MAGIC || target->state == MINI_OS_THREAD_STATE_INVALID)
        return MINI_OS_FALSE;
    return MINI_OS_TRUE;
}

/* Privileged C dispatcher entered ONLY from `mini_os_syscall` trampoline in port.S (which drops nPRIV on exit). */
mini_os_err_t mini_os_syscall_c(mini_os_syscall_id_t id, mini_os_uint32_t a0, mini_os_uint32_t a1, mini_os_uint32_t a2, mini_os_uint32_t a3)
{
    mini_os_thread_t* self = mini_os_thread_get_current();
    mini_os_err_t     ret = MINI_OS_ERR_INVAL;

    switch (id)
    {
    case MINI_OS_SYS_THREAD_DELAY_MS:
        ret = mini_os_thread_delay_ms(a0);
        break;
    case MINI_OS_SYS_THREAD_DELAY_TICK:
        ret = mini_os_thread_delay_tick(a0);
        break;
    case MINI_OS_SYS_THREAD_YIELD:
        ret = mini_os_thread_yield();
        break;
    case MINI_OS_SYS_THREAD_EXIT:
        mini_os_thread_exit((void*)(mini_os_size_t)a0);
        break;
    case MINI_OS_SYS_SEM_TAKE:
    {
        mini_os_semaphore_t* s = (mini_os_semaphore_t*)(mini_os_size_t)a0;

        if (mini_os_mpu_obj_valid(self, s, sizeof(mini_os_semaphore_t), &s->obj, MINI_OS_OBJ_MAGIC_SEM) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_semaphore_take(s, (mini_os_tick_t)a1);
        break;
    }
    case MINI_OS_SYS_SEM_GIVE:
    {
        mini_os_semaphore_t* s = (mini_os_semaphore_t*)(mini_os_size_t)a0;

        if (mini_os_mpu_obj_valid(self, s, sizeof(mini_os_semaphore_t), &s->obj, MINI_OS_OBJ_MAGIC_SEM) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_semaphore_give(s);
        break;
    }
    case MINI_OS_SYS_MUTEX_LOCK:
    {
        mini_os_mutex_t* m = (mini_os_mutex_t*)(mini_os_size_t)a0;

        if (mini_os_mpu_obj_valid(self, m, sizeof(mini_os_mutex_t), &m->obj, MINI_OS_OBJ_MAGIC_MUTEX) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_mutex_lock(m, (mini_os_tick_t)a1);
        break;
    }
    case MINI_OS_SYS_MUTEX_UNLOCK:
    {
        mini_os_mutex_t* m = (mini_os_mutex_t*)(mini_os_size_t)a0;

        if (mini_os_mpu_obj_valid(self, m, sizeof(mini_os_mutex_t), &m->obj, MINI_OS_OBJ_MAGIC_MUTEX) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_mutex_unlock(m);
        break;
    }
    case MINI_OS_SYS_QUEUE_SEND:
    {
        mini_os_queue_t* q = (mini_os_queue_t*)(mini_os_size_t)a0;
        const void*      msg = (const void*)(mini_os_size_t)a1;

        if (mini_os_mpu_obj_valid(self, q, sizeof(mini_os_queue_t), &q->obj, MINI_OS_OBJ_MAGIC_QUEUE) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, msg, q->msg_size, MINI_OS_FALSE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_queue_send(q, msg, (mini_os_tick_t)a2);
        break;
    }
    case MINI_OS_SYS_QUEUE_RECEIVE:
    {
        mini_os_queue_t* q = (mini_os_queue_t*)(mini_os_size_t)a0;
        void*            msg = (void*)(mini_os_size_t)a1;

        if (mini_os_mpu_obj_valid(self, q, sizeof(mini_os_queue_t), &q->obj, MINI_OS_OBJ_MAGIC_QUEUE) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, msg, q->msg_size, MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_queue_receive(q, msg, (mini_os_tick_t)a2);
        break;
    }
#if MINI_OS_EVENT
    case MINI_OS_SYS_EVENT_SET:
    {
        mini_os_event_t* e = (mini_os_event_t*)(mini_os_size_t)a0;

        if (mini_os_mpu_obj_valid(self, e, sizeof(mini_os_event_t), &e->obj, MINI_OS_OBJ_MAGIC_EVENT) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_event_set(e, a1);
        break;
    }
    case MINI_OS_SYS_EVENT_WAIT:
    {
        mini_os_event_t*  e = (mini_os_event_t*)(mini_os_size_t)a0;
        mini_os_uint32_t* out = (mini_os_uint32_t*)(mini_os_size_t)a3;

        if (mini_os_mpu_obj_valid(self, e, sizeof(mini_os_event_t), &e->obj, MINI_OS_OBJ_MAGIC_EVENT) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, out, sizeof(mini_os_uint32_t), MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_event_wait(e, a1, (mini_os_tick_t)a2, out);
        break;
    }
#endif
    case MINI_OS_SYS_TOPIC_PUBLISH:
    {
        mini_os_topic_t* t = (mini_os_topic_t*)(mini_os_size_t)a0;
        const void*      data = (const void*)(mini_os_size_t)a1;

        if (mini_os_mpu_obj_valid(self, t, sizeof(mini_os_topic_t), &t->obj, MINI_OS_OBJ_MAGIC_TOPIC) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, data, t->msg_size, MINI_OS_FALSE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_topic_publish(t, data);
        break;
    }
    case MINI_OS_SYS_TOPIC_READ:
    {
        mini_os_topic_t* t = (mini_os_topic_t*)(mini_os_size_t)a0;
        void*            out = (void*)(mini_os_size_t)a1;

        if (mini_os_mpu_obj_valid(self, t, sizeof(mini_os_topic_t), &t->obj, MINI_OS_OBJ_MAGIC_TOPIC) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, out, t->msg_size, MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_topic_read(t, out, (mini_os_tick_t)a2);
        break;
    }
    case MINI_OS_SYS_TOPIC_PEEK:
    {
        mini_os_topic_t* t = (mini_os_topic_t*)(mini_os_size_t)a0;
        void*            out = (void*)(mini_os_size_t)a1;

        if (mini_os_mpu_obj_valid(self, t, sizeof(mini_os_topic_t), &t->obj, MINI_OS_OBJ_MAGIC_TOPIC) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, out, t->msg_size, MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_topic_peek(t, out);
        break;
    }
    case MINI_OS_SYS_MBOX_ACQUIRE_SEND:
    {
        mini_os_mbox_t* m = (mini_os_mbox_t*)(mini_os_size_t)a0;
        void**          out_buf = (void**)(mini_os_size_t)a1;

        if (mini_os_mpu_obj_valid(self, m, sizeof(mini_os_mbox_t), &m->obj, MINI_OS_OBJ_MAGIC_MBOX) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, out_buf, sizeof(void*), MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_mbox_acquire_send(m, out_buf, (mini_os_tick_t)a2);
        break;
    }
    case MINI_OS_SYS_MBOX_POST:
    {
        mini_os_mbox_t*   m = (mini_os_mbox_t*)(mini_os_size_t)a0;
        mini_os_thread_t* tgt = (mini_os_thread_t*)(mini_os_size_t)a2;

        if (mini_os_mpu_obj_valid(self, m, sizeof(mini_os_mbox_t), &m->obj, MINI_OS_OBJ_MAGIC_MBOX) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else if (tgt != MINI_OS_NULL && mini_os_mpu_thread_valid(self, tgt) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_mbox_post(m, (mini_os_size_t)a1, tgt);
        break;
    }
    case MINI_OS_SYS_MBOX_CLAIM:
    {
        mini_os_mbox_t* m = (mini_os_mbox_t*)(mini_os_size_t)a0;
        const void**    out_buf = (const void**)(mini_os_size_t)a1;
        mini_os_size_t* out_len = (mini_os_size_t*)(mini_os_size_t)a2;

        if (mini_os_mpu_obj_valid(self, m, sizeof(mini_os_mbox_t), &m->obj, MINI_OS_OBJ_MAGIC_MBOX) == MINI_OS_FALSE || mini_os_mpu_ptr_accessible(self, out_buf, sizeof(const void*), MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else if (out_len != MINI_OS_NULL && mini_os_mpu_ptr_accessible(self, out_len, sizeof(mini_os_size_t), MINI_OS_TRUE) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_mbox_claim(m, out_buf, out_len, (mini_os_tick_t)a3);
        break;
    }
    case MINI_OS_SYS_MBOX_RELEASE:
    {
        mini_os_mbox_t* m = (mini_os_mbox_t*)(mini_os_size_t)a0;

        if (mini_os_mpu_obj_valid(self, m, sizeof(mini_os_mbox_t), &m->obj, MINI_OS_OBJ_MAGIC_MBOX) == MINI_OS_FALSE)
            ret = MINI_OS_ERR_PERM;
        else
            ret = mini_os_mbox_release(m);
        break;
    }
    default:
        ret = MINI_OS_ERR_NOTSUPP;
        break;
    }

    return ret;
}

#endif /* MINI_OS_MPU */

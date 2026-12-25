/**
 * @file critical.h
 * @author H-000-H
 * @brief Public critical-section and unified spinlock primitives.
 * @details When MINI_OS_SMP == 0, locks and critical sections collapse cleanly to
 *          local interrupt save/restore. When MINI_OS_SMP == 1, they mask local
 *          interrupts, support same-core reentrant nesting, and synchronize
 *          atomically across cores.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef CRITICAL_H
#define CRITICAL_H

#if MINI_OS_SMP
typedef struct mini_os_smp_lock
{
    mini_os_atomic_int8_t   locked;         /**< 0 = unlocked, 1 = locked */
    mini_os_atomic_uint32_t owner_plus_one; /**< 0 = unowned, (core_id + 1) = owning core */
    mini_os_uint32_t        nest;           /**< Recursive lock depth on owning core */
    mini_os_irq_t           saved_irq;      /**< Saved local IRQ state for mini_os_spinlock_lock/unlock */
} mini_os_smp_lock_t;

#define MINI_OS_SMP_LOCK_INIT {0, 0u, 0u, 0}

typedef mini_os_smp_lock_t mini_os_spinlock_t;
#define MINI_OS_SPINLOCK_INIT MINI_OS_SMP_LOCK_INIT

void          mini_os_lock_init(mini_os_smp_lock_t* lock);
mini_os_irq_t mini_os_lock_enter(mini_os_smp_lock_t* lock);
void          mini_os_lock_exit(mini_os_smp_lock_t* lock, mini_os_irq_t irq_level);

mini_os_err_t mini_os_spinlock_init(mini_os_spinlock_t* spinlock);
mini_os_err_t mini_os_spinlock_lock(mini_os_spinlock_t* spinlock);
mini_os_err_t mini_os_spinlock_unlock(mini_os_spinlock_t* spinlock);
mini_os_err_t mini_os_spinlock_is_locked(mini_os_spinlock_t* spinlock, mini_os_bool_t* locked);

/* Coarse application critical section (local IRQ mask + global kernel SMP lock). */
mini_os_irq_t mini_os_critical_enter(void);
void          mini_os_critical_exit(mini_os_irq_t irq_level);
void          mini_os_critical_enter_raw(void);
void          mini_os_critical_exit_raw(void);
#else
typedef struct mini_os_smp_lock
{
    mini_os_irq_t   saved_irq; /**< Outermost saved local IRQ state */
    mini_os_uint8_t nest;      /**< Recursive lock depth */
} mini_os_smp_lock_t;

#define MINI_OS_SMP_LOCK_INIT {0, 0u}

typedef mini_os_smp_lock_t mini_os_spinlock_t;
#define MINI_OS_SPINLOCK_INIT MINI_OS_SMP_LOCK_INIT

MINI_OS_STATIC_INLINE void mini_os_lock_init(mini_os_smp_lock_t* lock)
{
    if (lock != MINI_OS_NULL)
    {
        lock->saved_irq = 0;
        lock->nest = 0u;
    }
}

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_lock_enter(mini_os_smp_lock_t* lock)
{
    (void)lock;
    return mini_os_irq_save();
}

MINI_OS_STATIC_INLINE void mini_os_lock_exit(mini_os_smp_lock_t* lock, mini_os_irq_t irq_level)
{
    (void)lock;
    mini_os_irq_restore(irq_level);
}

MINI_OS_STATIC_INLINE mini_os_irq_t mini_os_critical_enter(void) { return mini_os_irq_save(); }
MINI_OS_STATIC_INLINE void          mini_os_critical_exit(mini_os_irq_t irq_level) { mini_os_irq_restore(irq_level); }
MINI_OS_STATIC_INLINE void          mini_os_critical_enter_raw(void) { mini_os_irq_disable(); }
MINI_OS_STATIC_INLINE void          mini_os_critical_exit_raw(void) { mini_os_irq_enable(); }
#endif /* MINI_OS_SMP */

/** Non-nestable critical section: unconditionally masks/unmasks interrupts (plus SMP lock when enabled). */
#define MINI_OS_ENTER_CRITICAL() mini_os_critical_enter_raw()
#define MINI_OS_EXIT_CRITICAL() mini_os_critical_exit_raw()

/** Nestable critical section: saves and restores prior interrupt state (plus SMP lock when enabled). */
#define MINI_OS_ENTER_CRITICAL_STRICT() mini_os_critical_enter()
#define MINI_OS_EXIT_CRITICAL_STRICT(irq_level) mini_os_critical_exit(irq_level)

#endif /* CRITICAL_H */

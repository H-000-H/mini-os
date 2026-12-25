/**
 * @file spinlock.h
 * @author H-000-H
 * @brief Unified spinlock compatibility API backed by critical.h.
 * @details Single semantic model across the entire kernel and applications:
 *  - When MINI_OS_SMP == 1: masks local interrupts, supports same-core recursive locking
 *    (`owner_plus_one` + `nest`), and busy-waits atomically across cores (`mini_os_smp_lock_t`).
 *  - When MINI_OS_SMP == 0: collapses to reentrant local IRQ save/restore with zero atomic overhead.
 * @copyright SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPINLOCK_H
#define SPINLOCK_H
#include "minierr.h"
#include <redef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#if !MINI_OS_SMP
MINI_OS_STATIC_INLINE mini_os_err_t mini_os_spinlock_init(mini_os_spinlock_t* spinlock)
{
    if (spinlock == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    mini_os_lock_init(spinlock);
    return MINI_OS_OK;
}

MINI_OS_STATIC_INLINE mini_os_err_t mini_os_spinlock_lock(mini_os_spinlock_t* spinlock)
{
    mini_os_irq_t irq;

    if (spinlock == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    irq = mini_os_irq_save();
    if (spinlock->nest == 0u)
        spinlock->saved_irq = irq;
    spinlock->nest++;
    return MINI_OS_OK;
}

MINI_OS_STATIC_INLINE mini_os_err_t mini_os_spinlock_unlock(mini_os_spinlock_t* spinlock)
{
    if (spinlock == MINI_OS_NULL || spinlock->nest == 0u)
        return MINI_OS_ERR_INVAL;
    spinlock->nest--;
    if (spinlock->nest == 0u)
    {
        mini_os_irq_t irq = spinlock->saved_irq;

        spinlock->saved_irq = 0;
        mini_os_irq_restore(irq);
    }
    return MINI_OS_OK;
}

MINI_OS_STATIC_INLINE mini_os_err_t mini_os_spinlock_is_locked(mini_os_spinlock_t* spinlock, mini_os_bool_t* locked)
{
    if (spinlock == MINI_OS_NULL || locked == MINI_OS_NULL)
        return MINI_OS_ERR_INVAL;
    *locked = (spinlock->nest > 0u) ? MINI_OS_TRUE : MINI_OS_FALSE;
    return MINI_OS_OK;
}
#endif /* !MINI_OS_SMP */

#ifdef __cplusplus
}
#endif
#endif /* SPINLOCK_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_SPINLOCK_H
#define HV_ARCH_SPINLOCK_H

#include <types.h>

/* Atomically return *p and store *p + 1: LDADD where the board's cores have
 * LSE (board.mk), else an LDXR/STXR loop, which has no bound. */
static inline u32 atomic_arch_fetch_inc_u32(u32 *p)
{
    return __atomic_fetch_add(p, 1U, __ATOMIC_RELAXED);
}

/* Spin-wait hint. */
static inline void cpu_arch_relax(void)
{
    __asm__ volatile("yield");
}

#endif /* HV_ARCH_SPINLOCK_H */

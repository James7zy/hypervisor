/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_SPINLOCK_H
#define HV_ARCH_SPINLOCK_H

#include <types.h>

int sched_yield(void);

/* x86's arch hooks, but a waiter yields: with more threads than free CPUs,
 * waiters that only pause keep ThreadSanitizer's lock on the ticket word
 * read-held, and the holder's unlock never gets to write it. */
static inline u32 atomic_arch_fetch_inc_u32(u32 *p)
{
    return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);
}

static inline void cpu_arch_relax(void)
{
    (void)sched_yield();
}

#endif /* HV_ARCH_SPINLOCK_H */

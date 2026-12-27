/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_SPINLOCK_H
#define HV_ARCH_SPINLOCK_H

#include <types.h>

/* x86's arch hooks for the race test, plus one stop: the next spin_lock of
 * the lock whose ticket counter is race_lock_at first runs race_lock_hook,
 * so a directed case lands another pCPU's write right there. */
extern u32 *race_lock_at;
void race_lock_hook(void);

static inline u32 atomic_arch_fetch_inc_u32(u32 *p)
{
    if (p == __atomic_load_n(&race_lock_at, __ATOMIC_RELAXED))
        race_lock_hook();
    return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);
}

static inline void cpu_arch_relax(void)
{
    __asm__ volatile("pause");
}

#endif /* HV_ARCH_SPINLOCK_H */

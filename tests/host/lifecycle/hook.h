/* SPDX-License-Identifier: BSD-3-Clause */
/* Force-included before every source of lifecycle_model_test: each atomic
 * access and each lock is a point where the seed may let another pCPU run
 * (life_yield), and a spinning pCPU always lets one (life_spin). */
#ifndef HV_TEST_LIFECYCLE_HOOK_H
#define HV_TEST_LIFECYCLE_HOOK_H

#include <types.h>

void life_yield(void);
void life_spin(void);

/* in place of <arch/spinlock.h>; the lock itself is the product's */
#define HV_ARCH_SPINLOCK_H
static inline u32 atomic_arch_fetch_inc_u32(u32 *p)
{
    life_yield();
    return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);
}
static inline void cpu_arch_relax(void) { life_spin(); }

#define __atomic_load_n(p, o) __extension__ ({ life_yield(); __atomic_load_n(p, o); })
#define __atomic_store_n(p, v, o) __extension__ ({ \
        __typeof__(*(p)) new_ = (v); \
        life_yield(); \
        __atomic_store_n(p, new_, o); })
#define __atomic_exchange_n(p, v, o) __extension__ ({ life_yield(); __atomic_exchange_n(p, v, o); })
#define __atomic_compare_exchange_n(p, e, d, w, s, f) __extension__ ({ \
        life_yield(); \
        __atomic_compare_exchange_n(p, e, d, w, s, f); })

/* and a full fence runs a directed case's host_on_barrier */
#include <arch/barrier.h>
#define __atomic_thread_fence(o) host_barrier()

#endif /* HV_TEST_LIFECYCLE_HOOK_H */

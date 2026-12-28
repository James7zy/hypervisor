/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_SPINLOCK_H
#define HV_ARCH_SPINLOCK_H

#include <types.h>

/* x86's arch hooks for the race test, plus one stop: the next spin_lock of
 * the lock whose ticket counter is race_lock_at first runs race_lock_hook,
 * so a directed case lands another pCPU's write right there. Before that,
 * race_lock_seen gets every lock (its ticket counter); race_unlock_seen
 * every one just let go. */
extern u32 *race_lock_at;
void race_lock_hook(void);
void race_lock_seen(u32 *p);

static inline u32 atomic_arch_fetch_inc_u32(u32 *p)
{
    race_lock_seen(p);
    if (p == __atomic_load_n(&race_lock_at, __ATOMIC_RELAXED))
        race_lock_hook();
    return __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);
}

static inline void cpu_arch_relax(void)
{
    __asm__ volatile("pause");
}

/* the lock itself is the product's */
#define spin_unlock spin_unlock_product
#include <spinlock.h>
#undef spin_unlock
void race_unlock_seen(struct spinlock *l);
static inline void spin_unlock(struct spinlock *l)
{
    spin_unlock_product(l);
    race_unlock_seen(l);
}

/* the product's own full fences stop at host_on_barrier too */
#include <arch/barrier.h>
#define __atomic_thread_fence(order) host_barrier()

/* Set by a directed case: another pCPU's steps, run once, right after the
 * next atomic load of the bool at host_bool_at. Weak, as host_on_barrier. */
__attribute__((weak)) const volatile void *host_bool_at;
__attribute__((weak)) void (*host_on_bool)(void);
static inline void host_bool_read(const volatile void *p)
{
    if (p == host_bool_at) {
        host_bool_at = NULL;
        host_on_bool();
    }
}
#define __atomic_load_n(p, order) __extension__ ({ \
    __typeof__(*(p)) val_ = __atomic_load_n(p, order); \
    if (__builtin_types_compatible_p(__typeof__(*(p)), bool)) \
        host_bool_read(p); \
    val_; })

#endif /* HV_ARCH_SPINLOCK_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_TEST_ARCH_BARRIER_H
#define HV_TEST_ARCH_BARRIER_H

/* Set by a directed case: another pCPU's steps, run once, right at the next
 * barrier. Unset (every other test) nothing runs. It shows that a barrier is
 * there and between which accesses, not that it is strong enough. Weak: each
 * file that includes this has it, the linker keeps one. */
__attribute__((weak)) void (*host_on_barrier)(void);

/* Host-test shim for <arch/barrier.h>: a full fence for both. */
static inline void host_barrier(void)
{
    void (*f)(void) = host_on_barrier;

    if (f != (void (*)(void))0) {
        host_on_barrier = (void (*)(void))0;
        f();
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
static inline void dmb_ish(void) { host_barrier(); }
static inline void dsb_ish(void) { host_barrier(); }

#endif /* HV_TEST_ARCH_BARRIER_H */

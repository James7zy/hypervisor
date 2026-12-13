/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_TEST_ARCH_BARRIER_H
#define HV_TEST_ARCH_BARRIER_H

/* Host-test shim for <arch/barrier.h>: a full fence for both. */
static inline void dmb_ish(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void dsb_ish(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

#endif /* HV_TEST_ARCH_BARRIER_H */

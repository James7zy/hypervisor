/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_BARRIER_H
#define HV_ARCH_BARRIER_H

/* Inner-shareable barriers, as functions so a host test can supply its
 * own (tests/host/arch/barrier.h): the host assembler has no dmb/dsb. */
static inline void dmb_ish(void) { __asm__ volatile("dmb ish" ::: "memory"); }
static inline void dsb_ish(void) { __asm__ volatile("dsb ish" ::: "memory"); }

#endif /* HV_ARCH_BARRIER_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VIRQ_H
#define HV_VIRQ_H

#include <types.h>
#include <spinlock.h>

/*
 * HV-042: the generic virq core (ADR-0033). Common code owns each VM's shared
 * external interrupt lines -- who may drive a line, whether it is level or
 * edge, whether it is asserted -- and asks the arch where a line goes. The
 * interrupt controller's own state (pending, priority, enable) stays in the
 * arch. Host-testable: no registers.
 */

struct vm;

/* Size of each VM's line number space; covers GIC SPIs and x86 GSIs. */
#define VIRQ_MAX 1024U

/* Who drives a line. NONE: unclaimed, any source may pulse it. */
#define VIRQ_SRC_NONE  0U
#define VIRQ_SRC_VUART 1U
#define VIRQ_SRC_DM    2U   /* the Service VM's device model (hypercall) */
#define VIRQ_SRC_PTDEV 3U   /* a passed-through physical interrupt */

struct virq_line {
    u8 owner;
    u8 level;      /* level-triggered: delivered while asserted */
    u8 asserted;
};

struct virq_table {
    struct spinlock  lock;
    struct virq_line line[VIRQ_MAX];
};

void virq_init(struct vm *m);
/* Claim `virq` for `src`; -1 if out of range or another source holds it. */
int  virq_claim(struct vm *m, u32 virq, u8 src, bool level);
/* Drive a level line; low -> high delivers once. -1 on a bad line/source. */
int  virq_set_level(struct vm *m, u32 virq, u8 src, bool high);
/* Deliver one edge. -1 on a bad line/source or on a level line. */
int  virq_pulse(struct vm *m, u32 virq, u8 src);
/* The arch saw the guest EOI a level line: deliver again if still high. */
void virq_eoi(struct vm *m, u32 virq);

#endif /* HV_VIRQ_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VIRQ_H
#define HV_VIRQ_H

#include <types.h>
#include <spinlock.h>
#include <hv_timer.h>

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

/* Who drives a line. NONE: unclaimed; the first non-PTDEV user claims it. */
#define VIRQ_SRC_NONE  0U
#define VIRQ_SRC_VUART 1U
#define VIRQ_SRC_DM    2U   /* the Service VM's device model (hypercall) */
#define VIRQ_SRC_PTDEV 3U   /* a passed-through physical interrupt */
#define VIRQ_SRC_HV    4U   /* the hypervisor itself: the io_req upcall, the vwdt */

struct virq_line {
    u8 owner;
    u8 level;      /* level-triggered: delivered while asserted */
    u8 asserted;
};

struct virq_table {
    struct spinlock  lock;
    struct virq_line line[VIRQ_MAX];
    /* HV-036: injection throttle, set by the Service VM. A delivery from
     * the DM or a passthrough source opens a window of thr_period counts;
     * deliveries inside it wait in thr_pend (coalesced, one bit a line)
     * until thr_timer closes it. Under `lock`. */
    u64              thr_period;   /* cpu_arch_now() counts; 0 = off */
    bool             thr_open;     /* a window is running: thr_timer armed */
    u32              thr_pend[VIRQ_MAX / 32U];
    struct hv_timer  thr_timer;
};

/* vcpu_arch_virq_raise flag (HV-042/ARM-b): report this delivery's guest
 * EOI through virq_eoi. Set for software level lines only: an edge needs no
 * resample, a passthrough line's physical link reports itself. */
#define VIRQ_RAISE_RESAMPLE 1U

void virq_init(struct vm *m);
/* Claim `virq` for `src`; -1 if out of range or another source holds it. */
int  virq_claim(struct vm *m, u32 virq, u8 src, bool level);
/* HV-019/common: give up `virq` (lowered, unclaimed); -1 unless `src` owns it. */
int  virq_release(struct vm *m, u32 virq, u8 src);
/* Drive a level line; low -> high delivers once. An unclaimed line is first
 * claimed, as a level line, by `src` (never PTDEV). -1 on a bad line/source
 * or an edge line. */
int  virq_set_level(struct vm *m, u32 virq, u8 src, bool high);
/* Deliver one edge. An unclaimed line is first claimed, as an edge line, by
 * `src` (never by PTDEV, which claims through ptdev_assign): one injector per
 * line. -1 on a bad line/source or a level line. */
int  virq_pulse(struct vm *m, u32 virq, u8 src);
/* The arch saw the guest EOI a level line: deliver again if still high. A
 * passthrough line is lowered and handed to ptdev_eoi instead: only the
 * physical line knows whether the device still asserts. */
void virq_eoi(struct vm *m, u32 virq);
/* HV-036: at most one delivery event per `period` counts (0 = off) for the
 * VM's DM and passthrough lines; held deliveries are coalesced and made when
 * the window closes. A running window keeps its deadline. */
void virq_throttle(struct vm *m, u64 period);
/* HV-036: throttle off and held deliveries dropped (VM create/reset/destroy;
 * the caller holds the VM's lifecycle lock, so no throttle call races it). */
void virq_throttle_reset(struct vm *m);

#endif /* HV_VIRQ_H */

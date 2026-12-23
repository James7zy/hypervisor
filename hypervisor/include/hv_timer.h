/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_HV_TIMER_H
#define HV_HV_TIMER_H

/*
 * Hypervisor timers (ADR-0041): one deadline-ordered queue per pCPU, run
 * from that pCPU's physical timer interrupt. A timer is a deadline and a
 * callback, embedded in its user's own structure; one-shot only (a
 * periodic user re-adds itself from the callback). Deadlines are in
 * cpu_arch_now() counts. Callers run with hypervisor interrupts masked.
 */
#include <types.h>

struct hv_timer {
    u64 deadline;
    /* Interrupt context, masked: must return. Re-adding itself takes a
     * deadline after cpu_arch_now(), or it runs again in the same expiry
     * (one not later than the snapshot loops). */
    void (*fn)(struct hv_timer *t);
    struct hv_timer *next;
    u32 pcpu;                           /* its queue, or HV_TIMER_IDLE */
};

#define HV_TIMER_IDLE      (~0U)
#define HV_TIMER_INIT(f)   ((struct hv_timer){ .fn = (f), .pcpu = HV_TIMER_IDLE })

/* (Re)arm t on pcpu's queue -- the caller's own pCPU -- taking it off any
 * queue first; t may sit on another pCPU's queue only if that owner is
 * quiesced (as for del: its callback could re-add t there meanwhile). Reprograms the physical timer when t is the new head or was
 * the old one, so what is programmed is never later than the true head (a
 * del's stale value only costs an early interrupt). */
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline);
/* Take t off its queue, from any pCPU; no-op when idle. Does not reprogram:
 * the early interrupt that may follow finds nothing due. Does not wait for
 * a callback already running on the owning pCPU, and racing an add there
 * it may lose (the timer ends up armed): a remote caller stops the owner
 * first (VM reset / destroy run on a quiesced vCPU). Quiescing stops the
 * vCPU, not its pCPU's timer interrupt: a user whose callback changes its
 * own state holds its own lock across the callback and across del plus
 * teardown (ADR-0041 amendment). */
void hv_timer_del(struct hv_timer *t);
/* pcpu's timer interrupt (the caller's own pCPU): run every timer due by
 * now, earliest first, each with the queue lock released, then program the
 * physical timer to the new head (~0: off). */
void hv_timer_expire(u32 pcpu);
/* pcpu's earliest deadline, ~0 when its queue is empty. A lock-free
 * sample for the hv shell: it may race an add or an expiry there. */
u64 hv_timer_next(u32 pcpu);

#endif /* HV_HV_TIMER_H */

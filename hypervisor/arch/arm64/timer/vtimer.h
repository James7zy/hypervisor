/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VTIMER_H
#define HV_VTIMER_H

struct vcpu;

#define CNTV_CTL_ENABLE (1ULL << 0)
#define CNTV_CTL_IMASK  (1ULL << 1)

/* Configure the EL1 virtual timer for the guest: let EL1 read the physical
 * counter/timer without trapping (CNTHCTL_EL2=0b11) and use a zero virtual
 * offset (CNTVOFF_EL2=0). Must be called before vm_run(). */
void vtimer_init(void);

/* A blocked vCPU's wake-up (ADR-0041 rule 5): the earlier of its CNTV and
 * (PPI 30 enabled) CNTP deadlines as an hv_timer on this pCPU (its affinity
 * pCPU), whose callback is sched_wake. Call at the block site, once both
 * timers are saved, on that pCPU, masked. */
void vtimer_wake_arm(struct vcpu *v);
/* Take v's wake-up off its queue, from any pCPU (reset / destroy: the
 * vCPU is stopped). */
void vtimer_wake_del(struct vcpu *v);

#endif /* HV_VTIMER_H */

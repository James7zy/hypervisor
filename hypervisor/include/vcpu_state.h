/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VCPU_STATE_H
#define HV_VCPU_STATE_H

#include <types.h>

/*
 * Per-vCPU run state (M11 slice A; ADR-0015: generic, lives in struct vcpu).
 * PSCI-visible mapping: ON = RUNNABLE ∪ RUNNING ∪ BLOCKED (suspend is still
 * "on"); ON_PENDING is the window between CPU_ON authorization and the target
 * pCPU's first pick; SYSTEM_OFF sweeps every vCPU of the VM to OFF (incl.
 * ON_PENDING — gate-① 2026-10-31 adjudication).
 */
enum vcpu_state {
    VCPU_OFF = 0,       /* zero-init: vm_init authors all vCPUs to OFF */
    VCPU_ON_PENDING,    /* CPU_ON authorized (regs authored), not yet picked */
    VCPU_RUNNABLE,      /* pickable */
    VCPU_RUNNING,       /* loaded on a pCPU (or in its exit path) */
    VCPU_BLOCKED,       /* CPU_SUSPEND retention (in-place wake, slice A) */
    VCPU_BLOCKED_IO,    /* HV-023b: waiting for an io_req completion; only
                           HC_IO_REQ_DONE wakes it (an IRQ must not) */
};

enum vcpu_event {
    VCPU_EV_CPU_ON,     /* PSCI CPU_ON authorization (OFF → ON_PENDING) */
    VCPU_EV_PICK,       /* target pCPU picked the vCPU (ON_PENDING → RUNNABLE) */
    VCPU_EV_LOAD,       /* loaded onto virtualization hardware (→ RUNNING) */
    VCPU_EV_BLOCK,      /* CPU_SUSPEND entered (RUNNING → BLOCKED) */
    VCPU_EV_WAKE,       /* wake event while blocked (BLOCKED → RUNNABLE) */
    VCPU_EV_OFF,        /* CPU_OFF / SYSTEM_OFF sweep (→ OFF) */
    VCPU_EV_YIELD,      /* cooperative WFI yield (RUNNING → RUNNABLE, M11 B1;
                           B2's block/wake may absorb this edge — ADR-0018
                           records the pending re-ruling) */
    VCPU_EV_BLOCK_IO,   /* MMIO miss published (RUNNING → BLOCKED_IO) */
    VCPU_EV_WAKE_IO,    /* io_req completion (BLOCKED_IO → RUNNABLE) */
};

/*
 * Atomically apply event `e`. Returns 0 when the legal edge commits,
 * -1 on an illegal/lost-race edge (no write by this caller). Acquire/release
 * publishes the CPU_ON register file and orders cross-pCPU wake/stop.
 */
int vcpu_state_step(enum vcpu_state *s, enum vcpu_event e);
/* Publish OFF and return the state at that exact point (for stop-kick). */
enum vcpu_state vcpu_state_stop(enum vcpu_state *s);

#endif /* HV_VCPU_STATE_H */

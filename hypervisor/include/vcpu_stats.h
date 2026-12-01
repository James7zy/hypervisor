/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VCPU_STATS_H
#define HV_VCPU_STATS_H

#include <types.h>

/*
 * HV-022 / H-167: lightweight per-vCPU diagnostic counters. Sampling only:
 * the owner pCPU increments, the EL2 shell reads from any pCPU with relaxed
 * loads; the values are not a consistent snapshot. No behavior depends on
 * them.
 */
enum vcpu_exit_reason {
    VCPU_EXIT_WFX = 0,   /* wait-for-interrupt/event */
    VCPU_EXIT_HVC,
    VCPU_EXIT_SMC,
    VCPU_EXIT_SYS,
    VCPU_EXIT_DABT,
    VCPU_EXIT_IABT,
    VCPU_EXIT_OTHER,
    VCPU_EXIT_SERROR,    /* asynchronous abort from the guest (HV-041) */
    VCPU_EXIT_COUNT
};

struct vcpu_stats {
    u32 exits[VCPU_EXIT_COUNT];
    u32 mmio;      /* local dispatch or forwarded to the Service VM */
    u32 virq_hw;
    u32 virq_sw;
    u32 line;      /* shared external line injections (ADR-0033) */
    u32 maint;
    u32 kick;
};

/* The arch maps its own exit syndrome to a reason (arm64: exit_reason.c);
 * common code only counts. */

#define VCPU_STATS_HEADER \
    "VM VCPU WFX HVC SMC SYS DABT IABT OTHER SERR MMIO IRQH IRQS LINE MAINT KICK"

#endif /* HV_VCPU_STATS_H */

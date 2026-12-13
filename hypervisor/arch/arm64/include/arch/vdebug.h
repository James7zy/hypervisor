/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_VDEBUG_H
#define ARM64_VDEBUG_H

#include <types.h>

/*
 * A vCPU's self-hosted debug state (ARM DDI0487 D2): MDSCR_EL1's
 * SS/TDCC/KDE/MDE, the breakpoint and watchpoint pairs, and its OS lock. Every
 * guest access traps (MDCR_EL2.TDA/TDOSA), so this shadow is the truth:
 * a write updates it and the live registers (vdebug_restore), resume and
 * load write it back, put never reads it. At most VDEBUG_BRPS / WRPS
 * pairs (id_filter reports no more). Asm-free (host-tested).
 */
#define VDEBUG_BRPS 6U
#define VDEBUG_WRPS 4U
/* ID_AA64DFR0_EL1 count fields (pairs - 1) and OSLSR_EL1's lock bit */
#define DFR0_BRPS_LSB     12U
#define DFR0_WRPS_LSB     20U
#define DFR0_CTX_CMPS_LSB 28U
#define OSLSR_OSLK        (1ULL << 1)

struct vdebug {
    u64 mdscr;
    u64 bvr[VDEBUG_BRPS];
    u64 bcr[VDEBUG_BRPS];
    u64 wvr[VDEBUG_WRPS];
    u64 wcr[VDEBUG_WRPS];
    bool oslk;
};

/* The pairs this CPU has (ID_AA64DFR0_EL1.BRPs / WRPs + 1), capped. */
u32 vdebug_brps(u64 dfr0);
u32 vdebug_wrps(u64 dfr0);

/* Warm reset: everything off, the OS lock locked (as at a PE reset). */
void vdebug_reset(struct vdebug *d);

/* An Op0=2 Op1=0 access (CRn, CRm, Op2): true if it is one of the
 * registers above (a read sets *val; a write takes it), false for any
 * other debug register. Pairs past the CPU's count read 0, ignore writes. */
bool vdebug_access(struct vdebug *d, u32 crn, u32 crm, u32 op2, bool wr, u64 *val,
                   u64 dfr0);

/* What the live MDSCR_EL1 holds: none of it while the OS lock is locked. */
u64 vdebug_mdscr_hw(const struct vdebug *d);

/* Write the shadow to this pCPU's debug registers (vm.c). */
void vdebug_restore(const struct vdebug *d);

#endif

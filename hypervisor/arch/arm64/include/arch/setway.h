/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARCH_SETWAY_H
#define ARCH_SETWAY_H

#include <types.h>

/*
 * Guest set/way cache maintenance (HCR_EL2.TSW) and the cache-enable tracking
 * it needs (HCR_EL2.TVM), as KVM does it: a set/way op cleans the whole VM to
 * PoC once and starts watching SCTLR_EL1; turning the caches on or off cleans
 * again, and caches on stops the watch. Asm-free (host-tested).
 */
#define SW_FLUSH     0x1U   /* clean + invalidate the VM's Normal memory */
#define SW_TVM_ON    0x2U
#define SW_TVM_OFF   0x4U

/*
 * One clean of the whole VM split across returns to the guest, so the tick
 * and other interrupts reach EL2 in between: the trapped instruction is
 * stepped over only once the clean has reached the end, and each time it
 * traps again the clean goes on from ipa (KVM reschedules between chunks
 * of stage2_flush_vm in the same way). While the guest goes back to an
 * unfinished clean's instruction its virtual CPU interface delivers
 * nothing (vgic_deliver), so no interrupt handler of its own runs before
 * that instruction traps again: none can dirty lines already cleaned or
 * leave the instruction behind. Its PSTATE is not touched. An exit from
 * any other pc (an exception the guest took to its own EL1 there) voids
 * the clean and turns delivery back on; the instruction, if it traps
 * again, starts over: a clean may be repeated, never cut short.
 */
struct setway_clean {
    u64 pc;     /* the trapped instruction's address */
    u64 ipa;    /* where the next chunk starts */
    u64 done;   /* bytes cleaned so far */
    u32 act;    /* its SW_* bits; without SW_FLUSH no clean is under way */
};

/* A trap at pc that, on its own, asks for act: the SW_* to carry out. The
 * clean under way goes on if it is pc's; anything else starts afresh and
 * drops it. */
u32 setway_begin(struct setway_clean *c, u64 pc, u32 act);

/* A chunk of the clean ended at next (0: the whole VM is clean). True once
 * the instruction is complete, and the clean is no longer under way. */
bool setway_advance(struct setway_clean *c, u64 next);

/* An exit of the guest (synchronous or IRQ) at pc. True if it voids a clean
 * unfinished at another instruction: delivery must be on again. */
bool setway_void(struct setway_clean *c, u64 pc);

/* A trapped DC ISW/CSW/CISW; tvm: HCR_EL2.TVM is already set on this vCPU. */
u32 setway_on_dc(bool tvm);

/* A trapped SCTLR_EL1 write from `old` to `new`. */
u32 setway_on_sctlr(u64 old, u64 new_val);

/* Op0=1 Op1=0 CRn=7 sysreg ISS fields of DC ISW/CSW/CISW. */
bool setway_is_dc(u32 op0, u32 op1, u32 crn, u32 crm, u32 op2);

/*
 * The EL1 registers HCR_EL2.TVM traps on write (Op0=3, Op1=0), by
 * (CRn << 8) | (CRm << 4) | Op2. FEAT_TCR2 / SCTLR2 / S1PIE / AIE add
 * TCR2, SCTLR2, PIR* and MAIR2/AMAIR2 to the trapped set; the ID filter
 * reports those features (and S1POE, whose POR EL2 does not switch)
 * absent, so a guest never writes them. The
 * MTE set/way forms (DC *GSW, *GDSW) also trap under TSW; MTE is hidden
 * too, so they reach the unhandled branch like any undefined sysreg.
 */
#define TVM_SCTLR       ((1U << 8) | (0U << 4) | 0U)
#define TVM_TTBR0       ((2U << 8) | (0U << 4) | 0U)
#define TVM_TTBR1       ((2U << 8) | (0U << 4) | 1U)
#define TVM_TCR         ((2U << 8) | (0U << 4) | 2U)
#define TVM_AFSR0       ((5U << 8) | (1U << 4) | 0U)
#define TVM_AFSR1       ((5U << 8) | (1U << 4) | 1U)
#define TVM_ESR         ((5U << 8) | (2U << 4) | 0U)
#define TVM_FAR         ((6U << 8) | (0U << 4) | 0U)
#define TVM_MAIR        ((10U << 8) | (2U << 4) | 0U)
#define TVM_AMAIR       ((10U << 8) | (3U << 4) | 0U)
#define TVM_CONTEXTIDR  ((13U << 8) | (0U << 4) | 1U)

bool setway_is_tvm_reg(u32 op0, u32 op1, u32 enc);

#endif

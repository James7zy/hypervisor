/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_VM_H
#define HV_ARCH_VM_H

/*
 * arm64 part of the vCPU (ADR-0015). The generic struct vcpu (<vm.h>) embeds
 * struct arch_regs first and struct vcpu_arch second, so the asm-visible
 * fields keep fixed offsets from the start of struct vcpu. The C layout and
 * the asm offset macros live together here (ADR-0003, as amended by
 * ADR-0015) and are pinned by tests/checks/check_offsets*.c.
 */

#ifndef __ASSEMBLER__
#include <types.h>
#include <spinlock.h>
#include <arch/vdebug.h>
#include <arch/setway.h>

struct arch_regs {
    u64 x[31];      /* x0–x30   offset 0x000 */
    u64 sp_el1;     /*           offset 0x0F8 */
    u64 elr_el2;    /*           offset 0x100 */
    u64 spsr_el2;   /*           offset 0x108 */
};

#define SPSR_EL2_SS (1ULL << 21)
#define PSTATE_NZCV (0xFULL << 28)
#define PSTATE_DIT  (1ULL << 24)
#define PSTATE_PAN  (1ULL << 22)
#define PSTATE_SSBS (1ULL << 12)
#define PSTATE_DAIF 0x3C0ULL
#define PSTATE_EL1H 0x5ULL
#define SCTLR_EL1_SPAN  (1ULL << 23)
#define SCTLR_EL1_DSSBS (1ULL << 44)

#define ESR_EL2_IL   (1ULL << 25)          /* clear: a 16-bit T32 instruction */
#define PSTATE_BTYPE (3ULL << 10)          /* AArch64 */
#define PSTATE_NRW   (1ULL << 4)           /* AArch32 */
#define PSTATE_T     (1ULL << 5)           /* AArch32: T32 */
#define PSTATE_IT    ((3ULL << 25) | (0x3FULL << 10))   /* AArch32 IT[1:0], IT[7:2] */

/* AArch32 ITSTATE, IT[7:0], from PSTATE[26:25] (IT[1:0]) and [15:10]. */
static inline u64 pstate_itstate(u64 p)
{
    return ((p >> 8) & 0xFCULL) | ((p >> 25) & 0x3ULL);
}

/* Past the instruction `esr` trapped, which EL2 emulated, as KVM's
 * kvm_skip_instr / kvm_skip_instr32: 4 bytes, 2 for a 16-bit T32 one (IL
 * clear); in a T32 IT block ITSTATE advances (ITAdvance), which a trap
 * leaves undone. Only T32 reads IL or ITSTATE: in AArch64 those PSTATE
 * bits are others (TCO, BTYPE, SSBS), of which BTYPE is cleared: only an
 * indirect branch sets it. SS cleared: a guest stepping it
 * takes its step exception right after it (active-pending), not one
 * instruction late (as KVM's kvm_incr_pc). */
static inline void guest_skip_insn(struct arch_regs *r, u64 esr)
{
    u64 p = r->spsr_el2 & ~SPSR_EL2_SS;

    if ((p & (PSTATE_NRW | PSTATE_T)) != (PSTATE_NRW | PSTATE_T)) {
        r->elr_el2 += 4ULL;                /* A64, A32 */
        if ((p & PSTATE_NRW) == 0ULL)
            p &= ~PSTATE_BTYPE;
    } else {
        u64 it = pstate_itstate(p);

        r->elr_el2 += ((esr & ESR_EL2_IL) != 0ULL) ? 4ULL : 2ULL;
        if (it != 0ULL) {
            /* the base condition IT[7:5] stays; past the last, all clear */
            it = ((it & 0x7ULL) == 0ULL) ? 0ULL : ((it & 0xE0ULL) | ((it << 1) & 0x1FULL));
            p = (p & ~PSTATE_IT) | ((it & 0xFCULL) << 8) | ((it & 0x3ULL) << 25);
        }
    }
    r->spsr_el2 = p;
}

/* Whether the AArch32 instruction `esr` trapped passed its condition, as
 * KVM's kvm_condition_valid32: a CPU may trap a CP14/CP15/CP10 access (EC
 * 0x03-0x08, 0x0C) that failed it (IMPLEMENTATION DEFINED). The ESR's
 * COND decides if CV is set, else (T32) the IT block's; outside a block it
 * passes. Any other exit passed: its ISS there holds something else. */
static inline bool guest_cond_pass(u64 esr, u64 spsr)
{
    static const u16 cc_map[16] = {         /* per cond, bit NZCV: passes */
        0xF0F0U, 0x0F0FU, 0xCCCCU, 0x3333U, 0xFF00U, 0x00FFU, 0xAAAAU, 0x5555U,
        0x0C0CU, 0xF3F3U, 0xAA55U, 0x55AAU, 0x0A05U, 0xF5FAU, 0xFFFFU, 0U,
    };
    const u64 ec = (esr >> 26) & 0x3FULL;
    u64 cond = (esr >> 20) & 0xFULL;

    if ((ec < 0x03ULL) || ((ec > 0x08ULL) && (ec != 0x0CULL))) {
        return true;
    }
    if ((esr & (1ULL << 24)) == 0ULL) {     /* CV clear */
        const u64 it = pstate_itstate(spsr);

        if (it == 0ULL) {
            return true;
        }
        cond = it >> 4;
    }
    return ((cc_map[cond] >> ((spsr >> 28) & 0xFULL)) & 1U) != 0U;
}

/* A synchronous exception taken to the guest's EL1, as KVM's
 * enter_exception64: its offset from VBAR_EL1 by the mode it came from, */
static inline u64 guest_exc_vector(u64 old)
{
    const u64 m = old & 0x1FULL;           /* PSTATE.M[4:0] */

    if (m == PSTATE_EL1H)
        return 0x200ULL;                   /* EL1h: current EL, SP_EL1 */
    if (m == 0x4ULL)
        return 0x000ULL;                   /* EL1t: current EL, SP_EL0 */
    if ((m & 0x10ULL) == 0ULL)
        return 0x400ULL;                   /* EL0, AArch64 */
    return 0x600ULL;                       /* EL0, AArch32 */
}

/* and the PSTATE it enters with: EL1h, DAIF masked; NZCV, DIT and PAN kept,
 * PAN set unless SCTLR_EL1.SPAN (RES1 without PAN), SSBS from
 * SCTLR_EL1.DSSBS; SS, IL, UAO, BTYPE cleared. */
static inline u64 guest_exc_pstate(u64 old, u64 sctlr_el1)
{
    u64 p = old & (PSTATE_NZCV | PSTATE_DIT | PSTATE_PAN);

    if ((sctlr_el1 & SCTLR_EL1_SPAN) == 0ULL)
        p |= PSTATE_PAN;
    if ((sctlr_el1 & SCTLR_EL1_DSSBS) != 0ULL)
        p |= PSTATE_SSBS;
    return p | PSTATE_DAIF | PSTATE_EL1H;
}

/* The ESR_EL1 of the synchronous external abort a guest takes for `esr`,
 * a Stage-2 abort (ESR_EL2 EC 0x20/0x24) nothing backs, from PSTATE `old`,
 * as KVM's inject_abt64: EC from the abort and the mode it came from (EL1:
 * current EL), IL as trapped, DFSC/IFSC 0x10 (also on a stage-1 walk,
 * whose level EL2 does not know), WnR kept for a data access but on a
 * walk, every other ISS field 0. */
static inline u64 guest_sea_esr(u64 esr, u64 old)
{
    const u64 m = old & 0x1FULL;
    u64 ec = (esr >> 26) & 0x3FULL;
    u64 iss = 0x10ULL;

    if ((m == PSTATE_EL1H) || (m == 0x4ULL)) {
        ec |= 1ULL;
    }
    if ((ec == 0x24ULL) || (ec == 0x25ULL)) {
        if ((esr & (1ULL << 7)) == 0ULL) {
            iss |= esr & (1ULL << 6);
        }
    }
    return (ec << 26) | (esr & (1ULL << 25)) | iss;
}

/* An instruction abort on the fetch of the guest's own vector table (its
 * entry or, S1PTW, the walk to it): an injected abort would enter the same
 * fault again, for good. VBAR_EL1[10:0] are RES0. */
static inline bool guest_sea_loops(u64 esr, u64 far, u64 vbar)
{
    return (((esr >> 26) & 0x3FULL) == 0x20ULL) && ((far - (vbar & ~0x7FFULL)) < 0x800ULL);
}

#define VGIC_SPI_WORDS 16U   /* 1024 INTIDs */
/* LPIs of a VM with a vITS -- INTIDs 8192..16383 (GICD_TYPER.IDbits
 * reports 14 bits there). */
#define VGIC_LPI_BASE  8192U
#define VGIC_LPI_NR    8192U
#define VGIC_LPI_WORDS (VGIC_LPI_NR / 64U)

struct vcpu_arch {
    u64 hcr_el2;             /* vcpu offset 0x110 */
    u64 vttbr_el2;           /* vcpu offset 0x118 */
    u64 ich_hcr_el2;         /* vcpu offset 0x120 */
    u64 ich_vmcr_el2;        /* vcpu offset 0x128 */
    u64 ich_lr[4];           /* vcpu offset 0x130 (LR0..LR3, 0x130..0x14F) */
    /* Fields below are NOT read by the exception-entry asm — append only. */
    /* Guards spi_pend and sgi_pending below; never reset at runtime. */
    struct spinlock spi_lock;
    /* Per-vCPU virtual-timer shadow (M11 B2, D4; appended tail — keeps the
     * generic struct vcpu tail's pinned offsets stable). CNTVOFF: per-vCPU
     * offset written at load/resume. cntv_ctl/cntv_cval: saved at put
     * (IMASKed) / block (saved, timer left LIVE — gate-1 R2). */
    u64 cntvoff;
    u64 cntv_ctl;
    u64 cntv_cval;
    /* EL1 bulk set (M11 B2 T4; Q9-derived, half-list-validated, bao/xvisor
     * diff in docs/debug/m11-b2-el1-halflist.md). The per-exception asm
     * frame covers GPRs/SP/ELR/SPSR; these are what two same-VM vCPUs of
     * one pCPU would otherwise clobber across a switch. */
    struct el1_state {
        u64 sctlr_el1;
        u64 ttbr0_el1;
        u64 ttbr1_el1;
        u64 tcr_el1;
        u64 mair_el1;
        u64 vbar_el1;
        u64 cpacr_el1;
        u64 tpidr_el1;
        u64 tpidrro_el0;
        u64 contextidr_el1;
        u64 esr_el1;
        u64 far_el1;
        /* M11 C T1b (gate-1 R1): SP_EL0 is Linux's `current`; ELR/SPSR_EL1
         * hold an in-flight EL1 exception; CNTKCTL is the guest's EL0
         * timer-access/event-stream control. */
        u64 sp_el0;
        u64 elr_el1;
        u64 spsr_el1;
        u64 tpidr_el0;
        u64 par_el1;
        u64 cntkctl_el1;
        /* guest-writable with HCR_EL2.TID2 clear: selects what CCSIDR_EL1
         * reads, so a switch between the two must not change it. */
        u64 csselr_el1;
    } el1;
    /* Pending virtual SGIs (INTID 0..15 -> bits) and PPIs pended by hand
     * through GICR_ISPENDR0 (16..31), per TARGET vCPU (M11 C T2; was per
     * pCPU, wrong once a pCPU hosts several vCPUs). Written
     * cross-core under spi_lock; flushed into LR1..LR3 by the
     * pCPU whose cur_vcpu this is (vgic_flush). */
    u32 sgi_pending;
    /* Guest FP/SIMD context (M11 C T3, ADR-0020 eager): saved at put AND
     * block, restored at resume/load. Layout bound to fp.S by the pins in
     * check_offsets_target.c (q at 0, fpsr 512, fpcr 520, size 528). */
    struct fp_state {
        u64 q[64];
        u64 fpsr;
        u64 fpcr;
    } __attribute__((aligned(16))) fp;
    /* Physical Active state of the vtimer PPI 27 (M11 C, tester Critical-1).
     * HW-forwarded (LR0 HW=1): EL2 only priority-drops, the physical line
     * stays Active until THIS vCPU's guest deactivates through the LR link.
     * That state belongs to the vCPU, not the pCPU: saved at put/block,
     * forced to the incoming vCPU's value at resume/load. Left on the pCPU,
     * it silenced the next vCPU's timer until the owner came back — forever
     * if the owner was killed (SYSTEM_OFF of the other VM). */
    bool timer_ppi_active;
    /* The physical PPI's pending was set by hand for this vCPU while its
     * timer was Active (vgic_vtimer_set_pending) and EL2 has not taken it
     * yet. A pCPU's pending is not the vCPU's, so restore writes it from
     * here: set for this vCPU, cleared for any other; vgic_ppi_state
     * reads it back as GICR_ISPENDR0 bit 27. */
    bool timer_ppi_pend;
    /* PPI 27 is disabled in this vCPU's frame (from reset, or by
     * ICENABLER0), so the physical PPI 27 is masked for it until its guest
     * enables PPI 27. The vCPU's, not the pCPU's: restore applies the
     * incoming vCPU's, or one guest silences a co-resident's timer. */
    bool timer_ppi_masked;
    /* GICD/GICR ICPENDR ([0]) and ICACTIVER ([1]) writes another vCPU made
     * on this one's list (bit n of word w: INTID 32w + n), current on its
     * pCPU or switched out. Only that pCPU writes this vCPU's list, live
     * or saved, so it applies them at its next kick or this vCPU's next
     * restore (vgic_lr_clear_asked); a copy leaving the list before that
     * is dropped on its way, the clear staying for any other copy, and a
     * pend made after withdraws its clear. */
    u32 lr_clr[2][32];
    /* From vgic_cpu_off to vgic_init: the vCPU is going off, still
     * RUNNING, so its list registers take nothing (the load blanks them).
     * Set by its own pCPU; cleared by vgic_init, at its next load or by
     * the pCPU resetting it, the vCPU OFF then. Atomic: a raise on
     * another pCPU reads it (vgic_inject_spi). */
    bool lr_off;
    /* pending SPIs, and the PPIs passed through (23, 30), by INTID (bit n = INTID n, under spi_lock).
     * A set, not a queue: an edge pending twice coalesces and nothing is
     * ever dropped; vgic_flush moves them into LR1..LR3. */
    u64 spi_pend[VGIC_SPI_WORDS];
    /* Virtual running priorities belong to the vCPU, including an IRQ
     * handler suspended by a switch or killed before its EOI. */
    u64 ich_ap0r[4];
    u64 ich_ap1r[4];
    /* EL1 physical timer shadow — saved at put/block, written at
     * resume/load (fresh load zeroes it: disabled). */
    u64 cntp_ctl;
    u64 cntp_cval;
    /* the guest's DISR_EL1: with FEAT_RAS and HCR_EL2.AMO its accesses
     * reach VDISR_EL2, per pCPU. Outside el1 so the FP block stays at
     * 0x210. */
    u64 vdisr_el2;
    /* Self-hosted debug (arch/vdebug.h): reset at load, written back at
     * load/resume and by every trapped write. */
    struct vdebug dbg;
    /* MDCR_EL2 for this vCPU (vcpu_mdcr): written at load and resume. */
    u64 mdcr_el2;
    /* the ESR of the access forwarded (io_wait, set with it): its
     * completion steps past that instruction (guest_skip_insn). */
    u64 io_esr;
    /* a set/way clean split across traps (arch/setway.h) */
    struct setway_clean sw;
};

/* The guest entry behind vcpu_arch_run (vm.c sets TWI first). */
void vcpu_arch_run_asm(struct vcpu *v);

struct vm;
/* the VM has the PMU passed through: given it and real-time */
bool vm_arch_pmu(const struct vm *m);

/* Hypervisor callee-saved context, saved by vcpu_arch_run_asm and restored by
 * hv_restore (vmexit_asm.S), one slot per pCPU. */
struct hv_ctx {
    u64 x19, x20, x21, x22, x23, x24, x25, x26, x27, x28, x29;
    u64 lr;   /* offset 0x058 */
    u64 sp;   /* offset 0x060 */
};

extern void hv_restore(void) __attribute__((noreturn));   /* vmexit_asm.S */

/* per-VM arch state (was [NR_VMS] arrays in stage2.c and
 * vgic_v3_mmio.c). VCPUS_PER_VM comes from <vm.h>, which defines it before
 * including this header. */
struct vgicv3_dist {                /* GICD shadow, 1024 INTIDs */
    u32 ctlr;
    u32 igroupr[32];
    u32 enabled[32];      /* ISENABLER/ICENABLER */
    u32 ipriorityr[256];  /* 1 byte/INTID, packed 4 per word */
    u32 icfgr[64];        /* 2 bits/INTID */
    u64 irouter[988];     /* SPIs 32..1019 */
    u16 pt_phys[988];     /* passthrough pINTID per SPI, 0 = none */
    /* software level lines whose guest EOI the virq core
     * wants (bit n = INTID n; atomic, vgic_lr.h). Per VM, not per vCPU:
     * a reroute moves the pending bit, the line stays the VM's. */
    u64 resample[VGIC_SPI_WORDS];
    /* bound SPIs disabled at the physical distributor till the vCPU they are
     * routed to is switched in (bit n = INTID n; written under pt_lock) */
    u64 pt_held[VGIC_SPI_WORDS];
};

struct vgicv3_redist {              /* one GICR shadow per vCPU */
    /* RD frame */
    u32 ctlr;
    u32 waker;            /* reset: ProcessorSleep | ChildrenAsleep */
    /* SGI frame */
    u32 igroupr0;
    u32 isenabler0;       /* PPI 27 enable lands here */
    u32 ipriorityr[8];    /* 8 regs x 4 INTIDs = 32 */
    u32 icfgr1;           /* PPIs (ICFGR0 = SGIs, RO edge) */
    u64 pendbaser;        /* kept for read-back only */
};

/* the virtual ITS of a post-launched VM (vgic_its.c). Its tables
 * live in guest memory; only the LPI configuration is cached here. */
struct vits {
    struct spinlock lock;           /* everything below; never reset */
    u32 ctlr;                       /* GITS_CTLR.Enabled */
    u64 cbaser, cwriter, creadr;
    u64 baser[2];                   /* Device, Collection */
    u64 propbaser;                  /* GICR_PROPBASER, CommonLPIAff = 0 */
    /* Per LPI (INTID - VGIC_LPI_BASE): [7:2] priority, bit 0 enable, as
     * read at the last INV/INVALL/EnableLPIs; read lock-free by vgic_flush. */
    u8  lpi_cfg[VGIC_LPI_NR];
    /* The vCPU the last MAPTI, MAPI or MOVI sent each LPI to: its bit in
     * that vCPU's row only, in none after DISCARD or if there was none. */
    u64 lpi_to[VCPUS_PER_VM][VGIC_LPI_WORDS];
    /* Pending LPIs per vCPU (bit n = INTID VGIC_LPI_BASE + n), under that
     * vCPU's spi_lock like spi_pend; here, not in struct vcpu_arch, so the
     * pinned vcpu offsets stay. */
    u64 lpi_pend[VCPUS_PER_VM][VGIC_LPI_WORDS];
    /* DISCARDed or CLEARed since that vCPU last listed it, likewise: a copy
     * leaving its list registers is dropped (lr_clr_drop). */
    u64 lpi_drop[VCPUS_PER_VM][VGIC_LPI_WORDS];
    u32 dropped;                    /* MSIs the tables did not translate */
    u32 cmd_err;                    /* commands skipped: unsupported or bad */
};

struct vm_arch {
    u64 *s2_root;                   /* Stage-2 L1 root, a table-pool page */
    /* Both vCPUs can access GICD and ANY GICR frame. Zero-initialized with
     * vm[]; never reset at run time. */
    struct spinlock vgic_lock;
    struct vgicv3_dist vgicd;
    struct vgicv3_redist vgicr[VCPUS_PER_VM];
    struct vits its;                /* post-launched VMs only */
    u64 msi_slots;                  /* its MSI slots (ptdev.h), under ptdev_lock */
    /* those whose LPI is disabled till a vCPU of this VM is switched in on
     * the pCPU it goes to; written under ptdev_lock */
    u64 msi_held;
};

#endif /* !__ASSEMBLER__ */

#ifdef __ASSEMBLER__
/* Offsets from the start of struct vcpu (arch_regs is its first member). */
#define VCPU_X0         0x000
#define VCPU_SP_EL1     0x0F8
#define VCPU_ELR        0x100
#define VCPU_SPSR       0x108
#define VCPU_HCR_EL2    0x110
#define VCPU_VTTBR_EL2  0x118
#define HV_LR           0x058
#define HV_SP           0x060
#define HV_CTX_SIZE     0x068
#endif /* __ASSEMBLER__ */

#endif /* HV_ARCH_VM_H */

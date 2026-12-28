/* SPDX-License-Identifier: BSD-3-Clause */
#include <sched.h>   /* sched_wake (M11 B2) */
#include <printk.h>
#include <cpu.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <vgic.h>
#include "vgic_v3_mmio.h"
#include "vgic_sgi.h"
#include "vgic_lr.h"
#include "vgic_its.h"
#include <virq.h>         /* virq_eoi */
#include <gic_v3.h>
#include <arch/sysreg.h>
#include <arch/barrier.h>
#include <board.h>

/* Pre-entry only: IMSC starts zero and only the target guest can enable it
 * after its sole restore. Early RX cannot publish LR1. Never reset spi_lock. */
/* ICH_VTR_EL2.ListRegs ([4:0]) = implemented LR count − 1. Probed once at
 * boot (M11 B2 T6): the struct is sized for 4 — less is unsupported (BUG),
 * more is capped at 4 (QEMU implements exactly 4; RK3588 may give more,
 * using only the first 4 loses nothing correctness-wise, revisit there). */
static u32 vgic_lr_count;
static u32 vgic_apr_count;
static u32 vgic_prebits;
static u8  vgic_prio_mask;   /* the priority bits the virtual interface keeps */

void vgic_probe(void)
{
    u64 vtr = SYSREG_READ(ICH_VTR_EL2);
    /* PreBits, not LR count, determines which AP registers exist. */
    u32 prebits = (u32)((vtr >> 26) & 7ULL) + 1U;
    if (prebits < 5U || prebits > 7U) {
        printk("[hv] BUG: unsupported vGIC preemption bits %u\n", prebits);
        cpu_arch_halt();
    }
    vgic_prebits = prebits;
    vgic_prio_mask = (u8)(0xFFU << (8U - ((u32)((vtr >> 29) & 7ULL) + 1U)));
    vgic_apr_count = 1U << (prebits - 5U);
    vgic_lr_count = (u32)((vtr & 0x1FULL) + 1ULL);
    if (vgic_lr_count < 4U) {
        printk("[hv] BUG: GIC implements %u LRs < 4 (struct vcpu pins 4)\n",
               (unsigned)vgic_lr_count);
        cpu_arch_halt();
    }
    if (vgic_lr_count > 4U)
        printk("[hv] vGIC: %u LRs, using the first 4 (cap; revisit RK3588)\n",
               (unsigned)vgic_lr_count);
}

void vgic_init(struct vcpu *vcpu)
{
    /* One-off (per PE): enable the EL2 sysreg interface and let EL1 use the
     * ICC_* interface. This is the only physical GIC register M2 touches. */
    SYSREG_WRITE(ICC_SRE_EL2, ICC_SRE_EL2_SRE | ICC_SRE_EL2_ENABLE);
    asm volatile("isb");

    /* Per-vCPU virtual interface: enabled, blank VMCR and list registers.
     * The guest programs its own VPMR/VENG1 via ICC_PMR_EL1/ICC_IGRPEN1_EL1.
     * TC=1 traps the guest's ICC_SGI1R_EL1 (IPI) writes to EL2 (M3.5). */
    vcpu->arch.ich_hcr_el2  = ICH_HCR_EL2_EN | ICH_HCR_EL2_TC |
                              ICH_HCR_EL2_EOICOUNT;
    vcpu->arch.ich_vmcr_el2 = 0;
    __atomic_store_n(&vcpu->arch.ich_lr[0], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu->arch.ich_lr[1], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu->arch.ich_lr[2], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu->arch.ich_lr[3], 0, __ATOMIC_RELAXED);
    /* The SPI/LPI pending sets are kept: what was routed here while the
     * vCPU was OFF waits for it, as at a GIC for a PE powered down. A new
     * guest's start clears them (vcpu_arch_destroy, vgic_vm_reset). */
    /* Fresh context: SGIs sent to the dead one are dropped, under
     * sgi_lock: a sender's read-modify-write cannot bring one back. One
     * sent from here on is the new context's, as to a PE powering on. */
    vgic_sgi_clear_pending(vcpu, ~0U);
    vcpu->arch.timer_ppi_active = false;   /* restore clears a dead owner's */
    /* likewise its hand-pended one */
    __atomic_store_n(&vcpu->arch.timer_ppi_pend, false, __ATOMIC_RELAXED);
    /* PPI 27 is forwarded only while enabled in this vCPU's frame:
     * GICR_ISENABLER0 resets to 0 and a CPU_ON keeps the frame. Under the
     * lock the frame's ISENABLER0 / ICENABLER0 hold, so a sibling's enable
     * of this frame is not overwritten. */
    spin_lock(&vcpu->owner->arch.vgic_lock);
    vcpu->arch.timer_ppi_masked =
        (vcpu->owner->arch.vgicr[vcpu->vcpu_idx].isenabler0 & (1U << BOARD_VTIMER_IRQ)) == 0U;
    /* Clears asked of a dead list. Under the lock too: not between an
     * ICPENDR's record and its wipe of the pending sets, or the flush of
     * this load could list a cleared copy with no record left. */
    for (u32 a = 0; a < 2U; a++)
        for (u32 w = 0; w < 32U; w++)
            __atomic_store_n(&vcpu->arch.lr_clr[a][w], 0U, __ATOMIC_RELAXED);
    spin_unlock(&vcpu->owner->arch.vgic_lock);
    __atomic_store_n(&vcpu->arch.lr_off, false, __ATOMIC_RELAXED);
    for (u32 i = 0; i < 4U; i++) {
        vcpu->arch.ich_ap0r[i] = 0;
        vcpu->arch.ich_ap1r[i] = 0;
    }
}

void vgic_inject_sw(struct vcpu *vcpu, u32 vintid, u8 prio)
{
    u64 lr = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 |
             ((u64)prio << ICH_LR_PRIO_SHIFT) |
             ((u64)vintid & ICH_LR_VINTID_MASK);

    vcpu->stats.virq_sw++;
    __atomic_store_n(&vcpu->arch.ich_lr[0], lr, __ATOMIC_RELAXED);
    /* Write the live register; the eret back to EL1 synchronises (no isb). */
    SYSREG_WRITE(ICH_LR0_EL2, lr);
}

void vgic_inject_hw(struct vcpu *vcpu, u32 vintid, u32 pintid, u8 prio)
{
    u64 lr = ICH_LR_STATE_PENDING | ICH_LR_HW | ICH_LR_GROUP1 |
             ((u64)prio << ICH_LR_PRIO_SHIFT) |
             ((u64)pintid << ICH_LR_PINTID_SHIFT) |
             ((u64)vintid & ICH_LR_VINTID_MASK);

    vcpu->stats.virq_hw++;
    __atomic_store_n(&vcpu->arch.ich_lr[0], lr, __ATOMIC_RELAXED);
    /* Write the live register; the eret back to EL1 synchronises (no isb). */
    SYSREG_WRITE(ICH_LR0_EL2, lr);
}

static u64 lr_get(u32 i)
{
    switch (i) {
    case 0: return SYSREG_READ(ICH_LR0_EL2);
    case 1: return SYSREG_READ(ICH_LR1_EL2);
    case 2: return SYSREG_READ(ICH_LR2_EL2);
    default: return SYSREG_READ(ICH_LR3_EL2);
    }
}

static void lr_set(u32 i, u64 lr)
{
    switch (i) {
    case 0: SYSREG_WRITE(ICH_LR0_EL2, lr); break;
    case 1: SYSREG_WRITE(ICH_LR1_EL2, lr); break;
    case 2: SYSREG_WRITE(ICH_LR2_EL2, lr); break;
    default: SYSREG_WRITE(ICH_LR3_EL2, lr); break;
    }
}

/* Live-pending probe for the WFI three-way (M11 B2, gate-1 R3): MUST read
 * the live ICH_LRx_EL2 state bits, never the shadow arrays — the guest's
 * IAR/EOI/DIR advance LR state (the vtimer's HW=1 LR0 too, ADR-0001) with
 * no shadow update; the shadow diverges by design (that is why vgic_save
 * exists). A stale shadow would read "pending" forever after the guest's
 * first EOI and every wfi would take the resume branch: rotation starves
 * and idle never blocks. */
bool vgic_has_pending(struct vcpu *vcpu)
{
    (void)vcpu;   /* the live LRs belong to THIS pCPU == the caller's */
    for (u32 i = 0; i < 4U; i++) {
        u64 lr = lr_get(i);
        /* State bits are [63:62]: 01=pending, 10=active, 11=both. Pending
         * only — an active-without-pending LR must NOT wake a wfi (the
         * interrupt is mid-service). Bit 0 is the vINTID's LSB: an odd
         * vINTID (27!) there made the first cut read "pending" forever. */
        if (((lr >> 62) & 1ULL) != 0ULL)
            return true;
    }
    return false;
}

/* ADR-0033: fill LR1..LR3 from this vCPU's pending SGIs, SPIs and
 * LPIs: the best VGIC_FLUSH_WANT by priority, ties lowest INTID first (the
 * GIC's own tie-break). Each source is taken out of its set under its own lock and the
 * unplaced remainder put back -- sgi_lock and spi_lock never nest, and a
 * bit set by a publisher in between simply stays pending for the next flush.
 * Only this pCPU writes its live LRs, so placement itself needs no lock.
 * Never does MMIO; safe in the maintenance and kick handlers.
 * must be called with no lock held -- completed level lines go to virq_eoi
 * (virq.lock), whose re-delivery may kick a pCPU and nest one flush. */
/* > the 3 LRs: the best (highest priority) this many of everything
 * deliverable are taken; beyond it, `more` keeps EOI armed. */
#define VGIC_FLUSH_WANT 8U

static bool spi_enabled(struct vcpu *v, u32 intid)
{
    return vgicv3_irq_enabled(v->owner->id, v->vcpu_idx, intid);
}

/* the guest's priority for INTID `intid` on v: its redistributor's
 * IPRIORITYR for an SGI or PPI, the distributor's for an SPI, the cached
 * LPI configuration for an LPI; cut to the implemented bits. */
u8 vgic_prio(struct vcpu *v, u32 intid)
{
    struct vm *m = v->owner;
    u32 word;

    if (intid >= VGIC_LPI_BASE)
        return vits_lpi_prio(m, intid) & vgic_prio_mask;
    if (intid < 32U)
        word = __atomic_load_n(&m->arch.vgicr[v->vcpu_idx].ipriorityr[intid / 4U],
                               __ATOMIC_RELAXED);
    else
        word = __atomic_load_n(&m->arch.vgicd.ipriorityr[intid / 4U], __ATOMIC_RELAXED);
    return (u8)(word >> ((intid % 4U) * 8U)) & vgic_prio_mask;
}

/* the pending set INTID `intid` (an SPI, an LPI or the PMU's PPI) lives in. */
_Static_assert(VGIC_LR_LPI_BASE == VGIC_LPI_BASE, "vgic_lr.h's LPI base");

static u64 *pend_word(struct vcpu *v, u32 intid)
{
    if (intid >= VGIC_LPI_BASE)
        return &v->owner->arch.its.lpi_pend[v->vcpu_idx][(intid - VGIC_LPI_BASE) / 64U];
    return &v->arch.spi_pend[intid / 64U];
}

/* intid's bit in v's pending set, under spi_lock. A relaxed store: the
 * sets are also peeked without the lock (vgic_spi_any, a GICR write's
 * drain check), and on arm64 it is the same plain str. */
static void pend_set(struct vcpu *v, u32 intid, bool on)
{
    u64 *w = pend_word(v, intid);
    u64 bit = 1ULL << (intid % 64U);

    __atomic_store_n(w, on ? (*w | bit) : (*w & ~bit), __ATOMIC_RELAXED);
}

/* the physical INTID a pending PPI is linked to: the PMU's own for a VM
 * that has it passed through (vgic_pmu_pend), none otherwise. */
static u32 pend_ppi_phys(struct vcpu *v, u32 intid)
{
    return intid == BOARD_PMU_IRQ && vm_arch_pmu(v->owner) ? BOARD_PMU_IRQ : 0U;
}

/* Under spi_lock: offer the deliverable bits of one pending set -- SPIs
 * guest-enabled, LPIs enabled in the cached configuration -- to the best
 * VGIC_FLUSH_WANT in want[]/prio[]. They stay in the set until chosen; an
 * SGI pushed out goes to *sgi_keep (it was taken from its queue already). */
static void take(struct vcpu *v, const u64 *pend, u32 words, u32 base, u32 *want, u8 *prio,
                 u32 *n, bool *more, u32 *sgi_keep)
{
    for (u32 w = 0; w < words; w++) {
        u64 bits = pend[w];

        while (bits != 0ULL) {
            u32 b = (u32)__builtin_ctzll(bits);
            u32 intid = base + w * 64U + b;

            bits &= bits - 1ULL;
            if (base == VGIC_LPI_BASE ? !vits_lpi_enabled(v->owner, intid)
                                      : !spi_enabled(v, intid))
                continue;
            /* A clear not applied yet either wipes this one or is older (a
             * CPU_OFF handed it on after): listed now, the clear's kick would
             * take it. That kick, or v's restore, flushes again. */
            if (vgic_lr_clr_asked(v, intid & ~31U, 1U << (intid % 32U)) != 0U)
                continue;
            u32 out = vgic_want_keep(want, prio, n, VGIC_FLUSH_WANT,
                                     VGIC_LR_WANT(intid, base == VGIC_LPI_BASE ? 0U :
                                                  intid < 32U ? pend_ppi_phys(v, intid) :
                                                  vgicd_spi_phys(v->owner, intid)),
                                     vgic_prio(v, intid));
            if (out == VGIC_WANT_NONE)
                continue;
            *more = true;
            if (out < 32U)      /* an SGI, out of its queue; the PMU's PPI stays in its set */
                *sgi_keep |= 1U << out;
        }
    }
}

/* A list register the guest has not taken yet carries its interrupt's
 * current priority: the guest may have changed it since it was listed. An
 * active one keeps its own (its running priority is the guest's). */
static u64 lr_reprio(struct vcpu *v, u64 lr)
{
    u64 r = lr;

    if ((lr & (ICH_LR_STATE_PENDING | ICH_LR_STATE_ACTIVE)) == ICH_LR_STATE_PENDING)
        r = (lr & ~((u64)0xFFU << ICH_LR_PRIO_SHIFT)) |
            ((u64)vgic_prio(v, (u32)(lr & ICH_LR_VINTID_MASK)) << ICH_LR_PRIO_SHIFT);
    return r;
}

/* A passthrough SPI released from v's VM may still be listed HW=1 here:
 * its link goes before the guest runs again (vgic_lr_unlink), so neither
 * its EOI nor EL2 on its behalf reaches the line, which may be another
 * VM's next. Only once the VM's pt_gen moved: read with acquire, so the
 * bindings read here, and by every take() after, are the release's. The
 * count read is then this vCPU's acknowledgement (ptdev drained). A link
 * take() made from a binding read before the release is caught by the
 * next flush, the count having moved since this one. */
static void pt_check(struct vcpu *v)
{
    u32 g = __atomic_load_n(&v->owner->pt_gen, __ATOMIC_ACQUIRE);

    if (g == v->pt_seen)
        return;
    for (u32 j = 1; j < 4U; j++) {
        u64 lr = lr_get(j);
        u32 p = (u32)((lr >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL);
        u32 id = (u32)(lr & ICH_LR_VINTID_MASK);

        if ((lr & ICH_LR_HW) == 0ULL || p < 32U || (lr >> 62) == 0ULL ||
            (id < 1020U && vgicd_spi_phys(v->owner, id) == p))
            continue;
        lr = vgic_lr_unlink(lr);
        __atomic_store_n(&v->arch.ich_lr[j], lr, __ATOMIC_RELAXED);
        lr_set(j, lr);
    }
    __atomic_store_n(&v->pt_seen, g, __ATOMIC_RELEASE);
}

u32 vgic_lr_clr_asked(struct vcpu *v, u32 base, u32 mask)
{
    if (base >= 1024U)
        return 0U;                      /* an LPI: no ICPENDR names it */
    return __atomic_load_n(&v->arch.lr_clr[0][base / 32U], __ATOMIC_ACQUIRE) & mask;
}

/* Whether a clear asked of v's list covers an SPI copy leaving it, want
 * word w (vINTID, pINTID << 16), looked at in the spi_lock section that
 * puts it back in the pending set: ICPENDR records the clear before it
 * clears the sets, so a move either sees the record or is undone by that
 * clear. Only looked at: another copy may be listed before the sets are
 * cleared, and the kick needs the record for it. One cleared goes to cl[]
 * for lr_clr_done, once: a flush may hold two copies of one vINTID (the
 * listed one evicted, a newer pend left unplaced), both from before the
 * clear, even if a raise withdraws it in between. The PMU's PPI is left:
 * its pending set ignores ICPENDR0 (vgic_pmu_pend). */
static bool lr_clr_drop(struct vcpu *v, u32 w, u32 *cl, u32 *ncl)
{
    u32 id = w & 0xFFFFU;

    if (id < 32U || id >= 1020U)
        return false;
    for (u32 i = 0; i < *ncl; i++)
        if ((cl[i] & 0xFFFFU) == id)
            return true;
    if (vgic_lr_clr_asked(v, id & ~31U, 1U << (id % 32U)) == 0U)
        return false;
    cl[(*ncl)++] = w;
    return true;
}

/* After the locks, the SPIs lr_clr_drop cleared, as an ICPENDR on the
 * pending set does: a hardware-linked copy's physical SPI deactivated at
 * the distributor (no list register will release it), if still bound to
 * it; a software level line resampled. */
static void lr_clr_done(struct vcpu *v, const u32 *cl, u32 ncl)
{
    for (u32 i = 0; i < ncl; i++) {
        u32 id = cl[i] & 0xFFFFU;
        u64 bit = 1ULL << (id % 64U);

        if ((cl[i] >> 16) != 0U)
            (void)vgicd_spi_hw(v->owner, id, cl[i] >> 16, gic_spi_clear_active);
        else if ((__atomic_fetch_and(&v->owner->arch.vgicd.resample[id / 64U], ~bit,
                                     __ATOMIC_RELAXED) & bit) != 0ULL)
            virq_eoi(v->owner, id);
    }
}

u32 vgic_lr_clr_withdraw(struct vcpu *v, u32 base, u32 mask)
{
    if (base >= 1024U)
        return 0U;                      /* an LPI: no ICPENDR names it */
    u32 *w = &v->arch.lr_clr[0][base / 32U];

    if ((__atomic_load_n(w, __ATOMIC_RELAXED) & mask) == 0U)
        return 0U;
    return __atomic_fetch_and(w, ~mask, __ATOMIC_ACQUIRE) & mask;
}

void vgic_flush(struct vcpu *v)
{
    u32 want[VGIC_FLUSH_WANT], n = 0;
    u8 prio[VGIC_FLUSH_WANT];
    bool more = false;
    /* Dropped by a clear: retracted, and unplaced or evicted (3). Apart: a
     * raise after the first drop is a new one, not covered by it. */
    u32 cr[3], ncr = 0;
    u32 cl[VGIC_FLUSH_WANT + 3U], ncl = 0;

    if (v == NULL || v != current_vcpu())
        return;                       /* live LRs live on their own pCPU */
    /* A pCPU whose vCPU went OFF still names it current: a kick there (the
     * CPU_ON's own) must not move its pending sets into LRs its load blanks.
     * Nor one on its way off (lr_off): a line raised again by its own
     * vgic_cpu_off waits in its pending set. */
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
    if (st == VCPU_OFF || st == VCPU_ON_PENDING || __atomic_load_n(&v->arch.lr_off, __ATOMIC_RELAXED)) {
        /* no refill is owed either: a stale underflow request would keep
         * the maintenance IRQ firing in this pCPU's idle window */
        if ((v->arch.ich_hcr_el2 & ICH_HCR_EL2_UIE) != 0ULL) {
            v->arch.ich_hcr_el2 &= ~ICH_HCR_EL2_UIE;
            SYSREG_WRITE(ICH_HCR_EL2, v->arch.ich_hcr_el2);
        }
        return;
    }
    pt_check(v);

    u64 lr[3] = { SYSREG_READ(ICH_LR1_EL2), SYSREG_READ(ICH_LR2_EL2),
                  SYSREG_READ(ICH_LR3_EL2) };
    /* a pending copy the guest made undeliverable (disabled, Group 0,
     * distributor off) leaves its slot and waits pending, as a GIC
     * retracts it. Back in its set before the enables are read again below:
     * a racing enable (store, dmb ish, look at the sets) finds it there and
     * kicks, or this flush sees the enable and lists it again.
     * shortcut: software slots only; a HW-linked one stays
     * (its physical INTID is active), until a passthrough guest masks a
     * pending line it must not take. */
    bool back = false;
    for (u32 i = 0; i < 3U; i++) {
        const u32 id = (u32)(lr[i] & ICH_LR_VINTID_MASK);

        if ((lr[i] & (ICH_LR_STATE_PENDING | ICH_LR_STATE_ACTIVE | ICH_LR_HW)) !=
                ICH_LR_STATE_PENDING || id >= 1020U || spi_enabled(v, id))
            continue;
        lr[i] = 0ULL;
        back = true;
        if (id < 32U) {
            vgic_sgi_return(v, 1U << id);
        } else {
            spin_lock(&v->arch.spi_lock);
            if (!lr_clr_drop(v, id, cr, &ncr))   /* cleared, as the kick would have */
                pend_set(v, id, true);
            spin_unlock(&v->arch.spi_lock);
        }
    }
    if (back)
        dmb_ish();

    /* SGIs and hand-pended PPIs: only guest-enabled ones are taken and
     * presented. */
    u32 en = 0, sgi_keep = 0;
    for (u32 i = 0; i < 32U; i++)
        if (spi_enabled(v, i))
            en |= 1U << i;
    u32 sgi = vgic_sgi_take(v, en);
    for (u32 i = 0; i < 32U; i++) {
        if ((sgi & (1U << i)) == 0U)
            continue;
        u32 out = vgic_want_keep(want, prio, &n, VGIC_FLUSH_WANT, i, vgic_prio(v, i));
        if (out != VGIC_WANT_NONE) {
            sgi_keep |= 1U << out;        /* past the cap: back, EOI stays */
            more = true;
        }
    }

    /* SPIs and LPIs compete with them by priority (the disabled stay);
     * the chosen leave their sets. */
    spin_lock(&v->arch.spi_lock);
    take(v, v->arch.spi_pend, VGIC_SPI_WORDS, 0U, want, prio, &n, &more, &sgi_keep);
    if (vits_present(v->owner))
        take(v, v->owner->arch.its.lpi_pend[v->vcpu_idx], VGIC_LPI_WORDS,
             VGIC_LPI_BASE, want, prio, &n, &more, &sgi_keep);
    for (u32 i = 0; i < n; i++) {
        u32 id = want[i] & 0xFFFFU;

        if (id >= 32U || (want[i] >> 16) != 0U)     /* the PMU's PPI too */
            pend_set(v, id, false);
    }
    spin_unlock(&v->arch.spi_lock);

    /* completed level lines, taken before placement reuses
     * their slots; reported to the virq core at the end, outside locks. */
    u64 *rs = v->owner->arch.vgicd.resample;
    u32 done[3];
    u32 ndone = vgic_lr_completed(lr, 3, rs, done);
    for (u32 i = 0; i < 3U; i++)
        lr[i] = lr_reprio(v, lr[i]);
    /* LR0 too: the vtimer's, listed with the priority it had when the
     * timer fired. The guest is not running, so its state cannot move. */
    u64 lr0 = SYSREG_READ(ICH_LR0_EL2);
    u64 lr0n = lr_reprio(v, lr0);
    if (lr0n != lr0) {
        __atomic_store_n(&v->arch.ich_lr[0], lr0n, __ATOMIC_RELAXED);
        SYSREG_WRITE(ICH_LR0_EL2, lr0n);
    }
    u32 ev[3], nev;
    u32 placed = vgic_lr_place(lr, 3, want, prio, n, more, ev, &nev);
    /* A pend its Active HW copy turned away is held by that copy's
     * physical INTID: pended there, as GICD_ISPENDR does for a passed-through
     * SPI and vgic_vtimer_set_pending for the vtimer. The physical INTID is
     * Active until the guest deactivates the copy (EL2 only drops its
     * priority), so it fires again then and not before. The PMU's PPI by a
     * hand pend; a passed-through SPI only if deactivated at the
     * distributor while still listed (none since a remote ICACTIVER is
     * applied by the list's own pCPU, vgic_lr_clear_vcpu). Kept here it
     * would wait for an exit, since a HW deactivate makes none, and the
     * underflow request with that copy the only valid LR would fire at
     * once, again and again. */
    u32 phys[VGIC_FLUSH_WANT];
    u32 held = vgic_lr_hw_held(lr, 3, want, n, placed, phys);
    for (u32 i = 0; i < n; i++) {
        if ((held & (1U << i)) == 0U)
            continue;
        if (phys[i] < 32U)
            gic_ppi_set_pending(current_vcpu_id(), phys[i], true);
        else
            (void)vgicd_spi_hw(v->owner, want[i] & 0xFFFFU, phys[i], gic_spi_set_pending);
    }
    placed |= held;
    vgic_lr_mark_resample(lr, 3, rs);
    u32 all = n >= 32U ? ~0U : (1U << n) - 1U;
    bool hw = false;
    for (u32 i = 0; i < 3U; i++)
        hw = hw || ((lr[i] & ICH_LR_HW) != 0ULL && (lr[i] >> 62) != 0ULL);
    /* a HW slot cannot carry EOI, so with leftovers and a HW
     * slot also ask for the underflow maintenance (<= 1 LR valid); all-SW
     * tables refill on EOI alone. Leftovers mean all three slots are full,
     * so UIE never fires on an idle table. */
    bool uie = hw && (more || placed != all || nev != 0U);
    u64 hcr = uie ? (v->arch.ich_hcr_el2 | ICH_HCR_EL2_UIE)
                  : (v->arch.ich_hcr_el2 & ~ICH_HCR_EL2_UIE);
    if (hcr != v->arch.ich_hcr_el2) {
        v->arch.ich_hcr_el2 = hcr;
        SYSREG_WRITE(ICH_HCR_EL2, hcr);
    }
    __atomic_store_n(&v->arch.ich_lr[1], lr[0], __ATOMIC_RELAXED);
    __atomic_store_n(&v->arch.ich_lr[2], lr[1], __ATOMIC_RELAXED);
    __atomic_store_n(&v->arch.ich_lr[3], lr[2], __ATOMIC_RELAXED);
    SYSREG_WRITE(ICH_LR1_EL2, lr[0]);
    SYSREG_WRITE(ICH_LR2_EL2, lr[1]);
    SYSREG_WRITE(ICH_LR3_EL2, lr[2]);

    /* Put back what found no slot (n <= VGIC_FLUSH_WANT < 32 bits), and
     * what a higher priority evicted. A HW-linked PPI goes back to its
     * pending set, never to the SGI queue, which would drop its link. */
    bool spi_left = false;
    for (u32 i = 0; i < n; i++) {
        if ((placed & (1U << i)) != 0U)
            continue;
        if (want[i] < 32U)
            sgi_keep |= 1U << want[i];
        else
            spi_left = true;
    }
    for (u32 i = 0; i < nev; i++) {
        if (ev[i] < 32U)
            sgi_keep |= 1U << ev[i];
        else
            spi_left = true;
    }
    if (sgi_keep != 0U)
        vgic_sgi_return(v, sgi_keep);
    if (spi_left) {
        spin_lock(&v->arch.spi_lock);
        for (u32 i = 0; i < n; i++) {
            u32 id = want[i] & 0xFFFFU;         /* drop the pINTID half */

            if ((placed & (1U << i)) == 0U && want[i] >= 32U && !lr_clr_drop(v, want[i], cl, &ncl))
                pend_set(v, id, true);
        }
        for (u32 i = 0; i < nev; i++) {
            u32 id = ev[i] & 0xFFFFU;

            if (ev[i] >= 32U && !lr_clr_drop(v, ev[i], cl, &ncl))
                pend_set(v, id, true);
        }
        spin_unlock(&v->arch.spi_lock);
    }
    if (placed != 0U)
        sched_wake(v);   /* a blocked cur_vcpu now has a pending vIRQ */
    /* A line still high is raised again. That may nest one flush, which
     * finds no completion: this one already rewrote every reported slot. */
    for (u32 i = 0; i < ndone; i++)
        virq_eoi(v->owner, done[i]);
    lr_clr_done(v, cr, ncr);
    lr_clr_done(v, cl, ncl);
}

/* ICH_HCR_EL2.TC traps the guest's ICC_DIR_EL1, so do what the virtual CPU
 * interface would: under VEOIM, clear the vINTID's Active state in its live
 * LR, release a hardware-linked physical INTID, then refill as the EOI
 * maintenance does. A software slot marked EOI also raises that interrupt
 * once it is Invalid (ICH_EISR_EL2), so the refill only saves its round
 * trip; a hardware one is never marked, and with leftovers waiting and at
 * least two LRs still valid (no underflow) only this refill reuses it.
 * VEOIM=0: EOIR already deactivated, and a DIR write is UNPREDICTABLE --
 * ignored. */
void vgic_deactivate(u32 vintid)
{
    u64 lr[4];

    /* An LPI's EOIR already deactivates it, whatever EOImode is. */
    if ((SYSREG_READ(ICH_VMCR_EL2) & ICH_VMCR_VEOIM) == 0ULL ||
        vintid >= VGIC_LPI_BASE)
        return;
    for (u32 i = 0; i < 4U; i++)
        lr[i] = lr_get(i);
    int i = vgic_lr_deactivate(lr, 4U, vintid);
    if (i < 0)
        return;
    lr_set((u32)i, lr[i]);
    if ((lr[i] & ICH_LR_HW) != 0ULL) {
        u32 p = (u32)((lr[i] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL);

        if (p < 32U)
            gic_deactivate(p);
        else
            (void)vgicd_spi_hw(current_vcpu()->owner, vintid, p, gic_deactivate);
    }
    vgic_flush(current_vcpu());
}

/* GICD/GICR ISACTIVER on the current vCPU's live LR1..3, under the VM's
 * vgic_lock: INTIDs base + n (mask bit n) become Active, in the slot
 * already holding one or else in an empty slot. */
void vgic_activate(u32 base, u32 mask)
{
    u64 lr[3];
    u8 prio[32];

    for (u32 b = 0; b < 32U; b++)
        prio[b] = vgic_prio(current_vcpu(), base + b);
    for (u32 j = 0; j < 3U; j++)
        lr[j] = lr_get(j + 1U);
    if (vgic_lr_activate(lr, 3U, base, mask, prio) == 0U)
        return;
    for (u32 j = 0; j < 3U; j++)
        lr_set(j + 1U, lr[j]);
}

/* GICR_ISPENDR0 (pending) or ICPENDR0 (!pending) on the vtimer's bit, for
 * the current vCPU (its own frame), under the VM's vgic_lock. The vtimer
 * lives in LR0 alone: a free LR0 takes it as a software pending one, a
 * software one gains or loses Pending. A HW one that is Active cannot also
 * be pending in the list register (the physical PPI holds that state), so
 * the physical PPI's Pending is set or cleared: set, it fires again once
 * the guest deactivates it and comes back through the timer path. A HW one
 * still pending is listed, so it no longer follows the line: an unpend
 * empties LR0 and deactivates the physical PPI, which fires again if the
 * line is still up (as KVM's vgic_hw_irq_cpending).
 * That pending is the pCPU's, so timer_ppi_pend tells vgic_restore whose
 * it is: switched out, the vCPU takes it along; gone OFF, its next (fresh)
 * load drops it. */
void vgic_vtimer_set_pending(struct vcpu *v, bool pending)
{
    u64 lr = SYSREG_READ(ICH_LR0_EL2);
    u64 st = lr & (ICH_LR_STATE_PENDING | ICH_LR_STATE_ACTIVE);
    bool hw = (lr & ICH_LR_HW) != 0ULL;

    if (hw && st == ICH_LR_STATE_ACTIVE) {
        gic_ppi_set_pending(current_vcpu_id(), BOARD_VTIMER_IRQ, pending);
        __atomic_store_n(&v->arch.timer_ppi_pend, pending, __ATOMIC_RELAXED);
    } else if (hw && st == ICH_LR_STATE_PENDING && !pending) {
        lr &= ~ICH_LR_STATE_PENDING;
        __atomic_store_n(&v->arch.ich_lr[0], lr, __ATOMIC_RELAXED);
        SYSREG_WRITE(ICH_LR0_EL2, lr);
        gic_deactivate(BOARD_VTIMER_IRQ);
    } else if (pending && st == 0ULL) {
        vgic_inject_sw(v, BOARD_VTIMER_IRQ, vgic_prio(v, BOARD_VTIMER_IRQ));
    } else if (!hw && st != 0ULL) {
        lr = pending ? (lr | ICH_LR_STATE_PENDING) : (lr & ~ICH_LR_STATE_PENDING);
        __atomic_store_n(&v->arch.ich_lr[0], lr, __ATOMIC_RELAXED);
        SYSREG_WRITE(ICH_LR0_EL2, lr);
    } else {
        /* already pending, or nothing to clear */
    }
}

/* GICR_ICACTIVER0 on the vtimer's bit, where vgic_vtimer_set_pending is
 * called: its Active state in LR0 ends, and with it a HW one's physical
 * PPI's, as the guest's own deactivate would do. Pending stays. */
void vgic_vtimer_clear_active(struct vcpu *v)
{
    u64 lr = SYSREG_READ(ICH_LR0_EL2);

    if ((lr & ICH_LR_STATE_ACTIVE) == 0ULL)
        return;
    lr &= ~ICH_LR_STATE_ACTIVE;
    __atomic_store_n(&v->arch.ich_lr[0], lr, __ATOMIC_RELAXED);
    SYSREG_WRITE(ICH_LR0_EL2, lr);
    if ((lr & ICH_LR_HW) != 0ULL)
        gic_deactivate(BOARD_VTIMER_IRQ);
}

/* The PMU overflow PPI fired at EL2 with v, a VM that has the PMU passed
 * through, current on its own pCPU: pending on v's PPI 23, which
 * vgic_flush lists HW=1, so the physical PPI stays Active until the guest
 * deactivates it and a level line cannot storm (as a passed-through SPI).
 * vgic_flush takes the pending bit when it lists it, and puts it back,
 * link and all, when it finds no slot or is evicted. A guest's own
 * GICR_ISPENDR0 pend of PPI 23 is a software one: listed as such, or
 * merged into a HW copy still pending, or, while that copy is Active,
 * handed to the physical PPI's pending (vgic_flush). ponytail: that
 * physical pending is not in GICR_ISPENDR0 reads, nor cleared by
 * ICPENDR0, and neither is an overflow waiting in the pending set (a level
 * line still high); track them as timer_ppi_pend does if a guest relies
 * on either. */
void vgic_pmu_pend(struct vcpu *v)
{
    spin_lock(&v->arch.spi_lock);
    pend_set(v, BOARD_PMU_IRQ, true);
    spin_unlock(&v->arch.spi_lock);
    vgic_flush(v);
    sched_wake(v);   /* the flush wakes only for what it listed */
}

/* A PMU vCPU's fresh load, its pCPU's PMU already reset (no overflow, no
 * interrupt enable): nothing the last one left pending or active, the
 * physical PPI enabled -- for good: anyone else's overflow there is
 * masked again by the handler. */
void vgic_pmu_reset(struct vcpu *v)
{
    u32 pcpu = current_vcpu_id();

    spin_lock(&v->arch.spi_lock);
    pend_set(v, BOARD_PMU_IRQ, false);
    spin_unlock(&v->arch.spi_lock);
    gic_ppi_set_pending(pcpu, BOARD_PMU_IRQ, false);
    gic_ppi_set_active(pcpu, BOARD_PMU_IRQ, false);
    gic_ppi_set_enable(pcpu, BOARD_PMU_IRQ, true);
}

/* ICC_RPR_EL1, trapped by TC: the current vCPU's live active priorities
 * (both groups, as the virtual interface computes it). */
u32 vgic_running_prio(void)
{
    u32 ap[4] = { 0U, 0U, 0U, 0U };

    ap[0] = (u32)(SYSREG_READ(ICH_AP0R0_EL2) | SYSREG_READ(ICH_AP1R0_EL2));
    if (vgic_apr_count >= 2U)
        ap[1] = (u32)(SYSREG_READ(ICH_AP0R1_EL2) | SYSREG_READ(ICH_AP1R1_EL2));
    if (vgic_apr_count == 4U) {
        ap[2] = (u32)(SYSREG_READ(ICH_AP0R2_EL2) | SYSREG_READ(ICH_AP1R2_EL2));
        ap[3] = (u32)(SYSREG_READ(ICH_AP0R3_EL2) | SYSREG_READ(ICH_AP1R3_EL2));
    }
    return vgic_ap_running_prio(ap, vgic_apr_count, vgic_prebits);
}

/* PSCI CPU_OFF of the current vCPU, before it goes OFF: vgic_init at its
 * next CPU_ON blanks the list registers, so hand their SPIs and LPIs on
 * now. One still pending is sent again to its route target (Linux reroutes a CPU's lines
 * before it goes down; the LR copy stayed behind). One the guest was
 * servicing is deactivated: a passthrough SPI at the distributor, a level
 * line through its resample. The PMU's PPI is dropped, its physical one
 * left Active until the next fresh load's vgic_pmu_reset. */
static void spi_notify(struct vcpu *target, bool local);

/* the vCPU SPI `id`, held by v, goes to now: its route target (v itself
 * for a 1-of-N or unaffinable one, as vgicd_spi_target names it). An LPI
 * moves under the vITS lock instead (vits_lpi_off). */
static struct vcpu *off_target(struct vcpu *v, u32 id)
{
    return &v->owner->vcpu[vgicd_spi_target(v->owner, id)];
}

/* `id`, taken from v going off (or from a vCPU it was handed to, see
 * off_move), pended on t != v under t's spi_lock: an
 * ICPENDR records on v before it clears the sets, so it either finds the
 * pend or left its record for lr_clr_drop to see. Not a new send, so
 * t's own record stays, and take() leaves the pend till that is applied.
 * One cleared goes to cl[] for lr_clr_done.
 * True if pended on t and t is going off too, after its scan perhaps
 * (the same order as vgic_inject_spi's): the caller moves it on. */
static bool off_hand(struct vcpu *v, struct vcpu *t, u32 id, u32 *cl, u32 *ncl)
{
    u32 phys = id < 1020U ? vgicd_spi_phys(v->owner, id) : 0U;

    spin_lock(&t->arch.spi_lock);
    bool cleared = lr_clr_drop(v, VGIC_LR_WANT(id, phys), cl, ncl);
    if (!cleared)
        pend_set(t, id, true);
    spin_unlock(&t->arch.spi_lock);
    if (!cleared)
        spi_notify(t, false);
    return !cleared && __atomic_load_n(&t->arch.lr_off, __ATOMIC_RELAXED);
}

/* v going or gone off (lr_off): `id` in v's own pending set goes to
 * off_target if that is another vCPU -- an SPI evicted back there after
 * its reroute, an LPI after its MOVI, or one a raise pended on v after
 * reading the old route. Taken under v's spi_lock, so of two takers one
 * hands it on; handed to a vCPU going off too, it follows the route on
 * from there. A clear meanwhile is found on v's record at every hop
 * (ICPENDR records on every vCPU but its own): v stays in its CPU_OFF,
 * while a later hop's source may be on again and the clear its own. An LPI
 * goes one hop: pended where it is mapped, the next MOVI takes it along.
 * No lock held.
 * ponytail: VCPUS_PER_VM hops at most, each after a reroute meanwhile (a
 * route to the vCPU it is on ends it); past that it waits on an off vCPU
 * till its CPU_ON. Rethink if a guest needs SPIs rerouted that fast
 * across vCPUs going off. */
static void off_move(struct vcpu *v, struct vcpu *u, u32 id)
{
    for (u32 hop = 0; hop < (u32)VCPUS_PER_VM; hop++) {
        struct vcpu *t;
        u32 cl[1], ncl = 0;

        if (id >= VGIC_LPI_BASE) {          /* as an MSI pends: no DISCARD or MOVI between */
            u32 to;

            if (vits_lpi_off(v->owner, id, u->vcpu_idx, &to))
                spi_notify(&v->owner->vcpu[to], false);
            return;
        }
        t = off_target(u, id);
        if (t == u)
            return;
        spin_lock(&u->arch.spi_lock);
        bool had = ((*pend_word(u, id) >> (id % 64U)) & 1ULL) != 0ULL;
        pend_set(u, id, false);
        spin_unlock(&u->arch.spi_lock);
        bool on_off = had && off_hand(v, t, id, cl, &ncl);
        lr_clr_done(v, cl, ncl);
        if (!on_off)
            return;
        u = t;
    }
}

void vgic_cpu_off(void)
{
    struct vcpu *v = current_vcpu();
    u32 pend[3], hwact[3], done[3], cl[3], np, nh, ncl = 0;

    /* A clear whose kick is still to come, applied now: left on record it
     * would also drop, below, an SPI sent after it and handed on to v.
     * First: a level line it completes may be listed again. */
    vgic_lr_clear_asked(v);
    u64 lr[3] = { SYSREG_READ(ICH_LR1_EL2), SYSREG_READ(ICH_LR2_EL2),
                  SYSREG_READ(ICH_LR3_EL2) };

    /* before any raise below can flush, and before the pending-set scan
     * (vgic_inject_spi) */
    __atomic_store_n(&v->arch.lr_off, true, __ATOMIC_RELAXED);
    vgic_lr_cpu_off(lr, 3U, pend, &np, hwact, &nh);
    u32 nd = vgic_lr_completed(lr, 3U, v->owner->arch.vgicd.resample, done);
    for (u32 i = 0; i < 3U; i++) {
        __atomic_store_n(&v->arch.ich_lr[i + 1U], 0, __ATOMIC_RELAXED);
        lr_set(i + 1U, 0);
    }
    /* No refill is owed any more: drop an underflow request. */
    v->arch.ich_hcr_el2 &= ~ICH_HCR_EL2_UIE;
    SYSREG_WRITE(ICH_HCR_EL2, v->arch.ich_hcr_el2);
    for (u32 i = 0; i < nh; i++)
        (void)vgicd_spi_hw(v->owner, hwact[i] & 0xFFFFU, hwact[i] >> 16, gic_spi_clear_active);
    /* All go back to v's pending set, and from there (off_move, below) an
     * SPI to its route target, an LPI where it was last mapped or moved:
     * Linux MOVIs a CPU's LPIs away before CPU_OFF, and lpi_move leaves
     * listed copies behind (KVM moves a pending one to its new target's
     * list). An SPI still routed to v waits there for its next CPU_ON
     * (lr_off: no local flush puts it back in the LRs); so does an LPI
     * still mapped to v, or to nothing: its redistributor's pending table
     * outlives CPU_OFF. */
    /* One a clear was asked of is dropped (lr_clr_drop); its pINTID is not
     * kept here, so a passed-through one is deactivated as bound now. */
    for (u32 i = 0; i < np; i++) {
        u32 phys = pend[i] < 1020U ? vgicd_spi_phys(v->owner, pend[i]) : 0U;

        spin_lock(&v->arch.spi_lock);
        if (!lr_clr_drop(v, VGIC_LR_WANT(pend[i], phys), cl, &ncl))
            pend_set(v, pend[i], true);
        spin_unlock(&v->arch.spi_lock);
    }
    /* What waits in v's own pending set goes the same way (off_move).
     * Its words are found under spi_lock: a raise pending on v after that
     * reads lr_off set and moves its own (vgic_inject_spi). */
    u32 words = VGIC_SPI_WORDS + (vits_present(v->owner) ? VGIC_LPI_WORDS : 0U);
    u64 nz[(VGIC_SPI_WORDS + VGIC_LPI_WORDS + 63U) / 64U] = { 0 };

    spin_lock(&v->arch.spi_lock);
    for (u32 w = 0; w < words; w++)
        if (*pend_word(v, w < VGIC_SPI_WORDS ? 64U * w : VGIC_LPI_BASE + 64U * (w - VGIC_SPI_WORDS)) != 0ULL)
            nz[w / 64U] |= 1ULL << (w % 64U);
    spin_unlock(&v->arch.spi_lock);
    for (u32 w = 0; w < words; w++) {
        u32 base = w < VGIC_SPI_WORDS ? 64U * w : VGIC_LPI_BASE + 64U * (w - VGIC_SPI_WORDS);
        u64 bits = (nz[w / 64U] >> (w % 64U)) & 1ULL ? __atomic_load_n(pend_word(v, base), __ATOMIC_RELAXED) : 0ULL;

        for (; bits != 0ULL; bits &= bits - 1ULL)
            if (base + (u32)__builtin_ctzll(bits) >= 32U)   /* the PMU's PPI stays */
                off_move(v, v, base + (u32)__builtin_ctzll(bits));
    }
    for (u32 i = 0; i < nd; i++)
        virq_eoi(v->owner, done[i]);
    lr_clr_done(v, cl, ncl);
}

/* The INTIDs base..base+31 in v's list registers in state `st`: live for
 * the current vCPU, as last saved for the others. LR0 holds only PPIs. */
static u32 lr_state_bits(struct vcpu *v, u32 base, u64 st)
{
    u32 word = 0U;
    /* a clear recorded on v and not yet applied (vgic_lr_clear_vcpu) is
     * done; LR0, which no clear touches, is not */
    u32 clr = __atomic_load_n(&v->arch.lr_clr[st == ICH_LR_STATE_ACTIVE ? 1 : 0][base / 32U],
                              __ATOMIC_ACQUIRE);

    for (u32 j = base < 32U ? 0U : 1U; j < 4U; j++) {
        u64 lr = v == current_vcpu() ? lr_get(j)
                 : __atomic_load_n(&v->arch.ich_lr[j], __ATOMIC_RELAXED);
        u32 id = (u32)(lr & ICH_LR_VINTID_MASK);

        if ((lr & st) != 0ULL && id >= base && id < base + 32U &&
            (j == 0U || (clr & (1U << (id - base))) == 0U))
            word |= 1U << (id - base);
    }
    return word;
}

/* GICD_ISPENDR / ISACTIVER word `idx` of VM m (SPIs idx*32..+31), under
 * its vgic_lock: the copies waiting in pending sets, the list registers,
 * and for a passthrough SPI a physical pending EL2 has not yet taken.
 * A vCPU running on another pCPU is read from the list registers it last
 * saved: the MMIO read asks that pCPU to flush (state_asked), so one read
 * may lag but a poll catches up after one kick. Likewise a passthrough SPI
 * being delivered (EL2 has taken it, not yet put it in a pending set) is
 * in neither place, so one read may give 0 between two that see it
 * pending. The binding is read without
 * pt_lock, but a line moves to another VM only once this VM's vCPUs have
 * acknowledged (ptdev.c, drained), which this trapped one cannot; one a
 * SYSTEM_OFF has just set OFF runs on at most until its kick lands
 * (drained's shortcut). */
u32 vgic_spi_state(struct vm *m, u32 idx, bool active)
{
    u32 base = idx * 32U;
    u32 word = 0U;
    u64 st = active ? ICH_LR_STATE_ACTIVE : ICH_LR_STATE_PENDING;

    if (idx == 0U || base >= VGIC_SPI_WORDS * 64U)
        return 0U;
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        struct vcpu *v = &m->vcpu[i];

        if (!active) {
            spin_lock(&v->arch.spi_lock);
            word |= (u32)(v->arch.spi_pend[base / 64U] >> (base % 64U));
            spin_unlock(&v->arch.spi_lock);
        }
        word |= lr_state_bits(v, base, st);
    }
    if (!active) {
        for (u32 b = 0; b < 32U; b++) {
            u32 phys = base + b < 1020U ? vgicd_spi_phys(m, base + b) : 0U;

            if (phys != 0U && gic_spi_pending(phys))
                word |= 1U << b;
        }
    }
    return word;
}

/* GICR_ISPENDR0 / ISACTIVER0 of vCPU v (its SGIs and PPIs): SGIs still
 * queued, and its list registers -- the same rules as vgic_spi_state --
 * and a vtimer pended by hand while Active, whose pending the physical PPI
 * holds (timer_ppi_pend).
 * shortcut: the MMIO read's flush (state_asked) re-saves LR1..3 only, so
 * PPI 27 in LR0 of a vCPU running elsewhere stays as last switched out;
 * Linux reads PPI state on its own frame only. Save LR0 in vgic_flush too
 * if a guest polls another CPU's vtimer state. */
u32 vgic_ppi_state(struct vcpu *v, bool active)
{
    u32 word = active ? 0U
                      : (u32)__atomic_load_n(&v->arch.sgi_pending, __ATOMIC_RELAXED);

    if (!active && __atomic_load_n(&v->arch.timer_ppi_pend, __ATOMIC_RELAXED))
        word |= 1U << BOARD_VTIMER_IRQ;
    if (!active)        /* a PMU overflow waiting in the pending set */
        word |= (u32)__atomic_load_n(&v->arch.spi_pend[0], __ATOMIC_RELAXED);

    return word | lr_state_bits(v, 0U, active ? ICH_LR_STATE_ACTIVE
                                              : ICH_LR_STATE_PENDING);
}

/* GICD/GICR ICPENDR (active false) or ICACTIVER (true) on the copies in
 * v's list registers LR1..3, under the VM's vgic_lock. The current vCPU's
 * live ones are cleared here: a physical SPI a slot no longer holds is
 * deactivated; a software level line left Invalid goes to done[] (at most
 * 3) for its resample. Returns how many in done[]; *freed tells a slot was
 * emptied.
 * Any other vCPU's list, live on its pCPU or saved, is written by that
 * pCPU alone: the clear is recorded on v (lr_clr) and *asked set, and that
 * pCPU applies it (vgic_lr_clear_asked) at the caller's kick or at v's
 * next switch-in (vgic_restore), whichever comes first; a move of the copy
 * out of the list before that drops it but keeps the record (lr_clr_drop),
 * a pend made after the clear withdraws it (vgic_lr_clr_withdraw), and v's
 * next load blanks list and record alike (vgic_init). A switched-out vCPU's
 * passthrough copy is so deactivated at its switch-in, not here: an
 * ICACTIVER on the active HW copy of a blocked one keeps its physical SPI
 * active until it runs again (or its VM is destroyed, which frees it). The
 * vtimer PPI in LR0 is kept, here as everywhere. */
u32 vgic_lr_clear_vcpu(struct vcpu *v, u32 base, u32 mask, bool active, u32 *done,
                       bool *freed, bool *asked)
{
    u64 st = active ? ICH_LR_STATE_ACTIVE : ICH_LR_STATE_PENDING;
    u64 lr[3];
    u32 hw[3];
    u32 nh = 0U;
    u32 changed;

    if (v != current_vcpu()) {
        __atomic_fetch_or(&v->arch.lr_clr[active ? 1 : 0][base / 32U], mask,
                          __ATOMIC_RELEASE);
        *asked = true;
        return 0U;
    }
    for (u32 j = 0; j < 3U; j++)
        lr[j] = lr_get(j + 1U);
    changed = vgic_lr_clear(lr, 3U, base, mask, st, hw, &nh);
    for (u32 j = 0; j < 3U; j++)
        if ((changed & (1U << j)) != 0U) {
            lr_set(j + 1U, lr[j]);
            __atomic_store_n(&v->arch.ich_lr[j + 1U], lr[j], __ATOMIC_RELAXED);
        }
    for (u32 i = 0; i < nh; i++) {
        if ((hw[i] >> 16) < 32U)        /* the PMU's PPI: v's own redistributor */
            gic_ppi_set_active(v->owner->config->vcpu_pcpu[v->vcpu_idx], hw[i] >> 16, false);
        else
            (void)vgicd_spi_hw(v->owner, hw[i] & 0xFFFFU, hw[i] >> 16, gic_spi_clear_active);
    }
    for (u32 j = 0; j < 3U; j++) {
        if ((changed & (1U << j)) == 0U)
            lr[j] = 0ULL;               /* report only the slots changed here */
        else if ((lr[j] >> 62) == 0ULL)
            *freed = true;
    }
    return vgic_lr_completed(lr, 3U, v->owner->arch.vgicd.resample, done);
}

/* On v's own pCPU with v its current vCPU (a kick, v's restore, its block
 * or CPU_OFF): the clears other vCPUs recorded on v, running or switched
 * out (vgic_lr_clear_vcpu). The caller flushes after, refilling an emptied
 * slot, unless v goes off. No lock may be held. */
void vgic_lr_clear_asked(struct vcpu *v)
{
    u32 done[3];               /* each slot empties at most once */
    u32 nd = 0U;
    bool freed = false;
    bool asked = false;
    bool locked = false;
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);

    /* As vgic_flush: an OFF or ON_PENDING vCPU's live list registers are
     * a dead list (SYSTEM_OFF leaves them, the idle window's kick gets
     * here); its load blanks them and lr_clr (vgic_init). */
    if (st == VCPU_OFF || st == VCPU_ON_PENDING)
        return;

    for (u32 a = 0; a < 2U; a++)
        for (u32 w = 0; w < 32U; w++) {
            /* Relaxed scan, locked take: a word set after it is read here
             * comes with its own kick (or this vCPU's next restore). */
            if (__atomic_load_n(&v->arch.lr_clr[a][w], __ATOMIC_RELAXED) == 0U)
                continue;
            if (!locked) {
                spin_lock(&v->owner->arch.vgic_lock);
                locked = true;
            }
            u32 m = __atomic_exchange_n(&v->arch.lr_clr[a][w], 0U, __ATOMIC_ACQUIRE);

            nd += vgic_lr_clear_vcpu(v, w * 32U, m, a != 0U, &done[nd], &freed,
                                     &asked);
        }
    if (locked)
        spin_unlock(&v->owner->arch.vgic_lock);
    for (u32 i = 0; i < nd; i++)
        virq_eoi(v->owner, done[i]);
}

void vgic_pt_settle(struct vm *m, u32 gen)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        struct vcpu *v = &m->vcpu[i];

        if ((s32)(__atomic_load_n(&v->pt_seen, __ATOMIC_ACQUIRE) - gen) >= 0)
            continue;           /* no kick for a vCPU that has checked */
        if (v == current_vcpu()) {
            vgic_flush(v);      /* no kick reaches this pCPU */
        } else if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_OFF &&
                   __atomic_load_n(&percpu[m->config->vcpu_pcpu[i]].cur_vcpu,
                                   __ATOMIC_ACQUIRE) == v) {
            asm volatile("dsb ish" ::: "memory");
            gic_kick_pcpu(m->config->vcpu_pcpu[i]);    /* its handler flushes */
        }
    }
}

bool vgic_spi_any(struct vcpu *v)
{
    for (u32 w = 0; w < VGIC_SPI_WORDS; w++)
        if (__atomic_load_n(&v->arch.spi_pend[w], __ATOMIC_RELAXED) != 0ULL)
            return true;
    for (u32 w = 0; vits_present(v->owner) && w < VGIC_LPI_WORDS; w++)
        if (__atomic_load_n(&v->owner->arch.its.lpi_pend[v->vcpu_idx][w],
                            __ATOMIC_RELAXED) != 0ULL)
            return true;
    return false;
}

bool vgic_spi_clear(struct vcpu *v, u32 intid)
{
    u64 bit = 1ULL << (intid % 64U);
    bool was;

    spin_lock(&v->arch.spi_lock);
    was = (v->arch.spi_pend[intid / 64U] & bit) != 0ULL;
    pend_set(v, intid, false);
    spin_unlock(&v->arch.spi_lock);
    return was;
}

void vgic_inject_spi(struct vcpu *target, u32 intid)
{
    bool local = target == current_vcpu();

    if ((intid >= 32U && intid < VGIC_SPI_WORDS * 64U) ||
        (intid >= VGIC_LPI_BASE && intid < VGIC_LPI_BASE + VGIC_LPI_NR &&
         vits_present(target->owner))) {
        /* before the pend: the flush that sees it sees the clear gone */
        (void)vgic_lr_clr_withdraw(target, intid & ~31U, 1U << (intid % 32U));
        spin_lock(&target->arch.spi_lock);
        pend_set(target, intid, true);
        spin_unlock(&target->arch.spi_lock);
        /* after the pend: an SPI pended on a vCPU going off after its
         * CPU_OFF scanned that word, from a route read before a reroute,
         * follows the route now */
        if (intid < VGIC_LPI_BASE && __atomic_load_n(&target->arch.lr_off, __ATOMIC_RELAXED))
            off_move(target, target, intid);
    }
    spi_notify(target, local);
}

/* target's pending set grew: its list refilled here, or its pCPU kicked */
static void spi_notify(struct vcpu *target, bool local)
{
    u32 pcpu = target->owner->config->vcpu_pcpu[target->vcpu_idx];

    if (local)
        vgic_flush(target);

    if (!local && __atomic_load_n(&target->state, __ATOMIC_ACQUIRE) != VCPU_OFF) {
        asm volatile("dsb ish" ::: "memory");
        gic_kick_pcpu(pcpu);
    }
    sched_wake(target);   /* no-op unless BLOCKED (M11 B2, gate-1 R6) */
    /* OFF target (post-SYSTEM_OFF console focus, M11 slice A): no kick.
     * The pCPU sits in its run loop's OFF-wait with EL2 IRQs masked; a kick
     * would pend forever and make every wfi return immediately — a permanent
     * busy-spin on a dead VM's keystrokes. The pending bit above is
     * kept: a CPU_OFF'd vCPU takes it at its re-ON, and a SYSTEM_OFF'd VM's
     * next guest starts with the sets cleared (vcpu_arch_destroy). */
}

/* The physical PPI 27 enable each pCPU last gave itself (true: masked), so
 * a switch writes the redistributor only when the incoming vCPU differs.
 * Only its own pCPU writes an entry, with EL2 IRQs masked; another pCPU
 * may only unmask the physical PPI (a mask from another frame is only
 * recorded on the vCPU), so false always means enabled (a stale true
 * costs one PPI that the handler masks again). */
static bool vtimer_masked[CONFIG_NR_CPUS];

/* v's PPI 27 mask, written through to pCPU `pcpu`: set when v's timer
 * fires with its interface down or its guest disables PPI 27 (both only
 * with v current on pcpu), cleared when its guest enables PPI 27, from
 * any pCPU: vgic_vtimer_apply there may be masking v meanwhile. */
void vgic_vtimer_mask(struct vcpu *v, u32 pcpu, bool mask)
{
    __atomic_store_n(&v->arch.timer_ppi_masked, mask, __ATOMIC_RELAXED);
    dsb_ish();      /* the flag before the enable: pcpu's vgic_vtimer_apply */
    if (pcpu == current_vcpu_id())
        vtimer_masked[pcpu] = mask;
    gic_ppi_set_enable(pcpu, BOARD_VTIMER_IRQ, !mask);
}

/* v's PPI 27 mask, applied to this pCPU's redistributor: v is current here,
 * EL2 IRQs masked. fired: PPI 27 was just taken, so it was enabled whatever
 * vtimer_masked says. The flag is only read: it is the guest's, and another
 * pCPU may enable PPI 27 for v at any point here. That one writes the flag,
 * then the enable; this disables (gic_ppi_set_enable ends with dsb sy), then
 * reads the flag again. If that still reads masked, the other's enable comes
 * after the disable and stands. */
void vgic_vtimer_apply(struct vcpu *v, bool fired)
{
    const u32 c = current_vcpu_id();
    const bool mask = __atomic_load_n(&v->arch.timer_ppi_masked, __ATOMIC_RELAXED);

    if (fired)
        vtimer_masked[c] = false;
    if (vtimer_masked[c] == mask)
        return;
    vtimer_masked[c] = mask;
    gic_ppi_set_enable(c, BOARD_VTIMER_IRQ, !mask);
    if (mask && !__atomic_load_n(&v->arch.timer_ppi_masked, __ATOMIC_RELAXED)) {
        vtimer_masked[c] = false;
        gic_ppi_set_enable(c, BOARD_VTIMER_IRQ, true);
    }
}

/* Every writer of ICH_HCR_EL2 copies the shadow, so En holds until this
 * turns it back on or the next load (vgic_init) starts afresh. With En
 * clear no maintenance interrupt is raised either (GICv3 ICH_HCR_EL2.En). */
void vgic_deliver(struct vcpu *v, bool on)
{
    u64 hcr = on ? (v->arch.ich_hcr_el2 | ICH_HCR_EL2_EN)
                 : (v->arch.ich_hcr_el2 & ~ICH_HCR_EL2_EN);

    if (hcr != v->arch.ich_hcr_el2) {
        v->arch.ich_hcr_el2 = hcr;
        SYSREG_WRITE(ICH_HCR_EL2, hcr);
    }
}

/* Entry (vcpu_arch_load) and switch-in (vcpu_arch_resume). Remote publishers
 * only enqueue into the pending sets, so the shadows are
 * restored as saved and vgic_flush below picks up what arrived meanwhile. */
void vgic_restore(struct vcpu *vcpu)
{
    /* cur_vcpu, stored by the switch, before the binding reads below
     * (pt_check, take()): pairs with ptdev drained's fence, which lets a
     * vCPU not current go */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    SYSREG_WRITE(ICH_HCR_EL2,  vcpu->arch.ich_hcr_el2);
    SYSREG_WRITE(ICH_VMCR_EL2, vcpu->arch.ich_vmcr_el2);
    /* An outgoing stop-IPI handler may never EOI. Its running priority
     * must not mask the incoming VM's pending interrupts. */
    SYSREG_WRITE(ICH_AP0R0_EL2, vcpu->arch.ich_ap0r[0]);
    SYSREG_WRITE(ICH_AP1R0_EL2, vcpu->arch.ich_ap1r[0]);
    if (vgic_apr_count >= 2U) {
        SYSREG_WRITE(ICH_AP0R1_EL2, vcpu->arch.ich_ap0r[1]);
        SYSREG_WRITE(ICH_AP1R1_EL2, vcpu->arch.ich_ap1r[1]);
    }
    if (vgic_apr_count == 4U) {
        SYSREG_WRITE(ICH_AP0R2_EL2, vcpu->arch.ich_ap0r[2]);
        SYSREG_WRITE(ICH_AP1R2_EL2, vcpu->arch.ich_ap1r[2]);
        SYSREG_WRITE(ICH_AP0R3_EL2, vcpu->arch.ich_ap0r[3]);
        SYSREG_WRITE(ICH_AP1R3_EL2, vcpu->arch.ich_ap1r[3]);
    }
    SYSREG_WRITE(ICH_LR0_EL2,  vcpu->arch.ich_lr[0]);
    /* A hand-pended vtimer's pending sits on the physical PPI: this
     * vCPU's goes back, the last resident's goes away (EL2 IRQs are
     * masked, so neither fires before the active state is right). */
    gic_ppi_set_pending(current_vcpu_id(), BOARD_VTIMER_IRQ,
                        vcpu->arch.timer_ppi_pend);
    gic_ppi_set_active(current_vcpu_id(), BOARD_VTIMER_IRQ,
                       vcpu->arch.timer_ppi_active);
    vgic_vtimer_apply(vcpu, false);
    /* LR1..LR3: publishers only touch the pending sets, never these
     * shadows, so the shadow is the guest's last view. */
    SYSREG_WRITE(ICH_LR1_EL2,  vcpu->arch.ich_lr[1]);
    SYSREG_WRITE(ICH_LR2_EL2,  vcpu->arch.ich_lr[2]);
    SYSREG_WRITE(ICH_LR3_EL2,  vcpu->arch.ich_lr[3]);
    /* Clears asked while this vCPU was switched out or (becoming) its
     * pCPU's current: no other pCPU writes the saved list. */
    vgic_lr_clear_asked(vcpu);
    /* Anything that waited while this vCPU was off gets a chance now. */
    vgic_flush(vcpu);
    asm volatile("isb");
}

/* Called by vcpu_arch_put/block on switch-away or block. There is no
 * publisher-wins merge: a remote publisher only enqueues into this vCPU's
 * waiting set (memory, under spi_lock), never into LR1's shadow, so the live
 * register is simply the last state the guest saw and is read unconditionally.
 * The waiting set itself needs no save — it never leaves this struct. */
void vgic_save(struct vcpu *vcpu)
{
    vcpu->arch.ich_hcr_el2  = SYSREG_READ(ICH_HCR_EL2);
    vcpu->arch.ich_vmcr_el2 = SYSREG_READ(ICH_VMCR_EL2);
    vcpu->arch.ich_ap0r[0] = SYSREG_READ(ICH_AP0R0_EL2);
    vcpu->arch.ich_ap1r[0] = SYSREG_READ(ICH_AP1R0_EL2);
    if (vgic_apr_count >= 2U) {
        vcpu->arch.ich_ap0r[1] = SYSREG_READ(ICH_AP0R1_EL2);
        vcpu->arch.ich_ap1r[1] = SYSREG_READ(ICH_AP1R1_EL2);
    }
    if (vgic_apr_count == 4U) {
        vcpu->arch.ich_ap0r[2] = SYSREG_READ(ICH_AP0R2_EL2);
        vcpu->arch.ich_ap1r[2] = SYSREG_READ(ICH_AP1R2_EL2);
        vcpu->arch.ich_ap0r[3] = SYSREG_READ(ICH_AP0R3_EL2);
        vcpu->arch.ich_ap1r[3] = SYSREG_READ(ICH_AP1R3_EL2);
    }
    __atomic_store_n(&vcpu->arch.ich_lr[0], SYSREG_READ(ICH_LR0_EL2), __ATOMIC_RELAXED);
    vcpu->arch.timer_ppi_active =
        gic_ppi_get_active(current_vcpu_id(), BOARD_VTIMER_IRQ);
    /* LR1..LR3: the pending sets are separate memory, so the live registers
     * are simply the last state this vCPU's guest saw. */
    __atomic_store_n(&vcpu->arch.ich_lr[1], SYSREG_READ(ICH_LR1_EL2), __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu->arch.ich_lr[2], SYSREG_READ(ICH_LR2_EL2), __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu->arch.ich_lr[3], SYSREG_READ(ICH_LR3_EL2), __ATOMIC_RELAXED);
}

void vgic_block(struct vcpu *v)
{
    /* report a level line the guest completed just before
     * blocking, while its LRs are still live -- a sibling's restore would
     * bury the completion in our shadow, and a line still high would never
     * wake us. The re-delivery's sched_wake undoes the block.
     * The clears asked of v first: the flush leaves an SPI with a clear on
     * record, and its kick may find another vCPU current. The fence pairs
     * with spi_notify's dsb: an SPI pended before v was BLOCKED (no wake)
     * is seen here, with any clear older than it. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    vgic_lr_clear_asked(v);
    vgic_flush(v);
    vgic_save(v);
}

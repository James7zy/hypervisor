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
#include <gic_v3.h>
#include <arch/sysreg.h>
#include <board.h>

/* Pre-entry only: IMSC starts zero and only the target guest can enable it
 * after its sole restore. Early RX cannot publish LR1. Never reset spi_lock. */
/* ICH_VTR_EL2.ListRegs ([4:0]) = implemented LR count − 1. Probed once at
 * boot (M11 B2 T6): the struct is sized for 4 — less is unsupported (BUG),
 * more is capped at 4 (QEMU implements exactly 4; RK3588 may give more,
 * using only the first 4 loses nothing correctness-wise, revisit there). */
static u32 vgic_lr_count;
static u32 vgic_apr_count;

void vgic_probe(void)
{
    u64 vtr = SYSREG_READ(ICH_VTR_EL2);
    /* PreBits, not LR count, determines which AP registers exist. */
    u32 prebits = (u32)((vtr >> 26) & 7ULL) + 1U;
    if (prebits < 5U || prebits > 7U) {
        printk("[hv] BUG: unsupported vGIC preemption bits %u\n", prebits);
        cpu_arch_halt();
    }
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
    vcpu->arch.ich_lr[0] = 0;
    vcpu->arch.ich_lr[1] = 0;
    vcpu->arch.ich_lr[2] = 0;
    vcpu->arch.ich_lr[3] = 0;
    spi_q_reset(&vcpu->arch.spi_q);
    /* Fresh context: SGIs sent to the dead one are dropped (a racing
     * sender's bit may be lost — same as an SGI to a powered-off PE). */
    vcpu->arch.sgi_pending = 0;
    vcpu->arch.timer_ppi_active = false;   /* restore clears a dead owner's */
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
    vcpu->arch.ich_lr[0] = lr;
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
    vcpu->arch.ich_lr[0] = lr;
    /* Write the live register; the eret back to EL1 synchronises (no isb). */
    SYSREG_WRITE(ICH_LR0_EL2, lr);
}

/* Shared encoding for LR1 (the PL011 SPI list register): pending, Group-1,
 * software (HW=0), fixed device-class priority 0xA0. Single place that builds
 * this bit pattern for both local and remote vgic_inject_spi delivery. */
static u64 vgic_spi_lr_encode(u32 intid, u32 phys)
{
    u64 lr = ICH_LR_STATE_PENDING | ICH_LR_GROUP1 |
             ((u64)0xA0 << ICH_LR_PRIO_SHIFT) |
             ((u64)intid & ICH_LR_VINTID_MASK);

    if (phys != 0U)
        lr |= ICH_LR_HW | ((u64)phys << ICH_LR_PINTID_SHIFT);
    return lr;
}

/* Software SPI injection into LR1 (the vtimer owns LR0 and is re-injected
 * every tick, so sharing LR0 would clobber this before the guest takes it).
 *
 * HW=0: EL2 owns the physical PL011, drains it and deactivates its IRQ in
 * irq_handler.c; guest completion must not release physical Active state.
 * Only the current target can use this PE's live LR1. Its live write and
 * pending clear stay under spi_lock so a later unrelated kick cannot replay
 * the shadow or clear a newer publication. Remote publication uses the same
 * lock, then orders the shadow before notifying the statically pinned PE. */
/* Live-pending probe for the WFI three-way (M11 B2, gate-1 R3): MUST read
 * the live ICH_LRx_EL2 state bits, never the shadow arrays — HW=1 LRs
 * (the vtimer PPI via LR0, ADR-0001) gain pending state in hardware from
 * the physical line, and the guest's IAR/EOI/DIR advance LR state with no
 * shadow update; the shadow diverges by design (that is why vgic_save
 * exists). A stale shadow would read "pending" forever after the guest's
 * first EOI and every wfi would take the resume branch: rotation starves
 * and idle never blocks. */
bool vgic_has_pending(struct vcpu *vcpu)
{
    (void)vcpu;   /* the live LRs belong to THIS pCPU == the caller's */
    for (int i = 0; i < 4; i++) {
        u64 lr;
        switch (i) {
        case 0: lr = SYSREG_READ(ICH_LR0_EL2); break;
        case 1: lr = SYSREG_READ(ICH_LR1_EL2); break;
        case 2: lr = SYSREG_READ(ICH_LR2_EL2); break;
        default: lr = SYSREG_READ(ICH_LR3_EL2); break;
        }
        /* State bits are [63:62]: 01=pending, 10=active, 11=both. Pending
         * only — an active-without-pending LR must NOT wake a wfi (the
         * interrupt is mid-service). Bit 0 is the vINTID's LSB: an odd
         * vINTID (27!) there made the first cut read "pending" forever. */
        if (((lr >> 62) & 1ULL) != 0ULL)
            return true;
    }
    return false;
}

/* Requires spi_lock; `v` is this pCPU's cur_vcpu. Places the first queued
 * SPI the guest has enabled into LR1 (EOI set while more wait). Never does
 * MMIO and never re-enters vgic_inject_spi. */
static void vgic_spi_drain_locked(struct vcpu *v)
{
    u64 lr = SYSREG_READ(ICH_LR1_EL2);

    /* Never rewrite a live LR1: a read-modify-write would race the guest's
     * own EOI and could resurrect or clobber the in-flight interrupt. Every
     * placed SPI carries EOI instead, so the guest's deactivate always
     * raises maintenance and this function runs again for a queued entry.
     *
     * A deactivated LR keeps its EOI bit and the maintenance condition is
     * level-sensitive: clear the register here or the maintenance PPI
     * storms and starves the guest. */
    if ((lr >> 62) != 0ULL)
        return;
    if (lr != 0ULL) {
        v->arch.ich_lr[1] = 0;
        SYSREG_WRITE(ICH_LR1_EL2, 0ULL);
    }
    for (u32 i = 0; i < v->arch.spi_q.n; i++) {
        struct spi_q_ent e = v->arch.spi_q.e[i];

        if (!vgicv3_irq_enabled(v->owner->id, v->vcpu_idx, e.intid))
            continue;                 /* masked: keep it queued (HV-018a) */
        (void)spi_q_remove(&v->arch.spi_q, e.intid);
        u64 ent = vgic_spi_lr_encode(e.intid, e.phys) | ICH_LR_EOI;
        v->arch.ich_lr[1] = ent;
        SYSREG_WRITE(ICH_LR1_EL2, ent);
        return;
    }
}

void vgic_spi_drain(struct vcpu *v)
{
    if (v == NULL || v != current_vcpu())
        return;                       /* live LR1 lives on its own pCPU */

    spin_lock(&v->arch.spi_lock);
    vgic_spi_drain_locked(v);
    spin_unlock(&v->arch.spi_lock);
}

void vgic_inject_spi(struct vcpu *target, u32 intid)
{
    bool local = target == current_vcpu();
    u32 pcpu = target->owner->config->vcpu_pcpu[target->vcpu_idx];

    target->stats.line++;
    spin_lock(&target->arch.spi_lock);
    (void)spi_q_push(&target->arch.spi_q, intid, 0);
    spin_unlock(&target->arch.spi_lock);

    if (local)
        vgic_spi_drain(target);

    if (!local && __atomic_load_n(&target->state, __ATOMIC_ACQUIRE) != VCPU_OFF) {
        asm volatile("dsb ish" ::: "memory");
        gic_kick_pcpu(pcpu);
    }
    sched_wake(target);   /* no-op unless BLOCKED (M11 B2, gate-1 R6) */
    /* OFF target (post-SYSTEM_OFF console focus, M11 slice A): no kick.
     * The pCPU sits in its run loop's OFF-wait with EL2 IRQs masked; a kick
     * would pend forever and make every wfi return immediately — a permanent
     * busy-spin on a dead VM's keystrokes. The shadow publication above is
     * terminal-state garbage either way: nothing re-ONs a SYSTEM_OFF'd VM,
     * and a CPU_OFF'd vCPU's re-ON wipes LRs via vgic_init. */
}

/* Cross-core companion to vgic_inject_spi: the kick handler calls this on
 * the CALLING pCPU to give its current vCPU's waiting set a chance to fill
 * LR1. Remote publishers never touch LR1 or its shadow (HV-019), so an
 * unrelated kick only observes the per-vCPU queue. */
void vgic_reload_spi_lr(struct vcpu *vcpu)
{
    vgic_spi_drain(vcpu);
}

/* Virtual SGIs via LR2/LR3 (LR0 = vtimer, LR1 = PL011 SPI); placement rules
 * in vgic_sgi_place.c. Live and shadow are written together, so this is
 * correct for a BLOCKED cur_vcpu too (its shadow was saved from these same
 * LRs, which nothing else changes while it sleeps). */
u16 vgic_place_sgis(struct vcpu *vcpu, u16 pend)
{
    u64 lr[2] = { SYSREG_READ(ICH_LR2_EL2), SYSREG_READ(ICH_LR3_EL2) };
    u16 deliver = 0;

    /* HV-018a: only a guest-enabled, Group-1 SGI may be presented; the rest
     * stay pending in sgi_pending (re-drained when the guest enables them). */
    for (u32 i = 0; i < 16U; i++) {
        if ((pend & (1U << i)) != 0U &&
            vgicv3_irq_enabled(vcpu->owner->id, vcpu->vcpu_idx, i))
            deliver |= (u16)(1U << i);
    }

    u16 left = vgic_sgi_place_lrs(lr, deliver);
    vcpu->arch.ich_lr[2] = lr[0];
    vcpu->arch.ich_lr[3] = lr[1];
    SYSREG_WRITE(ICH_LR2_EL2, lr[0]);
    SYSREG_WRITE(ICH_LR3_EL2, lr[1]);
    return (u16)((pend & (u16)~deliver) | left);
}

/* Initial entry (vcpu_arch_load) AND slice-B1 same-pCPU switch re-entry
 * (vcpu_arch_resume; svm_ctxsw profile — no remote shadow publishers there).
 * The runtime protocol with concurrent remote publishers (shadow-vs-live-LR
 * merge on wake) remains slice B2 (spec 8.1/D13). */
void vgic_restore(struct vcpu *vcpu)
{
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
    gic_ppi_set_active(current_vcpu_id(), BOARD_VTIMER_IRQ,
                       vcpu->arch.timer_ppi_active);
    /* LR1 under spi_lock, and the publisher flag cleared there (M11 C):
     * once the shadow is in the live register, the live register is the
     * authority. A flag left set made the NEXT put keep a stale shadow
     * (publisher-wins merge) over a fresher live value — lost or replayed
     * console bytes. Same lock as the publisher, so the orders are only
     * "restore after publish" (new value goes live; the later kick reload
     * is a no-op) or "publish after restore" (flag stays set; the kick or
     * the next put/restore applies it). */
    spin_lock(&vcpu->arch.spi_lock);
    SYSREG_WRITE(ICH_LR1_EL2,  vcpu->arch.ich_lr[1]);
    spin_unlock(&vcpu->arch.spi_lock);
    /* Anything that waited while this vCPU was off gets a chance now. */
    vgic_spi_drain(vcpu);
    SYSREG_WRITE(ICH_LR2_EL2,  vcpu->arch.ich_lr[2]);
    SYSREG_WRITE(ICH_LR3_EL2,  vcpu->arch.ich_lr[3]);
    asm volatile("isb");
}

/* Called by vcpu_arch_put/block on switch-away or block. HV-019 removed the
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
    vcpu->arch.ich_lr[0] = SYSREG_READ(ICH_LR0_EL2);
    vcpu->arch.timer_ppi_active =
        gic_ppi_get_active(current_vcpu_id(), BOARD_VTIMER_IRQ);
    vcpu->arch.ich_lr[2] = SYSREG_READ(ICH_LR2_EL2);
    vcpu->arch.ich_lr[3] = SYSREG_READ(ICH_LR3_EL2);

    /* The waiting set is separate memory, so the live register is simply the
     * last state this vCPU's guest saw (HV-019: no shadow-publish merge). */
    vcpu->arch.ich_lr[1] = SYSREG_READ(ICH_LR1_EL2);
}

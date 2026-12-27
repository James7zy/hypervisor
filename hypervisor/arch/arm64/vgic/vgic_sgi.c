/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SGI / IPI virtualization (M3.5).
 *
 * A guest vCPU sends an IPI by writing the system register ICC_SGI1R_EL1. The
 * target vCPU may be running on another pCPU whose live ICH_LR_EL2 we cannot
 * write from the sender, so cross-core injection is two steps:
 *
 *   1. sender pCPU traps the ICC_SGI1R_EL1 write (ICH_HCR_EL2.TC=1), records
 *      the pending SGI in the *target* vCPU's shared bitmap, and issues a
 *      physical "kick" SGI (BOARD_KICK_SGI) to the target pCPU;
 *   2. the target pCPU takes that physical SGI to EL2, drains its own pending
 *      bitmap, injects each pending vINTID into its own LR, and deactivates
 *      the kick.
 *
 * The bitmap is the only cross-core-written state, so all access is under a
 * single SGI spinlock.
 */
#include <types.h>
#include <board.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include <sched.h>          /* sched_wake (M11 B2) */
#include <percpu.h>
#include <spinlock.h>
#include <arch/sysreg.h>
#include <vgic.h>
#include <gic_v3.h>
#include "vgic_sgi.h"

/* Guards every vcpu->arch.sgi_pending (cross-core RMW). */
static struct spinlock sgi_lock = SPINLOCK_INIT;

/* ICC_SGI1R_EL1 fields (Arm IHI0069). For our flat 2-vCPU topology the target
 * is the affinity-0 list (TargetList bitmap) at Aff1=Aff2=Aff3=0. */
#define SGI1R_INTID_SHIFT   24
#define SGI1R_INTID_MASK    0xFULL
#define SGI1R_TARGETLIST    0xFFFFULL          /* bits [15:0] */
#define SGI1R_IRM           (1ULL << 40)       /* 1 = broadcast to all but self */
/* Aff1 [23:16], Aff2 [39:32], RS [47:44], Aff3 [55:48] */
#define SGI1R_AFF_RS        ((0xFFULL << 16) | (0xFFULL << 32) | (0xFULL << 44) | \
                             (0xFFULL << 48))

/*
 * Trap path (sender pCPU): decode the guest's ICC_SGI1R_EL1 value and mark
 * each TARGET vCPU's own pending bitmap (M11 C T2: per vCPU, not per pCPU
 * — a pCPU may host several). Delivery by where the target is:
 *   - itself: drain now (we are its pCPU, it is cur_vcpu);
 *   - cur_vcpu of another pCPU: the kick's handler drains it;
 *   - queued RUNNABLE / BLOCKED: resume/load drains it after vgic_restore;
 *     sched_wake requeues a BLOCKED one (and kicks its pCPU).
 * The kick goes to the target's affinity pCPU unconditionally (as before);
 * if that pCPU's cur_vcpu is someone else its drain is a cheap no-op.
 * With one security state (DS=1) ICC_SGI0R_EL1 and ICC_ASGI1R_EL1 raise
 * only the SGIs a target has in Group 0 (IGROUPR0 bit clear); ICC_SGI1R_EL1
 * raises either group (both as KVM does). Group 0 is never delivered (the
 * LRs are Group 1): such a pending is delivered by the GICR_IGROUPR0
 * write that makes it Group 1 (vgicr_write_sgi).
 */
void vgic_sgi_trap(u64 sgi1r, bool g1)
{
    u32 vintid = (u32)((sgi1r >> SGI1R_INTID_SHIFT) & SGI1R_INTID_MASK);
    struct vcpu *sender = current_vcpu();
    struct vm   *m     = sender->owner;
    u32 self   = sender->vcpu_idx;
    u32 targets;

    if (sgi1r & SGI1R_IRM)
        targets = ((1U << VCPUS_PER_VM) - 1U) & ~(1U << self); /* all but self */
    else if ((sgi1r & SGI1R_AFF_RS) != 0ULL)
        targets = 0U;   /* our vCPUs are Aff0 = index, Aff3..1 = 0: a list at
                         * another Aff3..1 names none (as KVM); RS != 0 is
                         * Aff0 >= 16, none either (RSS reads 0: RS RES0) */
    else
        targets = (u32)(sgi1r & SGI1R_TARGETLIST);

    for (u32 idx = 0; idx < (u32)m->config->nr_vcpus; idx++) {
        if (!(targets & (1U << idx)))
            continue;

        struct vcpu *t = &m->vcpu[idx];
        u32 pcpu = m->config->vcpu_pcpu[idx];

        if (!g1 && (__atomic_load_n(&m->arch.vgicr[idx].igroupr0, __ATOMIC_RELAXED) &
                    (1U << vintid)) != 0U)
            continue;

        vgic_lr_clr_withdraw(t, 0U, 1U << vintid);   /* before the pend, as an SPI's */
        spin_lock(&sgi_lock);
        __atomic_store_n(&t->arch.sgi_pending, t->arch.sgi_pending | 1U << vintid,
                         __ATOMIC_RELAXED);
        spin_unlock(&sgi_lock);

        if (t == sender) {
            vgic_flush(t);         /* self-IPI: no kick needed */
        } else {
            if (pcpu != current_vcpu_id())
                gic_kick_pcpu(pcpu);
            sched_wake(t);                  /* no-op unless BLOCKED */
        }
    }
}

u32 vgic_sgi_take(struct vcpu *v, u32 enabled)
{
    spin_lock(&sgi_lock);
    u32 pend = v->arch.sgi_pending & enabled;
    __atomic_store_n(&v->arch.sgi_pending, v->arch.sgi_pending & ~pend, __ATOMIC_RELAXED);
    spin_unlock(&sgi_lock);
    return pend;
}

void vgic_sgi_putback(struct vcpu *v, u32 bits)
{
    spin_lock(&sgi_lock);
    __atomic_store_n(&v->arch.sgi_pending, v->arch.sgi_pending | bits, __ATOMIC_RELAXED);
    spin_unlock(&sgi_lock);
}

void vgic_sgi_return(struct vcpu *v, u32 bits)
{
    spin_lock(&sgi_lock);
    bits &= ~vgic_lr_clr_withdraw(v, 0U, bits);
    __atomic_store_n(&v->arch.sgi_pending, v->arch.sgi_pending | bits, __ATOMIC_RELAXED);
    spin_unlock(&sgi_lock);
}

void vgic_sgi_clear_pending(struct vcpu *v, u32 mask)
{
    spin_lock(&sgi_lock);
    __atomic_store_n(&v->arch.sgi_pending, v->arch.sgi_pending & ~mask, __ATOMIC_RELAXED);
    spin_unlock(&sgi_lock);
}

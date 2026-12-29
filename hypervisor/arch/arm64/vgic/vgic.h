/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_H
#define HV_VGIC_H

#include <vm.h>   /* struct vcpu */
#include <vm_config.h>
#include <percpu.h>
#include <gic_v3.h>
#include <arch/barrier.h>

/* ICC_SRE_EL2: enable the EL2 system-register interface and permit EL1 to
 * use ICC_SRE_EL1. */
#define ICC_SRE_EL2_SRE     (1ULL << 0)
#define ICC_SRE_EL2_ENABLE  (1ULL << 3)

/* ICH_HCR_EL2: virtual CPU interface enable + SGI trap control. */
#define ICH_HCR_EL2_EN      (1ULL << 0)
#define ICH_HCR_EL2_UIE     (1ULL << 1)    /* maintenance when <= 1 LR valid */
#define ICH_HCR_EL2_TC      (1ULL << 10)   /* trap guest ICC_SGI*R_EL1 to EL2 */
/* EOI maintenance every one deactivation: the SPI waiting set and
 * the SGI refill both depend on it; EOICount=0 disables the event. */
#define ICH_HCR_EL2_EOICOUNT (1ULL << 27)

#define ICH_VMCR_VEOIM      (1ULL << 9)    /* guest ICC_CTLR_EL1.EOImode */
#define ICH_VMCR_VENG1      (1ULL << 1)    /* guest ICC_IGRPEN1_EL1.Enable */

#include "vgic_lr.h"   /* ICH_LR_* fields */

/* Pre-entry initialization only; never resets the BSS-zeroed SPI lock. */
void vgic_init(struct vcpu *vcpu);

/* Inject a pending, Group-1, software (HW=0) virtual interrupt via ICH_LR0.
 * Writes the live register so the vIRQ is presented on the next eret to EL1. */
void vgic_inject_sw(struct vcpu *vcpu, u32 vintid, u8 prio);

/* Inject a pending, Group-1, hardware-forwarded (HW=1) virtual interrupt via
 * ICH_LR0: the physical INTID is linked in pINTID so the guest's deactivate of
 * the virtual IRQ releases the physical one. See docs/adr/0001-*. */
void vgic_inject_hw(struct vcpu *vcpu, u32 vintid, u32 pintid, u8 prio);

/* Make SPI `intid` pending for `target` (its pending set, under spi_lock)
 * and get it delivered: flush now when target is this pCPU's current vCPU,
 * else kick the target's affinity pCPU, whose kick handler flushes. Return
 * means delivery initiated, not acknowledged; edges coalesce. May take the
 * VM's vgic_lock (a target going off): held by no caller, nor pt_lock. */
void vgic_inject_spi(struct vcpu *target, u32 intid);
/* Under m's vgic_lock: SPI `id` in any pending set but its route target's
 * goes to that one; true if one did, and the caller calls vgic_spi_notify
 * on the target once unlocked. The lock keeps the route, and a clear
 * (ICPENDR) whole on either side: a copy found here is newer than every
 * clear done, so only the target's own record (lr_clr) still counts. */
bool vgic_spi_follow(struct vm *m, u32 id);
/* target's pending set grew: its list refilled if it is current here, else
 * vgic_kick; woken if BLOCKED. No vGIC, vITS or spi_lock held. */
void vgic_spi_notify(struct vcpu *target);
/* Whether t is its pCPU's current vCPU, at this moment. */
static inline bool vgic_is_current(const struct vcpu *t)
{
    u32 pcpu = t->owner->config->vcpu_pcpu[t->vcpu_idx];

    return __atomic_load_n(&percpu[pcpu].cur_vcpu, __ATOMIC_ACQUIRE) == t;
}
/* Something was just stored for `t`, not this pCPU's current vCPU (a pending
 * bit, a clear, an enable): its pCPU is kicked if t is current there. If not,
 * t looks at its next switch-in (vgic_restore), and a kick would only take
 * the time of the vCPU that is. Current, not RUNNING: one being switched in
 * may have looked already, and one waiting in the idle window may go on
 * without a restore. Wakes nobody: sched_wake kicks for itself. */
static inline void vgic_kick(const struct vcpu *t)
{
    dmb_ish();      /* pairs with vgic_restore's fence: it sees the store, or this sees t */
    if (vgic_is_current(t))
        gic_kick_pcpu(t->owner->config->vcpu_pcpu[t->vcpu_idx]);
}

/* The current vCPU's trapped ICC_DIR_EL1 write (vgic.c). */
void vgic_deactivate(u32 vintid);
/* The current vCPU's PSCI CPU_OFF, before it goes OFF (vgic.c). */
void vgic_cpu_off(void);
/* The current vCPU's trapped ICC_RPR_EL1 read (vgic.c). */
u32 vgic_running_prio(void);
/* True if any live ICH_LRx_EL2 on THIS pCPU holds pending state (M11 B2;
 * live-only by design — see vgic.c). */
bool vgic_has_pending(struct vcpu *vcpu);
/* fill LR1..LR3 of `vcpu` -- THIS pCPU's cur_vcpu, else a no-op
 * -- from its pending SGIs and SPIs (vgic.c). Called on every path that can
 * make something deliverable: injection, kick, maintenance, enable, resume. */
void vgic_flush(struct vcpu *vcpu);
/* Whether THIS pCPU's cur_vcpu `vcpu` is offered virtual interrupts at all
 * (ICH_HCR_EL2.En, kept across switches): off, they wait in the list
 * registers and the pending sets, and an IAR reads spurious (vgic.c). */
void vgic_deliver(struct vcpu *vcpu, bool on);
/* Any SPI (or LPI) pending for `vcpu` (unlocked, relaxed: a wake probe). */
bool vgic_spi_any(struct vcpu *vcpu);
/* The current vCPU `v` is BLOCKED and saved (vcpu_arch_block): whether
 * something from before, which wakes nobody any more, must end its sleep. In
 * its list registers; in its pending sets, deliverable or not (enabling it
 * later may only kick); or a vtimer pended by hand that would fire at once:
 * one still Active or disabled would only make it spin. */
static inline bool vgic_must_wake(struct vcpu *v)
{
    return vgic_has_pending(v) || vgic_spi_any(v) ||
           __atomic_load_n(&v->arch.sgi_pending, __ATOMIC_RELAXED) != 0U ||
           (!__atomic_load_n(&v->arch.timer_ppi_masked, __ATOMIC_RELAXED) &&
            __atomic_load_n(&v->arch.timer_ppi_pend, __ATOMIC_RELAXED) && !v->arch.timer_ppi_active);
}
/* Drop SPI `intid` from `vcpu`'s pending set (GICD_ICPENDR, a reroute, a
 * passthrough release); true if it was there. */
bool vgic_spi_clear(struct vcpu *vcpu, u32 intid);
u32  vgic_spi_state(struct vm *m, u32 idx, bool active);
u32  vgic_ppi_state(struct vcpu *v, bool active);
void vgic_activate(u32 base, u32 mask);
/* GICR_ISPENDR0 / ICPENDR0's vtimer bit on the current vCPU's own frame. */
void vgic_vtimer_set_pending(struct vcpu *v, bool pending);
/* GICR_ICACTIVER0's, likewise. */
void vgic_vtimer_clear_active(struct vcpu *v);
/* The PPIs passed through to v, current on its own pCPU: the PMU overflow's
 * if its VM has the PMU, the EL1 physical timer's if it is real-time.
 * phys: PPI `intid`'s physical INTID, 0 if v does not have it. pend: it fired
 * (the handler). reset: a fresh load, the PMU or CNTP itself reset before:
 * clear what the last vCPU left, then enable it. */
u32  vgic_ppi_phys(struct vcpu *v, u32 intid);
void vgic_ppi_pend(struct vcpu *v, u32 intid);
void vgic_pmu_reset(struct vcpu *v);
void vgic_cntp_reset(struct vcpu *v);
/* v real-time: its physical PPI 30 enabled as its GICR_ISENABLER0 says. resume:
 * v's switch-in, no lock held; enable: under its VM's vgic_lock, any pCPU. */
void vgic_cntp_resume(struct vcpu *v);
void vgic_cntp_enable(struct vcpu *v);
/* v's physical PPI 27 mask (its timer fired with its interface down). */
void vgic_vtimer_mask(struct vcpu *v, u32 pcpu, bool mask);
/* That mask applied to THIS pCPU, whose current vCPU is v; never changes it.
 * fired: PPI 27 was just taken here. */
void vgic_vtimer_apply(struct vcpu *v, bool fired);
u8   vgic_prio(struct vcpu *v, u32 intid);
void vgic_lr_clear_asked(struct vcpu *v);
/* The clears of INTIDs base + n (mask bit n) asked of v's list (lr_clr) and
 * not applied yet. A copy moved meanwhile is dropped by them, not they by
 * it: v's own pCPU ends them (vgic_lr_clear_asked, vgic_init), or a new
 * pend (vgic_lr_clr_withdraw). */
u32  vgic_lr_clr_asked(struct vcpu *v, u32 base, u32 mask);
/* A pend of INTIDs base + n (mask bit n) on v, made after
 * any clear of them asked of v's list (lr_clr): that clear is withdrawn,
 * so the copy the pend may merge into stays pending. Returns the bits
 * withdrawn. */
u32  vgic_lr_clr_withdraw(struct vcpu *v, u32 base, u32 mask);
/* No lock held: m released a passthrough SPI at pt_gen `gen`
 * (vm_arch_ptdev_settle); vCPUs that have seen it are left alone. */
void vgic_pt_settle(struct vm *m, u32 gen);
u32  vgic_lr_clear_vcpu(struct vcpu *v, u32 base, u32 mask, bool active, u32 *done,
                        bool *freed, bool *asked);
/* Boot-time ICH_VTR probe: BUG-halts if the GIC implements < 4 LRs (M11 B2). */
void vgic_probe(void);

/* Switch-away / block save (vcpu_arch_put/block) and load / resume restore
 * of THIS pCPU's vGIC state; remote publishers touch only the pending sets. */
void vgic_save(struct vcpu *vcpu);
void vgic_restore(struct vcpu *vcpu);
/* The current vCPU `v` has just become BLOCKED: apply the clears asked of
 * it, list what waits, then save (vcpu_arch_block). No lock held. */
void vgic_block(struct vcpu *v);

#endif /* HV_VGIC_H */

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * EL2 physical-IRQ handler.
 *
 * Called from el1_irq_handler_asm after the guest frame is saved. The only
 * expected interrupt in M2.5 is the EL1 virtual-timer PPI (INTID 27): it is
 * hardware-forwarded into the guest's vGIC and only priority-dropped here —
 * never deactivated — so the level-sensitive line cannot re-pend and storm the
 * guest before it runs (ADR-0001). The guest's deactivate of the virtual IRQ
 * releases the physical one via the ICH_LR HW linkage.
 */
#include <types.h>
#include <printk.h>
#include <vm.h>
#include <board.h>
#include <percpu.h>
#include <cpu.h>
#include <sched.h>
#include <arch/sysreg.h>
#include <vgic.h>
#include <gic_v3.h>
#include <gic_its.h>
#include <console.h>
#include <vtimer.h>
#include <hv_timer.h>
#include <ptdev.h>
#include <trace.h>
#include "vgic_debug.h"
#include "vgic_sgi.h"

/* ICH_VMCR_EL2.VENG1 (bit 1): the guest's virtual Group-1 enable. If clear, the
 * guest cannot take a virtual Group-1 IRQ yet (its vGIC interface is not up). */
static inline bool guest_veng1(void)
{
    u64 vmcr;
    asm volatile("mrs %0, S3_4_C12_C11_7" : "=r"(vmcr));   /* ICH_VMCR_EL2 */
    return (vmcr & (1ULL << 1)) != 0ULL;
}

void el2_irq_handler(void)
{
    u32 intid = gic_ack_irq();

    trace_2l(TRACE_VMEXIT_EXTERNAL_INTERRUPT, intid, 0);

    if (intid == BOARD_KICK_SGI) {
        /* Cross-core IPI. Priority-drop + deactivate the physical kick first
         * (no LR linkage gates it) so it can't storm regardless of which path
         * below we take. */
        gic_priority_drop(intid);
        gic_deactivate(intid);

        /*
         * Whole-VM power-down (M11 slice A): the SYSTEM_OFF sweep set every
         * vCPU of this VM OFF and kicked only the siblings that were running
         * in their guest (vpsci.c psci_system_off_vm). We are such a sibling:
         * do NOT drain the SGI bitmap or return -- the trailing eret in
         * irq_handler_asm.S would re-enter the dead guest. Unwind to the run
         * loop instead (M11 C T6, gate-1 R2; same unwind as the sweep's own
         * pCPU): it sees prev OFF and picks the next vCPU. Halting here, as
         * before, bricked a SHARED pCPU — another VM's vCPUs queued on it
         * never ran again.
         * The cur_vcpu NULL guard is defense in depth for a future path that
         * reaches EL2 C on a vCPU-less pCPU (today only a Lower-EL exit gets
         * here, which such a pCPU never takes; gate-1 A1).
         */
        struct vcpu *cv = current_vcpu();
        if (cv == NULL || __atomic_load_n(&cv->state, __ATOMIC_ACQUIRE) == VCPU_OFF) {
            if (cpu_arch_this_percpu()->idle_window) {
                /* Reached via the current-EL vector from the idle window:
                 * parking here bricks the pCPU against future CPU_ONs and
                 * strands already-enqueued vCPUs (gate-2 Important-3).
                 * Return instead — sched_loop re-picks and stays live. */
                return;
            }
            if (cv == NULL) {
                printk("[hv] pCPU%u: no vCPU, parking\n",
                       (unsigned)current_vcpu_id());
                cpu_arch_halt();   /* no run loop context to unwind to */
            }
            hv_restore();          /* noreturn: run loop re-picks */
        }

        cv->stats.kick++;          /* this pCPU took a cross-core kick */

        /* Clears other vCPUs asked of cv's live list, before any unwind
         * below can re-enter cv without a restore. */
        vgic_lr_clear_asked(cv);

        /* a vCPU was queued here while cv's wfi went untrapped:
         * trap it again, so cv's next wfi yields now, not at the quantum's
         * end. Live only when cv's guest is what this IRQ interrupted. */
        if ((cv->arch.hcr_el2 & HCR_EL2_TWI) == 0ULL &&
            !sched_queue_empty(current_vcpu_id())) {
            cv->arch.hcr_el2 |= HCR_EL2_TWI;
            if (!cpu_arch_this_percpu()->idle_window)
                SYSREG_WRITE(HCR_EL2, cv->arch.hcr_el2);  /* eret syncs it */
        }

        /* Another VM on this CPU may need confirmation too. Only the loop
         * may ack; idle IRQs must return to EL2, never unwind a stale hv_ctx. */
        if (!cpu_arch_this_percpu()->idle_window &&
            sched_pause_pending(current_vcpu_id())) {
            sched_preempt_request();
            hv_restore();
        }

        /* Fill the current vCPU's LRs from its pending SGIs and SPIs: a
         * remote publisher only set a pending bit and kicked this pCPU,
         * which alone writes its live LRs. A kick for a queued
         * sibling, or plain IPI traffic, finds nothing new -- its resume
         * flushes. */
        vgic_flush(cv);
    } else if (intid == BOARD_VTIMER_IRQ) {
        /* vtimer PPI is per-CPU: inject into THIS core's current vCPU.
         * Taking it consumes a pending set by hand. */
        current_vcpu()->arch.timer_ppi_pend = false;
        if (__atomic_load_n(&current_vcpu()->arch.timer_ppi_masked, __ATOMIC_RELAXED)) {
            /* its guest has PPI 27 disabled (from reset, or ICENABLER0,
             * maybe from another frame), yet the physical PPI was on: another VM's enable on
             * this pCPU, or a mask not yet applied. Not delivered; mask it
             * again, the line stays high for the guest's ISENABLER0. */
            gic_priority_drop(intid);
            gic_deactivate(intid);
            vgic_vtimer_mask(current_vcpu(), current_vcpu_id(), true);
        } else if (guest_veng1()) {
            /* Guest's vGIC interface is up: hardware-forward (HW=1) and leave
             * Active — the guest's deactivate releases the physical via the LR
             * linkage (ADR-0001). This is the steady-state path (always true on
             * cpu0). */
            vgic_dbg("inject HW PPI=%u (timer, ICH_LR0)\n", intid);
            vgic_inject_hw(current_vcpu(), BOARD_VTIMER_IRQ, BOARD_VTIMER_IRQ,
                           vgic_prio(current_vcpu(), BOARD_VTIMER_IRQ));
            sched_wake(current_vcpu());   /* blocked-idle timer wake (R2) */
            gic_priority_drop(intid);   /* EOIR1 only — leave Active (ADR-0001) */
        } else {
            /*
             * Guest's vGIC interface is NOT up yet (early SMP secondary bring-up:
             * the guest arms its vtimer before enabling VENG1). A HW=1 forward
             * would wedge Active (the guest can't take/deactivate it) and the
             * core would never tick again. Instead: software-inject (HW=0) so
             * the vIRQ sits Pending in the LR for when the guest enables its
             * interface; deactivate the physical; and MASK the physical PPI at
             * this cpu's redistributor to stop the storm -- for this vCPU
             * only: vgic_restore applies each incoming vCPU's own mask. The
             * guest's later write to its virtual PPI-27 enable re-enables the
             * physical PPI (vgicr_write_sgi → vgic_vtimer_mask). */
            vgic_inject_sw(current_vcpu(), BOARD_VTIMER_IRQ,
                           vgic_prio(current_vcpu(), BOARD_VTIMER_IRQ));
            sched_wake(current_vcpu());   /* gate-1 R6: 4th entry point */
            gic_priority_drop(intid);
            gic_deactivate(intid);
            vgic_vtimer_mask(current_vcpu(), current_vcpu_id(), true);
        }
    } else if (intid == BOARD_VGIC_MAINT_IRQ) {
        /* EOI maintenance (M11 C T2): the guest deactivated an LR
         * that vgic_flush marked EOI because leftovers were waiting, or
         * because it is a level line to resample.
         * Refilling (or zeroing) the free slot removes the level
         * condition, so a full deactivate is storm-free. The live LRs are
         * cur_vcpu's in every context that can take this (masked sched
         * loop rebinds before restoring). */
        struct vcpu *cv = current_vcpu();
        if (cv != NULL) {
            cv->stats.maint++;
            vgic_flush(cv);          /* refill the freed slot */
        }
        gic_priority_drop(intid);
        gic_deactivate(intid);
    } else if (intid == BOARD_PMU_IRQ) {
        /* a PMU counter overflowed. The current vCPU's VM has the PMU
         * passed through: its PPI 23, priority drop only -- Active until
         * the guest deactivates the HW=1 list register (vgic_pmu_pend).
         * Otherwise it is counters a gone VM left running: masked here
         * and deactivated; the next PMU vCPU's load enables it again. */
        struct vcpu *cv = current_vcpu();

        gic_priority_drop(intid);
        if (cv != NULL && vm_arch_pmu(cv->owner)) {
            vgic_pmu_pend(cv);
        } else {
            gic_ppi_set_enable(current_vcpu_id(), intid, false);
            gic_deactivate(intid);
        }
    } else if (intid == BOARD_HYP_TIMER_IRQ) {
        /* EL2 timer: the hv_timer queue (ADR-0041; the preemption quantum
         * and blocked vCPUs' wake-ups). Level-triggered on CNTHP, so
         * consume the expired deadlines and re-program (or stop) it
         * BEFORE drop+deactivate, or it re-fires at once. Never
         * HW-forwarded: no guest owns this timer. */
        hv_timer_expire(current_vcpu_id());
        bool tick = sched_slice_take();
        gic_priority_drop(intid);
        gic_deactivate(intid);
        if (tick && !cpu_arch_this_percpu()->idle_window) {
            /* Quantum over: flag only. Converting the vCPU, queueing it and
             * picking the next all belong to sched_loop (one state-machine
             * path) — this context only unwinds. Inside the idle window
             * there is NO guest register file on the hardware, so
             * hv_restore would load a stale one: return and let the loop
             * re-check its queue instead. */
            sched_preempt_request();
            hv_restore();   /* noreturn: sched_loop consumes the flag */
        }
#ifdef CONFIG_DEBUG_UART
    } else if (intid == BOARD_PL011_IRQ) {
        /*
         * PL011 RX: EL2 owns the physical UART exclusively (M5 slice 2).
         * Which consumer each received byte belongs to -- the EL2 shell or
         * the focused VM's vuart -- is console policy, owned by dm/console.c.
         *
         * The physical SPI is fully deactivated below: there is no guest
         * driver left to read DR directly, so nothing needs the line held
         * Active to avoid a storm -- that rationale only applied when the
         * guest read hardware itself.
         */
        console_rx_drain();
        gic_priority_drop(intid);
        gic_deactivate(intid);
#endif  /* release: SPI 33 is the Service VM's, via ptdev */
    } else if (intid >= ITS_LPI_BASE) {
        /* ADR-0044: a passed-through function's MSI, LPI
         * 8192 + slot k (gic_its.c), injected as the guest's message
         * through its vITS right here (safe in this context: see
         * vits_inject_msi). An LPI has no active state: priority drop
         * only. Not bound any more (a release raced it): dropped. */
        (void)ptdev_msi_irq(intid - ITS_LPI_BASE);
        gic_priority_drop(intid);
    } else if (ptdev_irq(intid)) {
        /* a passed-through SPI, now pending on its virq line.
         * Priority-drop only: it stays Active until the guest deactivates
         * the HW=1 list register linked to it (same rule as the vtimer,
         * ADR-0001), so a level source cannot storm meanwhile.
         * ponytail: after a reroute the guest may deactivate it from another
         * PE than this one; QEMU allows it, confirm on GIC-600 at RK3588
         * bring-up (else deactivate via GICD_ICACTIVER). */
        gic_priority_drop(intid);
    } else {
        /* Unexpected (incl. spurious 1023): drop AND deactivate. */
        gic_priority_drop(intid);
        gic_deactivate(intid);
    }
}

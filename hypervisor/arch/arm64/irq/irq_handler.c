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
#include <vm_config.h>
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

/* One acknowledged interrupt. The kick's priority is dropped here, but it
 * comes back still Active (el2_irq_handler); where it leaves for the run loop
 * instead, or halts, it is deactivated first. */
static void irq_take(u32 intid)
{
    trace_2l(TRACE_VMEXIT_EXTERNAL_INTERRUPT, intid, 0);

    if (intid == BOARD_KICK_SGI) {
        /* Cross-core IPI. */
        gic_priority_drop(intid);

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
         * cur_vcpu is NULL in the idle window of a pCPU that has loaded no
         * vCPU yet or let go of its last at a pause; elsewhere the guard is
         * defense in depth (gate-1 A1).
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
            gic_deactivate(intid);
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
        /* Fill cv's LRs from its pending SGIs and SPIs, before any unwind
         * too: a remote publisher only set a pending bit and kicked this
         * pCPU, which alone writes its live LRs, and the kick is spent now.
         * A kick for a queued sibling, or plain IPI traffic, finds nothing
         * new -- its resume flushes. */
        vgic_flush(cv);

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
            gic_deactivate(intid);
            sched_preempt_request();
            hv_restore();
        }
    } else if (intid == BOARD_VTIMER_IRQ && current_vcpu() == NULL) {
        /* the timer of a vCPU let go at a pause, still live: left Active so
         * the level line cannot storm; the next vgic_restore writes the
         * incoming vCPU's own active state. A blocked one is woken by its
         * hv_timer. */
        gic_priority_drop(intid);
    } else if (intid == BOARD_VTIMER_IRQ) {
        /* vtimer PPI is per-CPU: inject into THIS core's current vCPU. */
        if (__atomic_load_n(&current_vcpu()->arch.timer_ppi_masked, __ATOMIC_RELAXED)) {
            /* its guest has PPI 27 disabled (from reset, or ICENABLER0,
             * maybe from another frame), yet the physical PPI was on: another VM's enable on
             * this pCPU, or a mask not yet applied. Not delivered; mask it
             * again, the line stays high for the guest's ISENABLER0, which
             * another pCPU may be writing right now: apply, never set. */
            gic_priority_drop(intid);
            gic_deactivate(intid);
            vgic_vtimer_apply(current_vcpu(), true);
            /* the acknowledge took a pending set by hand with it: back, for
             * the guest's ISENABLER0 */
            if (__atomic_load_n(&current_vcpu()->arch.timer_ppi_pend, __ATOMIC_RELAXED))
                gic_ppi_set_pending(current_vcpu_id(), intid, true);
        } else {
            /* Hardware-forward (HW=1) and leave Active — the guest's
             * deactivate releases the physical via the LR linkage (ADR-0001).
             * Also with the guest's group 1 off (ICC_IGRPEN1_EL1, not
             * trapped): it waits in LR0 for the enable and cannot storm.
             * Listing it consumes a pending set by hand. */
            __atomic_store_n(&current_vcpu()->arch.timer_ppi_pend, false, __ATOMIC_RELAXED);
            vgic_dbg("inject HW PPI=%u (timer, ICH_LR0)\n", intid);
            vgic_inject_hw(current_vcpu(), BOARD_VTIMER_IRQ, BOARD_VTIMER_IRQ,
                           vgic_prio(current_vcpu(), BOARD_VTIMER_IRQ));
            sched_wake(current_vcpu());   /* blocked-idle timer wake (R2) */
            gic_priority_drop(intid);   /* EOIR1 only — leave Active (ADR-0001) */
        }
    } else if (intid == BOARD_VGIC_MAINT_IRQ) {
        /* EOI maintenance (M11 C T2): the guest deactivated an LR
         * that vgic_flush marked EOI because leftovers were waiting, or
         * because it is a level line to resample.
         * Refilling (or zeroing) the free slot removes the level
         * condition, so a full deactivate is storm-free. If a vCPU is
         * current, the live LRs are its own (the masked sched loop
         * rebinds before restoring). */
        struct vcpu *cv = current_vcpu();
        enum vcpu_state st = cv != NULL ? __atomic_load_n(&cv->state, __ATOMIC_ACQUIRE) : VCPU_OFF;

        if (st != VCPU_OFF && st != VCPU_ON_PENDING) {
            cv->stats.maint++;
            vgic_flush(cv);          /* refill the freed slot */
        } else {
            /* let go at a pause, or stopped by another pCPU with its list
             * still live: nobody refills, so no more of them; the next
             * vgic_restore writes ICH_HCR_EL2 whole */
            SYSREG_WRITE(ICH_HCR_EL2, 0ULL);
        }
        gic_priority_drop(intid);
        gic_deactivate(intid);
    } else if (intid == BOARD_PMU_IRQ || intid == CNTP_PPI) {
        /* a PMU counter overflowed, or the EL1 physical timer is due. The
         * current vCPU's VM has it passed through (vgic_ppi_phys): its PPI
         * 23 or 30, priority drop only -- Active until the guest
         * deactivates the HW=1 list register (vgic_ppi_pend).
         * Otherwise it is one a gone VM left running, or that of a
         * vCPU let go at a pause: masked here and deactivated; the next such
         * vCPU's load or resume enables it again (the let-go one's level
         * line then fires for it, and so does the pending put back here: it
         * may be one set by hand, with no level behind it; a fresh load
         * clears it, ppi_blank). A blocked one is woken for that, or it
         * would never resume (sched_wake: no-op in any other state). */
        struct vcpu *cv = current_vcpu();

        gic_priority_drop(intid);
        if (cv != NULL && vgic_ppi_phys(cv, intid) != 0U) {
            vgic_ppi_pend(cv, intid);
        } else {
            gic_ppi_set_enable(current_vcpu_id(), intid, false);
            gic_ppi_set_pending(current_vcpu_id(), intid, true);
            gic_deactivate(intid);
            for (u32 i = 0; i < (u32)NR_VMS; i++) {
                /* without its lock, as vm_has_pcpu; no VM runs with pmu but not rt */
                const struct vm_config *c = __atomic_load_n(&vm[i].config, __ATOMIC_ACQUIRE);
                bool has = __atomic_load_n(intid == CNTP_PPI ? &c->rt : &c->pmu, __ATOMIC_RELAXED);

                for (u32 j = 0; has && j < (u32)VCPUS_PER_VM; j++)
                    if (__atomic_load_n(&c->vcpu_pcpu[j], __ATOMIC_RELAXED) == current_vcpu_id())
                        sched_wake(&vm[i].vcpu[j]);
            }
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
         * After a reroute the guest may deactivate it from another PE
         * than this one: allowed for an SPI (IHI 0069G 4.1.1), and the
         * HW=1 list register sends the deactivation to the Distributor. */
        gic_priority_drop(intid);
    } else {
        /* Unexpected (incl. spurious 1023): drop AND deactivate. */
        gic_priority_drop(intid);
        gic_deactivate(intid);
    }
}

void el2_irq_handler(void)
{
    u32 intid = gic_ack_irq();

    irq_take(intid);
    if (intid == BOARD_KICK_SGI) {
        /* All but the EL2 timer have one priority, and which of them the GIC
         * signals first is its own choice (QEMU: the lowest INTID, the kick):
         * vCPUs that kick a sibling here without end could keep another VM's
         * device interrupt waiting for good. An Active interrupt is never
         * signalled (IHI 0069 4): with the kick still Active this takes one
         * of the others, or nothing. A kick sent meanwhile stays pending.
         * Last, as the other one may leave for the run loop. */
        __asm__ volatile("isb");    /* the priority drop comes first */
        intid = gic_ack_irq();      /* complete, before the deactivation */
        gic_deactivate(BOARD_KICK_SGI);
        if (intid != GIC_SPURIOUS)
            irq_take(intid);
    }
}

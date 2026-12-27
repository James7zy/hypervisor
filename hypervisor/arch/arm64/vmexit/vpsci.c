/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>   /* struct vm_config (vcpu_pcpu[]) */
#include <percpu.h>
#include <arch/psci.h>
#include <arch/hypercall.h>   /* SMCCC_VERSION */
#include <arch/sysreg.h>   /* HCR_EL2_TVM */
#include <arch/barrier.h>
#include "vpsci.h"
#include <gic_v3.h>
#include <vgic.h>          /* vgic_cpu_off, vgic_has_pending, vgic_spi_any */
#include <cpu.h>
#include <sched.h>

/*
 * Guest-driven CPU_ON (M3.5 Slice 4; per-vCPU semantics since M11 slice A).
 * The guest's Linux issues PSCI CPU_ON to bring up each secondary vCPU; that HVC traps
 * here. We map the requested affinity to a vCPU index, author that vCPU's
 * boot state from the guest's args, publish ON_PENDING, and KICK the target
 * pCPU — which is already physically online (the hypervisor brought up every
 * pCPU at boot) and either running this VM's other vCPU or idling in its
 * authorization wait. Returns SUCCESS immediately (KVM precedent: CPU_ON
 * promises the target will run, not that it already does; the caller's own
 * secondary-holding protocol does the synchronizing).
 */
static u64 psci_cpu_on_guest(struct arch_regs *regs)
{
    struct vm *m = current_vcpu()->owner;

    u64 target_aff = regs->x[1];   /* MPIDR affinity of the target vCPU      */
    u64 entry      = regs->x[2];   /* guest IPA entry point                  */
    u64 ctx_id     = regs->x[3];   /* opaque context id, returned in x0      */

    /* VMPIDR_EL2 gives vCPU N affinity Aff0=N within its VM. */
    u64 aff = target_aff & 0xFFULL;   /* Aff0 */
    if ((target_aff & ~0xFFULL) != 0ULL || aff >= (u64)m->config->nr_vcpus)
        return PSCI_RET_INVALID_PARAMETERS;

    u32 idx  = (u32)aff;                    /* VM-local vCPU index */
    struct vcpu *v = &m->vcpu[idx];
    /* Claim the target first: with more than two vCPUs two siblings can
     * ask at once, and only one may author it. The loser sees a CPU_ON in
     * flight: ON_PENDING, as if the winner had already published. */
    u32 unclaimed = 0U;
    if (!__atomic_compare_exchange_n(&v->on_claim, &unclaimed, 1U, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return PSCI_RET_ON_PENDING;
    if (__atomic_load_n(&m->stopping, __ATOMIC_RELAXED) != 0U) {   /* the claim's acquire orders it */
        __atomic_store_n(&v->on_claim, 0U, __ATOMIC_RELEASE);
        return PSCI_RET_INTERNAL_FAILURE;   /* the VM is stopping itself */
    }
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
    /* an earlier CPU_ON not yet picked is ON_PENDING, not ALREADY_ON
     * (DEN0022 CPU_ON; TF-A answers the same) */
    if (st != VCPU_OFF) {
        __atomic_store_n(&v->on_claim, 0U, __ATOMIC_RELEASE);
        return st == VCPU_ON_PENDING ? PSCI_RET_ON_PENDING
                                     : PSCI_RET_ALREADY_ON;   /* percpu[].online is
                                        now the physical fact, not this check */
    }

    /*
     * Author the secondary's arm64 boot state (Documentation/arm64/booting.rst
     * secondary path): EL1h, DAIF masked, x0 = context_id (NOT the DTB), PC =
     * entry. CPU_ON gives the target a warm-reset register file — every other
     * GPR and sp are zero, nothing may leak from the CPU_OFF that parked it.
     * The live per-pCPU EL1 CPU state (SCTLR_EL1, TLBs) is reset on the
     * TARGET pCPU by vcpu_arch_load; from here (the caller's pCPU) we can
     * only author the saved register file. Shares vCPU0's Stage-2 / VMID /
     * HCR (Stage-2 vttbr was already set on every vCPU by stage2_init).
     */
    v->regs.elr_el2  = entry;
    v->regs.spsr_el2 = 0x3C5ULL;                 /* EL1h, DAIF masked         */
    v->launched      = false;  /* next entry is a fresh boot, not a resume */
    v->regs.sp_el1   = 0;   /* undefined at secondary entry; Linux sets its own */
    v->regs.x[0]     = ctx_id;
    for (u32 i = 1; i < 31U; i++)
        v->regs.x[i] = 0;
    /* vCPU0's traps, not its per-vCPU set/way cache tracking */
    v->arch.hcr_el2  = m->vcpu[0].arch.hcr_el2 & ~HCR_EL2_TVM;
    v->arch.sw       = (struct setway_clean){ 0 };

    /* Publish the register file BEFORE the state: a target that wakes through
     * any path other than the kick (spurious pending IRQ completing wfi) must
     * never observe ON_PENDING with the authoring still in flight — the
     * trailing dsb only orders against the kick. The receiver's acquire load
     * completes the pair (gate-2 Important 1). */
    dmb_ish();
    (void)vcpu_state_step(&v->state, VCPU_EV_CPU_ON);
    __atomic_store_n(&v->on_claim, 0U, __ATOMIC_RELEASE);
    /* Queue AFTER the state publish: the owner loop drops (dequeues and
     * discards) a picked vCPU that is not yet ON_PENDING/RUNNABLE, so
     * enqueued-while-OFF would strand the target. After: the owner either
     * sees the queue empty (idles until our kick) or picks it enterable. */
    sched_enqueue(v);
    u32 pcpu = m->config->vcpu_pcpu[idx];
    printk("[hv] PSCI: CPU_ON vCPU%u -> ON_PENDING (pCPU%u)\n",
           (unsigned)idx, (unsigned)pcpu);

    /* State first, then barrier, then kick: the target's pick loop must be
     * able to observe ON_PENDING when the kick interrupt lands (same shape
     * as the old VM-level off-flag protocol). */
    dsb_ish();
    cpu_arch_kick(pcpu);
    return PSCI_RET_SUCCESS;
}

/*
 * CPU_OFF (M11 slice A): stops ONLY this vCPU. The pCPU unwinds to its run
 * loop (hv_restore), which sees OFF and waits — a sibling CPU_ON can bring
 * this vCPU back (Linux cpu hotplug off/on cycles rely on that).
 */
static void psci_cpu_off_self(void)
{
    struct vcpu *v = current_vcpu();

    printk("[hv] PSCI: VM%u CPU_OFF - stopping vCPU%u (pCPU%u)\n",
           (unsigned)v->owner->id, (unsigned)v->vcpu_idx,
           (unsigned)current_vcpu_id());

    vgic_cpu_off();
    (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
    dsb_ish();
    hv_restore();   /* unwind to this pCPU's run loop; never erets back */
}

/* SYSTEM_OFF / SYSTEM_RESET(2): the WHOLE VM stops (vm_guest_stop). */
static void psci_system_off_vm(const char *what, u32 event)
{
    struct vm *m = current_vcpu()->owner;

    printk("[hv] PSCI: VM%u %s - stopping all vCPUs\n",
           (unsigned)m->id, what);
    vm_guest_stop(m, event);   /* an in-guest sibling unwinds in el2_irq_handler */

    hv_restore();   /* own pCPU unwinds; run loop sees OFF, picks the next
                     * vCPU (another VM's on a shared pCPU) or idles */
}

/*
 * CPU_SUSPEND (M11 pre-B shape, slice-A state machine). Retention: sleep at
 * EL2 until a wake interrupt, then return SUCCESS with the caller's context
 * intact (power_down entry point / context id accepted, ignored — ruling
 * 9.3). BLOCK before wfi and WAKE+LOAD after: the wake must land on RUNNING,
 * because this path resumes the guest via eret WITHOUT passing the run loop
 * — a RUNNABLE leak here makes the next timer exit re-run vgic_init and wipe
 * the live guest's GIC state (gate-1 R3). No physical reload happens in that
 * LOAD: the vCPU never left this pCPU.
 */
/*
 * CPU_SUSPEND (M11 B2 T7): retention via the scheduler's block path — the
 * in-place EL2 wfi parked the whole pCPU and its queue; now the vCPU
 * blocks (vcpu_arch_block saves; the vtimer stays live as its own wake
 * source) and any arriving interrupt's inject path sched_wakes it. Write
 * the SUCCESS return BEFORE blocking: on wake the loop re-picks and
 * resumes via eret with this frame — x0 reads SUCCESS, everything else
 * intact (DEN0022 retention; the caller's ELR already points past the
 * hvc). Non-empty queue → the wake may also come via a switch: put-style
 * quiesce is implicit in vcpu_arch_block's live-timer semantics only when
 * alone; with siblings the physical timer keeps firing on this pCPU — the
 * retention contract tolerates wake on ANY interrupt, and the timer's
 * PPI targets cur_vcpu, so a sibling's load redirects it harmlessly (the
 * recorded shared-timer gap, ADR-0019).
 */
static void psci_cpu_suspend(struct arch_regs *regs)
{
    struct vcpu *v = current_vcpu();

    regs->x[0] = PSCI_RET_SUCCESS;
    if (vcpu_state_step(&v->state, VCPU_EV_BLOCK) == 0) {
        vcpu_arch_block(v);
        /* What was listed or pending before the BLOCK wakes nobody: look
         * again, as handle_wfx does. The list registers too: a WFI looks at
         * them before it blocks. Pending but disabled counts, as there. */
        if (vgic_has_pending(v) || vgic_spi_any(v) ||
            __atomic_load_n(&v->arch.sgi_pending, __ATOMIC_RELAXED) != 0U) {
            (void)vcpu_state_step(&v->state, VCPU_EV_WAKE);
            sched_yield_cur();
        }
    }
    hv_restore();   /* no return: the loop re-picks (us after wake, or next) */
}

/*
 * AFFINITY_INFO (M11 slice A): reads the per-vCPU run state. Level must be
 * 0; the target affinity maps exactly like CPU_ON (Aff0 = VM-local vCPU
 * index, higher affinity fields must be zero). ON = pending ∪ runnable ∪
 * running ∪ blocked (suspend is still on); ON_PENDING is the window between
 * CPU_ON authorization and the target pCPU's first pick.
 */
static u64 psci_affinity_info(struct arch_regs *regs)
{
    struct vm *m = current_vcpu()->owner;
    u64 target_aff = regs->x[1];
    u32 level      = (u32)regs->x[2];

    if (level != 0U)
        return PSCI_RET_INVALID_PARAMETERS;

    u64 aff = target_aff & 0xFFULL;   /* Aff0 */
    if ((target_aff & ~0xFFULL) != 0ULL || aff >= (u64)m->config->nr_vcpus)
        return PSCI_RET_INVALID_PARAMETERS;

    switch (__atomic_load_n(&m->vcpu[(u32)aff].state, __ATOMIC_ACQUIRE)) {
    case VCPU_ON_PENDING:
        return PSCI_AFF_LEVEL_ON_PENDING;
    case VCPU_RUNNABLE:
    case VCPU_RUNNING:
    case VCPU_BLOCKED:
    case VCPU_BLOCKED_IO:
        return PSCI_AFF_LEVEL_ON;
    case VCPU_OFF:
    default:
        return PSCI_AFF_LEVEL_OFF;
    }
}

/* PSCI_FEATURES: SUCCESS for the calls we implement, else NOT_SUPPORTED. */
static u64 psci_features(u32 fn)
{
    switch (fn) {
    case PSCI_VERSION:
    case PSCI_CPU_OFF:
    case PSCI_CPU_SUSPEND_32:
    case PSCI_CPU_SUSPEND_64:
    case PSCI_CPU_ON_32:
    case PSCI_CPU_ON_64:
    case PSCI_AFFINITY_INFO_32:
    case PSCI_AFFINITY_INFO_64:
    case PSCI_MIGRATE_INFO_TYPE:
    case PSCI_SYSTEM_OFF:
    case PSCI_SYSTEM_RESET:
    case PSCI_SYSTEM_RESET2_32:
    case PSCI_SYSTEM_RESET2_64:
    case PSCI_FEATURES:
    /* Linux reads SMCCC_VERSION, and so leaves v1.0 with no 1.1
     * conduit, only if this says it exists (psci_init_smccc). */
    case SMCCC_VERSION:
        return PSCI_RET_SUCCESS;
    default:
        return PSCI_RET_NOT_SUPPORTED;
    }
}

void psci_handle(struct arch_regs *regs)
{
    u32 fn = (u32)regs->x[0];

    /* An SMC32 call passes W1..W3: the upper halves are not the caller's
     * (SMCCC). Every SMC32 PSCI call is narrowed, as KVM does for those
     * that take arguments: CPU_ON_32's target, entry and context id,
     * AFFINITY_INFO_32's target and level, SYSTEM_RESET2_32's type. */
    if ((fn & SMCCC_SMC64) == 0U) {
        for (u32 i = 1U; i < 4U; i++) {
            regs->x[i] &= 0xFFFFFFFFULL;
        }
    }

    switch (fn) {
    case PSCI_VERSION:
        regs->x[0] = PSCI_VERSION_1_1;
        break;
    case PSCI_FEATURES:
        regs->x[0] = psci_features((u32)regs->x[1]);
        break;
    case PSCI_CPU_SUSPEND_32:
    case PSCI_CPU_SUSPEND_64:
        psci_cpu_suspend(regs);   /* no return through this path */
        break;
    case PSCI_AFFINITY_INFO_32:
    case PSCI_AFFINITY_INFO_64:
        regs->x[0] = psci_affinity_info(regs);
        break;
    case PSCI_MIGRATE_INFO_TYPE:
        /* No trusted OS, MP-safe (DEN0022 5.7; kernel PSCI_0_2_TOS_MP). */
        regs->x[0] = PSCI_TOS_NOT_PRESENT_MP;
        break;
    case PSCI_CPU_OFF:
        psci_cpu_off_self();                /* no return */
        break;
    case PSCI_SYSTEM_OFF:
        psci_system_off_vm("SYSTEM_OFF", VM_LIFELINE_GUEST_OFF);   /* no return */
        break;
    case PSCI_SYSTEM_RESET:
        psci_system_off_vm("SYSTEM_RESET", VM_LIFELINE_GUEST_RESET); /* no return */
        break;
    case PSCI_SYSTEM_RESET2_32:
    case PSCI_SYSTEM_RESET2_64:
        /* reset_type: only 0 = SYSTEM_WARM_RESET is architectural
         * (PSCI 1.1); 1..0x7FFFFFFF are reserved and we have no vendor
         * types, so anything else is INVALID_PARAMETERS. reset_type is a
         * uint32 in both forms, as TF-A and KVM read it. */
        if ((u32)regs->x[1] != 0U) {
            regs->x[0] = PSCI_RET_INVALID_PARAMETERS;
            break;
        }
        psci_system_off_vm("SYSTEM_RESET2", VM_LIFELINE_GUEST_RESET); /* no return */
        break;
    case PSCI_CPU_ON_32:
    case PSCI_CPU_ON_64:
        regs->x[0] = psci_cpu_on_guest(regs);
        break;
    case TRNG_VERSION:
        /* every SMCCC 1.1 Linux probes it at boot; a quiet no. */
        regs->x[0] = PSCI_RET_NOT_SUPPORTED;
        break;
    default:
        if (vm_log_ok(current_vcpu()->owner, VM_LOG_PSCI))
            printk("[hv] PSCI: unknown fn=0x%x vm=%u\n", (unsigned)fn,
                   (unsigned)current_vcpu()->owner->id);
        regs->x[0] = PSCI_RET_NOT_SUPPORTED;
        break;
    }
}

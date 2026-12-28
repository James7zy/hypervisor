/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>         /* optee_ram_pa: the RAM window */
#include <percpu.h>
#include <sched.h>
#include <trace.h>
#include <vgic.h>               /* vgic_has_pending (M11 B2) */
#include <vtimer.h>             /* CNTV_CTL_* */
#include <arch/hypercall.h>
#include "vpsci.h"
#include "data_abort.h"
#include "exit_reason.h"
#include "id_filter.h"
#include <arch/setway.h>
#include <arch/sysreg.h>
#include "../mmu/stage2.h"   /* stage2_clean_ram, stage2_ram_gpa2hpa */
#include <cpu.h>              /* cpu_arch_map_ram */
#include "smc_route.h"
#include "optee_med.h"
#include <board.h>   /* BOARD_SMC_FIRMWARE */
#include <vgic_sgi.h>
#ifdef CONFIG_SVM_SERROR
#include "serror_hook.h"
#endif
#ifdef CONFIG_SVM_PTDEV
#include "ptdev_hook.h"
#endif
#ifdef CONFIG_SVM_WX
#include "wx_hook.h"
#endif
#ifdef CONFIG_SVM_FWB
#include "fwb_hook.h"
#endif

/*
 * ESR_EL2 Exception Class values (ARM DDI0487, ESR_ELx.EC field; names and
 * values follow Linux arch/arm64/include/esr.h for easy cross-reference).
 */
#define EC_WFX       0x01U   /* Trapped WFI/WFE (HCR_EL2.TWI/TWE) */
#define EC_HVC64     0x16U   /* HVC instruction execution, AArch64 */
#define EC_SMC64     0x17U   /* SMC instruction execution, AArch64 (TSC) */
#define EC_SYS64     0x18U   /* Trapped MSR/MRS */
#define EC_IABT_LOW  0x20U   /* Instruction Abort from a lower EL */
#define EC_DABT_LOW  0x24U   /* Data Abort from a lower EL */

static void handle_hvc(struct arch_regs *regs)
{
    u32 func_id = (u32)regs->x[0];
    u8  svc     = (u8)(func_id >> 24);

#ifdef CONFIG_SVM_SERROR
    if (func_id == SVM_SERROR_HVC)
        svm_serror_hook();   /* test-only: fake a guest SError */
#endif
#ifdef CONFIG_SVM_WX
    if (func_id == SVM_WX_HVC) {
        svm_wx_hook(regs);      /* test-only: EL2 W^X probes */
        return;
    }
#endif
#ifdef CONFIG_SVM_FWB
    if (func_id == SVM_FWB_HVC) {
        svm_fwb_hook(regs);     /* test-only: combined memory type */
        return;
    }
#endif
#ifdef CONFIG_SVM_PTDEV
    if (func_id == SVM_PTDEV_HVC) {
        svm_ptdev_hook(regs);   /* test-only: PTDEV driver */
        return;
    }
#endif

    /*
     * SMCCC base probes (M11 pre-B), before the PSCI dispatch: the kernel's
     * smccc probe queries these over the same hvc conduit. ARCH_FEATURES
     * answers SUCCESS only for itself and SMCCC_VERSION -- no TRNG, no
     * ARCH_SOC_ID, everything else NOT_SUPPORTED (DEN 0028 A).
     */
    if (func_id == SMCCC_VERSION) {
        regs->x[0] = SMCCC_VERSION_1_1;
        return;
    }
    if (func_id == SMCCC_ARCH_FEATURES) {
        u32 query = (u32)regs->x[1];
        regs->x[0] = (query == SMCCC_VERSION || query == SMCCC_ARCH_FEATURES)
                     ? 0ULL : SMCCC_NOT_SUPPORTED;
        return;
    }

    if (svc == 0x84 || svc == 0xC4) {   /* 32-bit or 64-bit PSCI */
        psci_handle(regs);
        return;
    }

    if ((func_id & SMCCC_VENDOR_HYP_QUERY_MASK) == SMCCC_VENDOR_HYP_QUERIES) {
        if (func_id != SMCCC_VENDOR_HYP_CALL_UID) {
            regs->x[0] = SMCCC_NOT_SUPPORTED;   /* Call Count, Revision, ... */
            return;
        }
        regs->x[0] = HYPER_UID_W0;
        regs->x[1] = HYPER_UID_W1;
        regs->x[2] = HYPER_UID_W2;
        regs->x[3] = HYPER_UID_W3;
        return;
    }

    /*
     * Vendor hypervisor range (0x8600xxxx): the hypercall ABI, call number in
     * the low 16 bits (ADR-0034). The caller is current_vcpu()->owner and
     * nothing in x1..x5 names it (E2: a guest must not be able to claim
     * another's identity). HC_GUEST_DONE stays here, not in the generic
     * table, because it never returns.
     */
    if ((func_id & HVC_VENDOR_MASK) == HVC_VENDOR_BASE) {
        u32 nr = func_id & ~HVC_VENDOR_MASK;

        if (nr == HC_GUEST_DONE) {
            struct vcpu *v = current_vcpu();

            /* the trapped wfi count shows the idle passthrough. Any guest
             * may call it again: the vCPU is entered again past the HVC. */
            if (vm_log_ok(v->owner, VM_LOG_DONE))
                printk("[hv] SVM HVC: done (x1=0x%lx) wfi exits %u vm=%u\n", regs->x[1],
                       (unsigned)v->stats.exits[VCPU_EXIT_WFX], (unsigned)v->owner->id);
            hv_restore();   /* no return */
        }

        u64 ret = 0;
        const u64 args[5] = { regs->x[1], regs->x[2], regs->x[3],
                              regs->x[4], regs->x[5] };
        s64 rc = hypercall_dispatch(current_vcpu()->owner, nr, args, &ret);
        regs->x[0] = (u64)rc;
        regs->x[1] = ret;
        return;
    }

    if (vm_log_ok(current_vcpu()->owner, VM_LOG_HVC))
        printk("[hv] HVC: unknown func_id=0x%x vm=%u\n", (unsigned)func_id,
               (unsigned)current_vcpu()->owner->id);
    regs->x[0] = SMCCC_NOT_SUPPORTED;
    /* ELR_EL2 already points past the HVC instruction */
}

/* A wake source of the vCPU's own: its vGIC interface is up and its
 * vtimer enabled, not masked, and its PPI not masked at the
 * redistributor. Live registers: v is the running vCPU. */
static bool wfi_own_wake(const struct vcpu *v)
{
    u64 ctl = SYSREG_READ(CNTV_CTL_EL0);

    return (SYSREG_READ(ICH_VMCR_EL2) & ICH_VMCR_VENG1) != 0ULL &&
           (ctl & (CNTV_CTL_ENABLE | CNTV_CTL_IMASK)) == CNTV_CTL_ENABLE &&
           !__atomic_load_n(&v->arch.timer_ppi_masked, __ATOMIC_RELAXED);
}

/* EC=0x01, trapped wfi or wfit (HCR_EL2.TWI, set only while others are
 * queued or the loop has its own work here: guest/vm.c). TWE is clear: a
 * wfe never traps here; the last leg only steps over one should it ever
 * arrive. Unlike HVC/SMC, a trapped
 * instruction exception reports ELR AT the instruction, so advancing past
 * it is required -- without it the guest re-executes the same wfi
 * forever. */
static void handle_wfx(struct arch_regs *regs, u64 esr)
{
    /* TI, ISS[1:0]: WFI 0, WFE 1, WFIT 2, WFET 3. A WFIT is stepped over:
     * it may end at any time, and nothing here would end it at its deadline.
     * WFI is three-way:
     *  (1) a virtual interrupt already pends (live ICH_LRx probe) -- the
     *      wfi completes at once: advance ELR and unwind WITHOUT a state
     *      change; the loop's RUNNING fast path re-enters this vCPU and
     *      the guest takes the pending interrupt (ELR must advance BEFORE
     *      the unwind -- the fast path never looks at ELR again).
     *  (2) others are queued and nothing of its own would end the wfi
     *      (wfi_own_wake) -- yield: the stub guests hand the pCPU over
     *      this way (ctxsw's wfi after its CNTV is off, debug's without a
     *      GIC or a timer).
     *  (3) else BLOCK: save (vcpu_arch_block) WITHOUT switching and
     *      without requeue; wake paths (sched_wake at the injection entry
     *      points) requeue it. Once another vCPU runs here, its CNTV
     *      deadline wakes it through vtimer_wake_arm (ADR-0041 rule 5).
     * ponytail: a vCPU whose timer is stopped (NOHZ, ENABLE=0) or that
     * waits only on an SPI or SGI still yields, and two such vCPUs still
     * hand the pCPU back and forth. Block them once there is evidence
     * they always have a wake source. */
    if ((esr & 3ULL) == 0ULL) {                 /* WFI */
        struct vcpu *v = current_vcpu();
        guest_skip_insn(regs, esr);

        if (vgic_has_pending(v))
            ;                                   /* (1) resume via fast path */
        else if (!sched_queue_empty(current_vcpu_id()) && !wfi_own_wake(v)) {
            if (vcpu_state_step(&v->state, VCPU_EV_YIELD) == 0)
                sched_yield_cur();              /* (2) yield */
        } else if (vcpu_state_step(&v->state, VCPU_EV_BLOCK) == 0) {
            vcpu_arch_block(v);                 /* (3) save, no switch */
            /* A wake that raced the probe-to-BLOCK window was no-op'd
             * (we were still RUNNING at its check) and burned: the vCPU
             * would sleep with a pending vIRQ and no queue entry, and
             * unlike the idle residual it does NOT heal on the next
             * arbitrary interrupt. Re-evaluate: a remotely published SPI
             * shadow or a leftover SGI bit means the wake happened --
             * self-WAKE and requeue. Others queued is no wake: it blocks
             * with them queued now. (Masked context: the locked probes
             * are safe here.) */
            if (vgic_spi_any(v) || v->arch.sgi_pending) {
                (void)vcpu_state_step(&v->state, VCPU_EV_WAKE);
                sched_yield_cur();
            }
        }
        /* Any step failure (swept OFF mid-flight) or the pending case:
         * unwind without requeue. */
        hv_restore();                           /* noreturn */
    }
    guest_skip_insn(regs, esr);                 /* WFIT, WFE, WFET */
}

/*
 * SMC forward leg: re-issue the guest's call from EL2 to the firmware.
 * w0 goes out as the routed 32-bit ID; x1-x7 as optee_mediate() left them
 * (only what the call reads), and w7[15:0], the SMCCC Client ID, is the
 * caller's, written here from `client` (optee_med.c chooses it) -- a guest
 * must not claim another's. Only x0-x3 come back (the v1.1 results; the
 * callee preserves x4-x7); the guest's x8+ never leave its frame. x8-x17 are
 * clobbers for EL2's own sake: SMCCC v1.0 firmware may corrupt them.
 * On plain QEMU the firmware is QEMU's PSCI model (NOT_SUPPORTED for every
 * TEE ID); with TF-A + OP-TEE (QEMU secure=on) the calls reach OP-TEE.
 */
void smc_forward(u64 *x, u16 client)
{
    register u64 r0 __asm__("x0") = (u32)x[0];
    register u64 r1 __asm__("x1") = x[1];
    register u64 r2 __asm__("x2") = x[2];
    register u64 r3 __asm__("x3") = x[3];
    register u64 r4 __asm__("x4") = x[4];
    register u64 r5 __asm__("x5") = x[5];
    register u64 r6 __asm__("x6") = x[6];
    register u64 r7 __asm__("x7") = (x[7] & ~0xFFFFULL) | client;

    __asm__ volatile("smc #0"
                     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3),
                       "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
                     :
                     : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                       "x16", "x17", "memory");
    x[0] = r0;
    x[1] = r1;
    x[2] = r2;
    x[3] = r3;
}

/* The OP-TEE mediator's view of a VM's RAM: read-write Normal-WB Stage-2
 * leaves only (stage2_ram_gpa2hpa), reached through this pCPU's window, and
 * only inside its RAM window -- the pages MEM_REGION keeps mapped while a
 * started client runs; not a BAR in its MMIO window, nor the Service VM's
 * peer window onto another VM's RAM. */
static int optee_ram_pa(u32 vm_id, u64 ipa, u64 *pa)
{
    if (vm_id >= NR_VMS || ipa - vm[vm_id].config->mem_base >= vm[vm_id].config->mem_size)
        return -1;
    return stage2_ram_gpa2hpa(&vm[vm_id], ipa, pa);
}

static int optee_copy(u32 vm_id, u64 ipa, void *buf, u32 len, bool to_vm)
{
    u8 *b = buf, *ram;
    u64 pa;

    if (len == 0U || (ipa & 0xFFFULL) + len > 0x1000U || optee_ram_pa(vm_id, ipa, &pa) != 0)
        return -1;
    ram = cpu_arch_map_ram((uintptr_t)pa, len);
    if (ram == NULL)
        return -1;
    for (u32 i = 0; i < len; i++) {
        if (to_vm)
            ram[i] = b[i];
        else
            b[i] = ram[i];
    }
    cpu_arch_unmap_ram(ram, len);
    return 0;
}

static const struct optee_port optee_port = {
    smc_forward, optee_ram_pa, optee_copy, stage2_page_take
};

/* EC=0x17, trapped smc (HCR_EL2.TSC). A trapped smc reports ELR AT the
 * instruction (unlike hvc), so step past it first -- before the local leg,
 * whose HC_GUEST_DONE never returns. The route (smc_route.c):
 * what hvc answers is answered the same; TEE calls go to the firmware only
 * from a TEE client -- the Service VM or a VM configured as one (ADR-0017,
 * 2026-12-11 revision) -- and only the OP-TEE calls optee_mediate() lets
 * through; everything else is NOT_SUPPORTED. */
static void handle_smc(struct arch_regs *regs, u64 esr)
{
    struct vm *m = current_vcpu()->owner;

    guest_skip_insn(regs, esr);
    switch (smc_route((u32)regs->x[0], vm_tee_client(m), BOARD_SMC_FIRMWARE)) {
    case SMC_LOCAL:
        handle_hvc(regs);
        return;
    case SMC_FORWARD:
        if (!optee_mediate(regs->x, m->id, &optee_port)) {
            static u32 refused;    /* guest user space can repeat it: log 64 */

            if (refused == 64U)
                printk("[hv] optee: further refusals not logged\n");
            if (refused++ < 64U)
                printk("[hv] optee: VM%u call 0x%x refused\n", (unsigned)m->id,
                       (unsigned)(u32)regs->x[0]);
            regs->x[0] = SMCCC_NOT_SUPPORTED;
        }
        return;
    default:
        if (vm_log_ok(m, VM_LOG_SMC))
            printk("[hv] SMC func_id=0x%x denied, returning NOT_SUPPORTED vm=%u\n",
                   (unsigned)(u32)regs->x[0], (unsigned)m->id);
        regs->x[0] = SMCCC_NOT_SUPPORTED;
    }
}

/*
 * Guest set/way maintenance (HCR_EL2.TSW) and the EL1 MMU-control writes
 * trapped while caches are being tracked (HCR_EL2.TVM). A set/way op only
 * reaches this pCPU's caches, not other PEs' or a system cache, so it is
 * replaced by a clean + invalidate of the whole VM by VA (arch/setway.h), a
 * chunk per trap. Returns true once the instruction at pc is complete;
 * until then the guest goes back to it with nothing delivered.
 */
static bool setway_apply(struct vcpu *v, u64 pc, u32 fresh, const char *why)
{
    static u32 logged;     /* a guest can repeat this at will: log 64 */
    struct setway_clean *c = &v->arch.sw;
    u32 act = setway_begin(c, pc, fresh);

    if ((act & SW_FLUSH) != 0U) {
        bool fin = setway_advance(c, stage2_clean_ram(v->owner, c->ipa, &c->done));

        vgic_deliver(v, fin);
        if (!fin)
            return false;  /* not stepped over: it traps again, goes on */
        if (logged == 64U)
            printk("[hv] further set/way cleans not logged\n");
        if (logged++ < 64U)
            printk("[hv] VM%u vcpu%u: %s: cleaned %lu KB to PoC\n",
                   (unsigned)v->owner->id, (unsigned)v->vcpu_idx, why,
                   (unsigned long)(c->done >> 10));
    }
    if ((act & SW_TVM_ON) != 0U)
        v->arch.hcr_el2 |= HCR_EL2_TVM;
    if ((act & SW_TVM_OFF) != 0U)
        v->arch.hcr_el2 &= ~HCR_EL2_TVM;
    if ((act & (SW_TVM_ON | SW_TVM_OFF)) != 0U)
        SYSREG_WRITE(HCR_EL2, v->arch.hcr_el2);
    return true;
}

/* A TVM-trapped write: the guest's EL1 state is live in the registers.
 * False while the clean a cache toggle asks for is under way: SCTLR_EL1
 * keeps its old value until the clean is done, as the instruction has not
 * executed yet. */
static bool tvm_write(struct vcpu *v, u64 pc, u32 enc, u64 val)
{
    switch (enc) {
    case TVM_SCTLR:
        if (!setway_apply(v, pc, setway_on_sctlr(SYSREG_READ(SCTLR_EL1), val),
                          (val & 0x5ULL) == 0x5ULL ? "caches on" : "caches off"))
            return false;
        SYSREG_WRITE(SCTLR_EL1, val);
        break;
    case TVM_TTBR0:      SYSREG_WRITE(TTBR0_EL1, val);      break;
    case TVM_TTBR1:      SYSREG_WRITE(TTBR1_EL1, val);      break;
    case TVM_TCR:        SYSREG_WRITE(TCR_EL1, val);        break;
    case TVM_AFSR0:      SYSREG_WRITE(AFSR0_EL1, val);      break;
    case TVM_AFSR1:      SYSREG_WRITE(AFSR1_EL1, val);      break;
    case TVM_ESR:        SYSREG_WRITE(ESR_EL1, val);        break;
    case TVM_FAR:        SYSREG_WRITE(FAR_EL1, val);        break;
    case TVM_MAIR:       SYSREG_WRITE(MAIR_EL1, val);       break;
    case TVM_AMAIR:      SYSREG_WRITE(AMAIR_EL1, val);      break;
    case TVM_CONTEXTIDR: SYSREG_WRITE(CONTEXTIDR_EL1, val); break;
    default:             break;
    }
    __asm__ volatile("isb");
    return true;
}

/* The guest's EL1 takes an Undefined Instruction exception at the trapped
 * instruction (EC 0, IL as trapped), as on a CPU without the register.
 * The EL1 registers are still the guest's here. */
static void inject_sync(struct arch_regs *regs, u64 esr_el1)
{
    SYSREG_WRITE(ELR_EL1, regs->elr_el2);
    SYSREG_WRITE(SPSR_EL1, regs->spsr_el2);
    SYSREG_WRITE(ESR_EL1, esr_el1);
    regs->elr_el2  = SYSREG_READ(VBAR_EL1) + guest_exc_vector(regs->spsr_el2);
    regs->spsr_el2 = guest_exc_pstate(regs->spsr_el2, SYSREG_READ(SCTLR_EL1));
}

static void inject_undef(struct arch_regs *regs, u64 esr)
{
    inject_sync(regs, esr & (1ULL << 25));
}

/*
 * Trapped GIC CPU-interface sysreg (EC=0x18). QEMU's ICH_HCR_EL2.TC=1 traps a
 * broader set than the architectural SGI generation registers: it also traps
 * the IRQ/FIQ priority group ICC_PMR_EL1, ICC_CTLR_EL1, ICC_RPR_EL1 (QEMU
 * gicv3_irqfiq_access). We need TC to trap ICC_SGI1R_EL1 for cross-core IPI
 * relay, so we must also faithfully EMULATE the other trapped registers — a
 * guest whose PMR/CTLR writes are dropped will mis-mask its interrupts and
 * wedge (this was the M3.5 SMP secondary hang).
 *
 * The guest's accesses target its VIRTUAL CPU interface; at EL2 those are the
 * ICV_* registers. We forward the trapped read/write to the matching ICV_*
 * register so the guest sees correct behaviour.
 *
 * ISS layout: Op0[21:20] Op2[19:17] Op1[16:14] CRn[13:10] Rt[9:5] CRm[4:1]
 * Direction[0] (0 = write). Op0=2 is the debug group, trapped by
 * MDCR_EL2.TDA/TDOSA (MDCR_EL2_INIT): it shares CRn=0 with the ID group, so the
 * ID branch must check Op0 (MDSCR_EL1 read back ID_ISAR2_EL1). MDSCR_EL1, the
 * breakpoint/watchpoint pairs and the OS lock are each vCPU's (arch/vdebug.h);
 * the other debug registers (DCC, claim tags, MDRAR) take the default branch,
 * read-as-zero and write-ignored, as do the ERR* records (CRn=5,
 * HCR_EL2.TERR). Trace (Op0=2 Op1=1, CPTR_EL2.TTA), AMU (Op1=3 CRn=13,
 * CPTR_EL2.TAM) and the other hidden features' registers UNDEF there, as
 * do the IMPLEMENTATION DEFINED ones (Op0=1 and 3, CRn=11 and 15:
 * HCR_EL2.TIDCP), which act on the whole core or cluster.
 */
static void handle_sysreg_trap(struct arch_regs *regs, u64 esr)
{
    u32 iss = (u32)(esr & 0x1FFFFFFU);
    u32 op0 = (iss >> 20) & 0x3U;
    u32 op2 = (iss >> 17) & 0x7U;
    u32 op1 = (iss >> 14) & 0x7U;
    u32 crn = (iss >> 10) & 0xFU;
    u32 crm = (iss >>  1) & 0xFU;
    u32 rt  = (iss >>  5) & 0x1FU;
    bool wr = (iss & 0x1U) == 0U;       /* direction bit 0: 0 = write */
    u64 enc = ((u64)crn << 8) | ((u64)crm << 4) | op2;   /* Op0=3 cases only */

    if (setway_is_dc(op0, op1, crn, crm, op2)) {
        struct vcpu *v = current_vcpu();

        if (setway_apply(v, regs->elr_el2,
                         setway_on_dc((v->arch.hcr_el2 & HCR_EL2_TVM) != 0ULL),
                         "set/way"))
            guest_skip_insn(regs, esr);
        return;
    }
    if (wr && setway_is_tvm_reg(op0, op1, (u32)enc)) {
        if (tvm_write(current_vcpu(), regs->elr_el2, (u32)enc,
                      (rt == 31U) ? 0ULL : regs->x[rt]))
            guest_skip_insn(regs, esr);
        return;
    }

    /* Self-hosted debug (Op0=2, Op1=0): the vCPU's shadow, live on write.
     * One line per pCPU at its first such trap shows MDCR_EL2 traps there. */
    if (op0 == 2U && op1 == 0U) {
        static bool seen[CONFIG_NR_CPUS];
        struct vcpu *v = current_vcpu();
        u64 val = (wr && rt != 31U) ? regs->x[rt] : 0ULL;
        u32 cpu = current_vcpu_id();

        if (cpu < CONFIG_NR_CPUS && !seen[cpu]) {
            seen[cpu] = true;
            printk("[hv] vdebug: pCPU%u traps guest debug registers\n", (unsigned)cpu);
        }
        if (vdebug_access(&v->arch.dbg, crn, crm, op2, wr, &val,
                          SYSREG_READ(ID_AA64DFR0_EL1))) {
            if (wr)
                vdebug_restore(&v->arch.dbg);
            else if (rt != 31U)
                regs->x[rt] = val;
            guest_skip_insn(regs, esr);
            return;
        }
    }

    /*
     * TID3 ID group (op0=3, op1=0, CRn=0): read the physical register and
     * forward it through id_reg_filter, which reports the features EL2 does
     * not switch as absent. CRm=0 never comes here: MIDR_EL1 and MPIDR_EL1
     * read VPIDR_EL2 / VMPIDR_EL2 untrapped, REVIDR_EL1 traps only under
     * TID1 (clear), so they read zero should it ever change. TID2's
     * CSSELR/CCSIDR/CLIDR/CTR_EL0 are not trapped (TID2 clear) and never
     * reach this branch.
     */
    if (op0 == 3U && crn == 0U && op1 == 0U) {
        if (wr) {
            if (vm_log_ok(current_vcpu()->owner, VM_LOG_IDREG))
                printk("[hv] TID3: write to ID reg C0_C%u_%u dropped vm=%u\n",
                       (unsigned)crm, (unsigned)op2, (unsigned)current_vcpu()->owner->id);
        } else {
            u64 v = 0;
            /*
             * Encodings from Linux arch/arm64/tools/sysreg (same kernel we
             * boot): AA64PFR=CRm4, AA64DFR/AFR=CRm5, AA64ISAR=CRm6,
             * AA64MMFR=CRm7; CRm1-3 hold the AArch32 ID_* set and MVFR*.
             * Raw S-encodings throughout: the toolchain's binutils does not
             * know every name. Unimplemented registers read-as-zero, which
             * is what a cpu without the feature reports anyway.
             */
            switch (enc) {
            #define FWD_ID(reg, e) case e: \
                __asm__ volatile("mrs %0, " #reg : "=r"(v)); break;
            /* CRm=1: ID_PFR0/1, ID_DFR0, ID_AFR0, ID_MMFR0-3 */
            FWD_ID(S3_0_C0_C1_0,       (1U << 4) | 0U)
            FWD_ID(S3_0_C0_C1_1,       (1U << 4) | 1U)
            FWD_ID(S3_0_C0_C1_2,       (1U << 4) | 2U)
            FWD_ID(S3_0_C0_C1_3,       (1U << 4) | 3U)
            FWD_ID(S3_0_C0_C1_4,       (1U << 4) | 4U)
            FWD_ID(S3_0_C0_C1_5,       (1U << 4) | 5U)
            FWD_ID(S3_0_C0_C1_6,       (1U << 4) | 6U)
            FWD_ID(S3_0_C0_C1_7,       (1U << 4) | 7U)
            /* CRm=2: ID_ISAR0-5, ID_MMFR4, ID_ISAR6 */
            FWD_ID(S3_0_C0_C2_0,       (2U << 4) | 0U)
            FWD_ID(S3_0_C0_C2_1,       (2U << 4) | 1U)
            FWD_ID(S3_0_C0_C2_2,       (2U << 4) | 2U)
            FWD_ID(S3_0_C0_C2_3,       (2U << 4) | 3U)
            FWD_ID(S3_0_C0_C2_4,       (2U << 4) | 4U)
            FWD_ID(S3_0_C0_C2_5,       (2U << 4) | 5U)
            FWD_ID(S3_0_C0_C2_6,       (2U << 4) | 6U)
            FWD_ID(S3_0_C0_C2_7,       (2U << 4) | 7U)
            /* CRm=3: MVFR0-2, ID_PFR2, ID_DFR1, ID_MMFR5 */
            FWD_ID(S3_0_C0_C3_0,       (3U << 4) | 0U)
            FWD_ID(S3_0_C0_C3_1,       (3U << 4) | 1U)
            FWD_ID(S3_0_C0_C3_2,       (3U << 4) | 2U)
            FWD_ID(S3_0_C0_C3_4,       (3U << 4) | 4U)
            FWD_ID(S3_0_C0_C3_5,       (3U << 4) | 5U)
            FWD_ID(S3_0_C0_C3_6,       (3U << 4) | 6U)
            /* CRm=4: ID_AA64PFR0/1/2, ZFR0, SMFR0, FPFR0 */
            FWD_ID(S3_0_C0_C4_0,       (4U << 4) | 0U)
            FWD_ID(S3_0_C0_C4_1,       (4U << 4) | 1U)
            FWD_ID(S3_0_C0_C4_2,       (4U << 4) | 2U)
            FWD_ID(S3_0_C0_C4_4,       (4U << 4) | 4U)
            FWD_ID(S3_0_C0_C4_5,       (4U << 4) | 5U)
            FWD_ID(S3_0_C0_C4_7,       (4U << 4) | 7U)
            /* CRm=5: ID_AA64DFR0/1, ID_AA64AFR0/1 */
            FWD_ID(S3_0_C0_C5_0,       (5U << 4) | 0U)
            FWD_ID(S3_0_C0_C5_1,       (5U << 4) | 1U)
            FWD_ID(S3_0_C0_C5_4,       (5U << 4) | 4U)
            FWD_ID(S3_0_C0_C5_5,       (5U << 4) | 5U)
            /* CRm=6: ID_AA64ISAR0-3 */
            FWD_ID(S3_0_C0_C6_0,       (6U << 4) | 0U)
            FWD_ID(S3_0_C0_C6_1,       (6U << 4) | 1U)
            FWD_ID(S3_0_C0_C6_2,       (6U << 4) | 2U)
            FWD_ID(S3_0_C0_C6_3,       (6U << 4) | 3U)
            /* CRm=7: ID_AA64MMFR0-4 */
            FWD_ID(S3_0_C0_C7_0,       (7U << 4) | 0U)
            FWD_ID(S3_0_C0_C7_1,       (7U << 4) | 1U)
            FWD_ID(S3_0_C0_C7_2,       (7U << 4) | 2U)
            FWD_ID(S3_0_C0_C7_3,       (7U << 4) | 3U)
            FWD_ID(S3_0_C0_C7_4,       (7U << 4) | 4U)
            default:
                /* Unknown ID-group read: read-as-zero and say so -- matches
                 * hardware without the feature, and keeps the gap visible. */
                if (vm_log_ok(current_vcpu()->owner, VM_LOG_IDREG))
                    printk("[hv] TID3: unknown ID reg C0_C%u_%u read as 0 vm=%u\n",
                           (unsigned)crm, (unsigned)op2, (unsigned)current_vcpu()->owner->id);
                break;
            }
            /* Features EL2 does not switch read as absent (ID filter table;
             * PAuth there since M11 C T6). */
            v = id_reg_filter((u32)enc, v);
            /* but a VM with the PMU passed through sees its version */
            if (enc == ID_ENC(5U, 0U) && vm_arch_pmu(current_vcpu()->owner))
                v |= SYSREG_READ(ID_AA64DFR0_EL1) & DFR0_PMUVER_MASK;
            if (rt != 31U)
                regs->x[rt] = v;
        }
        guest_skip_insn(regs, esr);
        return;
    }

    /* ACTLR_EL1 (TACR): architected, so no UNDEF; its bits are the core's,
     * not the VM's. Reads give the physical value, writes are ignored,
     * unlogged: as KVM (access_actlr, reset_actlr) and Xen. EL2 never
     * writes it, so the physical value is the reset one KVM records. */
    if (op0 == 3U && op1 == 0U && enc == ((1U << 8) | 1U)) {
        if (!wr && rt != 31U)
            regs->x[rt] = SYSREG_READ(ACTLR_EL1);
        guest_skip_insn(regs, esr);
        return;
    }

    /* ICC_SGI1R_EL1 (op2 5), ICC_ASGI1R_EL1 (6), ICC_SGI0R_EL1 (7): relay as
     * an IPI (write only); the last two raise Group 0 SGIs only. */
    if (crn == 12U && crm == 11U && (op2 == 5U || op2 == 6U || op2 == 7U)) {
        if (wr)
            vgic_sgi_trap((rt == 31U) ? 0ULL : regs->x[rt], op2 == 5U);
        guest_skip_insn(regs, esr);
        return;
    }

    /*
     * Other TC-trapped CPU-interface regs. The guest's VIRTUAL interface state
     * lives in ICH_VMCR_EL2 (VPMR[31:24], VBPR/VEOIM/VCBPR/VENG fields). The HW
     * normally updates these automatically when the guest accesses ICC_* with
     * SRE; TC forces a trap, so we replicate that update against ICH_VMCR_EL2.
     * We must NOT touch the physical ICC_* (that is EL2's own interface and
     * would break the hypervisor's interrupt handling).
     */
    u64 vmcr;
    __asm__ volatile("mrs %0, S3_4_C12_C11_7" : "=r"(vmcr));   /* ICH_VMCR_EL2 */
    u64 val = (!wr) ? 0ULL : ((rt == 31U) ? 0ULL : regs->x[rt]);

    switch (enc) {
    case (4U << 8) | (6U << 4) | 0U:    /* ICC_PMR_EL1 <-> VMCR.VPMR[31:24] */
        if (wr) {
            vmcr = (vmcr & ~(0xFFULL << 24)) | ((val & 0xFFULL) << 24);
            __asm__ volatile("msr S3_4_C12_C11_7, %0" :: "r"(vmcr));
            __asm__ volatile("isb");
        } else {
            val = (vmcr >> 24) & 0xFFULL;
        }
        break;
    case (12U << 8) | (12U << 4) | 4U:  /* ICC_CTLR_EL1: EOImode<->VMCR.VEOIM,
                                         * CBPR<->VMCR.VCBPR; other bits RAZ/WI */
        if (wr) {
            vmcr &= ~((1ULL << 9) | (1ULL << 4));               /* VEOIM | VCBPR */
            if (val & (1ULL << 1)) vmcr |= (1ULL << 9);         /* CTLR.EOImode */
            if (val & (1ULL << 0)) vmcr |= (1ULL << 4);         /* CTLR.CBPR    */
            __asm__ volatile("msr S3_4_C12_C11_7, %0" :: "r"(vmcr));
            __asm__ volatile("isb");
        } else {
            /* Read-only fields as ICV_CTLR_EL1 reports them, from ICH_VTR:
             * PRIbits, IDbits, SEIS, A3V. */
            u64 vtr = SYSREG_READ(ICH_VTR_EL2);
            val = (((vtr >> 29) & 7ULL) << 8) | (((vtr >> 23) & 7ULL) << 11) |
                  (((vtr >> 22) & 1ULL) << 14) | (((vtr >> 21) & 1ULL) << 15);
            if (vmcr & (1ULL << 9)) val |= (1ULL << 1);
            if (vmcr & (1ULL << 4)) val |= (1ULL << 0);
        }
        break;
    case (12U << 8) | (11U << 4) | 3U:  /* ICC_RPR_EL1 (RO): running priority */
        if (!wr)
            val = vgic_running_prio();
        break;
    case (12U << 8) | (11U << 4) | 1U:  /* ICC_DIR_EL1 (WO): TC traps it */
        if (wr)
            vgic_deactivate((u32)(val & 0xFFFFFFULL));
        break;
    default: {
        /* Registers every CPU has read as zero and ignore writes: the debug
         * registers vdebug does not shadow (Op0=2 except Op1=1, trace and
         * BRBE), the RAS error records (ERRIDR_EL1 zero: no records) and
         * the GIC CPU interface. Any other trapped one is of a feature the
         * guest is told is absent (PMU, AMU, trace, BRBE, what FGT traps):
         * UNDEF, as on a CPU without it. */
        const bool gic = (op0 == 3U) && (op1 == 0U) && (crn == 12U);
        const bool ras = (op0 == 3U) && (op1 == 0U) && (crn == 5U) &&
                         (crm >= 3U) && (crm <= 5U);
        const bool razwi = ((op0 == 2U) && (op1 != 1U)) || gic || ras;

        if (vm_log_ok(current_vcpu()->owner, razwi ? VM_LOG_SYSREG : VM_LOG_UNDEF))
            printk("[hv] EC=0x18 unhandled sysreg cpu%u S%u_%u_C%u_C%u_%u %s%s vm=%u\n",
                   (unsigned)current_vcpu_id(), (unsigned)op0, (unsigned)op1,
                   (unsigned)crn, (unsigned)crm, (unsigned)op2, wr ? "wr" : "rd",
                   razwi ? "" : " -> UNDEF", (unsigned)current_vcpu()->owner->id);
        if (!razwi) {
            inject_undef(regs, esr);
            return;
        }
        break;
    }
    }
    if (!wr && rt != 31U)
        regs->x[rt] = val;
    guest_skip_insn(regs, esr);
}

/*
 * Stop ONLY the current vCPU. The pCPU unwinds to its run
 * loop and keeps scheduling other vCPUs — a guest that faults must never take
 * the pCPU, and with it any co-resident VM, down. Same state-machine edge as
 * PSCI CPU_OFF (vpsci.c), so a later CPU_ON can revive this vCPU.
 */
static void park_current_vcpu(void) __attribute__((noreturn));

static void park_current_vcpu(void)
{
    struct vcpu *v = current_vcpu();

    (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
    __asm__ volatile("dsb ish" ::: "memory");
    hv_restore();   /* unwind to this pCPU's run loop; never erets back */
}

/* Every IRQ exit of a guest, from irq_handler_asm.S before el2_irq_handler:
 * one away from an unfinished set/way clean's instruction voids it, and the
 * guest's interrupts come back (setway_apply). */
void handle_irq_exit(void);
void handle_irq_exit(void)
{
    struct vcpu *v = current_vcpu();

    if (setway_void(&v->arch.sw, v->regs.elr_el2))
        vgic_deliver(v, true);
}

/* a lower-EL SError or AArch32 entry (vectors.S). Same rule as an
 * unknown EC: the guest loses its own vCPU, the pCPU keeps scheduling.
 * ponytail: blames whichever vCPU is current. EL2 never unmasks PSTATE.A,
 * so an SError pending across a switch (or raised by EL2 itself) lands on
 * the NEXT guest's eret. QEMU raises none; fix on real RAS hardware (dsb +
 * brief A-unmask at exit, or esb). */
void handle_lower_park(u64 esr, u64 elr) __attribute__((noreturn));
void handle_lower_park(u64 esr, u64 elr)
{
    u32 ec = (u32)(esr >> 26) & 0x3FU;
    struct vcpu *v = current_vcpu();

    v->stats.exits[arm64_exit_reason(ec)]++;
    printk("[hv] lower-EL exception: vm=%u vcpu=%u pcpu=%u ec=0x%x esr=0x%lx "
           "elr=0x%lx serror=%u: vCPU parked\n",
           (unsigned)v->owner->id, (unsigned)v->vcpu_idx,
           (unsigned)current_vcpu_id(), (unsigned)ec, esr, elr,
           (unsigned)v->stats.exits[VCPU_EXIT_SERROR]);
    park_current_vcpu();
}

void handle_exit(struct arch_regs *regs, u64 esr)
{
    u32 ec = (u32)(esr >> 26) & 0x3FU;
    struct vcpu *v = current_vcpu();

    /* every synchronous exit lands here before any park/unwind. */
    v->stats.exits[arm64_exit_reason(ec)]++;
    trace_2l(TRACE_VM_EXIT, esr, regs->elr_el2);
    if (setway_void(&v->arch.sw, regs->elr_el2))
        vgic_deliver(v, true);

    switch (ec) {
    case EC_WFX:      /* wfi = B1 cooperative yield (wfe untrapped) */
        handle_wfx(regs, esr);
        return;
    case EC_HVC64:
        handle_hvc(regs);
        return;
    case EC_SMC64:    /* routed by function ID */
        handle_smc(regs, esr);
        return;
    case EC_SYS64:    /* see handle_sysreg_trap */
        handle_sysreg_trap(regs, esr);
        return;
    case EC_IABT_LOW:
    case EC_DABT_LOW: { /* → MMIO trap-and-emulate */
        struct abort_snapshot fault;
        abort_snapshot_read(&fault, esr, regs->elr_el2);
        if (mmio_handle_data_abort(v, regs, &fault) == 0) {
            v->stats.mmio++;
            return;   /* handled: ELR advanced; el1_sync_handler erets back */
        }
        /* Unmapped IPA or permission fault with no MMIO handler behind it:
         * the access is not made, Stage-2 unchanged; the guest takes a
         * synchronous external abort, as from a bus with nothing there.
         * Any other fault status parks that vCPU (abort_classify says
         * why), and so does one whose vector table itself is unfetchable,
         * which an abort would enter for good. */
        data_abort_report(&fault);
        if (!abort_classify(&fault).guest_sea ||
            guest_sea_loops(esr, fault.far, SYSREG_READ(VBAR_EL1))) {
            park_current_vcpu();
        }
        SYSREG_WRITE(FAR_EL1, fault.far);
        inject_sync(regs, guest_sea_esr(esr, regs->spsr_el2));
        return;
    }
    case 0x03U:   /* AArch32 MCR/MRC CP15 */
    case 0x04U:   /* MCRR/MRRC CP15 */
    case 0x05U:   /* MCR/MRC CP14 */
    case 0x06U:   /* LDC/STC CP14 */
    case 0x08U:   /* VMRS, CP10 ID registers */
    case 0x0CU:   /* MRRC CP14 */
        /* EL2 emulates no AArch32 register: the program takes an Undefined
         * Instruction exception at EL1, as KVM's for one it does not know,
         * unless the instruction failed its condition. Not logged: EL0
         * repeats it at will. */
        if (guest_cond_pass(esr, regs->spsr_el2))
            inject_undef(regs, esr);
        else
            guest_skip_insn(regs, esr);
        return;
    case 0x09U:   /* PAuth: PACGA, which no EL1 register turns off */
    case 0x0AU:   /* LS64 */
    case 0x14U:   /* MRRS, MSRR, SYSP (FEAT_SYSREG128, FEAT_SYSINSTR128) */
    case 0x19U:   /* SVE */
    case 0x1DU:   /* SME */
    case 0x2DU:   /* GCS: GCSSTR, if firmware left GCSCR_EL1.STREn set */
        /* Features the guest does not have, whose instructions trap: it
         * takes the UNDEF a CPU without them gives. Not logged, as above.
         * FP (0x07) and ERET (0x1A) are not here: EL2 does not trap them,
         * so its own setup is wrong if one gets to default. */
        inject_undef(regs, esr);
        return;
    default:
        /* Unknown EC: same rule — a guest that trips an exit we do not
         * implement loses its own vCPU, not the pCPU. */
        printk("[hv] unexpected exit cpu%u EC=0x%x ESR=0x%lx ELR=0x%lx\n",
               (unsigned)current_vcpu_id(), (unsigned)ec, esr, regs->elr_el2);
        park_current_vcpu();
    }
}

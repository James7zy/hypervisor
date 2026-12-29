/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * arm64 implementation of the generic VM/vCPU hooks (ADR-0015). The generic
 * VM lifecycle lives in common/vm/vm.c; everything it needs from the
 * architecture comes through these functions.
 */
#include <types.h>
#include <vm.h>
#include <iommu.h>
#include <vm_config.h>
#include <printk.h>
#include <arch/sysreg.h>
#include "../mmu/stage2.h"
#include "../mmu/s2_table.h"
#include "../mmu/stage2_build.h"
#include "fp.h"
#include "pt_mmio.h"
#include "pt_pci.h"
#include <vtimer.h>
#include <ptdev.h>
#include <sched.h>
#include <percpu.h>
#include <vgic.h>
#include <vgic_v3_mmio.h>
#include <vgic_sgi.h>
#include <vgic_its.h>
#include <gic_v3.h>    /* physical SPI configuration */
#include <gic_its.h>   /* passthrough MSIs */
#include <board.h>
#include <arch/barrier.h>
#include "../vmexit/optee_med.h"

/* alone on its pCPU, the guest's wfi is not trapped -- it idles
 * on the hardware, woken by the same interrupts (ACRN's idle passthrough,
 * KVM's single_task_running). With others queued it traps, and
 * handle_wfx blocks or yields the vCPU; the kick that queues one re-arms
 * the trap (irq_handler.c). So it does while the scheduler loop has work
 * of its own here (sched_idle_may_sleep): an idle guest's wfi then hands
 * the pCPU back, and a reboot's RAM scrub runs between its wakes instead
 * of 2 ms per quantum. */
void vcpu_arch_run(struct vcpu *v)
{
    if (sched_idle_may_sleep(current_vcpu_id()))
        v->arch.hcr_el2 &= ~HCR_EL2_TWI;
    else
        v->arch.hcr_el2 |= HCR_EL2_TWI;
    vcpu_arch_run_asm(v);
}

bool vm_tee_client(const struct vm *m)
{
    return vm_is_service(m) || m->config->arch.tee_client || m->config->tee;
}

/* OP-TEE VM_CREATED for m, and what came of it on the console. */
static u32 tee_register(const struct vm *m)
{
    u32 rc = optee_vm_created(m->id, smc_forward);

    if (rc == OPTEE_RETURN_OK)
        printk("[hv] optee: VM%u registered\n", (unsigned)m->id);
    else if (rc == OPTEE_RETURN_ENOTAVAIL)
        printk("[hv] optee: no room for VM%u\n", (unsigned)m->id);
    return rc;
}

/* The device model's TEE client (vm_config.tee), registered while CREATED
 * as a static one is at vm_arch_create; reset and destroy treat both
 * alike. Off leaves a static client registered. */
int vm_arch_tee(struct vm *m, bool on)
{
    u32 rc;

    if (BOARD_SMC_FIRMWARE == 0)
        return on ? VM_LC_EINVAL : VM_LC_OK;
    if (!on) {
        if (!vm_is_service(m) && !m->config->arch.tee_client)
            optee_vm_destroyed(m->id, smc_forward);
        return VM_LC_OK;
    }
    rc = tee_register(m);
    if (rc == OPTEE_RETURN_OK)
        return VM_LC_OK;
    return rc == OPTEE_RETURN_ENOTAVAIL ? VM_LC_ENOSPC : VM_LC_EINVAL;
}

/* a fresh interrupt controller and Stage-2 tables. The VMID
 * stays bound to the slot (vm_configs[].arch.vmid): with static slots one
 * VMID per slot cannot leak, and destroy invalidates its translations.
 * ponytail: a VMID allocator once VMs outnumber static slots or come with a
 * run-time configuration. */
int vm_arch_create(struct vm *m)
{
    const struct vm_config_arch *a = &m->config->arch;
    int rc;

    /* a passed-through PMU is not switched: only a real-time VM, whose
     * pCPUs nothing else runs on, may have it (vm_arch_pmu checks again
     * at use) -- a static VM's from its board config */
    if (m->config->pmu && (!m->config->rt || !vm_arch_pmu_ok())) {
        printk("[hv] VM%u: PMU refused (%s)\n", (unsigned)m->id,
               !m->config->rt ? "not real-time" : "no PMUv3 counters");
        return -1;
    }
    vgic_vm_init(m);
    rc = stage2_init(m);
    if (rc != 0)
        return rc;
    /* static passthrough (the release console UART, VM0's). The
     * Service VM is never destroyed or reset alone (a reset is the whole
     * system's), so it is bound once; another VM's goes with its destroy. */
    for (u32 i = 0; i < 2U && a->pt_spi[i] != 0U; i++)
        if (ptdev_assign(m, a->pt_spi[i], a->pt_spi[i], true) != 0) {
            printk("[hv] VM%u: SPI %u not passed through\n",
                   (unsigned)m->id, (unsigned)a->pt_spi[i]);
            goto undo;
        }
    /* its PCI functions, each refused without an
     * SMMU (no bounce buffers); vm_destroy releases them (iommu_vm_release). */
    if (pt_pci_vm_assign(m) != 0)
        goto undo;
    /* its Trusted OS calls reach the firmware (smc_route), and an OP-TEE
     * built for virtualization answers only clients it was told of;
     * vm_arch_reset and vm_arch_destroy tell it the client went. */
    if (vm_tee_client(m) && BOARD_SMC_FIRMWARE != 0)
        (void)tee_register(m);
    return 0;
undo:
    iommu_vm_release(m);
    ptdev_release_vm(m);
    stage2_destroy(m);
    return -1;
}

/* A reset guest is a new client: OP-TEE drops the last one's partition --
 * its sessions and suspended calls -- and the mediator its slots, or the
 * new guest would find the last one's calls holding every thread. */
void vm_arch_reset(struct vm *m)
{
    if (!vm_tee_client(m) || BOARD_SMC_FIRMWARE == 0)
        return;
    optee_vm_destroyed(m->id, smc_forward);
    (void)tee_register(m);
}

/* Every table page back to the pool and the VMID's TLB entries gone. The
 * VM is not running (ADR-0037), so nothing walks the tables meanwhile. */
int vm_arch_destroy(struct vm *m)
{
    /* first: OP-TEE lets go of the pages its shadows point at */
    if (BOARD_SMC_FIRMWARE != 0)
        optee_vm_destroyed(m->id, smc_forward);     /* nothing unless a client */
    stage2_destroy(m);
    pt_mmio_vm_release(m);      /* its run-time devices are free */
    pt_pci_vm_release(m);       /* and its run-time ECAM window */
    return 0;
}

/* Nothing of the previous guest survives into the next one: registers, EL1
 * state, FP/SIMD, timers, the pending SPIs and the saved list registers
 * are zeroed (GICD pending/active reads see them before the vCPU's next
 * load). Pending SGIs and EL1 control state are re-initialized at the next
 * load (never-launched, ADR-0037); vttbr_el2 (the slot's tables) and
 * spi_lock (never reset at run time) are kept. */
void vcpu_arch_destroy(struct vcpu *v)
{
    /* Here, not at load: a load after CPU_ON keeps what waited for it. */
    spin_lock(&v->arch.spi_lock);
    for (u32 i = 0; i < VGIC_SPI_WORDS; i++)
        __atomic_store_n(&v->arch.spi_pend[i], 0ULL, __ATOMIC_RELAXED);   /* peeked unlocked */
    spin_unlock(&v->arch.spi_lock);
    for (u32 i = 0; i < 4U; i++)
        __atomic_store_n(&v->arch.ich_lr[i], 0, __ATOMIC_RELAXED);
    vtimer_wake_del(v);     /* stopped vCPU: may sit on its pCPU's queue */
    v->regs = (struct arch_regs){ 0 };
    v->arch.el1 = (struct el1_state){ 0 };
    v->arch.vdisr_el2 = 0;
    v->arch.sw = (struct setway_clean){ 0 };
    v->arch.fp = (struct fp_state){ 0 };
    v->arch.cntvoff = 0;
    v->arch.cntv_ctl = 0;
    v->arch.cntv_cval = 0;
    v->arch.cntp_ctl = 0;
    v->arch.cntp_cval = 0;
}

void vm_arch_devices_init(void)
{
    vgicv3_mmio_init();
    pt_pci_devices_init();      /* the trapped ECAM windows */
}

void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    /*
     * arm64 Linux boot protocol (Documentation/arm64/booting.rst):
     *   x0 = physical address of the DTB (here: guest IPA of the DTB)
     *   x1 = x2 = x3 = 0 (reserved, must be zero)
     *   PC = kernel entry; CPU in EL1h, DAIF masked, MMU/caches off.
     */
    v->regs.x[0] = (u64)cfg->arch.bootinfo_ipa;
    vtimer_wake_del(v);     /* the rebooted guest arms its own */
    /* A reboot starts the virtual GIC afresh: the last guest's enables,
     * priorities and routes must not reach the next one, and Linux will not
     * use a redistributor that boots with LPIs on ("Booted with LPIs
     * enabled"). Before ptdev_reset_vm, whose rebinding follows the routes. */
    if (v->vcpu_idx == 0U)
        vgic_vm_reset(v->owner);
    /* vtimer shadow reset (M11 B2): host timebase offset, timer disarmed
     * and masked; load programs the live registers from these. */
    v->arch.cntvoff = 0;
    v->arch.cntv_ctl = (1ULL << 1);   /* IMASK */
    v->arch.cntv_cval = 0;
    v->arch.cntp_ctl = 0;             /* EL1 physical timer off */
    v->arch.cntp_cval = 0;
    v->regs.x[1] = 0;
    v->regs.x[2] = 0;
    v->regs.x[3] = 0;

    /*
     * SPSR_EL2 = 0x3C5: M[4:0]=00101 (EL1h, SP_EL1), DAIF=1111 (all masked).
     */
    v->regs.elr_el2  = cfg->entry;
    v->regs.spsr_el2 = 0x3C5ULL;
    v->regs.sp_el1   = cfg->mem_base + cfg->mem_size - 0x10UL;

    /*
     * HCR_EL2: VM(0)|FMO(3)|IMO(4)|AMO(5)|TWI(13)|TID3(18)|TSC(19)|
     * TIDCP(20)|TACR(21)|TSW(22)|RW(31) set; HCD(29) clear (allow HVC).
     * RW=1: EL1 executes in AArch64 state. TWI: trap guest wfi, the B1 cooperative yield point. TWE stays
     * clear: wfe waits in the guest, and a physical IRQ (routed to
     * EL2 by IMO) still wakes it for the slice, a kick or a device.
     * ponytail: no directed yield on a spinning wfe; set TWE only while
     * other vCPUs queue on this pCPU, and yield on it, once real hardware
     * shows lock-holder spinning (QEMU 9.2.4 never traps wfe).
     * TID3: trap ID-group reads (ID_AA64*, the AArch32 ID_* set) -- the
     * handler forwards the physical value minus the features EL2 does not
     * switch (id_filter.c). MIDR/MPIDR never trap: VPIDR_EL2 (per pCPU,
     * VPIDR_EL2_INIT) and VMPIDR_EL2 (per vCPU) answer them.
     * TSC: trap guest smc -- routed by function ID (smc_route.c),
     * never straight to EL3 (ADR-0017). Live on QEMU too: virt's PSCI
     * conduit is smc, so QEMU keeps TSC writable without EL3.
     * TSW: trap guest set/way ops -- replaced by a clean of the whole VM,
     * with TVM set per vCPU until its caches come on (vmexit.c, setway.c).
     * TIDCP: trap the IMPLEMENTATION DEFINED registers (CPUACTLR,
     * CPUPWRCTLR, the DSU's CLUSTER*, L2CTLR): they act on the physical core
     * or cluster, not the vCPU, so they UNDEF (vmexit.c default). TACR: trap
     * ACTLR_EL1, which reads its physical value and ignores writes.
     */
    v->arch.hcr_el2 = HCR_EL2_GUEST_BASE;
    v->arch.sw = (struct setway_clean){ 0 };
    /* TERR: the ERR* error records are global, not per VM, so they trap and
     * read as zero (ERRIDR_EL1.NUM=0: no records), as in KVM. RES0 without
     * FEAT_RAS (ID_AA64PFR0_EL1.RAS[31:28]), so set only where it exists. */
    if (((SYSREG_READ(ID_AA64PFR0_EL1) >> 28) & 0xFULL) != 0ULL)
        v->arch.hcr_el2 |= HCR_EL2_TERR;
    /* TLOR: LORSA/LOREA/LORN/LORC_EL1 are per-PE state EL2 does not switch
     * (the ID filter hides LO), so they trap to UNDEF, as in KVM. RES0
     * without FEAT_LOR (ID_AA64MMFR1_EL1.LO[19:16]; every Armv8.1 core). */
    if (((SYSREG_READ(ID_AA64MMFR1_EL1) >> 16) & 0xFULL) != 0ULL)
        v->arch.hcr_el2 |= HCR_EL2_TLOR;
    /* FWB: exactly when the Stage-2 descriptors are in the S2FWB format
     * (stage2_init, which vm_arch_create runs before this). */
    if (stage2_fwb_attr != 0U)
        v->arch.hcr_el2 |= HCR_EL2_FWB;

    vgic_init(v);

    /* The launch line reads arch-only config; vm_init calls
     * this once per VM, for vCPU0. SVM expect files match its prefix. */
#ifdef CONFIG_GUEST_SVM
    printk("SVM: launching VMID=%u entry=0x%lx ram_pa=0x%lx\n",
           (unsigned)cfg->arch.vmid, (unsigned long)cfg->entry,
           (unsigned long)cfg->ram_pa);
#else
    printk("[hv] Linux guest: VMID=%u entry=0x%lx dtb=0x%lx ram_pa=0x%lx\n",
           (unsigned)cfg->arch.vmid, (unsigned long)cfg->entry,
           (unsigned long)cfg->arch.bootinfo_ipa, (unsigned long)cfg->ram_pa);
#endif
}

static void el1_restore(struct vcpu *v);

/* CNTHCTL_EL2.EL1PCEN gives the guest CNTP_* untrapped, so they
 * are vCPU state. No IMASK at put: PPI 30 is enabled for a real-time vCPU
 * alone (vgic_cntp_enable). Due while its pCPU has let go of it, it masks
 * itself (irq_handler.c); the next load or resume overwrites both, and only
 * then sets the enable. */
static void cntp_save(struct vcpu *v)
{
    v->arch.cntp_cval = SYSREG_READ(CNTP_CVAL_EL0);
    v->arch.cntp_ctl  = SYSREG_READ(CNTP_CTL_EL0);
}

static void cntp_restore(const struct vcpu *v)
{
    SYSREG_WRITE(CNTP_CVAL_EL0, v->arch.cntp_cval);
    SYSREG_WRITE(CNTP_CTL_EL0, v->arch.cntp_ctl);
}

/* Debug pair i (the register names are immediates). */
#define DBG_PAIR(i, kind, val, ctl) do {                    \
        SYSREG_WRITE(DBG##kind##VR##i##_EL1, val);          \
        SYSREG_WRITE(DBG##kind##CR##i##_EL1, ctl);          \
    } while (0)

void vdebug_restore(const struct vdebug *d)
{
    u64 dfr0 = SYSREG_READ(ID_AA64DFR0_EL1);
    u32 nb = vdebug_brps(dfr0), nw = vdebug_wrps(dfr0);

    _Static_assert(VDEBUG_BRPS == 6U && VDEBUG_WRPS == 4U, "one line per pair");
    DBG_PAIR(0, B, d->bvr[0], d->bcr[0]);      /* every CPU has one of each */
    if (nb > 1U) DBG_PAIR(1, B, d->bvr[1], d->bcr[1]);
    if (nb > 2U) DBG_PAIR(2, B, d->bvr[2], d->bcr[2]);
    if (nb > 3U) DBG_PAIR(3, B, d->bvr[3], d->bcr[3]);
    if (nb > 4U) DBG_PAIR(4, B, d->bvr[4], d->bcr[4]);
    if (nb > 5U) DBG_PAIR(5, B, d->bvr[5], d->bcr[5]);
    DBG_PAIR(0, W, d->wvr[0], d->wcr[0]);
    if (nw > 1U) DBG_PAIR(1, W, d->wvr[1], d->wcr[1]);
    if (nw > 2U) DBG_PAIR(2, W, d->wvr[2], d->wcr[2]);
    if (nw > 3U) DBG_PAIR(3, W, d->wvr[3], d->wcr[3]);
    /* The physical OS lock (locked from PE reset) would hold back every
     * guest breakpoint, watchpoint and step; the guest's own lock is
     * vdebug_mdscr_hw's to apply. */
    SYSREG_WRITE(OSLAR_EL1, 0ULL);
    SYSREG_WRITE(MDSCR_EL1, vdebug_mdscr_hw(d));
    __asm__ volatile("isb");
}

/* an architected PMUv3 with event counters (HPMN 0 needs FEAT_HPMN0);
 * PMCR_EL0 is read only once PMUVer says it exists.
 * shortcut: checked on the calling pCPU (the Service VM's for a
 * post-launched VM), so every pCPU is taken to have the same PMU -- true
 * of QEMU and RK3588 (A55 and A76: PMUv3, 6 counters); record it per pCPU
 * at CPU init if a board's cores differ. */
bool vm_arch_pmu_ok(void)
{
    u64 ver = DFR0_PMUVER(SYSREG_READ(ID_AA64DFR0_EL1));

    return ver != 0ULL && ver != 0xFULL && PMCR_N(SYSREG_READ(PMCR_EL0)) != 0ULL;
}

bool vm_arch_pmu(const struct vm *m)
{
    return m->config->pmu && m->config->rt;
}

/* this vCPU's MDCR_EL2: debug registers trapped (vdebug.c), and the PMU
 * too unless its VM has it passed through; that VM gets every counter
 * (HPMN = PMCR_EL0.N, read only for a VM that vm_arch_pmu_ok let have
 * the PMU -- vm_arch_create or vm_set_affinity: it is UNDEFINED without one) and no event counting at EL2 where PMUv3p1 can
 * say so.
 * shortcut: the guest still sees some of its own pCPU's EL2 time: without
 * PMUv3p1 (QEMU cortex-a72) an event type with NSH set counts EL2, and
 * HPMD leaves the cycle counter counting there unless the guest sets
 * PMCR.DP (HCCD needs PMUv3p5, not on RK3588's A76/A55). Its own exits and
 * kicks only; switch the PMU in full if a VM must not time EL2. */
static u64 vcpu_mdcr(const struct vcpu *v)
{
    u64 mdcr;

    if (!vm_arch_pmu(v->owner))
        return (SYSREG_READ(MDCR_EL2) & MDCR_EL2_HPMN_MASK) | MDCR_EL2_TRAPS;
    mdcr = PMCR_N(SYSREG_READ(PMCR_EL0)) | MDCR_EL2_DEBUG_TRAPS;
    return DFR0_PMUVER(SYSREG_READ(ID_AA64DFR0_EL1)) >= 4ULL ? mdcr | MDCR_EL2_HPMD : mdcr;
}

/* the PMU as at reset, counters stopped and zeroed: a passed-through
 * vCPU's fresh load, so the last real-time VM on this pCPU leaves it
 * nothing (every other VM is trapped and sees none of it). */
static void pmu_reset(void)
{
    u64 n = PMCR_N(SYSREG_READ(PMCR_EL0));

    SYSREG_WRITE(PMCNTENCLR_EL0, ~0ULL);
    SYSREG_WRITE(PMINTENCLR_EL1, ~0ULL);
    SYSREG_WRITE(PMOVSCLR_EL0, ~0ULL);
    for (u64 i = 0; i < n; i++) {
        SYSREG_WRITE(PMSELR_EL0, i);
        __asm__ volatile("isb");
        SYSREG_WRITE(PMXEVTYPER_EL0, 0ULL);
    }
    SYSREG_WRITE(PMSELR_EL0, 0ULL);
    SYSREG_WRITE(PMCCFILTR_EL0, 0ULL);
    SYSREG_WRITE(PMUSERENR_EL0, 0ULL);
    SYSREG_WRITE(PMCR_EL0, (1ULL << 6) | (1ULL << 2) | (1ULL << 1));   /* LC; C, P: zero; E clear */
    __asm__ volatile("isb");
}

/* After vgic_restore, whose fence comes after the store of cur_vcpu and
 * before this look: vm_arch_msi_settle's other half. */
static void msi_unhold(struct vm *m)
{
    if (__atomic_load_n(&m->arch.msi_held, __ATOMIC_RELAXED) != 0ULL)
        ptdev_msi_unhold(m);
}

void vcpu_arch_load(struct vcpu *v)
{
    /* Blank the per-vCPU virtual interface on every load: every slice-A load
     * is a fresh-boot load (OFF->ON cycles included), so a re-ONed vCPU must
     * not inherit the dead context's ich_lr[]/VMCR. Lives here (not in the
     * generic run loops) because vgic_init is an arch symbol (ADR-0015) and
     * this is the pCPU-local point both loops share (gate-2 Important 2). */
    vgic_init(v);
    /* Virtual MPIDR: Aff0 = VM-local vCPU index. */
    SYSREG_WRITE(VMPIDR_EL2, (u64)v->vcpu_idx);
    __asm__ volatile("isb");

    /*
     * Fresh-boot EL1 CPU state. Every caller loads a RUNNABLE vCPU (first
     * boot or a PSCI CPU_ON re-authorization), and EL1 sysregs are not
     * saved across CPU_OFF: a parked vCPU leaves its guest's live SCTLR_EL1
     * (MMU on, the boot idmap long uninstalled) on this pCPU. Eretting to
     * the CPU_ON physical entry with that state faults on the very first
     * fetch — level-0 IABT at the entry address (M11 slice-A hotplug
     * re-online gate crash). Warm-reset equivalent: MMU/caches off, the
     * dead context's stage-1 TLB entries and I-cache lines dropped
     * (current VMID only; Stage-2 stays — a sibling vCPU still runs on
     * it). SCTLR_EL1 has no RES1 bits, so 0 is a legal reset value.
     * M11 C T1b: the WHOLE EL1 set is zeroed and restored (not just SCTLR),
     * so a fresh load never inherits the previous resident's TTBR/VBAR/
     * TPIDR/SP_EL0 — under cross-VM sharing that resident is another VM.
     */
    /* Stage-2 FIRST (M11 C, gate-1 adjudication a): VTTBR_EL2 selects the
     * VMID that the tlbi below targets — before this, it still names the
     * OUTGOING VM, and flushing that would leave the incoming VM's stale
     * stage-1 entries live. stage2_activate ends with isb. */
    stage2_activate(v);
    /* Stage 2 on (VM=1) before the tlbi, which el1_restore's isb orders:
     * on a pCPU's first load HCR_EL2 is still the host's (VM=0), and a
     * speculative AT after the flush, both stages off until the entry
     * code's write, would leave an entry under this VMID (A55 1530923). */
    SYSREG_WRITE(HCR_EL2, v->arch.hcr_el2);
    __builtin_memset(&v->arch.el1, 0, sizeof(v->arch.el1));
    v->arch.vdisr_el2 = 0;             /* no deferred SError of the last resident's */
    el1_restore(v);                    /* ends with isb */
    __builtin_memset(&v->arch.fp, 0, sizeof(v->arch.fp));
    fp_restore(&v->arch.fp);           /* fresh FP file, not the last resident's */
    /* Stage 1 AND stage 2: a slot's VMID outlives the VM, and
     * this pCPU may have walked the previous incarnation's tables (a stale
     * VTTBR left live at EL2 while idle) -- a recreated VM must not see
     * those entries. */
    __asm__ volatile("tlbi vmalls12e1\n\tic iallu\n\tdsb nsh\n\tisb"
                     ::: "memory");

    /* Per-vCPU virtual timer (M11 B2): offset from the shadow (fresh boot
     * has cntvoff=0/ctl=IMASK from reset); program BEFORE vGIC restore so
     * an armed deadline's PPI paths see the right owner. */
    /* Fresh load resets the CNTV shadow too (gate-1 A3): a re-ONed vCPU
     * must not restore the dead context's expired, unmasked deadline. */
    v->arch.cntv_ctl  = (1ULL << 1);   /* IMASK */
    v->arch.cntv_cval = 0;
    SYSREG_WRITE(CNTVOFF_EL2, v->arch.cntvoff);
    SYSREG_WRITE(CNTV_CVAL_EL0, v->arch.cntv_cval);
    SYSREG_WRITE(CNTV_CTL_EL0, v->arch.cntv_ctl);
    /* nor the last resident's EL1 physical timer. */
    v->arch.cntp_ctl  = 0;
    v->arch.cntp_cval = 0;
    cntp_restore(v);
    __asm__ volatile("isb");
    /* nor its breakpoints, watchpoints or step */
    vdebug_reset(&v->arch.dbg);
    vdebug_restore(&v->arch.dbg);
    v->arch.mdcr_el2 = vcpu_mdcr(v);
    SYSREG_WRITE(MDCR_EL2, v->arch.mdcr_el2);
    if (vm_arch_pmu(v->owner)) {
        pmu_reset();
        vgic_pmu_reset(v);
    }
    if (v->owner->config->rt)
        vgic_cntp_reset(v);

    vgic_restore(v);   /* also flushes SGIs/SPIs sent while off-CPU */
    msi_unhold(v->owner);
}


/* ---- EL1 bulk save/restore (M11 B2 T4) -------------------------------- */
static void el1_save(struct vcpu *v)
{
    v->arch.el1.sctlr_el1      = SYSREG_READ(SCTLR_EL1);
    v->arch.el1.ttbr0_el1      = SYSREG_READ(TTBR0_EL1);
    v->arch.el1.ttbr1_el1      = SYSREG_READ(TTBR1_EL1);
    v->arch.el1.tcr_el1        = SYSREG_READ(TCR_EL1);
    v->arch.el1.mair_el1       = SYSREG_READ(MAIR_EL1);
    v->arch.el1.vbar_el1       = SYSREG_READ(VBAR_EL1);
    v->arch.el1.cpacr_el1      = SYSREG_READ(CPACR_EL1);
    v->arch.el1.tpidr_el1      = SYSREG_READ(TPIDR_EL1);
    v->arch.el1.tpidrro_el0    = SYSREG_READ(TPIDRRO_EL0);
    v->arch.el1.contextidr_el1 = SYSREG_READ(CONTEXTIDR_EL1);
    v->arch.el1.esr_el1        = SYSREG_READ(ESR_EL1);
    v->arch.el1.far_el1        = SYSREG_READ(FAR_EL1);
    v->arch.el1.sp_el0         = SYSREG_READ(SP_EL0);
    v->arch.el1.elr_el1        = SYSREG_READ(ELR_EL1);
    v->arch.el1.spsr_el1       = SYSREG_READ(SPSR_EL1);
    v->arch.el1.tpidr_el0      = SYSREG_READ(TPIDR_EL0);
    v->arch.el1.par_el1        = SYSREG_READ(PAR_EL1);
    v->arch.el1.cntkctl_el1    = SYSREG_READ(CNTKCTL_EL1);
    v->arch.el1.csselr_el1     = SYSREG_READ(CSSELR_EL1);
    if ((v->arch.hcr_el2 & HCR_EL2_TERR) != 0ULL)    /* set iff FEAT_RAS */
        v->arch.vdisr_el2 = SYSREG_READ(S3_4_C12_C1_1);   /* VDISR_EL2 */
}

static void el1_restore(struct vcpu *v)
{
    /* Translation registers first, SCTLR last, then isb: the restore runs
     * under the PREVIOUS resident's live state; this ordering is inert
     * today (M follows its own saved value) and becomes load-bearing at
     * slice C's cross-VM switches. */
    SYSREG_WRITE(TTBR0_EL1, v->arch.el1.ttbr0_el1);
    SYSREG_WRITE(TTBR1_EL1, v->arch.el1.ttbr1_el1);
    SYSREG_WRITE(TCR_EL1, v->arch.el1.tcr_el1);
    SYSREG_WRITE(MAIR_EL1, v->arch.el1.mair_el1);
    SYSREG_WRITE(VBAR_EL1, v->arch.el1.vbar_el1);
    SYSREG_WRITE(CPACR_EL1, v->arch.el1.cpacr_el1);
    SYSREG_WRITE(TPIDR_EL1, v->arch.el1.tpidr_el1);
    SYSREG_WRITE(TPIDRRO_EL0, v->arch.el1.tpidrro_el0);
    SYSREG_WRITE(CONTEXTIDR_EL1, v->arch.el1.contextidr_el1);
    SYSREG_WRITE(ESR_EL1, v->arch.el1.esr_el1);
    SYSREG_WRITE(FAR_EL1, v->arch.el1.far_el1);
    SYSREG_WRITE(SP_EL0, v->arch.el1.sp_el0);
    SYSREG_WRITE(ELR_EL1, v->arch.el1.elr_el1);
    SYSREG_WRITE(SPSR_EL1, v->arch.el1.spsr_el1);
    SYSREG_WRITE(TPIDR_EL0, v->arch.el1.tpidr_el0);
    SYSREG_WRITE(PAR_EL1, v->arch.el1.par_el1);
    SYSREG_WRITE(CNTKCTL_EL1, v->arch.el1.cntkctl_el1);
    SYSREG_WRITE(CSSELR_EL1, v->arch.el1.csselr_el1);
    if ((v->arch.hcr_el2 & HCR_EL2_TERR) != 0ULL)
        SYSREG_WRITE(S3_4_C12_C1_1, v->arch.vdisr_el2);   /* VDISR_EL2 */
    SYSREG_WRITE(SCTLR_EL1, v->arch.el1.sctlr_el1);
    __asm__ volatile("isb");
}

void vcpu_arch_put(struct vcpu *v)
{
    /* Switch-away save (M11 B2): vGIC shadow + vtimer, save-then-IMASK
     * (xvisor cpu_vcpu_switch.S precedent: a deadline that passed off-CPU
     * re-raises the level PPI when the unmasked CTL is restored on resume).
     * Same pCPU as the coming resume by construction. EL1 bulk: T4. */
    vgic_save(v);
    el1_save(v);
    fp_save(&v->arch.fp);
    v->arch.cntv_cval = SYSREG_READ(CNTV_CVAL_EL0);
    v->arch.cntv_ctl  = SYSREG_READ(CNTV_CTL_EL0);
    SYSREG_WRITE(CNTV_CTL_EL0, v->arch.cntv_ctl | (1ULL << 1));  /* IMASK */
    cntp_save(v);
    __asm__ volatile("dsb ish" ::: "memory");
}

/* Block-site save (M11 B2, gate-1 R1/R2): same shadows as put, but the
 * physical timer stays LIVE (armed/unmasked as the guest left it) — it is
 * the blocked vCPU's own wake source: the PPI fires at EL2, inject_hw
 * targets cur_vcpu == this blocked owner, sched_wake requeues. Once this
 * pCPU switches ANOTHER vCPU in, the live CNTV is the newcomer's, and once
 * it confirms a pause of this VM, cur_vcpu is NULL; the
 * sleeper's deadline is then covered by its hv_timer wake-up (vtimer.c,
 * ADR-0041 rule 5). */
void vcpu_arch_block(struct vcpu *v)
{
    vgic_block(v);
    el1_save(v);
    fp_save(&v->arch.fp);   /* switching away from a blocker skips put */
    v->arch.cntv_cval = SYSREG_READ(CNTV_CVAL_EL0);
    v->arch.cntv_ctl  = SYSREG_READ(CNTV_CTL_EL0);
    cntp_save(v);
    vtimer_wake_arm(v);     /* its deadline outlives the switch-away */
    __asm__ volatile("dsb ish" ::: "memory");
}

void vcpu_arch_resume(struct vcpu *v)
{
    /* Already-launched vCPU re-entering THIS pCPU: shadow restore only. No
     * vgic_init blanking, no EL1 neutralize — the live guest's GIC state
     * and EL1 must survive the round trip. Runtime protocol (publisher
     * merge) per T5. The vtimer shadow restores the guest's armed state
     * (put saved it IMASKed: an expired deadline re-raises on the unmask). */
    SYSREG_WRITE(CNTVOFF_EL2, v->arch.cntvoff);
    SYSREG_WRITE(CNTV_CVAL_EL0, v->arch.cntv_cval);
    SYSREG_WRITE(CNTV_CTL_EL0, v->arch.cntv_ctl);
    cntp_restore(v);
    /* Stage-2 BEFORE the EL1 restore (M11 C, gate-1 adjudication a): EL1&0
     * table walks may happen speculatively while we sit at EL2. With the
     * incoming EL1 registers under the OUTGOING VMID, those walks would
     * plant the incoming VM's entries in the outgoing VM's TLB tag — and
     * the tlbi below (current VMID only) would not remove them. VTTBR
     * first confines any mixed-window walk to the incoming VMID, which the
     * trailing tlbi purges. Same VM: rewrites the same VTTBR, harmless. */
    stage2_activate(v);
    el1_restore(v);
    fp_restore(&v->arch.fp);
    /* Flush the INCOMING VMID's stage-1 entries (tlbi vmalle1 targets the
     * VMID now in VTTBR_EL2). Conservative: same-VMID siblings with
     * divergent stage-1 must not see each other's walks either. ASID/VMID-
     * tagged avoidance deferred (condition: RK3588 cost + spec 8.3).
     * The order and this tlbi are also the speculative-AT workaround
     * (Cortex-A55 erratum 1530923): what a walk leaves in the mixed window
     * is tagged with the incoming VMID and purged here. Dropping the tlbi
     * for tagging needs KVM's EPD sequence instead. */
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb nsh\n\tisb" ::: "memory");
    /* Reprogram the identity: a resumed vCPU must not read the LAST
     * fresh-loaded vCPU's Aff0 (its MPIDR_EL1 reads VMPIDR_EL2 untrapped). */
    SYSREG_WRITE(VMPIDR_EL2, (u64)v->vcpu_idx);
    SYSREG_WRITE(MDCR_EL2, v->arch.mdcr_el2);   /* the isb below syncs it */
    vdebug_restore(&v->arch.dbg);   /* ends with isb */
    /* masked if one fired while v was let go at a pause */
    if (vm_arch_pmu(v->owner))
        gic_ppi_set_enable(current_vcpu_id(), BOARD_PMU_IRQ, true);
    if (v->owner->config->rt)
        vgic_cntp_resume(v);
    vgic_restore(v);          /* also flushes SGIs/SPIs sent while off-CPU */
    msi_unhold(v->owner);
}

/* sched's vCPU row: no arm64 fields */
void vcpu_arch_sched_dump(const struct vcpu *v)
{
    (void)v;
}

/* ADR-0033: the virq core's raise is the SPI path (pending set,
 * remote kick, flush on the owning pCPU). */
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    /* before the pending bit, so the flush that places the
     * line (after spi_lock) already sees it and arms EOI. */
    if ((flags & VIRQ_RAISE_RESAMPLE) != 0U && virq < VGIC_SPI_WORDS * 64U)
        __atomic_fetch_or(&v->owner->arch.vgicd.resample[virq / 64U],
                          1ULL << (virq % 64U), __ATOMIC_RELAXED);
    v->stats.line++;     /* counted here: a reroute is not a new line */
    vgic_inject_spi(v, virq);
}

/* nothing to release. Passthrough lines use the HW=1 link,
 * so the guest's deactivation already freed the physical SPI, and the vGIC
 * never reports their EOI; this matters on a controller that masks the
 * source until EOI (x86 IOAPIC). */
void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m;
    (void)phys;
}

/* SPIs only (an SGI/PPI is per-PE state the guest cannot own).
 * The physical SPI reaches the pCPU of the vCPU the line routes to, and
 * virt -> phys is kept for the HW=1 list register (vgicd_spi_bind). */
int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    if (phys < 32U || phys > 1019U)
        return -1;
    vgicd_spi_bind(m, virt, phys, level);
    return 0;
}

/* Forget and disable it (vgicd_spi_unbind), then deactivate at the
 * distributor, and drop a copy still waiting in a pending set: it was
 * acked for the binding that ends here (and pending sets now survive into
 * the next guest's first load). These two stay outside pt_lock, a leaf
 * (the pending sets take spi_lock). A reroute (vgic_spi_follow), a flush
 * or a delivery under way may still put a copy back behind the loop, and
 * vgic_lock would stop the first only. Accepted: it is one more interrupt
 * for m, never another VM's, and a software one, its EOI reaching no
 * line; if m has bound virt again by then, that EOI may end the new
 * line's interrupt early, and a level line raises it again.
 * A HW LR still live in the guest keeps
 * the link until its vCPU next checks (vgic_flush, after m's pt_gen moves):
 * true, so the line goes to no other VM before. Until then EL2 acts on the
 * physical SPI for it only while m's binding still is that line
 * (vgicd_spi_hw), and the guest's own EOI deactivates an SPI that is
 * inactive, or m's own again. An SPI another pCPU took meanwhile waits on
 * ptdev_lock in ptdev_irq and then finds the table as left. */
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    vgicd_spi_unbind(m, virt, phys);
    gic_spi_clear_active(phys);
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        (void)vgic_spi_clear(&m->vcpu[i], virt);
    return true;
}

void vm_arch_ptdev_settle(struct vm *m, u32 gen)
{
    vgic_pt_settle(m, gen);
}

#ifdef CONFIG_ARM_SMMUV3
/* ADR-0044: the guest's message must be its vITS's doorbell;
 * the device sends EventID `idx` there through the physical ITS
 * (irq/gic_its.c), whose doorbell has the same address -- the vITS frame's
 * GPA is the ITS's PA -- and which the SMMU domain maps at that IOVA
 * (iommu_arch_msi_window). The guest's EventID (data) is translated at
 * each delivery by vits_inject_msi.
 * the LPI targets the pCPU of the vCPU the guest's vITS
 * sends (bdf, data) to -- vCPU0 while it sends it nowhere -- so the vITS
 * injects locally, no kick. ptdev_msi_retarget calls this again when a
 * vITS command moves it; gic_its_map then has it moved. */
/* `bdf` is the BDF the guest sees, its vITS's DeviceID; the
 * physical ITS knows the function by its host BDF (pt_pci_host_bdf). */
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    int host = pt_pci_host_bdf(m, bdf), rc;

    if (!vits_present(m) || addr != BOARD_GIC_ITS_BASE + GITS_TRANSLATER || host < 0)
        return -1;
    rc = gic_its_map((u16)host, idx, k, m->config->vcpu_pcpu[vits_msi_vcpu(m, bdf, data)]);
    if (rc < 0)
        return -1;
    m->arch.msi_slots |= 1ULL << k;
    if (rc != 0)        /* disabled: vm_arch_msi_settle enables it, or a switch-in */
        __atomic_store_n(&m->arch.msi_held, m->arch.msi_held | 1ULL << k, __ATOMIC_RELAXED);
    *paddr = addr;
    *pdata = idx;
    return 0;
}

void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k)
{
    (void)bdf; (void)idx;
    gic_its_unmap(k);
    for (u32 i = 0; i < (u32)NR_VMS; i++) {     /* its VM's: k's next one is not held */
        vm[i].arch.msi_slots &= ~(1ULL << k);
        __atomic_store_n(&vm[i].arch.msi_held, vm[i].arch.msi_held & ~(1ULL << k), __ATOMIC_RELAXED);
    }
}

/* An LPI is taken by whoever runs on its pCPU, so the first one for a VM that
 * does not run there disables all of that VM's there: what the device sends
 * stays pending in the redistributor till the VM is back (msi_unhold). With
 * no vCPU current it takes nobody's time, and only that one is. One taken in
 * its own VM's time changes nothing: if its slot is held by now, it went to
 * another pCPU since, and whoever moved it has settled it. */
static u64 msi_to_hold(const struct vm *m, u64 slot)
{
    const struct vcpu *c = current_vcpu();
    u64 open = m->arch.msi_slots & ~m->arch.msi_held, here = 0ULL;

    if (c == NULL)
        return open & slot;
    for (; c->owner != m && open != 0ULL; open &= open - 1ULL)
        if (gic_its_cpu((u32)__builtin_ctzll(open)) == current_vcpu_id())
            here |= open & -open;
    return here;
}

/* The slots looked at are marked held first, then cur_vcpu is read: a
 * switch-in stores cur_vcpu and then looks at the marks, so one of the two
 * enables the LPI. */
u32 vm_arch_msi_settle(struct vm *m, u64 slots)
{
    u64 look = slots != 0ULL ? msi_to_hold(m, slots) : m->arch.msi_held;
    u64 held = m->arch.msi_held | look;
    u32 cpus = 0U, wake = 0U;

    if (look == 0ULL)
        return 0U;
    gic_its_sync();             /* moved, before anything is enabled */
    __atomic_store_n(&m->arch.msi_held, held, __ATOMIC_RELAXED);
    dmb_ish();
    for (; look != 0ULL; look &= look - 1ULL) {
        u32 k = (u32)__builtin_ctzll(look), cpu = gic_its_cpu(k);
        const struct vcpu *c = __atomic_load_n(&percpu[cpu].cur_vcpu, __ATOMIC_ACQUIRE);
        bool here = c != NULL && c->owner == m;

        gic_its_enable(k, here);
        if (here)
            held &= ~(1ULL << k);
        else
            cpus |= 1U << cpu;
    }
    __atomic_store_n(&m->arch.msi_held, held, __ATOMIC_RELAXED);
    gic_its_sync();
    for (u32 i = 0; i < m->config->nr_vcpus; i++)
        if ((cpus >> m->config->vcpu_pcpu[i] & 1U) != 0U)
            wake |= 1U << i;
    return wake;
}

bool iommu_arch_msi_window(u64 *iova, u64 *pa)
{
    if (!gic_its_on())
        return false;
    *iova = BOARD_GIC_ITS_BASE + (GITS_TRANSLATER & ~0xFFFULL);
    *pa = *iova;
    return true;
}
#else
/* ADR-0044: without an SMMU nothing is passed through, and the
 * physical ITS driver (irq/gic_its.c) is built only with one: every MSI
 * message is refused and its vector stays masked (the device's MSI off),
 * and no domain holds a doorbell. */
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)paddr; (void)pdata;
    return -1;
}

void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k)
{
    (void)bdf; (void)idx; (void)k;
}

u32 vm_arch_msi_settle(struct vm *m, u64 slots)
{
    (void)m; (void)slots;
    return 0U;
}

bool iommu_arch_msi_window(u64 *iova, u64 *pa)
{
    (void)iova; (void)pa;
    return false;
}

/* no SMMUv3 on this board (iommu/smmuv3.c when
 * CONFIG_ARM_SMMUV3), so iommu_assign refuses every device and the other
 * hooks are never reached. */
bool iommu_arch_present(void)
{
    return false;
}

int iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len)
{
    (void)m; (void)gpa; (void)pa; (void)len;
    return -1;
}

int iommu_arch_unmap(struct vm *m, u64 gpa, u64 len)
{
    (void)m; (void)gpa; (void)len;
    return -1;
}

void iommu_arch_unmap_all(struct vm *m)
{
    (void)m;
}

int iommu_arch_attach(struct vm *m, u32 dev)
{
    (void)m; (void)dev;
    return -1;
}

void iommu_arch_detach(u32 dev)
{
    (void)dev;
}
#endif

/* the generic hypercall layer's Stage-2 hooks. */
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len,
                       u32 prot)
{
    /* UNMAP carries no attributes; the encoder ignores attr for it. */
    u32 attr = op == STAGE2_OP_UNMAP ? 0U : s2_attr_from_prot(prot);

    if (attr == S2_ATTR_INVALID)
        return VM_MEM_EINVAL;

    switch (op) {
    case STAGE2_OP_MAP:
    case STAGE2_OP_PROTECT:
    case STAGE2_OP_UNMAP:
        break;
    default:
        return VM_MEM_EINVAL;
    }
    int rc = stage2_region_op(m, op, ipa, pa, len, attr);

    if (rc == 0)
        return 0;
    return rc == S2_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
}

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    return stage2_gpa2hpa(m, gpa, pa) == 0 ? 0 : VM_MEM_EINVAL;
}

u32 vm_arch_table_pages(u32 *total)
{
    return stage2_pool_pages(total);
}

/* the vITS takes 32-bit EventIDs and DeviceIDs below VITS_DEVIDS. */
int vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid)
{
    if (data >> 32 != 0ULL || devid >= VITS_DEVIDS)
        return VM_MSI_EINVAL;
    switch (vits_inject_msi(m, addr, (u32)data, (u32)devid)) {
    case 0:           return 0;
    case VITS_ENODEV: return VM_MSI_ENODEV;
    default:          return VM_MSI_EINVAL;
    }
}

/* shared lines are the SPIs, 32..1019, delivered to the vCPU the
 * guest's GICD_IROUTER names. */
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    if (m == NULL || virq < 32U || virq > 1019U)
        return NULL;
    return &m->vcpu[vgicd_spi_target(m, virq)];
}

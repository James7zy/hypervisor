/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <arch/sysreg.h>
#include <arch/psci.h>
#include <cpu.h>
#include <printk.h>
#include <board.h>
#include <board_info.h>
#include <gic_v3.h>
#include <gic_its.h>
#include <vtimer.h>
#include <vgic.h>               /* vgic_probe (M11 B2) */
#include "../mmu/el2_mmu.h"
#include "../iommu/smmuv3_tbl.h"
#include "../guest/pt_pci.h"
#ifdef BOARD_PCIE_DBI
#include <pci.h>
#include "../guest/pci_dwc.h"
#endif

/* secondary_entry (head.S): EL2 PA a secondary core is powered on at. */
extern char secondary_entry[];

#if defined(BOARD_PCIE_DBI) && !defined(CONFIG_ARM_SMMUV3)
/* No SMMU to pass anything through behind: scan the bus and list what
 * answered (a DesignWare root without firmware, before its SMMU works). */
static void pci_list(void)
{
    pci_scan(true);                     /* no firmware: the hypervisor numbers the buses */
    for (u32 i = 0; i < pci_n_pdevs; i++)
        printk("[hv] PCI: %x:%x.%u %x:%x class %x\n", (unsigned)(pci_pdevs[i].bdf >> 8),
               (unsigned)((pci_pdevs[i].bdf >> 3) & 0x1FU), (unsigned)(pci_pdevs[i].bdf & 7U),
               (unsigned)pci_pdevs[i].vendor, (unsigned)pci_pdevs[i].device,
               (unsigned)pci_pdevs[i].cls);
}
#endif

void cpu_arch_init(void)
{
    /* Full known value: reset HCR is UNKNOWN; DAIF stays masked. */
    SYSREG_WRITE(HCR_EL2, HCR_EL2_HOST_BASE);
    __asm__ volatile("isb" ::: "memory");

    /* The EL2 Stage-1 MMU is already on: head.S turned it on (el2_mmu_boot)
     * before the first printk. */

    /*
     * MDCR_EL2 (ADR-0017): guest PMU and debug-register accesses
     * trap to EL2. Self-hosted debug is each vCPU's shadow (arch/vdebug.h);
     * the ID filter reports the PMU absent and handle_sysreg_trap's default
     * makes its registers UNDEF at the guest's EL1. Every pCPU
     * (secondary.c); then per vCPU, where a vm_arch_pmu VM's PMU is
     * not trapped (vcpu_mdcr).
     */
    MDCR_EL2_INIT();
    SYSREG_WRITE(HSTR_EL2, 0ULL);   /* resets UNKNOWN: trap no CP15 access */
    IMPDEF_EL2_INIT();      /* not firmware's ACTLR_EL2/HACR_EL2 (sysreg.h) */
    VPIDR_EL2_INIT();
    HCRX_EL2_INIT();        /* FEAT_MOPS for guests, every pCPU (sysreg.h) */
    FGT_EL2_INIT();         /* no fine-grained trap, every pCPU (sysreg.h) */

    /* CPTR_EL2 (M11 C T3): full defined value, never read-modify-write —
     * the reset value is architecturally UNKNOWN (bits: sysreg.h). */
    SYSREG_WRITE(CPTR_EL2, CPTR_EL2_INIT);

    printk("[hv] Hello from EL2 on %s, CurrentEL=0x%lx\n", board_name,
           SYSREG_READ(CurrentEL));
    BHB_EL2_REPORT(0U);

    gic_init();
    vgic_probe();   /* ICH_VTR: validate the LR-count contract (M11 B2 T6) */
    vtimer_init();
#ifdef BOARD_PCIE_DBI
    /* a DesignWare root with no firmware behind it: the board brings the
     * link up, then configuration access opens; a link that stays down
     * leaves an empty bus. */
    if (board_pcie_link_up() && !pci_dwc_start())
        printk("[hv] PCIe: iATU regions did not enable, bus left empty\n");
#endif
#ifdef CONFIG_ARM_SMMUV3
    pt_pci_init();          /* the PCIe bus 0, its BARs placed */
    smmuv3_init();          /* after the timer (it polls events) */
    gic_its_init();         /* passthrough MSIs; before the secondaries */
#elif defined(BOARD_PCIE_DBI)
    pci_list();             /* no SMMU: list the bus, pass nothing through */
#endif
}

void cpu_arch_halt(void)
{
    for (;;)
        __asm__ volatile("wfi");
}

void cpu_arch_system_off(void)
{
    psci_system_off();
    cpu_arch_halt();        /* the firmware has no SYSTEM_OFF */
}

/* Physical PSCI CPU_ON; ctx = pCPU id, the target its MPIDR (board.h). */
s64 cpu_arch_power_on(u32 pcpu)
{
    return psci_cpu_on(BOARD_PCPU_MPIDR(pcpu), (u64)(uintptr_t)secondary_entry,
                       (u64)pcpu);
}

void cpu_arch_idle(void)
{
    /* The caller keeps IRQ masked; an eligible pending IRQ ends WFI. */
    __asm__ volatile("dsb sy; wfi" ::: "memory");
}

void cpu_arch_irq_enable(void)
{
    __asm__ volatile("msr daifclr, #2; isb" ::: "memory");
}

void cpu_arch_irq_disable(void)
{
    __asm__ volatile("msr daifset, #2" ::: "memory");
}

/* sched's pCPU row: no arm64 fields */
void cpu_arch_sched_dump(u32 pcpu)
{
    (void)pcpu;
}

void cpu_arch_kick(u32 pcpu)
{
    __asm__ volatile("dsb ish" ::: "memory");
    gic_kick_pcpu(pcpu);
}

void cpu_arch_dcache_clean(const void *p, size_t len)
{
    u64 ctr;

    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    /* CTR_EL0.DminLine: log2 of the smallest D-cache line, in words. */
    uintptr_t line = 4UL << ((ctr >> 16) & 0xFU);
    uintptr_t a = (uintptr_t)p & ~(line - 1U), end = (uintptr_t)p + len;

    for (; a < end; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

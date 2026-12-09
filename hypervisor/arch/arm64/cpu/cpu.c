/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <arch/sysreg.h>
#include <arch/psci.h>
#include <cpu.h>
#include <printk.h>
#include <board_info.h>
#include <gic_v3.h>
#include <gic_its.h>
#include <vtimer.h>
#include <vgic.h>               /* vgic_probe (M11 B2) */
#include "../mmu/el2_mmu.h"
#include "../iommu/smmuv3_tbl.h"
#include "../guest/pt_pci.h"

/* secondary_entry (head.S): EL2 PA a secondary core is powered on at. */
extern char secondary_entry[];

void cpu_arch_init(void)
{
    /* Full known value: reset HCR is UNKNOWN; DAIF stays masked. */
    SYSREG_WRITE(HCR_EL2, HCR_EL2_HOST_BASE);
    __asm__ volatile("isb" ::: "memory");

    /* EL2 Stage-1 MMU, identity map, before anything else touches memory
     * (M11 prerequisite A slice 1): a page-table mistake must show up here,
     * immediately, not get mixed up with later state. */
    el2_mmu_init();
    el2_mmu_enable();

    /*
     * MDCR_EL2 (ADR-0017): guest PMU and debug-register accesses
     * trap to EL2. No virtual debug or PMU support yet: they land in
     * handle_sysreg_trap's default (logged, read-as-zero, writes dropped),
     * and the ID filter reports the PMU absent. Every pCPU (secondary.c).
     */
    MDCR_EL2_INIT();
    HCRX_EL2_INIT();        /* FEAT_MOPS for guests, every pCPU (sysreg.h) */

    /* CPTR_EL2 (M11 C T3): full defined value, never read-modify-write —
     * the reset value is architecturally UNKNOWN (bits: sysreg.h). */
    SYSREG_WRITE(CPTR_EL2, CPTR_EL2_INIT);

    printk("[hv] Hello from EL2 on %s, CurrentEL=0x%lx\n", board_name,
           SYSREG_READ(CurrentEL));

    gic_init();
    vgic_probe();   /* ICH_VTR: validate the LR-count contract (M11 B2 T6) */
    vtimer_init();
#ifdef CONFIG_ARM_SMMUV3
    pt_pci_init();          /* the PCIe bus 0, its BARs placed */
    smmuv3_init();          /* after the timer (it polls events) */
    gic_its_init();         /* passthrough MSIs; before the secondaries */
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

/* Physical PSCI CPU_ON; ctx = pCPU id, and the target affinity equals the
 * pCPU id on QEMU virt GICv3 (<16 cores). */
s64 cpu_arch_power_on(u32 pcpu)
{
    return psci_cpu_on((u64)pcpu, (u64)(uintptr_t)secondary_entry, (u64)pcpu);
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

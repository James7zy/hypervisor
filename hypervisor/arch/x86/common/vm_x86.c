/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * A VM's x86 platform (XL-021): a static Linux VM's boot layout, the reset
 * and sleep ports, and the devices each VM gets on its buses.
 */
#include <types.h>
#include <cpu.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include "vioapic.h"
#include "vintr.h"
#include "vendor.h"
#include "pci.h"
#include <iommu.h>
#include "../guest/x86_boot.h"
#ifdef CONFIG_X86_MMIO_TESTDEV
#include "mmio_testdev.h"
#endif
#ifdef CONFIG_X86_PT_TEST
#include "pt_dma_test.h"
#endif

_Static_assert(X86_BOOT_GSI_MAX == VIOAPIC_PINS, "the DSDT's GSIs are the vIOAPIC's pins");

/* A Linux VM (HV-054): lay out its boot from the images QEMU's loader
 * staged in its RAM (identity-mapped, so ram_pa is a host pointer).
 * shortcut: vm_reset does not rebuild, and a VM re-created after
 * hc_vm_destroy rebuilds from RAM its last run wrote (bounded, it only
 * spoils its own boot). A static Linux VM that resets itself (port 0xCF9)
 * stays stopped; restarting one needs the images from outside any VM
 * (a DM-launched VM is reloaded by its device model). */
int x86_vm_boot_prepare(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    /* XL-022: a VM whose passthrough table cannot be honoured stays down.
     * The check reads the static table, so m->config must be its entry. */
    int pt = cfg != &vm_configs[m->id] ? PCI_PT_ENODEV :
             pci_pt_check(vm_configs, (u32)NR_VMS, m->id, pci_pdevs, pci_n_pdevs);

    if (pt != 0) {
        printk("[hv] %s: VM%u: passthrough table refused (%d)\n", x86_virt_name,
               (unsigned)m->id, pt);
        return -1;
    }
    for (u32 k = 0; k < X86_PT_MAX; k++)
        for (u32 i = 0; i < pci_n_pdevs; i++)
            if (cfg->arch.pt[k].bdf != 0U && pci_pdevs[i].bdf == cfg->arch.pt[k].bdf)
                pci_pt_log(&pci_pdevs[i], m->id);
    if (cfg->load_order != VM_LOAD_STATIC || cfg->arch.bootinfo_ipa == 0U)
        return 0;
    /* shortcut: one command line for every Linux VM; move it into
     * vm_config_arch when two VMs differ. */
    const struct x86_boot_cfg bc = {
        .ram_size = cfg->mem_size, .bzimage_gpa = X86_BOOT_BZIMAGE_GPA,
        .initrd_gpa = X86_BOOT_INITRD_GPA, .initrd_size = X86_BOOT_INITRD_MAX,
        .ncpus = VCPUS_PER_VM, .tsc_khz = cpu_arch_timer_freq() / 1000U, .vm_id = m->id,
        .upcall_gsi = cfg->upcall_irq,
        .cmdline = X86_BOOT_LINUX_CMDLINE,
    };
    int b = cfg->mem_base != 0U || cfg->entry != X86_BOOT_KERNEL_GPA ||
            cfg->arch.bootinfo_ipa != X86_BOOT_PARAMS_GPA ? -4 :
            x86_boot_build((u8 *)cfg->ram_pa, &bc);

    if (b != 0) {
        printk("[hv] %s: VM%u: no Linux to boot (%d)\n", x86_virt_name, (unsigned)m->id, b);
        return -1;
    }
    return 0;
}

/* The reset control register (the FADT's RESET_REG): a write with RST_CPU
 * (bit 2) stops the whole VM and tells the Service VM, as arm64's PSCI
 * SYSTEM_RESET does. Reads 0; other writes are dropped. On the writing
 * vCPU's own exit, so its run loop sees it OFF next. */
static int reset_port(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;

    if (!acc->is_write) {
        acc->data = 0;
    } else if (acc->data & 4U) {
        printk("[hv] %s: VM%u reset (port 0xcf9) - stopping all vCPUs\n", x86_virt_name,
               (unsigned)m->id);
        vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    }
    return 0;
}

/* The sleep control register (the FADT's SLEEP_CONTROL_REG, DM-014/AMD):
 * SLP_EN (bit 5) with SLP_TYP 5, the DSDT's \_S5, powers the VM off as
 * PSCI SYSTEM_OFF does on arm64. The status register next to it reads 0;
 * other writes are dropped. */
static int sleep_port(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;

    if (!acc->is_write) {
        acc->data = 0;
    } else if (acc->addr == X86_BOOT_SLEEP_PORT && (acc->data & 0x20U) &&
               ((acc->data >> 2) & 7U) == 5U) {
        printk("[hv] %s: VM%u power-off (S5) - stopping all vCPUs\n", x86_virt_name,
               (unsigned)m->id);
        vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);
    }
    return 0;
}

int x86_vm_pt_assign(struct vm *m)
{
    const struct vm_config *cfg = m->config;

    for (u32 k = 0; k < X86_PT_MAX; k++) {
        u16 bdf = cfg->arch.pt[k].bdf;

        if (bdf == 0U)
            continue;
        if (iommu_assign(m, bdf) != 0) {
            printk("[hv] %s: VM%u: device 0x%x not assigned (no IOMMU, or the IOMMU refused)\n",
                   x86_virt_name, (unsigned)m->id, (unsigned)bdf);
            iommu_vm_release(m);
            return -1;
        }
    }
    return 0;
}

/* Each VM's I/O APIC on its MMIO bus (the vLAPIC is per vCPU: the stage-2
 * fault path takes its page itself), its reset port and its sleep ports. */
void vm_arch_devices_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (mmio_bus_register(&vm[i], VIOAPIC_GPA, VIOAPIC_SIZE, x86_ioapic_mmio, &vm[i]) != 0 ||
            pio_bus_register(&vm[i], 0xCF9U, 1U, reset_port, &vm[i]) != 0 ||
            pio_bus_register(&vm[i], X86_BOOT_SLEEP_PORT, 2U, sleep_port, &vm[i]) != 0)
            printk("[hv] BUG: VM%u: no room for the I/O APIC or the reset / sleep ports\n", (unsigned)i);
#ifdef CONFIG_X86_MMIO_TESTDEV
    x86_mmio_testdev_init();                            /* test-only (HV-053) */
#endif
#ifdef CONFIG_X86_PT_TEST
    x86_pt_dma_test();                                  /* test-only (HV-028/AMD) */
#endif
}

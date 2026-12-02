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
#include "ioapic.h"
#include "x86.h"
#include <ptdev.h>
#include <iommu.h>
#include <hypercall.h>
#include <vm_mem.h>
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

/* HV-027: each VM's view of its passed-through functions, and its
 * configuration address latch (0xCF8).
 * shortcut: set when the VM is created, not by vm_reset -- a guest reset
 * between a BAR's sizing write and its restore boots to a BAR reading its
 * size mask once. Clear them on reset when a static VM with a device is
 * reset in use (vm_reset has no arch hook for the VM yet). */
static struct pci_vdev vdevs[NR_VMS][X86_PT_MAX];
static u32 cf8[NR_VMS];

/* A device's memory BARs into the VM's NPT, GPA = HPA, uncached; the BARs
 * cannot move (pci_vdev_write), and pci_pt_check kept them off the VM's
 * RAM, device windows and APIC pages. Torn down with the NPT. */
static int map_bars(struct vm *m, const struct pci_pdev *p)
{
    for (u32 b = 0; b < 6U; b++) {
        const struct pci_bar *r = &p->bar[b];

        if (!r->io && r->size != 0U &&
            vm_arch_mem_region(m, HC_MEM_OP_MAP, r->base, r->base, r->size,
                               VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE) != 0)
            return -1;
    }
    return 0;
}

/* Called last in vm_arch_create: DMA isolation before anything else
 * (ADR-0043), then the BARs, the configuration space and the INTx line. */
int x86_vm_pt_assign(struct vm *m)
{
    const struct vm_config *cfg = m->config;

    cf8[m->id] = 0;
    for (u32 k = 0; k < X86_PT_MAX; k++) {
        u16 bdf = cfg->arch.pt[k].bdf;
        const struct pci_pdev *p = NULL;

        vdevs[m->id][k] = (struct pci_vdev){ 0 };
        if (bdf == 0U)
            continue;
        for (u32 i = 0; i < pci_n_pdevs; i++)
            if (pci_pdevs[i].bdf == bdf)
                p = &pci_pdevs[i];
        if (iommu_assign(m, bdf) != 0) {
            printk("[hv] %s: VM%u: device 0x%x not assigned (no IOMMU, or the IOMMU refused)\n",
                   x86_virt_name, (unsigned)m->id, (unsigned)bdf);
            iommu_vm_release(m);
            return -1;
        }
        if (p == NULL || map_bars(m, p) != 0) {
            printk("[hv] %s: VM%u: device 0x%x: its BARs not mapped\n", x86_virt_name,
                   (unsigned)m->id, (unsigned)bdf);
            iommu_vm_release(m);
            return -1;
        }
        /* The bindings made so far are vm_arch_destroy's to undo. */
        if (cfg->arch.pt[k].host_gsi != 0U &&
            ptdev_assign(m, cfg->arch.pt[k].host_gsi, cfg->arch.pt[k].gsi, true) != 0) {
            printk("[hv] %s: VM%u: device 0x%x: GSI %u not bound to pin %u\n", x86_virt_name,
                   (unsigned)m->id, (unsigned)bdf, (unsigned)cfg->arch.pt[k].host_gsi,
                   (unsigned)cfg->arch.pt[k].gsi);
            iommu_vm_release(m);
            return -1;
        }
        vdevs[m->id][k].p = p;
    }
    return 0;
}

void x86_vm_pt_release(struct vm *m)
{
    if (m->config == NULL)
        return;
    for (u32 k = 0; k < X86_PT_MAX; k++)
        if (m->config->arch.pt[k].host_gsi != 0U)
            (void)ptdev_release(m, m->config->arch.pt[k].host_gsi);    /* -1: never bound */
}

/* HV-019/AMD: a passed-through PCI INTx -- level, active low -- goes to
 * the pCPU of the VM's vCPU0; edge sources are not offered, nor the ISA
 * GSIs 0-15 (edge, active high: COM1's among them). Masked from its
 * arrival (lapic.c) until the guest EOIs the line. */
int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)virt;
    return level && phys >= 16U ? x86_ioapic_route(phys, x86_apic_id[m->config->vcpu_pcpu[0]]) : -1;
}

void vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)virt;
    x86_ioapic_mask(phys, true);
}

void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m;
    x86_ioapic_mask(phys, false);
}

/* Configuration mechanism one for a VM with passthrough devices: the
 * 0xCF8 latch (dword accesses only) and the 0xCFC-0xCFF data window. Its
 * own functions go through pci_vdev; every other one reads as absent.
 * 0xCF9 stays the reset port, registered before this. */
static int cfg_port(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;
    u32 latch = cf8[m->id], off = (latch & 0xFCU) | (u32)(acc->offset & 3U);
    struct pci_vdev *d = NULL;

    if (acc->offset == 0U && acc->size == 4U) {
        if (acc->is_write)
            cf8[m->id] = (u32)acc->data;
        else
            acc->data = latch;
        return 0;
    }
    /* Bits 30:24 set (AMD's extended-register selector, reserved): absent. */
    for (u32 k = 0; acc->offset >= 4U && (latch & 0xFF000000U) == 0x80000000U && k < X86_PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL && vdevs[m->id][k].p->bdf == (u16)(latch >> 8))
            d = &vdevs[m->id][k];
    /* The bus keeps an access inside 0xCFC-0xCFF; pci_vdev also wants it
     * naturally aligned. */
    if (d == NULL || (off & (acc->size - 1U)) != 0U) {
        if (!acc->is_write)
            acc->data = ~0ULL;
    } else if (acc->is_write) {
        pci_vdev_write(d, off, acc->size, (u32)acc->data);
    } else {
        acc->data = pci_vdev_read(d, off, acc->size);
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
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        for (u32 k = 0; k < X86_PT_MAX; k++)
            if (vm_configs[i].arch.pt[k].bdf != 0U) {
                if (pio_bus_register(&vm[i], 0xCF8U, 8U, cfg_port, &vm[i]) != 0)
                    printk("[hv] BUG: VM%u: no room for the PCI configuration ports\n", (unsigned)i);
                break;
            }
#ifdef CONFIG_X86_MMIO_TESTDEV
    x86_mmio_testdev_init();                            /* test-only (HV-053) */
#endif
#ifdef CONFIG_X86_PT_TEST
    x86_pt_dma_test();                                  /* test-only (HV-028/AMD) */
    x86_pt_irq_test();                                  /* test-only (HV-019/AMD) */
#endif
}

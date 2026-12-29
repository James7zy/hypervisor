/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * A VM's x86 platform: a static Linux VM's boot layout, the reset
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
#include <vwdt.h>
#include "../guest/x86_boot.h"
#ifdef CONFIG_X86_MMIO_TESTDEV
#include "mmio_testdev.h"
#endif
#ifdef CONFIG_X86_PT_TEST
#include "pt_dma_test.h"
#endif

_Static_assert(X86_BOOT_GSI_MAX == VIOAPIC_PINS, "the DSDT's GSIs are the vIOAPIC's pins");

/* A Linux VM: lay out its boot from the images QEMU's loader
 * staged in its RAM, through this pCPU's window.
 * shortcut: vm_reset does not rebuild, and a VM re-created after
 * hc_vm_destroy rebuilds from RAM its last run wrote (bounded, it only
 * spoils its own boot). A static Linux VM that resets itself (port 0xCF9)
 * is rebooted by vm_restart, which puts the images back first;
 * a DM-launched VM is reloaded by its device model. */
int x86_vm_boot_prepare(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    /* a VM whose passthrough table cannot be honoured stays down.
     * The check reads the static table: m->config is its entry, or a
     * post-launched VM's copy of it, the same table (vm_lifecycle.c). */
    int pt = pci_pt_check(vm_configs, (u32)NR_VMS, m->id, pci_pdevs, pci_n_pdevs);

    if (pt != 0) {
        printk("[hv] %s: VM%u: passthrough table refused (%d)\n", x86_virt_name,
               (unsigned)m->id, pt);
        return -1;
    }
    for (u32 k = 0; k < X86_PT_MAX; k++)
        for (u32 i = 0; i < pci_n_pdevs; i++)
            if (cfg->arch.pt[k].bdf != 0U && pci_pdevs[i].bdf == cfg->arch.pt[k].bdf)
                pci_pt_log("x86:", &pci_pdevs[i], m->id);
    if (cfg->load_order != VM_LOAD_STATIC || cfg->arch.bootinfo_ipa == 0U)
        return 0;
    /* shortcut: one command line for every Linux VM; move it into
     * vm_config_arch when two VMs differ. */
    struct x86_boot_cfg bc = {
        .ram_size = cfg->mem_size, .bzimage_gpa = X86_BOOT_BZIMAGE_GPA,
        .initrd_gpa = X86_BOOT_INITRD_GPA, .initrd_size = X86_BOOT_INITRD_MAX,
        .ncpus = (u32)m->config->nr_vcpus, .tsc_khz = cpu_arch_timer_freq() / 1000U, .vm_id = m->id,
        .upcall_gsi = cfg->upcall_irq,
        .cmdline = X86_BOOT_LINUX_CMDLINE,
    };
    /* a VM with the watchdog has PCI0 and probes it (cfg_port, and
     * from 0x100 up ecam_mmio); its other slots read as absent. */
    if (cfg->vwdt_base != 0U) {
        bc.pci_mmio_base = X86_BOOT_PCI_MMIO;
        bc.pci_mmio_size = X86_BOOT_PCI_MMIO_END - X86_BOOT_PCI_MMIO;
        bc.ecam_gpa = X86_BOOT_ECAM_GPA;
        bc.cmdline = X86_BOOT_PCI_CMDLINE;
    }
    int b = -4;

    if (cfg->mem_base == 0U && cfg->entry == X86_BOOT_KERNEL_GPA &&
        cfg->arch.bootinfo_ipa == X86_BOOT_PARAMS_GPA) {
        u8 *ram = cpu_arch_map_ram(cfg->ram_pa, cfg->mem_size);

        b = ram == NULL ? -5 : x86_boot_build(ram, &bc);
        if (ram != NULL)
            cpu_arch_unmap_ram(ram, cfg->mem_size);
    }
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

/* The sleep control register (the FADT's SLEEP_CONTROL_REG):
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
        x86_ipi_print();
        printk("[hv] %s: VM%u power-off (S5) - stopping all vCPUs\n", x86_virt_name,
               (unsigned)m->id);
        vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);
    }
    return 0;
}

/* each VM's view of its passed-through functions, and its
 * configuration address latch (0xCF8). Set when the VM is created; a
 * device assigned at run time takes a free slot; vm_reset clears
 * the sizing state (vm_arch_dev_quiesce). */
static struct pci_vdev vdevs[NR_VMS][X86_PT_MAX];
static u32 cf8[NR_VMS];
/* the host BDF of each MSI slot's function (vm_arch_msi_bind) */
static u16 msi_host[X86_MSI_VECS];

/* where `m` sees `p` (pci_pt_vbdf), or -1: another of its functions, in
 * any slot but k, is seen there, or m's watchdog's slot. A lent VF goes to
 * a slot `m` has free, as on arm64 (pci_pt_vbdf_free), past the ones
 * cfg_port answers first: 0, a DM-launched VM's host bridge, and the
 * watchdog's. */
static int vbdf_free(const struct vm *m, u32 k, const struct pci_pdev *p)
{
    bool wdt = m->config->vwdt_base != 0U;
    int v = pci_pt_vbdf_free(vdevs[m->id], X86_PT_MAX, p,
                             1U | (wdt ? 1U << X86_BOOT_WDT_SLOT : 0U));

    if (p->vf != 0U)
        return v;
    /* the watchdog's slot (cfg_port answers it first): not seen there */
    if (wdt && (v >> 3) == X86_BOOT_WDT_SLOT)
        return -1;
    for (u32 i = 0; i < X86_PT_MAX; i++)
        if (i != k && vdevs[m->id][i].p != NULL && vdevs[m->id][i].vbdf == v)
            return -1;
    return v;
}

/* p is in slot k of m now: seen at v. */
static void seen_at(struct vm *m, u32 k, const struct pci_pdev *p, int v)
{
    vdevs[m->id][k].vbdf = (u16)v;                  /* m is not running yet */
    pci_pt_log("x86:", p, m->id);
    if (v != p->bdf)
        printk("x86:   seen by VM%u at 0:%x.%u\n", (unsigned)m->id, (unsigned)((v >> 3) & 0x1F),
               (unsigned)(v & 7));
}

/* A VM sees configuration space (the ports are claimed at boot) only if its
 * static configuration passes something through. */
static bool pt_capable(const struct vm_config *c)
{
    for (u32 k = 0; k < X86_PT_MAX; k++)
        if (c->arch.pt[k].bdf != 0U)
            return true;
    return false;
}

/* Decoding and bus mastering off, INTx disabled, MSI / MSI-X off and their
 * bindings gone, then the function reset (pci_vdev_quiesce): no DMA, no
 * interrupt, nothing the last guest set up survives into the next one. */
static void quiet(const struct vm *m, struct pci_vdev *d)
{
    const struct pci_pdev *p = d->p;

    pci_vdev_quiesce(d);
    printk("[hv] %s: VM%u: PCI %x:%x.%u quiesced\n", x86_virt_name, (unsigned)m->id,
           (unsigned)(p->bdf >> 8), (unsigned)((p->bdf >> 3) & 0x1FU), (unsigned)(p->bdf & 7U));
}

/* vm.h: a host function that no static table names, to a VM
 * that sees configuration space, behind the IOMMU -- the steps
 * x86_vm_pt_assign takes for a static one, in a free slot. A
 * DM-launched VM too. Its function sits on the VM's bus 0 (vbdf_free: a
 * VF in a slot the VM has free), BARs GPA = HPA, and cfg_port answers for it ahead of the DM, so it keeps
 * working when the DM is gone (a real-time VM is never forwarded at all);
 * the DM keeps that slot free. Its domain stays empty (iommu.c).
 * A VF is lent out of its PF's VM (pci_vf_lend) while it is on, as on
 * arm64 (pt_pci_dev_assign): that VM sees it no more, and gets it back at
 * deassign or when `m` is destroyed (x86_vm_pt_release). Not to the PF's
 * own VM: its view has the VF already, read-only. */
int vm_arch_dev_assign(struct vm *m, u64 dev)
{
    int rc = dev > 0xFFFFU ? PCI_PT_ENODEV :
             pci_pt_dyn_check(vm_configs, (u32)NR_VMS, m->id, pci_pdevs, pci_n_pdevs, (u16)dev);
    /* The ports are claimed (vm_arch_devices_init) and the domain known. */
    bool cfg = m->config->load_order == VM_LOAD_POST_LAUNCHED ||
               (m->config == &vm_configs[m->id] && pt_capable(m->config));
    const struct pci_pdev *p = NULL;
    u32 k = 0;
    int v;

    if (rc == PCI_PT_ENODEV || rc == PCI_PT_EHYP || rc == PCI_PT_ETAKEN)
        return rc == PCI_PT_ENODEV ? VM_DEV_ENODEV : rc == PCI_PT_EHYP ? VM_DEV_EPERM : VM_DEV_EBUSY;
    if (rc != 0 || !cfg || !iommu_arch_present())
        return VM_DEV_EINVAL;
    for (u32 i = 0; i < pci_n_pdevs; i++)
        if (pci_pdevs[i].bdf == (u16)dev)
            p = &pci_pdevs[i];
    for (u32 i = 0; p->vf != 0U && i < X86_PT_MAX; i++)
        if (vdevs[m->id][i].p != NULL && vdevs[m->id][i].p->bdf == pci_sriovs[p->vf - 1U].pf)
            return VM_DEV_EPERM;
    while (k < X86_PT_MAX && vdevs[m->id][k].p != NULL)
        k++;
    if (k == X86_PT_MAX || (v = vbdf_free(m, k, p)) < 0)
        return VM_DEV_EBUSY;                    /* no slot, or its view taken */
    if (p->vf != 0U && pci_vf_lend(p, true) != 0)
        return VM_DEV_EBUSY;                    /* off, lent already, its PF not in D0 */
    if (p->bdf != (u16)dev) {                   /* turned off and on again since: */
        (void)pci_vf_lend(p, false);            /* the record is another RID's now */
        return VM_DEV_EBUSY;
    }
    if (iommu_assign(m, (u32)dev) != 0) {
        rc = VM_DEV_EBUSY;                      /* held */
    } else if (pci_vdev_assign(&vdevs[m->id][k], m, p) != 0) {
        (void)iommu_release(m, (u32)dev);
        rc = VM_DEV_EBUSY;
    }
    if (rc != 0) {
        if (p->vf != 0U)
            (void)pci_vf_lend(p, false);
        return rc;
    }
    seen_at(m, k, p, v);
    return 0;
}

/* refused: x86's DM wires a bus-0 function's INTx itself (its
 * guest_pt_intx); one behind a root port goes on MSI only. */
int vm_arch_dev_intx(struct vm *m, u64 dev)
{
    (void)m;
    (void)dev;
    return VM_DEV_EINVAL;
}

/* Only a run-time assignment is undone: a static table's device stays. */
int vm_arch_dev_deassign(struct vm *m, u64 dev)
{
    for (u32 k = 0; k < X86_PT_MAX; k++) {
        struct pci_vdev *d = &vdevs[m->id][k];

        const struct pci_pdev *p = d->p;

        if (p == NULL || p->bdf != dev || m->config->arch.pt[k].bdf == dev)
            continue;
        quiet(m, d);
        pci_vdev_release(d);
        (void)iommu_release(m, (u32)dev);
        if (p->vf != 0U)
            (void)pci_vf_lend(p, false);
        return 0;
    }
    return VM_DEV_ENODEV;
}

/* vendor.h. A lent VF goes back to its PF's VM, quiet and blocked first
 * (arm64's pt_pci_vm_release); its NPT is gone already, so only its traps
 * are dropped. The other functions stay for vm_arch_dev_quiesce. */
void x86_vm_pt_release(struct vm *m)
{
    for (u32 k = 0; k < X86_PT_MAX; k++) {
        struct pci_vdev *d = &vdevs[m->id][k];
        const struct pci_pdev *p = d->p;

        if (p == NULL || p->vf == 0U)
            continue;
        quiet(m, d);
        (void)iommu_release(m, p->bdf);
        pci_vdev_drop(d);
        (void)pci_vf_lend(p, false);
    }
}

/* No firmware keeps state for a guest here. */
void vm_arch_reset(struct vm *m)
{
    (void)m;
}

/* no PMU passthrough on x86 yet */
bool vm_arch_pmu_ok(void)
{
    return false;
}

/* no TEE on x86: a TEE client is refused */
int vm_arch_tee(struct vm *m, bool on)
{
    (void)m;
    return on ? VM_LC_EINVAL : VM_LC_OK;
}

bool vm_tee_client(const struct vm *m)
{
    (void)m;
    return false;
}

void vm_arch_dev_quiesce(struct vm *m)
{
    cf8[m->id] = 0;
    for (u32 k = 0; k < X86_PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL)
            quiet(m, &vdevs[m->id][k]);
}

/* A failed create undoes what x86_vm_pt_assign did so far; a destroy is
 * vm_destroy's (iommu_vm_release, ptdev_release_vm). The BAR mappings go
 * with the NPT. */
static void pt_undo(struct vm *m)
{
    iommu_vm_release(m);
    ptdev_release_vm(m);
}

/* Called last in vm_arch_create: DMA isolation before anything else
 * (ADR-0043), then the BARs, the configuration space and the INTx line. */
int x86_vm_pt_assign(struct vm *m)
{
    const struct vm_config *cfg = m->config;

    cf8[m->id] = 0;
    for (u32 k = 0; k < X86_PT_MAX; k++)
        pci_vdev_drop(&vdevs[m->id][k]);        /* what the last destroy left */
    for (u32 k = 0; k < X86_PT_MAX; k++) {
        u16 bdf = cfg->arch.pt[k].bdf;
        const struct pci_pdev *p = NULL;
        int v = 0;

        if (bdf == 0U)
            continue;
        for (u32 i = 0; i < pci_n_pdevs; i++)
            if (pci_pdevs[i].bdf == bdf)
                p = &pci_pdevs[i];
        if (p != NULL && (v = vbdf_free(m, k, p)) < 0) {
            printk("[hv] %s: VM%u: device 0x%x not assigned: another is seen at its slot\n",
                   x86_virt_name, (unsigned)m->id, (unsigned)bdf);
            pt_undo(m);
            return -1;
        }
        if (iommu_assign(m, bdf) != 0) {
            printk("[hv] %s: VM%u: device 0x%x not assigned (no IOMMU, or the IOMMU refused)\n",
                   x86_virt_name, (unsigned)m->id, (unsigned)bdf);
            pt_undo(m);
            return -1;
        }
        if (p == NULL || pci_vdev_assign(&vdevs[m->id][k], m, p) != 0) {
            printk("[hv] %s: VM%u: device 0x%x: its BARs not mapped\n", x86_virt_name,
                   (unsigned)m->id, (unsigned)bdf);
            pt_undo(m);
            return -1;
        }
        vdevs[m->id][k].vbdf = (u16)v;
        if (cfg->arch.pt[k].host_gsi != 0U &&
            ptdev_assign(m, cfg->arch.pt[k].host_gsi, cfg->arch.pt[k].gsi, true) != 0) {
            printk("[hv] %s: VM%u: device 0x%x: GSI %u not bound to pin %u\n", x86_virt_name,
                   (unsigned)m->id, (unsigned)bdf, (unsigned)cfg->arch.pt[k].host_gsi,
                   (unsigned)cfg->arch.pt[k].gsi);
            pt_undo(m);
            return -1;
        }
    }
    return 0;
}

/* a passed-through PCI INTx -- level, active low -- goes to
 * the pCPU of the VM's vCPU0, then to that of the last EOI; edge sources are not offered, nor the ISA
 * GSIs 0-15 (edge, active high: COM1's among them). Masked from its
 * arrival (lapic.c) until the guest EOIs the line. */
int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)virt;
    return level && phys >= 16U ? x86_ioapic_route(phys, x86_apic_id[m->config->vcpu_pcpu[0]]) : -1;
}

/* nothing outlives it: the guest's EOI finds the binding by (VM, line) */
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)virt;
    x86_ioapic_mask(phys, true);
    return false;
}

void vm_arch_ptdev_settle(struct vm *m, u32 gen)
{
    (void)m; (void)gen;
}

/* Called on the EOI's pCPU. A line still high interrupts at once: there, in
 * the time of the vCPU that ended it. A sibling that ends it again and again
 * would else take the time of whoever runs on vCPU0's pCPU. */
void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m;
    x86_ioapic_unmask_to(phys, x86_apic_id[current_vcpu_id()]);
}

/* ADR-0044: slot k is host vector X86_VEC_MSI + k on the pCPU of
 * the message's destination vCPU (x86_msi_pcpu), through the vendor's
 * remapping entry; x86_irq hands it to ptdev_msi_irq, which injects the
 * guest's message as it then stands. A message the vLAPICs would not take
 * is refused (its vector stays masked). */
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    int pcpu = x86_msi_pcpu(m, addr, data);
    const struct pci_vdev *d = NULL;

    /* `bdf` is where m sees it; the IOMMU knows the host's */
    for (u32 i = 0; i < X86_PT_MAX; i++)
        if (vdevs[m->id][i].p != NULL && vdevs[m->id][i].vbdf == bdf)
            d = &vdevs[m->id][i];
    if (pcpu < 0 || k >= X86_MSI_VECS || d == NULL)
        return -1;
    msi_host[k] = d->p->bdf;
    return x86_iommu_msi(d->p->bdf, idx, k, x86_apic_id[pcpu], X86_VEC_MSI + k, paddr, pdata);
}

void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k)
{
    (void)bdf;
    if (k < X86_MSI_VECS)
        x86_iommu_msi_clear(msi_host[k], idx, k);
}

/* ponytail: nothing is held: a device's MSIs may take the time of another VM
 * on the pCPU they go to. A bound needs the TPR or posted interrupts. */
u32 vm_arch_msi_settle(struct vm *m, u64 slots)
{
    (void)m; (void)slots;
    return 0U;
}

/* x86 MSIs are interrupt requests (0xFEExxxxx), remapped, never DMA. */
bool iommu_arch_msi_window(u64 *iova, u64 *pa)
{
    (void)iova; (void)pa;
    return false;
}

/* Register `off` (below 0x1000) of the function `m` sees at `vbdf`, for
 * cfg_port and ecam_mmio (arm64's ecam_access): its own functions through
 * pci_vdev, the VFs a PF of them has on read-only (pci_vdev_vf), the
 * watchdog through vwdt (below 0x100; above, none). -1: no function
 * there. An unaligned or 8-byte access reads all ones, its write dropped. */
static int cfg_access(struct vm *m, u16 vbdf, u32 off, struct mmio_access *acc)
{
    bool wdt = m->config->vwdt_base != 0U && vbdf == PCI_BDF(0, X86_BOOT_WDT_SLOT, 0);
    struct pci_vdev *d = NULL;
    const struct pci_pdev *vf = NULL;

    for (u32 k = 0; k < X86_PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL && vdevs[m->id][k].vbdf == vbdf)
            d = &vdevs[m->id][k];
    for (u32 k = 0; k < X86_PT_MAX && d == NULL && vf == NULL && !wdt; k++)
        vf = pci_vdev_vf(&vdevs[m->id][k], vbdf);
    if (d == NULL && vf == NULL && !wdt)
        return -1;
    if (acc->size > 4U || (off & (acc->size - 1U)) != 0U || (wdt && off >= 0x100U)) {
        if (!acc->is_write)
            acc->data = ~0ULL;
    } else if (vf != NULL) {
        if (!acc->is_write)
            acc->data = pci_vdev_vf_read(vf, off, acc->size);
    } else if (acc->is_write) {
        if (wdt)
            vwdt_cfg_write(m, off, acc->size, (u32)acc->data);
        else
            pci_vdev_write(d, off, acc->size, (u32)acc->data);
    } else {
        acc->data = wdt ? vwdt_cfg_read(m, off, acc->size) : pci_vdev_read(d, off, acc->size);
    }
    return 0;
}

/* Configuration mechanism one for a VM with passthrough devices or the
 * watchdog, and for every DM-launched VM (one may be given a
 * function at run time): the 0xCF8 latch (dword accesses only) and the
 * 0xCFC-0xCFF data window, through cfg_access; no function there fails,
 * which x86_exit_pio turns into the
 * device model's io_req for a VM that has one (its PCI bus),
 * an absent function otherwise. A latch write goes on to the device model
 * too, so both hold it. 0xCF9 stays the reset port, registered before this. */
static int cfg_port(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;
    u32 latch = cf8[m->id], off = (latch & 0xFCU) | (u32)(acc->offset & 3U);
    /* Bits 30:24 set (AMD's extended-register selector, reserved): absent. */
    bool on = acc->offset >= 4U && (latch & 0xFF000000U) == 0x80000000U;

    if (acc->offset == 0U && acc->size == 4U) {
        if (!acc->is_write) {
            acc->data = latch;
            return 0;
        }
        cf8[m->id] = (u32)acc->data;
        return -1;
    }
    return on ? cfg_access(m, (u16)(latch >> 8), off, acc) : -1;
}

/* A static Linux VM's ECAM window (X86_BOOT_ECAM_GPA, the MCFG's: bus 0),
 * every register of the functions cfg_port answers for; an empty slot
 * reads all ones and its write is dropped, as no device model sees it. */
static int ecam_mmio(struct mmio_access *acc, void *ctx)
{
    if (cfg_access(ctx, (u16)(acc->offset >> 12), (u32)acc->offset & 0xFFFU, acc) != 0 &&
        !acc->is_write)
        acc->data = ~0ULL;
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
        if ((pt_capable(&vm_configs[i]) || vm_configs[i].vwdt_base != 0U ||
             vm_configs[i].load_order == VM_LOAD_POST_LAUNCHED) &&
            pio_bus_register(&vm[i], 0xCF8U, 8U, cfg_port, &vm[i]) != 0)
            printk("[hv] BUG: VM%u: no room for the PCI configuration ports\n", (unsigned)i);
    /* the static Linux VMs x86_vm_boot_prepare gives PCI0 an MCFG */
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm_configs[i].vwdt_base != 0U && vm_configs[i].load_order == VM_LOAD_STATIC &&
            mmio_bus_register(&vm[i], X86_BOOT_ECAM_GPA, X86_BOOT_ECAM_SIZE, ecam_mmio, &vm[i]) != 0)
            printk("[hv] BUG: VM%u: no room for the PCI ECAM window\n", (unsigned)i);
#ifdef CONFIG_X86_MMIO_TESTDEV
    x86_mmio_testdev_init();                            /* test-only */
#endif
#ifdef CONFIG_X86_PT_TEST
    x86_pt_dma_test();                                  /* test-only */
    x86_pt_irq_test();                                  /* test-only */
#endif
}

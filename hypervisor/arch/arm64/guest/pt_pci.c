/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-037/ARM: PCI functions passed through to a VM on arm64, the way x86
 * does it (vm_x86.c): the function sits at its host BDF on the VM's bus,
 * its DMA goes through the SMMU (StreamID = BDF), its memory BARs are
 * mapped GPA = HPA, and its configuration space is <pci.h>'s pci_vdev
 * behind the VM's trapped ECAM window. The hypervisor placed the BARs
 * (pt_pci_init: no firmware), and they never move.
 */
#include <board.h>
#include <printk.h>
#include <iommu.h>
#include <io_req.h>
#include <mmio.h>
#include <pci.h>
#include <vm.h>
#include <vm_config.h>
#include <vm_mem.h>
#include <hypercall.h>
#include "pt_pci.h"

#define PT_MAX 2U       /* vm_config_arch.pt_bdf[] */
_Static_assert(sizeof(((struct vm_config_arch *)0)->pt_bdf) == PT_MAX * sizeof(u32),
               "pt_bdf[] has PT_MAX entries");
/* GPA = HPA: the BAR window and the ECAM lie above every page the
 * hypervisor serves (GIC, vuart, vwdt, io_req) and below every VM's RAM,
 * so neither can land on them. Device windows are checked per function. */
_Static_assert(BOARD_PCIE_MMIO >= BOARD_IO_REQ_IPA + NR_VMS * IO_REQ_PAGE_SIZE &&
               BOARD_PCIE_MMIO + BOARD_PCIE_MMIO_SIZE <= BOARD_PCIE_ECAM &&
               BOARD_PCIE_ECAM + BOARD_PCIE_ECAM_SIZE <= BOARD_LINUX_RAM_IPA,
               "the PCIe windows overlap what the hypervisor or a VM's RAM uses");

/* Each VM's view of its functions; set by vm_arch_create. */
static struct pci_vdev vdevs[NR_VMS][PT_MAX];

static bool overlaps(u64 a, u64 alen, u64 b, u64 blen)
{
    return alen != 0U && blen != 0U && a < b + blen && b < a + alen;
}

/* Some VM's device window covers part of [b, b + n): its owner would
 * reach the function's registers raw, past pci_vdev or the BAR owner. */
static bool windowed(u64 b, u64 n)
{
    for (u32 v = 0; v < (u32)NR_VMS; v++)
        for (u32 w = 0; w < VM_MAX_DEV_WIN; w++)
            if (overlaps(b, n, vm_configs[v].dev_win[w].base, vm_configs[v].dev_win[w].size))
                return true;
    return false;
}

/* 0, or why `p` cannot be passed through (PCI_PT_E*). */
static int pt_check(const struct pci_pdev *p)
{
    if (pci_pt_hyp(p))
        return PCI_PT_EHYP;
    if (windowed(BOARD_PCIE_ECAM + ((u64)p->bdf << 12), 0x1000U))
        return PCI_PT_EOVERLAP;
    for (u32 b = 0; b < 6U; b++) {
        u64 base = p->bar[b].base, size = p->bar[b].size;

        if (p->bar[b].io || size == 0U)
            continue;
        if (base == 0U)
            return PCI_PT_EUNSET;
        /* shortcut: a BAR under 4 KB is refused, as on x86, though
         * pci_place_bars gave it a page of its own; map the whole page
         * when a board needs such a device. */
        if (((base | size) & 0xFFFU) != 0U)
            return PCI_PT_EPAGE;
        if (windowed(base, size))
            return PCI_PT_EOVERLAP;
    }
    return 0;
}

void pt_pci_init(void)
{
    pci_scan();
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    printk("[hv] PCI: %u devices, BARs placed from 0x%lx\n", (unsigned)pci_n_pdevs,
           (unsigned long)BOARD_PCIE_MMIO);
}

/* DMA isolation first (ADR-0043), then the BARs, then the configuration
 * space. A function some other VM holds is refused by iommu_assign. */
int pt_pci_vm_assign(struct vm *m)
{
    const u32 *bdf = m->config->arch.pt_bdf;

    for (u32 k = 0; k < PT_MAX; k++)
        vdevs[m->id][k] = (struct pci_vdev){ 0 };
    for (u32 k = 0; k < PT_MAX && bdf[k] != 0U; k++) {
        const struct pci_pdev *p = NULL;
        int rc;

        for (u32 i = 0; i < pci_n_pdevs; i++)
            if (pci_pdevs[i].bdf == bdf[k])
                p = &pci_pdevs[i];
        rc = p == NULL ? PCI_PT_ENODEV : pt_check(p);
        if (rc != 0) {
            printk("[hv] VM%u: PCI 0x%x refused (%d)\n", (unsigned)m->id, (unsigned)bdf[k], rc);
            return -1;
        }
        if (iommu_assign(m, bdf[k]) != 0) {
            printk("[hv] VM%u: PCI 0x%x not assigned (no SMMU, or the SMMU refused)\n",
                   (unsigned)m->id, (unsigned)bdf[k]);
            return -1;
        }
        for (u32 b = 0; b < 6U; b++)
            if (!p->bar[b].io && p->bar[b].size != 0U &&
                vm_arch_mem_region(m, (u32)HC_MEM_OP_MAP, p->bar[b].base, p->bar[b].base,
                                   p->bar[b].size, VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE) != 0) {
                printk("[hv] VM%u: PCI 0x%x: its BARs not mapped\n", (unsigned)m->id,
                       (unsigned)bdf[k]);
                return -1;
            }
        vdevs[m->id][k].p = p;
        pci_pt_log("[hv]", p, m->id);
    }
    return 0;
}

/* A VM's ECAM window (ACRN's vpci_mmio_cfg_access): its own functions
 * through pci_vdev. Every other BDF, the extended space (0x100 and up),
 * an 8-byte or unaligned access reads all ones and its write is dropped,
 * as an empty slot or a function without extended space answers. */
static int ecam_access(struct mmio_access *acc, void *ctx)
{
    const struct vm *m = ctx;
    u32 off = (u32)acc->offset & 0xFFFU, size = acc->size;
    struct pci_vdev *d = NULL;

    for (u32 k = 0; k < PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL && vdevs[m->id][k].p->bdf == (u16)(acc->offset >> 12))
            d = &vdevs[m->id][k];
    if (d == NULL || off >= 0x100U || size > 4U || (off & (size - 1U)) != 0U) {
        if (!acc->is_write)
            acc->data = size >= 8U ? ~0ULL : (1ULL << (8U * size)) - 1U;
    } else if (acc->is_write) {
        pci_vdev_write(d, off, size, (u32)acc->data);
    } else {
        acc->data = pci_vdev_read(d, off, size);
    }
    return 0;
}

void pt_pci_devices_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm_configs[i].arch.pt_bdf[0] != 0U &&
            mmio_bus_register(&vm[i], BOARD_PCIE_ECAM, BOARD_PCIE_ECAM_SIZE, ecam_access,
                              &vm[i]) != 0)
            printk("[hv] BUG: VM%u: no room for the PCI ECAM window\n", (unsigned)i);
}

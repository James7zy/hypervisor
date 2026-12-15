/* SPDX-License-Identifier: BSD-3-Clause */
/* configuration mechanism one and the passthrough checks (see
 * pci.h); the enumeration is common/pci/pci.c. */
#include <types.h>
#include <spinlock.h>
#include <vm.h>
#include <vm_config.h>
#include "pci.h"
#include "x86.h"
#include "vioapic.h"

/* shortcut: interrupts stay on and BAR sizing takes the lock per access;
 * fine for the boot scan and for the passthrough exit handlers (interrupts masked,
 * one access at a time). An interrupt-context caller needs an irqsave
 * lock, and a run-time BAR probe one held across write-read-restore. */
static struct spinlock cfg_lock = SPINLOCK_INIT;

static u32 cfg_addr(u16 bdf, u32 off)
{
    return 0x80000000U | ((u32)bdf << 8) | (off & 0xFCU);
}

/* Offsets below 0x100 only (mechanism one); size 1, 2 or 4, naturally
 * aligned (the caller checks). */
u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    u16 port = (u16)(0xCFCU + (off & 3U));
    u32 v;

    spin_lock(&cfg_lock);
    outl(0xCF8, cfg_addr(bdf, off));
    v = size == 1U ? inb(port) : size == 2U ? inw(port) : inl(port);
    spin_unlock(&cfg_lock);
    return v;
}

void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    u16 port = (u16)(0xCFCU + (off & 3U));

    spin_lock(&cfg_lock);
    outl(0xCF8, cfg_addr(bdf, off));
    if (size == 1U)
        outb(port, (u8)val);
    else if (size == 2U)
        outw(port, (u16)val);
    else
        outl(port, val);
    spin_unlock(&cfg_lock);
}

static bool overlaps(u64 a, u64 alen, u64 b, u64 blen)
{
    return alen != 0U && blen != 0U && a < b + blen && b < a + alen;
}

/* Can `bdf` go to VM `id`? Slot `k` of its static table names it, or
 * X86_PT_MAX for a run-time assignment: then no static table at
 * all may name it -- a configured device is not moved at run time. */
static int pt_one(const struct vm_config *cfgs, u32 nvms, u32 id, u32 k, u16 bdf,
                  const struct pci_pdev *devs, u32 ndev)
{
    const struct vm_config *c = &cfgs[id];
    const struct pci_pdev *p = NULL;
    u32 lo, hi;

    for (u32 i = 0; i < ndev; i++)
        if (devs[i].bdf == bdf)
            p = &devs[i];
    if (p == NULL)
        return PCI_PT_ENODEV;
    if (pci_pt_hyp(p))
        return PCI_PT_EHYP;
    /* shortcut: the Bus Master of the ports above is left as the firmware
     * set it (QEMU's DMA ignores a bridge's); turn it on when a board's
     * firmware leaves a root port's off. */
    if (!pci_pt_upstream_ok(p))
        return PCI_PT_ETOPO;
    /* Its isolation group must be itself: x86 gives the IOMMU one
     * requester, and below a switch without ACS a peer's BAR is reached
     * past it. shortcut: such a switch's functions are refused, not
     * assigned as a group (arm64's iommu_assign_group); do that when an
     * x86 board puts a device there. */
    pci_pt_group(p, &lo, &hi);
    if (lo != hi)
        return PCI_PT_ETOPO;
    for (u32 v = 0; v < nvms; v++)
        for (u32 j = 0; j < X86_PT_MAX; j++)
            if ((v != id || j != k) && bdf != 0U && cfgs[v].arch.pt[j].bdf == bdf)   /* 0: empty */
                return PCI_PT_ETAKEN;
    /* A static table cannot place a post-launched VM's device: its RAM is
     * not known at boot. A run-time one comes after the DM gave it
     * RAM, inside the window checked below. */
    if (c->load_order != VM_LOAD_STATIC && k != X86_PT_MAX)
        return PCI_PT_ELATE;
    for (u32 b = 0; b < 6U; b++) {
        u64 base = p->bar[b].base, size = p->bar[b].size;

        if (p->bar[b].io || size == 0U)
            continue;
        /* Never placed by the firmware: mapped GPA = HPA it would be
         * host memory from 0. */
        if (base == 0U)
            return PCI_PT_EUNSET;
        /* shortcut: the NPT maps whole pages, and another device's
         * registers may share a partial one: refused. Map it after
         * checking the page's other occupants when a board needs such
         * a device. */
        if (((base | size) & 0xFFFU) != 0U)
            return PCI_PT_EPAGE;
        if (overlaps(base, size, c->mem_base, c->mem_size) ||
            vlapic_overlaps(base, size) || vioapic_overlaps(base, size))
            return PCI_PT_EOVERLAP;
        for (u32 w = 0; w < VM_MAX_DEV_WIN; w++)
            if (overlaps(base, size, c->dev_win[w].base, c->dev_win[w].size))
                return PCI_PT_EOVERLAP;
        /* The HPA side (passthrough maps it as is): no static VM's backing
         * RAM, no other function's registers. */
        for (u32 v = 0; v < nvms; v++)
            if (cfgs[v].load_order == VM_LOAD_STATIC &&
                overlaps(base, size, cfgs[v].ram_pa, cfgs[v].mem_size))
                return PCI_PT_EOVERLAP;
        for (u32 i = 0; i < ndev; i++)
            for (u32 o = 0; o < 6U; o++)
                if (&devs[i] != p && !devs[i].bar[o].io &&
                    overlaps(base, size, devs[i].bar[o].base, devs[i].bar[o].size))
                    return PCI_PT_EOVERLAP;
    }
    return 0;
}

int pci_pt_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                 const struct pci_pdev *devs, u32 ndev)
{
    for (u32 k = 0; k < X86_PT_MAX; k++) {
        int rc = cfgs[id].arch.pt[k].bdf == 0U ? 0 :
                 pt_one(cfgs, nvms, id, k, cfgs[id].arch.pt[k].bdf, devs, ndev);

        if (rc != 0)
            return rc;
    }
    return 0;
}

int pci_pt_dyn_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                     const struct pci_pdev *devs, u32 ndev, u16 bdf)
{
    return pt_one(cfgs, nvms, id, X86_PT_MAX, bdf, devs, ndev);
}

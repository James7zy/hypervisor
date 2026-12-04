/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-022: host PCI enumeration and passthrough checks (see pci.h). */
#include <types.h>
#include <spinlock.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include "pci.h"
#include "x86.h"
#include "vioapic.h"

struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
u32 pci_n_pdevs;
static bool full;

/* shortcut: interrupts stay on and BAR sizing takes the lock per access;
 * fine for the boot scan and for HV-027's exit handlers (interrupts masked,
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

u64 pci_bar_size(u32 lo, u32 hi, bool is64, bool io)
{
    if (io) {
        /* A 16-bit decoder may read its upper half back as 0. */
        u32 m = lo & ~3U;

        return m == 0U ? 0U : (u64)(u32)(~(m | 0xFFFF0000U) + 1U);
    }
    if ((lo & ~0xFU) == 0U && (!is64 || hi == 0U))
        return 0;
    u64 m = (u64)(lo & ~0xFU) | ((is64 ? (u64)hi : 0xFFFFFFFFULL) << 32);

    return ~m + 1U;
}

/* Decoding off while the BAR holds all ones, so the probe never claims
 * someone else's addresses. Returns the next BAR index. */
static u32 probe_bar(struct pci_pdev *p, u32 i)
{
    u32 off = 0x10U + 4U * i;
    u32 lo = pci_cfg_read(p->bdf, off, 4), hi = 0, lo_m, hi_m = 0;
    /* A 64-bit BAR in slot 5 is malformed: size it as 32-bit. */
    bool io = (lo & 1U) != 0U, is64 = !io && ((lo >> 1) & 3U) == 2U && i < 5U;

    pci_cfg_write(p->bdf, off, 4, ~0U);
    lo_m = pci_cfg_read(p->bdf, off, 4);
    pci_cfg_write(p->bdf, off, 4, lo);
    if (is64) {
        hi = pci_cfg_read(p->bdf, off + 4U, 4);
        pci_cfg_write(p->bdf, off + 4U, 4, ~0U);
        hi_m = pci_cfg_read(p->bdf, off + 4U, 4);
        pci_cfg_write(p->bdf, off + 4U, 4, hi);
    }
    p->bar[i] = (struct pci_bar){
        .base = io ? (lo & ~3U) : ((u64)hi << 32) | (lo & ~0xFU),
        .size = pci_bar_size(lo_m, hi_m, is64, io), .io = io, .is64 = is64 };
    return is64 ? i + 2U : i + 1U;
}

static void scan_bus(u32 bus, u32 depth)
{
    for (u32 d = 0; d < 32U; d++)
        for (u32 f = 0; f < 8U; f++) {
            u16 bdf = PCI_BDF(bus, d, f);
            u32 id = pci_cfg_read(bdf, 0x00, 4);
            u8 hdr;

            if ((u16)id == 0xFFFFU) {
                if (f == 0U)
                    break;
                continue;
            }
            hdr = (u8)pci_cfg_read(bdf, 0x0E, 1);
            if ((hdr & 0x7FU) == 1U && depth < 8U) {
                u32 sec = pci_cfg_read(bdf, 0x19, 1);

                if (sec > bus)
                    scan_bus(sec, depth + 1U);
            } else if ((hdr & 0x7FU) == 0U && pci_n_pdevs == PCI_PDEV_MAX) {
                if (!full)
                    printk("x86: PCI: table full, %x:%x.%u and later not recorded\n",
                           bus, d, f);
                full = true;
            } else if ((hdr & 0x7FU) == 0U) {
                struct pci_pdev *p = &pci_pdevs[pci_n_pdevs++];
                u16 cmd = (u16)pci_cfg_read(bdf, 0x04, 2);
                /* A host bridge keeps decoding (Linux mmio_always_on). */
                bool host = (pci_cfg_read(bdf, 0x08, 4) >> 16) == 0x0600U;

                *p = (struct pci_pdev){ .bdf = bdf, .vendor = (u16)id,
                                        .device = (u16)(id >> 16),
                                        .cls = (u16)(pci_cfg_read(bdf, 0x08, 4) >> 16),
                                        .pin = (u8)pci_cfg_read(bdf, 0x3D, 1) };
                if (!host)
                    pci_cfg_write(bdf, 0x04, 2, cmd & ~3U);
                for (u32 i = 0; i < 6U; )
                    i = probe_bar(p, i);
                if (!host)
                    pci_cfg_write(bdf, 0x04, 2, cmd);
            }
            if (f == 0U && !(hdr & 0x80U))
                break;              /* single-function device */
        }
}

static bool overlaps(u64 a, u64 alen, u64 b, u64 blen)
{
    return alen != 0U && blen != 0U && a < b + blen && b < a + alen;
}

bool pci_pt_hyp(const struct pci_pdev *p)
{
    return (p->cls >> 8) == 0x06U || p->cls == 0x0806U;
}

/* Can `bdf` go to VM `id`? Slot `k` of its static table names it, or
 * X86_PT_MAX for a run-time assignment (HSM-009): then no static table at
 * all may name it -- a configured device is not moved at run time. */
static int pt_one(const struct vm_config *cfgs, u32 nvms, u32 id, u32 k, u16 bdf,
                  const struct pci_pdev *devs, u32 ndev)
{
    const struct vm_config *c = &cfgs[id];
    const struct pci_pdev *p = NULL;

    for (u32 i = 0; i < ndev; i++)
        if (devs[i].bdf == bdf)
            p = &devs[i];
    if (p == NULL)
        return PCI_PT_ENODEV;
    if (pci_pt_hyp(p))
        return PCI_PT_EHYP;
    for (u32 v = 0; v < nvms; v++)
        for (u32 j = 0; j < X86_PT_MAX; j++)
            if ((v != id || j != k) && bdf != 0U && cfgs[v].arch.pt[j].bdf == bdf)   /* 0: empty */
                return PCI_PT_ETAKEN;
    /* A static table cannot place a post-launched VM's device: its RAM is
     * not known at boot. A run-time one (HV-037) comes after the DM gave it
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
        /* The HPA side (HV-027 maps it as is): no static VM's backing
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

void pci_scan(void)
{
    pci_n_pdevs = 0;
    scan_bus(0, 0);
}

void pci_pt_log(const struct pci_pdev *p, u32 vm_id)
{
    printk("x86: PCI %x:%x.%u %x:%x -> VM%u\n", (unsigned)(p->bdf >> 8),
           (unsigned)((p->bdf >> 3) & 0x1FU), (unsigned)(p->bdf & 7U),
           (unsigned)p->vendor, (unsigned)p->device, (unsigned)vm_id);
    for (u32 i = 0; i < 6U; i++)
        if (p->bar[i].size != 0U)
            printk("x86:   BAR%u %s 0x%lx +0x%lx\n", (unsigned)i, p->bar[i].io ? "io" : "mem",
                   (unsigned long)p->bar[i].base, (unsigned long)p->bar[i].size);
}

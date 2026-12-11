/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * PCI functions passed through to a VM on arm64, the way x86
 * does it (vm_x86.c): the function sits at its host BDF on the VM's bus
 * (one behind a bridge, at that bridge's slot on bus 0, guest_bdf),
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
#include <ptdev.h>
#include <vm.h>
#include <vm_config.h>
#include "pt_pci.h"
#include "../mmu/el2_mmu.h"

#define PT_MAX 2U       /* vm_config_arch.pt_bdf[] */
_Static_assert(PT_MAX < 32U, "guest_bdf: a free slot for a lent VF");
_Static_assert(sizeof(((struct vm_config_arch *)0)->pt_bdf) == PT_MAX * sizeof(u32),
               "pt_bdf[] has PT_MAX entries");
/* GPA = HPA for the BAR window; the VM's ECAM (BOARD_VPCI_ECAM) is
 * trapped. Neither may land on a VM's RAM -- each VM's starts at
 * BOARD_LINUX_RAM_IPA, the Service VM's the largest, plus its peer window
 * -- nor on a page the hypervisor serves (io_req, vuart, GIC, vWDT), nor
 * on each other. Device windows are checked per function. */
#if BOARD_PCIE_MMIO_SIZE != 0   /* a board with a PCIe BAR window */
#define APART(a, as, b, bs) ((u64)(a) + (as) <= (u64)(b) || (u64)(b) + (bs) <= (u64)(a))
#ifdef BOARD_PEER_RAM_IPA
#define APART_RAM(a, as) (APART(a, as, BOARD_LINUX_RAM_IPA, BOARD_SERVICE_RAM_SIZE) && \
                          APART(a, as, BOARD_PEER_RAM_IPA, BOARD_LINUX_RAM_SIZE))
#else
#define APART_RAM(a, as) APART(a, as, BOARD_LINUX_RAM_IPA, BOARD_SERVICE_RAM_SIZE)
#endif
#ifdef BOARD_VWDT_BASE
#define APART_VWDT(a, as) APART(a, as, BOARD_VWDT_BASE, 0x1000U)
#else
#define APART_VWDT(a, as) true
#endif
#define APART_HV(a, as) (APART(a, as, BOARD_IO_REQ_IPA, NR_VMS * IO_REQ_PAGE_SIZE) && \
                         APART(a, as, BOARD_UART_BASE, 0x1000U) && \
                         APART(a, as, BOARD_GIC_DIST_BASE, 0x200000U) && APART_VWDT(a, as))
_Static_assert(BOARD_SERVICE_RAM_SIZE >= BOARD_LINUX_RAM_SIZE &&
               BOARD_SERVICE_RAM_SIZE >= BOARD_DM_VM_RAM_SIZE, "the Service VM's RAM is the largest");
_Static_assert(APART_RAM(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE) &&
               APART_RAM(BOARD_VPCI_ECAM, BOARD_VPCI_ECAM_SIZE),
               "a PCIe window overlaps a VM's RAM");
_Static_assert(APART_HV(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE) &&
               APART_HV(BOARD_VPCI_ECAM, BOARD_VPCI_ECAM_SIZE),
               "a PCIe window overlaps a page the hypervisor serves");
_Static_assert(APART(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE, BOARD_VPCI_ECAM, BOARD_VPCI_ECAM_SIZE),
               "the BAR window overlaps the VMs' ECAM");
/* the hypervisor reaches a function's MSI-X table through its
 * own identity map (pci_bar_read32 / write32), whose device part ends at
 * EL2_DEV_END; a BAR above it would be an EL2 data abort on a guest's
 * table access. pci_place_bars keeps every BAR in this window, and they
 * never move. */
_Static_assert(BOARD_PCIE_MMIO + BOARD_PCIE_MMIO_SIZE <= EL2_DEV_END,
               "EL2 cannot reach the PCIe BAR window");
#endif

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

/* `bdf`'s ECAM page is under some VM's window (a board with no ECAM:
 * never, its configuration space is not memory a VM can map). */
static bool ecam_windowed(u16 bdf)
{
    return BOARD_PCIE_ECAM_SIZE != 0U && windowed(BOARD_PCIE_ECAM + ((u64)bdf << 12), 0x1000U);
}

/* Some VM reaches `q` raw: its ECAM page or a memory BAR under a window. */
static bool raw(const struct pci_pdev *q)
{
    if (ecam_windowed(q->bdf))
        return true;
    for (u32 b = 0; b < 6U; b++)
        if (!q->bar[b].io && q->bar[b].base != 0U && windowed(q->bar[b].base, q->bar[b].size))
            return true;
    return false;
}

/* 0, or why `p` cannot be passed through (PCI_PT_E*). */
static int pt_check(const struct pci_pdev *p)
{
    u32 lo, hi;

    if (pci_pt_hyp(p))
        return PCI_PT_EHYP;
    if (!pci_pt_upstream_ok(p))
        return PCI_PT_ETOPO;
    /* a peer in its isolation group that a VM drives raw (no StreamID
     * of its own in the SMMU) could reach it past the SMMU. shortcut: a
     * switch port's own ECAM page under a window would let that VM turn
     * its ACS off; no board gives one, refuse such a window if one does */
    pci_pt_group(p, &lo, &hi);
    for (u32 i = 0; lo != hi && i < pci_n_pdevs; i++)
        if (&pci_pdevs[i] != p && pci_pdevs[i].bdf >= lo && pci_pdevs[i].bdf <= hi && raw(&pci_pdevs[i]))
            return PCI_PT_EOVERLAP;
    if (ecam_windowed(p->bdf))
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
    pci_scan(true);                     /* no firmware: the hypervisor numbers the buses */
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    printk("[hv] PCI: %u devices, BARs placed from 0x%lx\n", (unsigned)pci_n_pdevs,
           (unsigned long)BOARD_PCIE_MMIO);
    for (u32 k = 0; k < pci_n_sriovs; k++)
        for (u32 b = 0; b < 6U; b++)
            if (pci_sriovs[k].vf_bar[b].base != 0U)
                printk("[hv] PCI: %x:%x.%u VF BAR%u 0x%lx, %u x 0x%lx\n",
                       (unsigned)(pci_sriovs[k].pf >> 8), (unsigned)((pci_sriovs[k].pf >> 3) & 0x1FU),
                       (unsigned)(pci_sriovs[k].pf & 7U), (unsigned)b,
                       (unsigned long)pci_sriovs[k].vf_bar[b].base, (unsigned)pci_sriovs[k].total,
                       (unsigned long)pci_sriovs[k].vf_bar[b].size);
}

/* The scan's record of `bdf`, or NULL. */
static const struct pci_pdev *pdev_of(u32 bdf)
{
    /* the count grows when VFs are first recorded (pci_sriov_ctl) */
    for (u32 i = 0, n = __atomic_load_n(&pci_n_pdevs, __ATOMIC_ACQUIRE); i < n; i++)
        if (pci_pdevs[i].bdf == bdf)
            return &pci_pdevs[i];
    return NULL;
}

/*
 * the BDF a VM sees `p` at: on bus 0, at its own slot if it is on the
 * root bus; behind a bridge, at the slot of the bridge right above it (a root port's, or a
 * switch's downstream port's device number), its own function: the VM
 * needs no bridge to find it (Linux scans bus 0 of the tree's ECAM), and
 * its DeviceID stays below 256, the vITS's range. Two functions of one VM
 * that land on one slot are refused (take). pt_pci_dev_intx gives the VM
 * the line its slot names, whichever the host's is.
 * The SMMU and the physical ITS keep the host BDF.
 * A lent VF is seen at function 0 -- Linux looks at no other function
 * of a slot without it -- of that slot, or of the next one `m` has free,
 * wrapping at 32 (PT_MAX functions leave one free): a VF has no INTx, so
 * its slot names nothing else, and two VFs of one slot both fit. A
 * function assigned later that would be seen where a VF is, is refused
 * (take); one at another function of its slot is not seen.
 * shortcut: the VFs of a PF `m` holds do not make a slot taken (two
 * SR-IOV PFs, and they come and go with VF Enable); the lent VF hides
 * one of them then; check against the VF range at VF Enable when a board
 * has two SR-IOV PFs.
 */
static u16 guest_bdf(const struct vm *m, const struct pci_pdev *p)
{
    u32 bus = p->bdf >> 8, v = p->bdf & 0xFFU;

    for (u32 i = 0; bus != CONFIG_PCI_ROOT_BUS && i < pci_n_pdevs; i++)
        if (pci_pdevs[i].sec == bus) {
            v = (pci_pdevs[i].bdf & 0xF8U) | (p->bdf & 7U);
            break;
        }
    if (p->vf != 0U) {
        u32 slot = v >> 3, i = 0;

        while (i < PT_MAX) {
            if (vdevs[m->id][i].p != NULL && (vdevs[m->id][i].vbdf >> 3) == slot) {
                slot = (slot + 1U) & 31U;
                i = 0;
            } else {
                i++;
            }
        }
        v = slot << 3;
    }
    return (u16)v;
}

/* `p` (pt_check passed) into slot k of `m`: DMA isolation first
 * (ADR-0043), then the BARs and the MSI-X table trap (pci_vdev_assign),
 * then the configuration space. A function some other VM holds is
 * refused by iommu_assign_group, the one owner record -- so is one while
 * another VM holds a peer in its isolation group. VM_DEV_EBUSY, with what
 * was done undone, if the SMMU, the Stage-2 or the MMIO bus refused. */
static int take(struct vm *m, u32 k, const struct pci_pdev *p)
{
    u16 vbdf = guest_bdf(m, p);
    u32 lo, hi;

    /* Two bridges with one slot number (root ports that are functions of
     * one device, downstream ports of two switches), or a bridge and a
     * bus-0 function sharing it, give the same view: one per VM. */
    for (u32 i = 0; i < PT_MAX; i++)
        if (i != k && vdevs[m->id][i].p != NULL && vdevs[m->id][i].vbdf == vbdf) {
            printk("[hv] VM%u: PCI 0x%x not assigned: VM%u sees 0x%x there\n", (unsigned)m->id,
                   (unsigned)p->bdf, (unsigned)m->id, (unsigned)vdevs[m->id][i].p->bdf);
            return VM_DEV_EBUSY;
        }
    pci_pt_group(p, &lo, &hi);
    if (iommu_assign_group(m, p->bdf, lo, hi) != 0) {
        printk("[hv] VM%u: PCI 0x%x not assigned (no SMMU, the SMMU refused, or another VM "
               "holds one of 0x%x-0x%x)\n", (unsigned)m->id, (unsigned)p->bdf, (unsigned)lo, (unsigned)hi);
        return VM_DEV_EBUSY;
    }
    if (pci_vdev_assign(&vdevs[m->id][k], m, p) != 0) {
        printk("[hv] VM%u: PCI 0x%x: its BARs not mapped\n", (unsigned)m->id,
               (unsigned)p->bdf);
        (void)iommu_release(m, p->bdf);
        return VM_DEV_EBUSY;
    }
    vdevs[m->id][k].vbdf = vbdf;                    /* m is not running yet */
    pci_pt_log("[hv]", p, m->id);
    if (vdevs[m->id][k].vbdf != p->bdf)
        printk("[hv]   seen by VM%u at 0:%x.%u\n", (unsigned)m->id,
               (unsigned)((vdevs[m->id][k].vbdf >> 3) & 0x1FU), (unsigned)(vdevs[m->id][k].vbdf & 7U));
    return 0;
}

int pt_pci_vm_assign(struct vm *m)
{
    const u32 *bdf = m->config->arch.pt_bdf;

    for (u32 k = 0; k < PT_MAX; k++)
        pci_vdev_drop(&vdevs[m->id][k]);        /* what the last destroy left */
    for (u32 k = 0; k < PT_MAX && bdf[k] != 0U; k++) {
        const struct pci_pdev *p = pdev_of(bdf[k]);
        int rc = p == NULL ? PCI_PT_ENODEV : p->vf != 0U ? PCI_PT_EVF : pt_check(p);

        if (rc != 0) {
            printk("[hv] VM%u: PCI 0x%x refused (%d)\n", (unsigned)m->id, (unsigned)bdf[k], rc);
            return -1;
        }
        if (take(m, k, p) != 0)
            return -1;
    }
    return 0;
}

/* A VM's ECAM window (ACRN's vpci_mmio_cfg_access): its own functions,
 * at the BDF it sees them at (guest_bdf), through pci_vdev, and the VFs
 * a PF of them has on, read-only (pci_vdev_vf). Every other BDF, an 8-byte
 * or unaligned access reads all ones and its write is dropped, as an empty
 * slot answers. */
static int ecam_access(struct mmio_access *acc, void *ctx)
{
    const struct vm *m = ctx;
    u32 off = (u32)acc->offset & 0xFFFU, size = acc->size;
    u16 at = (u16)(acc->offset >> 12);
    struct pci_vdev *d = NULL;
    const struct pci_pdev *vf = NULL;

    for (u32 k = 0; k < PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL && vdevs[m->id][k].vbdf == at)
            d = &vdevs[m->id][k];
    for (u32 k = 0; k < PT_MAX && d == NULL && vf == NULL; k++)
        vf = pci_vdev_vf(&vdevs[m->id][k], at);
    if ((d == NULL && vf == NULL) || size > 4U || (off & (size - 1U)) != 0U) {
        if (!acc->is_write)
            acc->data = size >= 8U ? ~0ULL : (1ULL << (8U * size)) - 1U;
    } else if (vf != NULL) {
        if (!acc->is_write)
            acc->data = pci_vdev_vf_read(vf, off, size);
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
            mmio_bus_register(&vm[i], BOARD_VPCI_ECAM, BOARD_VPCI_ECAM_SIZE, ecam_access,
                              &vm[i]) != 0)
            printk("[hv] BUG: VM%u: no room for the PCI ECAM window\n", (unsigned)i);
}

/* run-time assignment (vm.h vm_arch_dev_*), above
 * all for a VM the DM launches. The function joins m the way a static one
 * does (pt_check, take), in a free slot; m's ECAM window comes with its
 * first function and, unless m's static configuration has one
 * (pt_pci_devices_init), goes with its last: the ECAM of a DM-launched VM
 * that holds none is its DM's PCI bus again. m is CREATED, so
 * none of its vCPUs walks the bus or the slots meanwhile. */
static void drop_window(struct vm *m)
{
    if (vm_configs[m->id].arch.pt_bdf[0] == 0U)
        (void)mmio_bus_unregister(m, BOARD_VPCI_ECAM);
}

static bool holds_any(const struct vm *m)
{
    for (u32 k = 0; k < PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL)
            return true;
    return false;
}

/* A VM's static configuration has `p`, or a peer in its isolation
 * group: that VM's next create would be refused. */
static bool configured(const struct pci_pdev *p)
{
    u32 lo, hi;

    pci_pt_group(p, &lo, &hi);
    for (u32 v = 0; v < (u32)NR_VMS; v++)
        for (u32 k = 0; k < PT_MAX; k++)
            if (vm_configs[v].arch.pt_bdf[k] >= lo && vm_configs[v].arch.pt_bdf[k] <= hi)
                return true;
    return false;
}

/* `m` holds the function at host BDF `bdf`. */
static bool holds(const struct vm *m, u32 bdf)
{
    for (u32 k = 0; k < PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL && vdevs[m->id][k].p->bdf == bdf)
            return true;
    return false;
}

/* A VF goes the same way, lent out of its PF's VM (pci_vf_lend) while it
 * is on; that VM sees it no more, and gets it back at deassign or when
 * `m` is destroyed (pt_pci_vm_release). Not to the PF's own VM: its view
 * has the VF already, read-only. */
int pt_pci_dev_assign(struct vm *m, u32 bdf)
{
    const struct pci_pdev *p = pdev_of(bdf);
    int rc = p == NULL ? PCI_PT_ENODEV : pt_check(p);
    u32 k = 0;

    if (rc == PCI_PT_ENODEV || rc == PCI_PT_EHYP)
        return rc == PCI_PT_ENODEV ? VM_DEV_ENODEV : VM_DEV_EPERM;
    if (p->vf != 0U && holds(m, pci_sriovs[p->vf - 1U].pf))
        return VM_DEV_EPERM;
    if (rc == PCI_PT_EOVERLAP || configured(p))
        return VM_DEV_EBUSY;            /* a VM's static configuration has it */
    if (rc != 0 || !iommu_arch_present())
        return VM_DEV_EINVAL;           /* a BAR it cannot map; no SMMU */
    while (k < PT_MAX && vdevs[m->id][k].p != NULL)
        k++;
    if (k == PT_MAX)
        return VM_DEV_EBUSY;
    if (p->vf != 0U && pci_vf_lend(p, true) != 0)
        return VM_DEV_EBUSY;            /* off, or lent already */
    if (p->bdf != bdf) {                /* turned off and on again since pdev_of: */
        (void)pci_vf_lend(p, false);    /* the record is another RID's now */
        return VM_DEV_EBUSY;
    }
    if (!mmio_bus_has(m, BOARD_VPCI_ECAM) &&
        mmio_bus_register(m, BOARD_VPCI_ECAM, BOARD_VPCI_ECAM_SIZE, ecam_access, m) != 0)
        rc = VM_DEV_EBUSY;
    else
        rc = take(m, k, p);
    if (rc != 0 && !holds_any(m))
        drop_window(m);
    if (rc != 0 && p->vf != 0U)
        (void)pci_vf_lend(p, false);
    return rc;
}

int pt_pci_dev_intx(struct vm *m, u32 bdf)
{
    for (u32 k = 0; k < PT_MAX; k++) {
        struct pci_vdev *d = &vdevs[m->id][k];
        u32 pin, hpin, slot = 0, line = 0, vline = 0;

        if (d->p == NULL || d->p->bdf != bdf)
            continue;
        pin = d->p->vf != 0U ? 0U : pci_cfg_read(d->p->bdf, 0x3D, 1);    /* a VF has none */
        /* the host's line: the pin swizzled up to its bus-0 slot. m sees
         * the function on bus 0 at d->vbdf's slot (guest_bdf), the pin as
         * it is, through an interrupt-map like the board's (the DM's).
         * shortcut: a static VM's bus-0 function on the same line is not
         * seen (its pt_spi may not list it); refuse lines any pt_bdf is
         * wired to once a board puts both on one line. */
        if (pin >= 1U && pin <= 4U && (hpin = pci_intx_route((u16)bdf, pin, &slot)) != 0U) {
            line = BOARD_PCIE_INTX(slot, hpin);
            vline = BOARD_PCIE_INTX((d->vbdf >> 3) & 0x1FU, pin);
        }
        if (line == 0U || vline == 0U)
            return VM_DEV_ENODEV;
        if (ptdev_assign(m, line, vline, true) != 0)
            return VM_DEV_EINVAL;       /* a line is another's, or no room */
        __atomic_store_n(&d->intx, (u16)line, __ATOMIC_RELEASE);
        printk(vline == line ? "[hv] VM%u: PCI %x:%x.%u INTx -> line %u\n" :
               "[hv] VM%u: PCI %x:%x.%u INTx -> line %u (VM%u's %u)\n", (unsigned)m->id,
               (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U),
               (unsigned)line, (unsigned)m->id, (unsigned)vline);
        return 0;
    }
    return VM_DEV_EINVAL;
}

/* pci_vdev_quiesce, as x86's quiet(): no I/O, memory or bus master, INTx
 * disabled, MSI / MSI-X off and their bindings gone, the shadow reset. */
static void quiet(const struct vm *m, struct pci_vdev *d)
{
    u16 bdf = d->p->bdf;

    pci_vdev_quiesce(d);
    printk("[hv] VM%u: PCI %x:%x.%u quiesced\n", (unsigned)m->id, (unsigned)(bdf >> 8),
           (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U));
}

/* Only a run-time function: a static one is the configuration's. */
int pt_pci_dev_deassign(struct vm *m, u32 bdf)
{
    for (u32 k = 0; k < PT_MAX; k++) {
        struct pci_vdev *d = &vdevs[m->id][k];
        const struct pci_pdev *p = d->p;

        if (p == NULL || p->bdf != bdf || m->config->arch.pt_bdf[k] == bdf)
            continue;
        quiet(m, d);
        if (d->intx != 0U)              /* its line back too */
            (void)ptdev_release(m, d->intx);
        pci_vdev_release(d);
        (void)iommu_release(m, bdf);
        if (p->vf != 0U)
            (void)pci_vf_lend(p, false);
        if (!holds_any(m))
            drop_window(m);
        return 0;
    }
    return VM_DEV_ENODEV;
}

int pt_pci_host_bdf(const struct vm *m, u16 vbdf)
{
    for (u32 k = 0; k < PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL && vdevs[m->id][k].vbdf == vbdf)
            return vdevs[m->id][k].p->bdf;
    return -1;
}

void pt_pci_vm_quiesce(struct vm *m)
{
    for (u32 k = 0; k < PT_MAX; k++)
        if (vdevs[m->id][k].p != NULL)
            quiet(m, &vdevs[m->id][k]);
}

/* vm_arch_destroy: the slots stay for vm_arch_dev_quiesce, which runs
 * next; the next create clears them (pt_pci_vm_assign). A lent VF goes
 * back to its PF's VM now, quiet and blocked first; its Stage-2 is gone
 * already, so only its traps are dropped. */
void pt_pci_vm_release(struct vm *m)
{
    for (u32 k = 0; k < PT_MAX; k++) {
        struct pci_vdev *d = &vdevs[m->id][k];
        const struct pci_pdev *p = d->p;

        if (p == NULL || p->vf == 0U)
            continue;
        quiet(m, d);
        (void)iommu_release(m, p->bdf);
        pci_vdev_drop(d);
        (void)pci_vf_lend(p, false);
    }
    drop_window(m);
}

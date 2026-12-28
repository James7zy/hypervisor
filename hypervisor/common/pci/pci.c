/* SPDX-License-Identifier: BSD-3-Clause */
/* host PCI enumeration and BAR placement (see <pci.h>);
 * the configuration access is the arch's. */
#include <types.h>
#include <printk.h>
#include <pci.h>

_Static_assert(CONFIG_PCI_LAST_BUS >= CONFIG_PCI_ROOT_BUS, "last bus below the root bus");

struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
u32 pci_n_pdevs;
struct pci_sriov pci_sriovs[PCI_SRIOV_MAX];
u32 pci_n_sriovs;
static bool full;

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

/* BAR i of the array at `reg` (0x10, or a PF's VF BARs), into bar[i].
 * Decoding off while the BAR holds all ones, so the probe never claims
 * someone else's addresses. `n`: the array's BAR count (6, a bridge 2).
 * Returns the next BAR index. */
static u32 probe_bar(u16 bdf, u32 reg, struct pci_bar *bar, u32 i, u32 n)
{
    u32 off = reg + 4U * i;
    u32 lo = pci_cfg_read(bdf, off, 4), hi = 0, lo_m, hi_m = 0;
    /* A 64-bit BAR in the last slot is malformed: size it as 32-bit. */
    bool io = (lo & 1U) != 0U, is64 = !io && ((lo >> 1) & 3U) == 2U && i + 1U < n;

    pci_cfg_write(bdf, off, 4, ~0U);
    lo_m = pci_cfg_read(bdf, off, 4);
    pci_cfg_write(bdf, off, 4, lo);
    if (is64) {
        hi = pci_cfg_read(bdf, off + 4U, 4);
        pci_cfg_write(bdf, off + 4U, 4, ~0U);
        hi_m = pci_cfg_read(bdf, off + 4U, 4);
        pci_cfg_write(bdf, off + 4U, 4, hi);
    }
    bar[i] = (struct pci_bar){
        .base = io ? (lo & ~3U) : ((u64)hi << 32) | (lo & ~0xFU),
        .size = pci_bar_size(lo_m, hi_m, is64, io), .io = io, .is64 = is64 };
    return is64 ? i + 2U : i + 1U;
}

/* the capabilities pci_vdev shadows. An MSI-X table or PBA must
 * lie inside an implemented memory BAR, or the function keeps no MSI-X. */
static bool msix_fits(const struct pci_pdev *p, u32 ob, u64 len)
{
    const struct pci_bar *b = &p->bar[ob & 7U];

    return (ob & 7U) < 6U && !b->io && b->size != 0U && (ob & ~7U) + len <= b->size;
}

void pci_scan_caps(struct pci_pdev *p)
{
    u32 c = (pci_cfg_read(p->bdf, 0x06, 2) & 0x10U) != 0U ? pci_cfg_read(p->bdf, 0x34, 1) & 0xFCU : 0U;

    p->msi = 0;
    p->msix = 0;
    p->nullcap = 0;
    p->port = 0;
    p->pcie = 0;

    for (u32 n = 0; c >= 0x40U && n < 48U; n++) {
        u32 id = pci_cfg_read(p->bdf, c, 1), ctl = pci_cfg_read(p->bdf, c + 2U, 2);
        u32 en = id == 0x05U ? 0x0001U : id == 0x11U ? 0x8000U : 0U;    /* MSI, MSI-X Enable */

        /* Left on by firmware, it would keep the function from sending the
         * INTx of a guest that reads MSI as off (as Linux's pci_msi_init). */
        if ((ctl & en) != 0U) {
            ctl &= ~en;
            pci_cfg_write(p->bdf, c + 2U, 2, ctl);
        }
        if (id == 0x05U && p->msi == 0U) {
            p->msi = (u8)c;
            p->msi_ctl = (u16)ctl;
        } else if (id == 0x10U) {
            p->port = (u8)((ctl >> 4) & 0xFU);
            p->pcie = (u8)c;
            p->devctl = (u16)pci_cfg_read(p->bdf, c + 8U, 2);
            p->devctl2 = (u16)pci_cfg_read(p->bdf, c + 0x28U, 2);
        } else if (id == 0x11U && p->msix == 0U) {
            p->msix_n = (u16)((ctl & 0x7FFU) + 1U);
            p->msix_tbl = pci_cfg_read(p->bdf, c + 4U, 4);
            p->msix_pba = pci_cfg_read(p->bdf, c + 8U, 4);
            if (msix_fits(p, p->msix_tbl, 16ULL * p->msix_n) &&
                msix_fits(p, p->msix_pba, 8ULL * ((p->msix_n + 63U) / 64U)))
                p->msix = (u8)c;
        }
        if (en != 0U && c != p->msi && c != p->msix)
            p->nullcap |= 1ULL << ((c - 0x40U) / 4U);
        c = pci_cfg_read(p->bdf, c + 1U, 1) & 0xFCU;
    }
}

static u32 last_bus;    /* the highest bus number seen or given */
static bool numbering;  /* pci_scan's `number` */

#define SRIOV_ID      0x10U
#define SRIOV_TOTAL   0x0EU
#define SRIOV_OFFSET  0x14U  /* First VF Offset; VF Stride at 0x16 */
#define SRIOV_VF_DEV  0x1AU

/* `bdf`'s extended capability `id`, or 0: at most 48, each past 0xFF. */
static u32 ext_cap(u16 bdf, u32 id)
{
    u32 c = 0x100U;

    for (u32 n = 0; n < 48U && c >= 0x100U; n++) {
        u32 h = pci_cfg_read(bdf, c, 4);

        if (h == 0U || h == ~0U)
            return 0;
        if ((h & 0xFFFFU) == id)
            return c;
        c = (h >> 20) & 0xFFCU;
    }
    return 0;
}

/*
 * `bdf`'s SR-IOV capability, if any, VFs off (their BARs move under them
 * otherwise), then into pci_sriovs with each VF BAR sized, for
 * pci_place_bars (a tree the hypervisor numbers). Where the extended
 * space reads all ones (x86 without an ECAM) there is none to find.
 * shortcut: VFs found on (a warm boot) are turned off but the PF keeps
 * none -- the capability may not be read for 1 s after (PCIe 9.3.3.3.1)
 * and there is no delay yet; add one when a board boots that way.
 */
static void scan_sriov(u16 bdf)
{
    u32 c = ext_cap(bdf, SRIOV_ID), ctl;
    struct pci_sriov *s;

    if (c == 0U)
        return;
    ctl = pci_cfg_read(bdf, c + PCI_SRIOV_CTL, 2);
    pci_cfg_write(bdf, c + PCI_SRIOV_CTL, 2, ctl & ~(PCI_SRIOV_VFE | PCI_SRIOV_MSE));
    if ((ctl & PCI_SRIOV_VFE) != 0U || pci_n_sriovs >= PCI_SRIOV_MAX) {
        printk("PCI: %x:%x.%u SR-IOV not recorded, %s\n", (unsigned)(bdf >> 8),
               (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U),
               (ctl & PCI_SRIOV_VFE) != 0U ? "its VFs were on" : "table full");
        return;
    }
    s = &pci_sriovs[pci_n_sriovs++];
    *s = (struct pci_sriov){ .pf = bdf, .cap = (u16)c,
                             .total = (u16)pci_cfg_read(bdf, c + SRIOV_TOTAL, 2),
                             .ari = (ctl & PCI_SRIOV_ARI) != 0U };
    for (u32 i = 0; i < 6U; )
        i = probe_bar(bdf, c + PCI_SRIOV_VF_BAR, s->vf_bar, i, 6U);
    printk("PCI: %x:%x.%u SR-IOV, %u VFs\n", (unsigned)(bdf >> 8),
           (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U), (unsigned)s->total);
}

static void scan_bus(u32 bus, u32 depth);

#define ACS_ID      0x0DU
#define ACS_ISOLATE 0x1DU   /* Source Validation, P2P Request / Completion Redirect, Upstream Forwarding */

/* A downstream port's ACS isolation on, if it has all of it: true if it
 * reads back on. */
static bool acs_on(u16 bdf)
{
    u32 c = ext_cap(bdf, ACS_ID);

    if (c == 0U || (pci_cfg_read(bdf, c + 4U, 2) & ACS_ISOLATE) != ACS_ISOLATE)
        return false;
    pci_cfg_write(bdf, c + 6U, 2, pci_cfg_read(bdf, c + 6U, 2) | ACS_ISOLATE);
    return (pci_cfg_read(bdf, c + 6U, 2) & ACS_ISOLATE) == ACS_ISOLATE;
}

/* A type 0 or type 1 (bridge) function into pci_pdevs; NULL if full. */
static struct pci_pdev *record(u16 bdf, u32 id, u32 type)
{
    struct pci_pdev spare, *p = &spare;     /* not recorded, but still made quiet */
    u16 cmd = (u16)pci_cfg_read(bdf, 0x04, 2);
    /* A host bridge keeps decoding (Linux mmio_always_on). */
    bool host = (pci_cfg_read(bdf, 0x08, 4) >> 16) == 0x0600U;

    if (pci_n_pdevs < PCI_PDEV_MAX)
        p = &pci_pdevs[pci_n_pdevs++];
    *p = (struct pci_pdev){ .bdf = bdf, .vendor = (u16)id, .device = (u16)(id >> 16),
                            .cls = (u16)(pci_cfg_read(bdf, 0x08, 4) >> 16),
                            .pin = (u8)pci_cfg_read(bdf, 0x3D, 1),
                            .line = (u8)pci_cfg_read(bdf, 0x3C, 1),
                            .cache_line = (u8)pci_cfg_read(bdf, 0x0C, 1), .fw = true };
    /* DMA and MSIs the firmware left running stop here: no IOMMU holds them
     * yet, and later they would hit the function's VM, whose driver turns
     * bus mastering on itself. INTx too: it would hold a pin other VMs'
     * functions may share, with nobody to acknowledge it. The hypervisor's
     * own keep both: a bridge (one with a wrong class too, by its header
     * type) forwards by bus mastering. The reads below push out writes
     * still under way. */
    if (type == 0U && !pci_pt_hyp(p))
        cmd = (u16)((cmd & ~4U) | 0x0400U);
    if (p == &spare) {
        if (!full)
            printk("PCI: table full, %x:%x.%u and later not recorded\n",
                   (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U));
        full = true;
        pci_cfg_write(bdf, 0x04, 2, cmd);
        pci_scan_caps(p);
        return NULL;
    }
    if (!host)
        pci_cfg_write(bdf, 0x04, 2, cmd & ~3U);
    for (u32 i = 0, n = type == 1U ? 2U : 6U; i < n; )
        i = probe_bar(bdf, 0x10U, p->bar, i, n);
    pci_scan_caps(p);
    if (type == 0U)
        scan_sriov(bdf);
    if (p->port == PCI_PORT_DOWN)
        p->acs = acs_on(bdf);
    if (!host)
        pci_cfg_write(bdf, 0x04, 2, cmd);
    return p;
}

/*
 * the buses behind a bridge. One no firmware numbered (secondary
 * not above its own bus: arm64 virt) takes the next number, and its
 * subordinate closes on the last bus found behind it, as Linux's second
 * pci_scan_bridge pass. shortcut: numbers follow the buses seen so far, so
 * a board mixing numbered and unnumbered bridges could collide; renumber
 * the whole tree when one does.
 */
static void scan_bridge(u16 bdf, u32 bus, u32 depth, struct pci_pdev *p)
{
    u32 sec = pci_cfg_read(bdf, 0x19, 1), sub = pci_cfg_read(bdf, 0x1A, 1);
    bool ours = sec <= bus;

    if (ours && !numbering)
        return;                     /* firmware left it off */
    if (ours) {
        if (last_bus >= CONFIG_PCI_LAST_BUS)
            return;                 /* no bus number left */
        sec = ++last_bus;
        pci_cfg_write(bdf, 0x18, 1, bus);
        pci_cfg_write(bdf, 0x19, 1, sec);
        pci_cfg_write(bdf, 0x1A, 1, 0xFFU);
    } else {
        u32 top = sub > sec ? sub : sec;

        if (top > last_bus)
            last_bus = top;
    }
    scan_bus(sec, depth + 1U);
    if (ours) {
        sub = last_bus;
        pci_cfg_write(bdf, 0x1A, 1, sub);
    }
    if (p != NULL) {
        p->sec = (u8)sec;
        p->sub = (u8)sub;
    }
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
            if ((hdr & 0x7FU) <= 1U) {
                struct pci_pdev *p = record(bdf, id, hdr & 0x7FU);

                if ((hdr & 0x7FU) == 1U && depth < 8U)
                    scan_bridge(bdf, bus, depth, p);
            }
            if (f == 0U && !(hdr & 0x80U))
                break;              /* single-function device */
        }
}

void pci_scan(bool number)
{
    pci_n_pdevs = 0;
    pci_n_sriovs = 0;
    full = false;
    last_bus = CONFIG_PCI_ROOT_BUS;
    numbering = number;
    scan_bus(CONFIG_PCI_ROOT_BUS, 0);
}

struct place {
    u64 next, end;
    u16 done[PCI_PDEV_MAX];     /* bit b: slot b placed (place_slot) */
};

/* Slot b of pci_pdevs[i]: its BAR b (0-5) or, for a PF, VF BAR b - 6
 * (6-11), all its VFs' at once. NULL if there is none to place; else
 * the bytes it takes, the register it is written to and its alignment
 * (one BAR's size, at least a page). */
static struct pci_bar *place_slot(u32 i, u32 b, u64 *len, u32 *reg, u64 *align)
{
    const struct pci_pdev *p = &pci_pdevs[i];
    struct pci_bar *r = NULL;
    u64 n = 1;

    if (p->vf != 0U) {
        return NULL;                    /* its BARs are its PF's VF BARs */
    } else if (b < 6U) {
        r = &pci_pdevs[i].bar[b];
        *reg = 0x10U + 4U * b;
    } else {
        for (u32 k = 0; k < pci_n_sriovs; k++)
            if (pci_sriovs[k].pf == p->bdf) {
                r = &pci_sriovs[k].vf_bar[b - 6U];
                *reg = pci_sriovs[k].cap + PCI_SRIOV_VF_BAR + 4U * (b - 6U);
                n = pci_sriovs[k].total;
            }
    }
    if (r == NULL || r->io || r->size == 0U || n == 0U)
        return NULL;
    *align = r->size < 0x1000U ? 0x1000U : r->size;
    *len = *align > ~0ULL / n ? ~0ULL : *align * n;    /* too big: will not fit */
    return r;
}

/* Bus `bus`'s own memory BARs (slots 0-5), or its VF BAR arrays (6-11:
 * after them, so a big array never crowds a device out), largest (BAR
 * size times VFs) first, ties: the first scanned. Behind a bridge, below
 * 4 GB: its memory window is 32-bit. */
static void place_bus_bars(struct place *s, u32 bus, u32 first)
{
    for (;;) {
        struct pci_bar *r = NULL;
        u32 di = 0, bi = 0, reg = 0;
        u64 len = 0, align = 0, key = 0;

        for (u32 i = 0; i < pci_n_pdevs; i++)
            for (u32 b = first; b < first + 6U; b++) {
                u64 l, a;
                u32 o;
                struct pci_bar *c = place_slot(i, b, &l, &o, &a);
                u64 k = c == NULL ? 0U : l / a * c->size;

                if (c != NULL && (u32)(pci_pdevs[i].bdf >> 8) == bus &&
                    (s->done[i] & (1U << b)) == 0U && (r == NULL || k > key)) {
                    r = c;
                    key = k;
                    di = i;
                    bi = b;
                    len = l;
                    reg = o;
                    align = a;
                }
            }
        if (r == NULL)
            return;
        s->done[di] = (u16)(s->done[di] | (1U << bi));

        u64 at = (s->next + align - 1U) & ~(align - 1U);
        u16 bdf = pci_pdevs[di].bdf;

        if (at < s->next || at > s->end || len > s->end - at ||
            ((!r->is64 || bus != CONFIG_PCI_ROOT_BUS) && at + len > 0x100000000ULL)) {
            printk("PCI: %x:%x.%u %sBAR%u (0x%lx) does not fit, left unset\n",
                   (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U),
                   bi < 6U ? "" : "VF ", (unsigned)(bi % 6U), (unsigned long)len);
            r->base = 0;
            continue;
        }
        r->base = at;
        s->next = at + len;
        pci_cfg_write(bdf, reg, 4, (u32)at);    /* the type bits are read-only */
        if (r->is64)
            pci_cfg_write(bdf, reg + 4U, 4, (u32)(at >> 32));
    }
}

#define WIN_ALIGN 0x100000ULL   /* a bridge's memory window: 1 MB units */

static u64 win_up(u64 a)
{
    u64 r = (a + WIN_ALIGN - 1U) & ~(WIN_ALIGN - 1U);

    return r < a ? ~(WIN_ALIGN - 1U) : r;
}

/* Bridge `p`'s windows: memory [lo, hi) (closed if empty or not below
 * 4 GB), prefetchable and I/O closed (base above limit); then forwarding
 * on, unless its own BARs did not fit. */
static void bridge_windows(const struct pci_pdev *p, u64 lo, u64 hi)
{
    bool open = hi > lo && hi <= 0x100000000ULL, placed = true;
    u16 cmd = (u16)pci_cfg_read(p->bdf, 0x04, 2);
    /* Memory Base / Limit: address bits 31:20 in bits 15:4 of each half. */
    u32 mem = open ? (((u32)(lo >> 16) & 0xFFF0U) | (((u32)((hi - 1U) >> 16) & 0xFFF0U) << 16))
                   : 0x0000FFF0U;

    pci_cfg_write(p->bdf, 0x20, 4, mem);
    pci_cfg_write(p->bdf, 0x24, 4, 0x0000FFF0U);
    pci_cfg_write(p->bdf, 0x28, 4, 0);
    pci_cfg_write(p->bdf, 0x2C, 4, 0);
    pci_cfg_write(p->bdf, 0x1C, 2, 0x00F0U);
    pci_cfg_write(p->bdf, 0x30, 4, 0);
    for (u32 b = 0; b < 2U; b++)
        placed = placed && (p->bar[b].io || p->bar[b].size == 0U || p->bar[b].base != 0U);
    if (open && placed)
        pci_cfg_write(p->bdf, 0x04, 2, cmd | 6U);   /* Memory Space, Bus Master */
    else if (open)
        printk("PCI: bridge %x:%x.%u: its own BAR unset, not forwarding\n",
               (unsigned)(p->bdf >> 8), (unsigned)((p->bdf >> 3) & 0x1FU), (unsigned)(p->bdf & 7U));
}

static void place_bus(struct place *s, u32 bus, u32 depth)
{
    place_bus_bars(s, bus, 0U);
    place_bus_bars(s, bus, 6U);
    for (u32 i = 0; i < pci_n_pdevs && depth < 8U; i++) {
        const struct pci_pdev *p = &pci_pdevs[i];
        u64 lo;

        if ((u32)(p->bdf >> 8) != bus || p->sec <= bus)
            continue;               /* not a bridge on this bus */
        lo = s->next = win_up(s->next);
        place_bus(s, p->sec, depth + 1U);
        s->next = win_up(s->next);
        bridge_windows(p, lo, s->next);
    }
}

void pci_place_bars(u64 base, u64 size)
{
    struct place s = { .next = base, .end = base + size };

    place_bus(&s, CONFIG_PCI_ROOT_BUS, 0);
}

/* bridge `bdf`'s memory (`reg` 0x20) or prefetchable (0x24, its upper
 * halves if 64-bit) window as it is: [*lo, return), empty if closed */
static u64 window(u16 bdf, u32 reg, u64 *lo)
{
    u32 w = pci_cfg_read(bdf, reg, 4);
    bool is64 = reg == 0x24U && (w & 0xFU) == 1U;
    u64 hb = is64 ? pci_cfg_read(bdf, 0x28, 4) : 0U, hl = is64 ? pci_cfg_read(bdf, 0x2C, 4) : 0U;
    u64 end = ((hl << 32) | ((u64)((w >> 16) & 0xFFF0U) << 16)) + WIN_ALIGN;

    *lo = (hb << 32) | ((u64)(w & 0xFFF0U) << 16);
    return end > *lo ? end : *lo;
}

/* A firmware-placed tree: what bridge `br`'s window [lo, end) already
 * holds, up to the address returned -- its subtree's memory BARs and
 * bridge windows (a prefetchable one too: SeaBIOS puts it in the memory
 * window of a parent that has none), and VF BAR arrays the firmware put
 * wholly inside it, which are kept (marked done in `s`). */
static u64 window_used(struct place *s, const struct pci_pdev *br, u64 lo, u64 end)
{
    u64 top = lo;

    for (u32 j = 0; j < pci_n_pdevs; j++) {
        const struct pci_pdev *p = &pci_pdevs[j];
        u32 bus = (u32)(p->bdf >> 8);
        if (bus < br->sec || bus > br->sub)
            continue;
        for (u32 n = 0; n < 12U; n++) {
            u64 len, al;
            u32 reg;
            const struct pci_bar *r = place_slot(j, n, &len, &reg, &al);

            if (r == NULL || r->base == 0U || r->base < lo || r->base >= end ||
                (n >= 6U && len > end - r->base))
                continue;           /* not in the window: a VF array is placed again */
            if (n >= 6U)
                s->done[j] = (u16)(s->done[j] | (1U << n));
            top = r->base + len > top ? r->base + len : top;
        }
        for (u32 reg = 0x20U; p->sec > bus && reg <= 0x24U; reg += 4U) {
            u64 clo, cend = window(p->bdf, reg, &clo);

            if (cend > clo && clo >= lo && clo < end && cend > top)
                top = cend;
        }
    }
    return top;
}

void pci_place_vf_bars(void)
{
    if (full) {
        /* functions left out still decode the firmware's BARs */
        printk("PCI: table full: VF BARs not placed\n");
        return;
    }
    for (u32 k = 0; k < pci_n_sriovs; k++)
        if ((u32)(pci_sriovs[k].pf >> 8) == CONFIG_PCI_ROOT_BUS)
            printk("PCI: %x:%x.%u on the root bus: VF BARs not placed\n",
                   (unsigned)(pci_sriovs[k].pf >> 8), (unsigned)((pci_sriovs[k].pf >> 3) & 0x1FU),
                   (unsigned)(pci_sriovs[k].pf & 7U));
    for (u32 i = 0; i < pci_n_pdevs; i++) {
        const struct pci_pdev *br = &pci_pdevs[i];
        struct place s = { 0 };
        u64 lo, top;

        if (br->sec <= (u32)(br->bdf >> 8))
            continue;               /* not a bridge */
        /* shortcut: the memory window only, so a tight root-port window
         * on a real board leaves VF BARs "does not fit"; use the
         * prefetchable window then, keeping MSI-X tables below 4 GB. */
        s.end = window(br->bdf, 0x20U, &lo);
        s.next = top = window_used(&s, br, lo, s.end);
        place_bus_bars(&s, br->sec, 6U);
        for (u32 k = 0; k < pci_n_sriovs; k++)
            for (u32 b = 0; b < 6U; b++) {
                const struct pci_sriov *v = &pci_sriovs[k];

                /* below the used top: one the firmware placed, kept */
                if ((u32)(v->pf >> 8) == br->sec && v->vf_bar[b].base != 0U)
                    printk("PCI: %x:%x.%u VF BAR%u 0x%lx, %u x 0x%lx, in %x:%x.%u's window 0x%lx-0x%lx "
                           "used to 0x%lx: %s\n",
                           (unsigned)(v->pf >> 8), (unsigned)((v->pf >> 3) & 0x1FU),
                           (unsigned)(v->pf & 7U), (unsigned)b, (unsigned long)v->vf_bar[b].base,
                           (unsigned)v->total, (unsigned long)v->vf_bar[b].size,
                           (unsigned)(br->bdf >> 8), (unsigned)((br->bdf >> 3) & 0x1FU),
                           (unsigned)(br->bdf & 7U), (unsigned long)lo, (unsigned long)(s.end - 1U),
                           (unsigned long)top, v->vf_bar[b].base >= top ? "placed" : "kept");
            }
    }
}

struct pci_sriov *pci_sriov_of(u16 bdf)
{
    for (u32 k = 0; k < pci_n_sriovs; k++)
        if (pci_sriovs[k].pf == bdf)
            return &pci_sriovs[k];
    return NULL;
}

/* RID `rid` (the PF's, as the host or a VM numbers it) plus `d` stays on
 * its bus. */
static bool same_bus(u32 rid, u32 d)
{
    return ((rid + d) >> 8) == (rid >> 8);
}

/* The VF BAR arrays where they were placed: a reset, the guest's or the
 * quiesce's, leaves them 0. */
static void vf_bars_put(const struct pci_sriov *s)
{
    for (u32 b = 0; b < 6U; b++)
        if (s->vf_bar[b].size != 0U) {
            pci_cfg_write(s->pf, s->cap + PCI_SRIOV_VF_BAR + 4U * b, 4, (u32)s->vf_bar[b].base);
            if (s->vf_bar[b].is64)
                pci_cfg_write(s->pf, s->cap + PCI_SRIOV_VF_BAR + 4U * b + 4U, 4,
                              (u32)(s->vf_bar[b].base >> 32));
        }
}

void pci_sriov_restore(const struct pci_sriov *s)
{
    pci_cfg_write(s->pf, s->cap + PCI_SRIOV_CTL, 2, s->ari ? PCI_SRIOV_ARI : 0U);
    vf_bars_put(s);
}

/*
 * VFs about to go on, as pci_sriov_ctl says, recorded and their BARs
 * written back (a PF reset clears them); false if they may not go on.
 * A record keeps `vf` from its reservation on, so pdev_of, which reads
 * the table unlocked, never takes one for an ordinary function.
 * shortcut: TotalVFs records are reserved at the first enable in a table
 * of PCI_PDEV_MAX, so a NIC with 64 VFs is refused even for two; record
 * NumVFs, or grow the table, for such a board.
 */
static bool vfs_on(struct pci_sriov *s, u16 vbdf)
{
    u32 c = s->cap, n = pci_cfg_read(s->pf, c + PCI_SRIOV_NUM, 2), k = (u32)(s - pci_sriovs);
    u32 off = pci_cfg_read(s->pf, c + SRIOV_OFFSET, 2), st = pci_cfg_read(s->pf, c + SRIOV_OFFSET + 2U, 2);
    u32 dev = pci_cfg_read(s->pf, c + SRIOV_VF_DEV, 2), last;
    const struct pci_pdev *pf = NULL;

    for (u32 i = 0; i < pci_n_pdevs && pf == NULL; i++)
        if (pci_pdevs[i].bdf == s->pf && pci_pdevs[i].vf == 0U)
            pf = &pci_pdevs[i];
    /* VF Stride is unused for one VF (PCIe 9.3.3.10) */
    if (pf == NULL || n == 0U || n > s->total || off == 0U || (n > 1U && st == 0U))
        return false;
    last = off + st * (n - 1U);
    if (!same_bus(s->pf, last) || !same_bus(vbdf, last))
        return false;
    for (u32 b = 0; b < 6U; b++) {
        const struct pci_bar *r = &s->vf_bar[b];

        if (r->size != 0U && (r->io || r->base == 0U || ((r->base | r->size) & 0xFFFU) != 0U))
            return false;
    }
    for (u32 i = 0; i < n; i++)
        for (u32 j = 0; j < pci_n_pdevs; j++)
            if (pci_pdevs[j].bdf == s->pf + off + st * i && pci_pdevs[j].vf != k + 1U)
                return false;   /* a function, or another PF's VF (on or off), has that RID */
    if (s->vfs == 0U) {
        if (pci_n_pdevs + s->total > PCI_PDEV_MAX)
            return false;
        s->vfs = pci_n_pdevs;
        for (u32 i = 0; i < s->total; i++)     /* no BDF a function has */
            pci_pdevs[s->vfs + i] = (struct pci_pdev){ .bdf = 0xFFFFU, .vf = (u8)(k + 1U) };
        __atomic_store_n(&pci_n_pdevs, pci_n_pdevs + s->total, __ATOMIC_RELEASE);
    }
    for (u32 i = 0; i < n; i++) {
        struct pci_pdev *v = &pci_pdevs[s->vfs + i];

        /* No VF configuration read: none may come for 100 ms after VF
         * Enable (PCIe 9.3.3.3.1); the class is the PF's. */
        v->vendor = pf->vendor;
        v->device = (u16)dev;
        v->cls = pf->cls;
        for (u32 b = 0; b < 6U; b++)
            v->bar[b] = (struct pci_bar){ .base = s->vf_bar[b].size == 0U ? 0U :
                                                  s->vf_bar[b].base + s->vf_bar[b].size * i,
                                          .size = s->vf_bar[b].size, .is64 = s->vf_bar[b].is64 };
        v->bdf = (u16)(s->pf + off + st * i);
    }
    vf_bars_put(s);
    s->num = (u16)n;
    s->offset = (u16)off;
    s->stride = (u16)st;
    return true;
}

void pci_sriov_ctl(struct pci_sriov *s, u16 vbdf, u32 want)
{
    u32 a = s->cap + PCI_SRIOV_CTL, cur = pci_cfg_read(s->pf, a, 2);
    bool start = (want & PCI_SRIOV_VFE) != 0U && (cur & PCI_SRIOV_VFE) == 0U;

    /* ARI Capable Hierarchy moves every PF's VF RIDs: the device's, as
     * pci_vdev's DEVCTL2_KEEP */
    want = (want & (PCI_SRIOV_VFE | PCI_SRIOV_MSE)) | (cur & PCI_SRIOV_ARI);
    /* a VF another VM holds stays there and decoding (pci_vf_lend) */
    if (s->lent != 0U) {
        s->off_due = (want & PCI_SRIOV_VFE) == 0U;
        want |= cur & (PCI_SRIOV_VFE | PCI_SRIOV_MSE);
    }
    if (start && !vfs_on(s, vbdf)) {
        printk("PCI: %x:%x.%u VFs refused\n", (unsigned)(s->pf >> 8),
               (unsigned)((s->pf >> 3) & 0x1FU), (unsigned)(s->pf & 7U));
        want &= ~PCI_SRIOV_VFE;
        start = false;
    }
    if ((want & PCI_SRIOV_VFE) == 0U)
        __atomic_store_n(&s->on, false, __ATOMIC_RELEASE);  /* not seen, then gone */
    pci_cfg_write(s->pf, a, 2, want);
    if (start)
        __atomic_store_n(&s->on, true, __ATOMIC_RELEASE);   /* there, then seen */
}

u32 pci_bar_read32(u64 pa)
{
    return (pa >> 32) == 0U ? *(volatile u32 *)(uintptr_t)pa : 0U;
}

void pci_bar_write32(u64 pa, u32 val)
{
    if ((pa >> 32) == 0U)
        *(volatile u32 *)(uintptr_t)pa = val;
}

/* The bridge whose secondary bus is `bus` (not the root bus), or NULL. */
static const struct pci_pdev *bridge_to(u32 bus)
{
    for (u32 i = 0; bus != CONFIG_PCI_ROOT_BUS && i < pci_n_pdevs; i++)
        if (pci_pdevs[i].sec == bus)
            return &pci_pdevs[i];
    return NULL;
}

/* The Root Port `p` is under, or NULL (the root bus, or not through PCIe ports
 * that forward). A downstream port's parent is its switch's upstream
 * port; anything else's is a downstream or a root port. */
static const struct pci_pdev *root_port_of(const struct pci_pdev *p)
{
    bool want_up = false;       /* the child is a downstream port */

    for (u32 hop = 0; hop < 16U && (p->bdf >> 8) != CONFIG_PCI_ROOT_BUS; hop++) {
        const struct pci_pdev *b = bridge_to(p->bdf >> 8);

        if (b == NULL || (pci_cfg_read(b->bdf, 0x04, 2) & 2U) == 0U ||
            (want_up ? b->port != PCI_PORT_UP : b->port != PCI_PORT_ROOT && b->port != PCI_PORT_DOWN))
            return NULL;
        if (b->port == PCI_PORT_ROOT)
            return (b->bdf >> 8) == CONFIG_PCI_ROOT_BUS ? b : NULL;
        want_up = b->port == PCI_PORT_DOWN;
        p = b;
    }
    return NULL;
}

bool pci_pt_upstream_ok(const struct pci_pdev *p)
{
    return (p->bdf >> 8) == CONFIG_PCI_ROOT_BUS || root_port_of(p) != NULL;
}

u16 pci_pt_vbdf(const struct pci_pdev *p)
{
    const struct pci_pdev *b = bridge_to(p->bdf >> 8);

    return (u16)(b == NULL ? p->bdf & 0xFFU : (b->bdf & 0xF8U) | (p->bdf & 7U));
}

int pci_pt_vbdf_free(const struct pci_vdev *held, u32 n, const struct pci_pdev *p, u32 reserved)
{
    u32 v = pci_pt_vbdf(p), slot = v >> 3;

    if (p->vf == 0U)
        return (int)v;
    for (u32 tries = 0; tries < 32U; tries++, slot = (slot + 1U) & 31U) {
        bool used = ((reserved >> slot) & 1U) != 0U;

        for (u32 i = 0; i < n && !used; i++)
            used = held[i].p != NULL && (u32)(held[i].vbdf >> 3) == slot;
        if (!used)
            return (int)(slot << 3);
    }
    return -1;
}

void pci_pt_group(const struct pci_pdev *p, u32 *lo, u32 *hi)
{
    const struct pci_pdev *r = root_port_of(p);

    *lo = *hi = p->bdf;
    if (r == NULL)
        return;
    for (u32 i = 0; i < pci_n_pdevs; i++) {
        const struct pci_pdev *b = &pci_pdevs[i];
        u32 bus = b->bdf >> 8;

        if (bus >= r->sec && bus <= r->sub && b->port == PCI_PORT_DOWN && !b->acs) {
            *lo = (u32)r->sec << 8;
            *hi = (u32)r->sub << 8 | 0xFFU;
            return;
        }
    }
}

u32 pci_intx_route(u16 bdf, u32 pin, u32 *slot)
{
    u32 dev = (bdf >> 3) & 0x1FU, p0 = pin - 1U;

    for (u32 hop = 0; hop < 16U && (bdf >> 8) != CONFIG_PCI_ROOT_BUS; hop++) {
        const struct pci_pdev *b = bridge_to(bdf >> 8);

        if (b == NULL)
            return 0;
        /* the bridge's secondary-bus swizzle. shortcut: by the device
         * number, as QEMU does; under ARI forwarding (never turned on
         * here) a function past 7 swizzles as device 0 -- VFs, the only
         * such functions passed through, have no INTx */
        p0 = (p0 + dev) % 4U;
        bdf = b->bdf;
        dev = (bdf >> 3) & 0x1FU;
    }
    if ((bdf >> 8) != CONFIG_PCI_ROOT_BUS)
        return 0;
    *slot = dev;
    return p0 + 1U;
}

bool pci_pt_hyp(const struct pci_pdev *p)
{
    return (p->cls >> 8) == 0x06U || p->cls == 0x0806U;
}

void pci_pt_log(const char *who, const struct pci_pdev *p, u32 vm_id)
{
    printk("%s PCI %x:%x.%u %x:%x -> VM%u\n", who, (unsigned)(p->bdf >> 8),
           (unsigned)((p->bdf >> 3) & 0x1FU), (unsigned)(p->bdf & 7U),
           (unsigned)p->vendor, (unsigned)p->device, (unsigned)vm_id);
    for (u32 i = 0; i < 6U; i++)
        if (p->bar[i].size != 0U)
            printk("%s   BAR%u %s 0x%lx +0x%lx\n", who, (unsigned)i, p->bar[i].io ? "io" : "mem",
                   (unsigned long)p->bar[i].base, (unsigned long)p->bar[i].size);
}

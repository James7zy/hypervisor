/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-022, HV-037/ARM: host PCI enumeration and BAR placement (see <pci.h>);
 * the configuration access is the arch's. */
#include <types.h>
#include <printk.h>
#include <pci.h>

struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
u32 pci_n_pdevs;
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

/* HV-061: the capabilities pci_vdev shadows. An MSI-X table or PBA must
 * lie inside an implemented memory BAR, or the function keeps no MSI-X. */
static bool msix_fits(const struct pci_pdev *p, u32 ob, u64 len)
{
    const struct pci_bar *b = &p->bar[ob & 7U];

    return (ob & 7U) < 6U && !b->io && b->size != 0U && (ob & ~7U) + len <= b->size;
}

static void scan_caps(struct pci_pdev *p)
{
    u32 c = (pci_cfg_read(p->bdf, 0x06, 2) & 0x10U) != 0U ? pci_cfg_read(p->bdf, 0x34, 1) & 0xFCU : 0U;

    for (u32 n = 0; c >= 0x40U && n < 48U; n++) {
        u32 id = pci_cfg_read(p->bdf, c, 1);

        if (id == 0x05U && p->msi == 0U) {
            p->msi = (u8)c;
            p->msi_ctl = (u16)pci_cfg_read(p->bdf, c + 2U, 2);
        } else if (id == 0x11U && p->msix == 0U) {
            p->msix_n = (u16)((pci_cfg_read(p->bdf, c + 2U, 2) & 0x7FFU) + 1U);
            p->msix_tbl = pci_cfg_read(p->bdf, c + 4U, 4);
            p->msix_pba = pci_cfg_read(p->bdf, c + 8U, 4);
            if (msix_fits(p, p->msix_tbl, 16ULL * p->msix_n) &&
                msix_fits(p, p->msix_pba, 8ULL * ((p->msix_n + 63U) / 64U)))
                p->msix = (u8)c;
        }
        c = pci_cfg_read(p->bdf, c + 1U, 1) & 0xFCU;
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
            if ((hdr & 0x7FU) == 1U && depth < 8U) {
                u32 sec = pci_cfg_read(bdf, 0x19, 1);

                if (sec > bus)
                    scan_bus(sec, depth + 1U);
            } else if ((hdr & 0x7FU) == 0U && pci_n_pdevs == PCI_PDEV_MAX) {
                if (!full)
                    printk("PCI: table full, %x:%x.%u and later not recorded\n",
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
                scan_caps(p);
                if (!host)
                    pci_cfg_write(bdf, 0x04, 2, cmd);
            }
            if (f == 0U && !(hdr & 0x80U))
                break;              /* single-function device */
        }
}

void pci_scan(void)
{
    pci_n_pdevs = 0;
    scan_bus(0, 0);
}

/* shortcut: bus 0 only -- a BAR behind a bridge needs the bridge's
 * window programmed too; place them when a board has bridges. */
void pci_place_bars(u64 base, u64 size)
{
    u64 next = base, end = base + size;
    u8 done[PCI_PDEV_MAX] = { 0 };

    for (;;) {
        struct pci_bar *r = NULL;
        u32 di = 0, bi = 0;

        for (u32 i = 0; i < pci_n_pdevs; i++)
            for (u32 b = 0; b < 6U; b++) {
                const struct pci_bar *c = &pci_pdevs[i].bar[b];

                if ((pci_pdevs[i].bdf >> 8) == 0U && !c->io && c->size != 0U &&
                    (done[i] & (1U << b)) == 0U && (r == NULL || c->size > r->size)) {
                    r = &pci_pdevs[i].bar[b];
                    di = i;
                    bi = b;
                }
            }
        if (r == NULL)
            return;
        done[di] = (u8)(done[di] | (1U << bi));

        u64 align = r->size < 0x1000U ? 0x1000U : r->size;
        u64 at = (next + align - 1U) & ~(align - 1U);
        u16 bdf = pci_pdevs[di].bdf;

        if (at < next || at > end || r->size > end - at ||
            (!r->is64 && at + r->size > 0x100000000ULL)) {
            printk("PCI: %x:%x.%u BAR%u (0x%lx) does not fit, left unset\n",
                   (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1FU), (unsigned)(bdf & 7U),
                   (unsigned)bi, (unsigned long)r->size);
            r->base = 0;
            continue;
        }
        r->base = at;
        next = at + align;
        pci_cfg_write(bdf, 0x10U + 4U * bi, 4, (u32)at);    /* the type bits are read-only */
        if (r->is64)
            pci_cfg_write(bdf, 0x14U + 4U * bi, 4, (u32)(at >> 32));
    }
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

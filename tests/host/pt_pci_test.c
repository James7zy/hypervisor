/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: enumeration and BAR placement (common pci.c;
 * bridges numbered, windows around their buses) over a fake ECAM, then arch/arm64/guest/pt_pci.c's create-time
 * checks and the VM's trapped ECAM window, over fake IOMMU, Stage-2 and
 * MMIO bus hooks; the Function Level Reset of a function that stops for
 * its VM or goes back, and before its first VM, over a fake reset and
 * clock; the bus mastering,
 * MSI, MSI-X and INTx firmware left on; last, what a VM sees of an MSI or
 * MSI-X capability not recorded and of INTx Disable, and the MSI Mask Bits
 * it leaves.
 */
#include <string.h>
#include <board.h>
#include <iommu.h>
#include <mmio.h>
#include <pci.h>
#include <vm.h>
#include <vm_config.h>
#include <vm_mem.h>
#include <hypercall.h>
#include <ptdev.h>
#include "host_test.h"
#include "../../hypervisor/arch/arm64/guest/pt_pci.h"

int tests_run;
int tests_failed;

int printk(const char *fmt, ...) { (void)fmt; return 0; }

/* ---- the fake bus ---------------------------------------------------- */

struct fn {
    u16 bdf;
    u8  cs[4096];
    u64 size[6];        /* a 64-bit BAR's size sits in its low slot */
    u32 vf_cap;         /* a PF: its SR-IOV capability, VF BARs sized by vf_size */
    u64 vf_size[6];
    u16 vf_of;          /* a VF: its PF, absent while the PF's VFs are off */
    /* A Function Level Reset, as PCIe r6.0 6.6.2 has it (pci_cfg_write
     * starts one): through Initiate FLR in Device Control when the
     * PCIe capability at `pcie` has DevCap FLR, or through the AF
     * capability at `af`. It clears what the last guest left running
     * (`armed`: a DMA ring still enabled), the command register, the BAR
     * addresses, MSI-X Enable, Device Control (2) and VF Enable; for
     * 100 ms, plus `extra` (Configuration RRS), the function answers no
     * configuration access (all ones, writes dropped). Transactions
     * Pending (AF: TP) reads set until `trpnd`. */
    u8  pcie, af, msix;
    bool armed;
    u32 flr_n, flr_cmd, early;
    bool trpnd_at_flr;
    u64 flr_t, ready_at, extra, first_after, trpnd;
    u8  ctl[2];         /* Message Controls watched (0: none), and the writes to each */
    u32 ctl_w[2];
};

static struct fn fns[16];
static u32 nfns;
static u32 cfg_writes;

/* The hypervisor keeps it: a bridge, by class or by header type, an IOMMU. */
static bool hyp_cls(const struct fn *f)
{
    return (f->cs[0x0E] & 0x7FU) == 1U || f->cs[0x0B] == 0x06U || (f->cs[0x0B] == 0x08U && f->cs[0x0A] == 0x06U);
}
/* BARs of the others written all ones (sized), and how many of those
 * writes found I/O, Memory Space or Bus Master still on */
static u32 sizings, sizings_on;
/* MSI or MSI-X Enables turned off in the others, and how many of those
 * writes found INTx Disable clear */
static u32 msi_offs, msi_offs_intx;

static void put32(u8 *cs, u32 off, u32 v) { memcpy(cs + off, &v, 4); }
static u32 get32(const u8 *cs, u32 off) { u32 v; memcpy(&v, cs + off, 4); return v; }

/* the capability header at `dw` is an MSI's or MSI-X's, its Enable on */
static bool msi_en(const struct fn *f, u32 dw)
{
    u32 h = get32(f->cs, dw);

    return ((h & 0xFFU) == 0x05U && (h & 0x10000U) != 0U) || ((h & 0xFFU) == 0x11U && (h >> 31) != 0U);
}

static struct fn *add(u16 bdf, u32 id, u32 cls, u8 hdr)
{
    struct fn *f = &fns[nfns++];

    memset(f, 0, sizeof(*f));
    f->bdf = bdf;
    put32(f->cs, 0x00, id);
    put32(f->cs, 0x08, cls << 16);
    f->cs[0x0E] = hdr;
    return f;
}

/* BAR i: `flags` its type bits (1 io, 0x4 64-bit, 0x8 prefetchable). */
static void bar(struct fn *f, u32 i, u64 size, u32 flags)
{
    f->size[i] = size;
    put32(f->cs, 0x10U + 4U * i, flags);
}

/* hv_timer's clock: 1 MHz, a millisecond a reading. */
static u64 now_t;
u64 cpu_arch_now(void) { return now_t += 1000U; }
u64 cpu_arch_timer_freq(void) { return 1000000U; }
#define FLR_WAIT 100000U        /* 100 ms in those counts */

/* `off`, `size` reach byte `at` of the function's space. */
static bool covers(u32 off, u32 size, u32 at) { return at >= off && at < off + size; }

static void flr(struct fn *f)
{
    f->flr_n++;
    f->flr_t = now_t;
    f->flr_cmd = get32(f->cs, 0x04) & 0xFFFFU;
    f->trpnd_at_flr = now_t < f->trpnd;
    f->first_after = 0;
    f->ready_at = f->extra > ~0ULL / 2U ? ~0ULL : now_t + FLR_WAIT + f->extra;
    f->armed = false;
    f->cs[0x04] = 0;
    f->cs[0x05] = 0;
    f->cs[0x0C] = 0;                                /* Cache Line Size */
    f->cs[0x3C] = 0;                                /* Interrupt Line */
    for (u32 i = 0; i < 6U; i++)
        put32(f->cs, 0x10U + 4U * i, f->size[i] != 0U ? get32(f->cs, 0x10U + 4U * i) & 0xFU : 0U);
    if (f->msix != 0U)
        f->cs[f->msix + 3U] &= 0x3FU;
    if (f->pcie != 0U) {
        f->cs[f->pcie + 8U] = 0x10;                 /* Device Control as reset leaves it */
        f->cs[f->pcie + 9U] = 0x28;
        f->cs[f->pcie + 0x28U] = 0;
        f->cs[f->pcie + 0x29U] = 0;
    }
    if (f->vf_cap != 0U) {
        f->cs[f->vf_cap + 8U] &= 0xE0U;             /* VF Enable, VF MSE, ARI off */
        put32(f->cs, f->vf_cap + 0x10U, 0);         /* NumVFs */
        put32(f->cs, f->vf_cap + 0x20U, 1);         /* System Page Size: 4 KB */
        for (u32 i = 0; i < 6U; i++)                /* VF BARs: their type bits */
            put32(f->cs, f->vf_cap + 0x24U + 4U * i,
                  f->vf_size[i] != 0U ? get32(f->cs, f->vf_cap + 0x24U + 4U * i) & 0xFU : 0U);
    }
}

/* An access to `f`: when it comes after an FLR, and whether within 100 ms. */
static void touch(struct fn *f)
{
    if (f->flr_n == 0U)
        return;
    if (f->first_after == 0U)
        f->first_after = now_t;
    if (now_t < f->flr_t + FLR_WAIT)
        f->early++;
}

static struct fn *lookup(u16 bdf)
{
    for (u32 i = 0; i < nfns; i++)
        if (fns[i].bdf == bdf) {
            const struct fn *pf = fns[i].vf_of != 0U ? lookup(fns[i].vf_of) : NULL;

            return pf != NULL && (pf->cs[pf->vf_cap + 8U] & 1U) == 0U ? NULL : &fns[i];
        }
    /* 00:07.0 is single-function, but its function 1 decodes too. */
    return bdf == PCI_BDF(0, 7, 1) ? lookup(PCI_BDF(0, 7, 0)) : NULL;
}

u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    struct fn *f = lookup(bdf);
    u32 v = 0xFFFFFFFFU;

    if (f != NULL) {
        touch(f);
        if (now_t < f->ready_at) {
            now_t += 10U;                           /* the read's own retries */
            return size == 4U ? v : v & ((1U << (8U * size)) - 1U);
        }
        memcpy(&v, f->cs + off, size);
        if (now_t < f->trpnd && f->pcie != 0U && covers(off, size, f->pcie + 0x0AU))
            v |= 0x20U << (8U * (f->pcie + 0x0AU - off));      /* Transactions Pending */
        else if (now_t < f->trpnd && f->af != 0U && covers(off, size, f->af + 5U))
            v |= 1U << (8U * (f->af + 5U - off));              /* TP */
    }
    return size == 4U ? v : v & ((1U << (8U * size)) - 1U);
}

/* BAR i of the array at `reg`, sized by sz[]. */
static void bar_write(struct fn *f, u32 reg, const u64 *sz, u32 i, u32 val)
{
    u32 off = reg + 4U * i, type = get32(f->cs, off) & 0xFU;
    bool hi = i > 0U && sz[i] == 0U && (get32(f->cs, off - 4U) & 0x7U) == 0x4U;
    u64 mask = hi ? ~(sz[i - 1U] - 1U) >> 32 : ~(sz[i] - 1U);

    if (hi)
        put32(f->cs, off, val & (u32)mask);
    else if (sz[i] == 0U)
        put32(f->cs, off, 0);
    else
        put32(f->cs, off, (val & (u32)mask & ((type & 1U) ? ~3U : ~0xFU)) | type);
}

/* A BAR keeps the address bits its size decodes and its type bits; so
 * does a PF's VF BAR. */
void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    struct fn *f = lookup(bdf);
    u32 vf = f != NULL ? f->vf_cap + 0x24U : 0U;
    bool en = f != NULL && off >= 0x40U && off < 0x100U && !hyp_cls(f) && msi_en(f, off & ~3U);

    cfg_writes++;
    if (f == NULL || off >= 0x1000U)
        return;
    touch(f);
    for (u32 k = 0; k < 2U; k++)
        f->ctl_w[k] += f->ctl[k] != 0U && off < f->ctl[k] + 2U && off + size > f->ctl[k];
    if (now_t < f->ready_at)
        return;                                     /* an FLR under way drops it */
    /* A bridge (header type 1) has two BARs; 0x18 up are its buses and windows. */
    if (off >= 0x10U && off < ((f->cs[0x0E] & 0x7FU) == 1U ? 0x18U : 0x28U) && size == 4U) {
        if (val == ~0U && !hyp_cls(f)) {
            sizings++;
            sizings_on += (f->cs[0x04] & 7U) != 0U;
        }
        bar_write(f, 0x10U, f->size, (off - 0x10U) / 4U, val);
    }
    else if (f->vf_cap != 0U && off >= vf && off < vf + 24U && size == 4U)
        bar_write(f, vf, f->vf_size, (off - vf) / 4U, val);
    else
        memcpy(f->cs + off, &val, size);
    if (en && !msi_en(f, off & ~3U)) {
        msi_offs++;
        msi_offs_intx += (f->cs[0x05] & 4U) == 0U;
    }
    if (f->pcie != 0U && covers(off, size, f->pcie + 9U) && (f->cs[f->pcie + 9U] & 0x80U) != 0U &&
        (get32(f->cs, f->pcie + 4U) & (1U << 28)) != 0U)
        flr(f);
    else if (f->af != 0U && covers(off, size, f->af + 4U) && (f->cs[f->af + 4U] & 1U) != 0U &&
             (f->cs[f->af + 3U] & 2U) != 0U)
        flr(f);
    if (f->pcie != 0U)
        f->cs[f->pcie + 9U] &= 0x7FU;               /* Initiate FLR reads 0 */
    if (f->af != 0U)
        f->cs[f->af + 4U] &= 0xFEU;
}

static void board(void)
{
    struct fn *f;

    nfns = 0;
    add(PCI_BDF(0, 0, 0), 0x00081B36U, 0x0600U, 0);         /* gpex host bridge */
    f = add(PCI_BDF(0, 1, 0), 0x10001AF4U, 0x0200U, 0x80);   /* multi-function */
    bar(f, 0, 0x20, 1);                                      /* io: never placed */
    bar(f, 1, 0x1000, 0);
    bar(f, 4, 0x4000, 0xC);                                  /* 64-bit prefetchable */
    put32(f->cs, 0x24, 0x12);                                /* its upper half: junk */
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00025011U);                         /* MSI-X, 3 vectors */
    put32(f->cs, 0x44, 0x00000004U);                         /* table: BAR4 + 0 */
    put32(f->cs, 0x48, 0x00000804U);                         /* PBA: BAR4 + 0x800 */
    put32(f->cs, 0x50, 0x00800005U);                         /* MSI, 64-bit, last */
    f = add(PCI_BDF(0, 1, 2), 0x0001ABCDU, 0x0601U, 0);      /* an ISA bridge */
    bar(f, 0, 0x2000, 0);
    f = add(PCI_BDF(0, 2, 0), 0x11E81234U, 0x00FFU, 0);      /* edu */
    bar(f, 0, 0x100000, 0);
    f->cs[0x06] = 0x10;                                      /* capabilities */
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00000005U);                         /* MSI, last */
    f = add(PCI_BDF(0, 3, 0), 0x11E81234U, 0x00FFU, 0);
    bar(f, 0, 0x100000, 0);
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00005011U);                         /* MSI-X, 1 vector */
    put32(f->cs, 0x44, 0x00100000U);                         /* past BAR0's end */
    put32(f->cs, 0x50, 0x00000011U);                         /* a second one */
    put32(f->cs, 0x54, 0x00000001U);                         /* in BAR1: none */
    f = add(PCI_BDF(0, 4, 0), 0x00011B36U, 0x0604U, 1);      /* a bridge to bus 1 */
    f->cs[0x19] = 1;                                         /* numbered by firmware */
    f->cs[0x1A] = 1;
    f = add(PCI_BDF(1, 0, 0), 0x11E81234U, 0x00FFU, 0);
    bar(f, 0, 0x100000, 0);
    /* a PCIe Root Port no firmware numbered, with its own (MSI-X)
     * BAR; 00:04.0 above is a PCI-to-PCI bridge (no PCIe capability). */
    f = add(PCI_BDF(0, 8, 0), 0x000C1B36U, 0x0604U, 0x81);   /* multi-function */
    bar(f, 0, 0x1000, 0);
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00420010U);                         /* PCIe, Root Port, last */
    f = add(PCI_BDF(2, 0, 0), 0x0002ABCDU, 0x0880U, 0);
    bar(f, 0, 0x2000, 0);
    /* a second Root Port in the same slot: what is behind
     * it is seen at 00:08.0 as well. */
    f = add(PCI_BDF(0, 8, 1), 0x000C1B36U, 0x0604U, 1);
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00420010U);
    f = add(PCI_BDF(3, 0, 0), 0x0003ABCDU, 0x0880U, 0);
    bar(f, 0, 0x1000, 0);
    f = add(PCI_BDF(0, 5, 0), 0x0005ABCDU, 0x0880U, 0);
    bar(f, 0, 0x100, 0);                                     /* under a page */
    bar(f, 1, 0x100, 0);
    f = add(PCI_BDF(0, 6, 0), 0x0006ABCDU, 0x0880U, 0);
    bar(f, 0, 0x40000000, 0);                                /* 1 GB: no room */
    f = add(PCI_BDF(0, 7, 0), 0x0007ABCDU, 0x0880U, 0);
    bar(f, 0, 0x1000, 0);
}

static const struct pci_pdev *pdev(u16 bdf)
{
    for (u32 i = 0; i < pci_n_pdevs; i++)
        if (pci_pdevs[i].bdf == bdf)
            return &pci_pdevs[i];
    return NULL;
}

static u32 reg(u16 bdf, u32 off) { return get32(lookup(bdf)->cs, off); }

static void test_scan(void)
{
    /* Firmware's scan (x86): an unnumbered bridge is neither numbered nor walked. */
    board();
    pci_scan(false);
    TEST_ASSERT(pci_n_pdevs == 12U && pdev(PCI_BDF(2, 0, 0)) == NULL &&
                reg(0x40, 0x18) == 0U && pdev(PCI_BDF(1, 0, 0)) != NULL);
    board();
    pt_pci_init();
    /* Every function, bridges included; 00:01.1 is absent, 00:07.1
     * is not a second function. */
    TEST_ASSERT(pci_n_pdevs == 14U && pdev(0x41)->sec == 3U && pdev(0x300) != NULL);
    TEST_ASSERT(pdev(PCI_BDF(0, 7, 1)) == NULL);
    TEST_ASSERT(pdev(PCI_BDF(1, 0, 0)) != NULL && pdev(PCI_BDF(0, 1, 2)) != NULL);
    /* The firmware's numbers kept; the unnumbered bridge takes the next
     * bus, primary 0, subordinate closed on its subtree. */
    TEST_ASSERT(pdev(0x20)->sec == 1U && pdev(0x20)->sub == 1U && reg(0x20, 0x18) == 0x00010100U);
    TEST_ASSERT(pdev(0x40)->sec == 2U && pdev(0x40)->sub == 2U &&
                (reg(0x40, 0x18) & 0xFFFFFFU) == 0x020200U);
    TEST_ASSERT(pdev(PCI_BDF(2, 0, 0)) != NULL && pdev(0x40)->bar[0].size == 0x1000U &&
                pdev(0x40)->bar[1].size == 0U && pdev(0x10)->sec == 0U);
    TEST_ASSERT(pdev(0x40)->port == PCI_PORT_ROOT && pdev(0x20)->port == 0U && pdev(0x10)->port == 0U);
    TEST_ASSERT(pdev(0x10)->vendor == 0x1234U && pdev(0x10)->device == 0x11E8U &&
                pdev(0x10)->cls == 0x00FFU);
    TEST_ASSERT(pdev(0x08)->bar[0].io && pdev(0x08)->bar[0].size == 0x20U);
    TEST_ASSERT(pdev(0x08)->bar[4].is64 && pdev(0x08)->bar[4].size == 0x4000U);
    /* MSI and MSI-X as found; an MSI-X structure outside an
     * implemented memory BAR leaves the function without MSI-X. */
    TEST_ASSERT(pdev(0x08)->msix == 0x40U && pdev(0x08)->msix_n == 3U &&
                pdev(0x08)->msix_tbl == 0x4U && pdev(0x08)->msix_pba == 0x804U);
    TEST_ASSERT(pdev(0x08)->msi == 0x50U && pdev(0x08)->msi_ctl == 0x0080U);
    TEST_ASSERT(pdev(0x10)->msi == 0x40U && pdev(0x10)->msix == 0U);
    TEST_ASSERT(pdev(0x18)->msix == 0U && pdev(0x18)->msi == 0U && pdev(0x30)->msix == 0U);
}

/* Largest first from BOARD_PCIE_MMIO, each on its own pages; I/O and what
 * does not fit stay 0; a function's decoding stays off. Then each
 * bridge's subtree in a 1 MB-aligned window, the bridge forwarding. */
static void test_place(void)
{
    const u64 w = BOARD_PCIE_MMIO;

    TEST_ASSERT(pdev(0x30)->bar[0].base == 0U);                     /* 1 GB */
    TEST_ASSERT(pdev(0x10)->bar[0].base == w && reg(0x10, 0x10) == (u32)w);
    TEST_ASSERT(pdev(0x18)->bar[0].base == w + 0x100000U);
    TEST_ASSERT(pdev(0x08)->bar[4].base == w + 0x200000U);
    TEST_ASSERT(reg(0x08, 0x20) == (u32)(w + 0x200000U) + 0xCU && reg(0x08, 0x24) == 0U);
    TEST_ASSERT(pdev(0x0A)->bar[0].base == w + 0x204000U);           /* 8 KB */
    TEST_ASSERT(pdev(0x08)->bar[1].base == w + 0x206000U);           /* 4 KB, ties by BDF */
    TEST_ASSERT(pdev(0x38)->bar[0].base == w + 0x207000U);
    TEST_ASSERT(pdev(0x40)->bar[0].base == w + 0x208000U);           /* the root port's */
    TEST_ASSERT(pdev(0x28)->bar[0].base == w + 0x209000U);           /* 256 B, a page */
    TEST_ASSERT(pdev(0x28)->bar[1].base == w + 0x20A000U);           /* ... each */
    TEST_ASSERT(pdev(0x08)->bar[0].base == 0U);                      /* io */
    /* Bus 1 from the next MB, bus 2 from the one after; memory window
     * base / limit as address bits 31:20 (a 1 MB window: equal halves),
     * prefetchable and I/O windows closed. */
    TEST_ASSERT(pdev(0x100)->bar[0].base == w + 0x300000U && reg(0x100, 0x10) == (u32)w + 0x300000U);
    TEST_ASSERT(reg(0x20, 0x20) == ((u32)(w + 0x300000U) >> 16) * 0x10001U);
    TEST_ASSERT(pdev(0x200)->bar[0].base == w + 0x400000U);
    TEST_ASSERT(reg(0x40, 0x20) == ((u32)(w + 0x400000U) >> 16) * 0x10001U);
    TEST_ASSERT(reg(0x40, 0x24) == 0x0000FFF0U && (reg(0x40, 0x1C) & 0xFFFFU) == 0x00F0U);
    for (u32 i = 0; i < nfns; i++)
        TEST_ASSERT((fns[i].cs[0x04] & 7U) == ((fns[i].cs[0x0E] & 0x7FU) == 1U ? 6U : 0U));
}

/* Across 4 GB: a 64-bit BAR may go above it, a 32-bit one may not. */
static void test_place_4g(void)
{
    pci_place_bars(0xFFE00000ULL, 0x400000ULL);
    TEST_ASSERT(pdev(0x10)->bar[0].base == 0xFFE00000ULL);
    TEST_ASSERT(pdev(0x18)->bar[0].base == 0xFFF00000ULL);
    TEST_ASSERT(pdev(0x08)->bar[4].base == 0x100000000ULL && reg(0x08, 0x24) == 1U);
    TEST_ASSERT(pdev(0x0A)->bar[0].base == 0U && pdev(0x08)->bar[1].base == 0U);
    /* Behind a bridge, 32-bit only: past 4 GB, nothing fits; window closed. */
    TEST_ASSERT(pdev(0x100)->bar[0].base == 0U && reg(0x20, 0x20) == 0x0000FFF0U);
    /* Back to the board's window for the rest. */
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    TEST_ASSERT(pdev(0x10)->bar[0].base == BOARD_PCIE_MMIO);
}

/* A PF with its SR-IOV capability at `cap`: VF MSE and ARI hierarchy set. */
static struct fn *pf(u16 bdf, u32 cap, u16 total)
{
    struct fn *f = add(bdf, 0x10C98086U, 0x0200U, 0);

    f->vf_cap = cap;
    put32(f->cs, cap, 0x00010010U);                 /* SR-IOV, version 1, last */
    put32(f->cs, cap + 0x08U, 0x18U);
    put32(f->cs, cap + 0x0CU, (u32)total << 16 | total);
    return f;
}

/* A PF behind a root port (AER, ARI, then SR-IOV, as QEMU's igb); on bus
 * 0 one with no VFs, one past the table, one whose VFs were left on, a
 * chain that loops and one that points below 0x100. */
static void test_sriov(void)
{
    const u64 w = BOARD_PCIE_MMIO;
    struct fn *f;

    nfns = 0;
    add(PCI_BDF(0, 0, 0), 0x00081B36U, 0x0600U, 0);
    f = add(PCI_BDF(0, 1, 0), 0x000C1B36U, 0x0604U, 1);       /* root port */
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00420010U);
    f = pf(PCI_BDF(1, 0, 0), 0x160U, 7U);
    bar(f, 0, 0x20000, 0);
    bar(f, 3, 0x1000, 0);
    put32(f->cs, 0x100, 0x15010001U);                         /* AER, next 0x150 */
    put32(f->cs, 0x150, 0x1601000EU);                         /* ARI, next 0x160 */
    put32(f->cs, 0x160, 0x17010010U);                         /* SR-IOV, next 0x170: junk */
    put32(f->cs, 0x174, 0x00020080U);                         /* First VF Offset, Stride */
    put32(f->cs, 0x178, 0x10CA0000U);                         /* VF Device ID */
    put32(f->cs, 0x180, 1U);                                  /* System Page Size: 4 KB */
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00026010U);                          /* PCIe endpoint, next 0x60 */
    put32(f->cs, 0x60, 0x00037001U);                          /* PM, next 0x70; PMCSR D0 */
    put32(f->cs, 0x70, 0x03060013U);                          /* AF: FLR, last */
    f->af = 0x70;
    for (u32 i = 0; i < 2U; i++) {                            /* 01:10.0, 01:10.2 */
        struct fn *v = add((u16)(0x180U + 2U * i), 0xFFFFFFFFU, 0x0200U, 0);

        v->vf_of = 0x100;
        v->cs[0x2C] = (u8)(0xA0U + i);                       /* its own */
        v->cs[0x06] = 0x10;
        v->cs[0x34] = 0x40;
        put32(v->cs, 0x40, 0x00020011U);                      /* MSI-X, 3 vectors, last */
        put32(v->cs, 0x44, 0x00000003U);                      /* table: BAR3 + 0 */
        put32(v->cs, 0x48, 0x00002003U);                      /* PBA: BAR3 + 0x2000 */
        v->cs[0x3D] = 1;                                      /* would be INTA: a VF has none */
    }
    f->vf_size[0] = 0x4000;                                   /* 64-bit */
    put32(f->cs, 0x160 + 0x24, 0x4);
    f->vf_size[3] = 0x4000;
    pf(PCI_BDF(0, 2, 0), 0x100U, 0U)->vf_size[0] = 0x1000;
    pf(PCI_BDF(0, 3, 0), 0x100U, 2U)->vf_size[0] = 0x1000;
    f = add(PCI_BDF(0, 4, 0), 0x0004ABCDU, 0x0880U, 0);
    put32(f->cs, 0x100, 0xFFFFFFFFU);                         /* no extended space */
    put32(pf(PCI_BDF(0, 5, 0), 0x100U, 2U)->cs, 0x108, 0x19U);  /* VF Enable on */
    put32(add(PCI_BDF(0, 6, 0), 0x0006ABCDU, 0x0880U, 0)->cs, 0x100, 0x10010001U);
    put32(add(PCI_BDF(0, 7, 0), 0x0007ABCDU, 0x0880U, 0)->cs, 0x100, 0x04010001U);
    pt_pci_init();

    /* Two recorded; every PF's VFs off, the other control bits kept. */
    TEST_ASSERT(pci_n_sriovs == 2U && pci_sriovs[0].pf == 0x100U && pci_sriovs[0].cap == 0x160U &&
                pci_sriovs[0].total == 7U && pci_sriovs[1].pf == 0x10U && pci_sriovs[1].total == 0U);
    TEST_ASSERT(reg(0x100, 0x168) == 0x10U && reg(0x10, 0x108) == 0x10U &&
                reg(0x18, 0x108) == 0x10U && reg(0x28, 0x108) == 0x10U);
    TEST_ASSERT(pci_sriovs[0].vf_bar[0].size == 0x4000U && pci_sriovs[0].vf_bar[0].is64 &&
                pci_sriovs[0].vf_bar[3].size == 0x4000U && pci_sriovs[0].vf_bar[1].size == 0U);
    /* Behind the port, the PF's BARs first, then the VF BAR0 and BAR3
     * arrays (7 x 16 KB, ties by slot), each 16 KB-aligned. */
    TEST_ASSERT(pdev(0x100)->bar[0].base == w && pdev(0x100)->bar[3].base == w + 0x20000U);
    TEST_ASSERT(pci_sriovs[0].vf_bar[0].base == w + 0x24000U &&
                reg(0x100, 0x184) == (u32)(w + 0x24000U) + 0x4U && reg(0x100, 0x188) == 0U);
    TEST_ASSERT(pci_sriovs[0].vf_bar[3].base == w + 0x40000U && reg(0x100, 0x190) == (u32)w + 0x40000U);
    TEST_ASSERT(reg(0x08, 0x20) == ((u32)w >> 16) * 0x10001U);  /* one 1 MB window */
    /* No VFs: nothing placed for them. */
    TEST_ASSERT(pci_sriovs[1].vf_bar[0].size == 0x1000U && pci_sriovs[1].vf_bar[0].base == 0U);

    /* Room for the PF's BARs only: the arrays are left 0, the PF placed. */
    pci_place_bars(w, 0x28000ULL);
    TEST_ASSERT(pdev(0x100)->bar[0].base == w && pdev(0x100)->bar[3].base == w + 0x20000U);
    TEST_ASSERT(pci_sriovs[0].vf_bar[0].base == 0U && pci_sriovs[0].vf_bar[3].base == 0U);
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
}

/* ---- the VM side ----------------------------------------------------- */

struct vm vm[NR_VMS];
/* VM0 has 00:07.0's ECAM page and 00:03.0's BAR as device windows; VM1
 * is given 00:02.0. */
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .dev_win = { { BOARD_PCIE_ECAM + (0x38UL << 12), 0x1000 },
                         { BOARD_PCIE_MMIO + 0x100000UL, 0x100000 } } },
    [1] = { .arch.pt_bdf = { 0x10 } },
};
static struct vm_config cfg;

static int iommu_rc, map_rc;
static bool iommu_on = true;
static u32 iommu_dev, maps, unmaps, released;
static u64 map_ipa, map_pa, map_len;
static u32 map_prot;

static u32 grp_lo, grp_hi;

int iommu_assign_group(struct vm *m, u32 dev, u32 lo, u32 hi)
{
    (void)m;
    iommu_dev = dev;
    grp_lo = lo;
    grp_hi = hi;
    return iommu_rc;
}

/* when released: whether the function still runs what its last guest
 * left (-1: not on the bus), and the clock */
static int released_armed = -1;
static u64 released_at;

int iommu_release(struct vm *m, u32 dev)
{
    const struct fn *f = lookup((u16)dev);

    (void)m;
    released = dev;
    released_armed = f != NULL ? f->armed : -1;
    released_at = now_t;
    return 0;
}

bool iommu_arch_present(void)
{
    return iommu_on;
}

/* A failing MAP fails each time; UNMAP always works. */
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    (void)m;
    if (op == HC_MEM_OP_UNMAP) {
        unmaps++;
        return 0;
    }
    maps++;
    map_ipa = ipa; map_pa = pa; map_len = len; map_prot = prot;
    return map_rc;
}

/* Each VM's bus: whether it has the ECAM window; the MSI-X
 * pages registered anywhere else, counted. */
static u32 nregs, nunregs, ntraps;
static bool win[NR_VMS];
static u64 reg_base, reg_len, trap_base, trap_len;
static mmio_handler_t ecam;
static void *reg_ctx;

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    if (base != BOARD_VPCI_ECAM) {
        ntraps++;
        trap_base = base; trap_len = len;
        return 0;
    }
    nregs++;
    win[m->id] = true;
    reg_base = base; reg_len = len; ecam = h; reg_ctx = ctx;
    return 0;
}

int mmio_bus_unregister(struct vm *m, u64 base)
{
    if (base != BOARD_VPCI_ECAM && ntraps != 0U) {
        ntraps--;
        return 0;
    }
    if (!win[m->id] || base != BOARD_VPCI_ECAM)
        return -1;
    nunregs++;
    win[m->id] = false;
    return 0;
}

/* the MSI binding table; nothing is bound here. */
static u32 msi_released;

int ptdev_msi_set(struct vm *m, u16 bdf, u32 idx, u64 addr, u32 data, u64 *paddr, u32 *pdata)
{
    (void)m; (void)bdf; (void)idx; (void)addr; (void)data; (void)paddr; (void)pdata;
    return -1;
}

void ptdev_msi_clear(struct vm *m, u16 bdf, u32 idx)
{
    (void)m; (void)bdf; (void)idx;
}

void ptdev_msi_release_dev(struct vm *m, u16 bdf)
{
    (void)m;
    msi_released = bdf;
}

/* the INTx bindings: the last one asked for, and released. */
static int ptdev_rc;
static u32 bound_line, bound_virt, released_line;
static struct vm *bound_vm;
static bool bound_level;

int ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level)
{
    bound_vm = m; bound_line = phys; bound_virt = virt; bound_level = level;
    return ptdev_rc;
}

int ptdev_release(struct vm *m, u32 phys)
{
    (void)m;
    released_line = phys;
    return 0;
}

bool ptdev_bound(const struct vm *m, u32 phys)
{
    return phys != 0U && m == bound_vm && phys == bound_line && ptdev_rc == 0;
}

bool mmio_bus_has(struct vm *m, u64 addr)
{
    return win[m->id] && addr >= BOARD_VPCI_ECAM && addr < BOARD_VPCI_ECAM + BOARD_VPCI_ECAM_SIZE;
}

static int assign(u32 a, u32 b)
{
    cfg.arch.pt_bdf[0] = a;
    cfg.arch.pt_bdf[1] = b;
    iommu_dev = 0;
    maps = 0;
    return pt_pci_vm_assign(&vm[1]);
}

static void test_assign(void)
{
    vm[1].id = 1;
    vm[1].config = &cfg;
    TEST_ASSERT(assign(0x10, 0) == 0 && iommu_dev == 0x10U && maps == 1U);
    TEST_ASSERT(map_ipa == BOARD_PCIE_MMIO && map_pa == BOARD_PCIE_MMIO &&
                map_len == 0x100000U && map_prot == (VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE));
    TEST_ASSERT(assign(0x10, 0x08) == 0 && maps == 3U);              /* io BAR not mapped */
    /* Refused before the IOMMU or the Stage-2 is touched. */
    TEST_ASSERT(assign(0x48, 0) == -1 && iommu_dev == 0U);           /* no such function */
    TEST_ASSERT(assign(0x0A, 0) == -1 && iommu_dev == 0U);           /* the hypervisor's */
    TEST_ASSERT(assign(0x38, 0) == -1 && iommu_dev == 0U);           /* ECAM page raw in VM0 */
    TEST_ASSERT(assign(0x18, 0) == -1 && iommu_dev == 0U);           /* BAR raw in VM0 */
    TEST_ASSERT(assign(0x28, 0) == -1 && iommu_dev == 0U);           /* under a page */
    TEST_ASSERT(assign(0x30, 0) == -1 && iommu_dev == 0U);           /* never placed */
    TEST_ASSERT(assign(0x20, 0) == -1 && iommu_dev == 0U);           /* a bridge */
    /* behind a PCI-to-PCI bridge (its DMA aliased): refused; right
     * behind a forwarding root port: given; not once the port stops forwarding. */
    TEST_ASSERT(assign(0x100, 0) == -1 && iommu_dev == 0U);
    TEST_ASSERT(assign(0x200, 0) == 0 && iommu_dev == 0x200U);
    iommu_dev = 0;
    lookup(0x40)->cs[0x04] = 0;
    TEST_ASSERT(assign(0x200, 0) == -1 && iommu_dev == 0U);
    lookup(0x40)->cs[0x04] = 6;
    TEST_ASSERT(assign(0x10, 0x30) == -1 && maps == 1U);             /* the second one */
    iommu_rc = -1;
    TEST_ASSERT(assign(0x10, 0) == -1 && iommu_dev == 0x10U && maps == 0U);
    iommu_rc = 0;
    map_rc = -1;
    TEST_ASSERT(assign(0x10, 0) == -1);
    map_rc = 0;
    TEST_ASSERT(assign(0x10, 0) == 0);
}

static u64 rd(void *ctx, u64 off, u8 size)
{
    struct mmio_access a = { .addr = BOARD_VPCI_ECAM + off, .offset = off, .size = size };

    TEST_ASSERT(ecam(&a, ctx) == 0);
    return a.data;
}

static void wr(void *ctx, u64 off, u8 size, u64 val)
{
    struct mmio_access a = { .addr = BOARD_VPCI_ECAM + off, .offset = off, .size = size,
                             .is_write = true, .data = val };

    TEST_ASSERT(ecam(&a, ctx) == 0);
}

static void test_ecam(void)
{
    const u64 own = 0x10UL << 12, other = 0x18UL << 12;
    u32 n;

    vm[0].id = 0;
    pt_pci_devices_init();
    TEST_ASSERT(nregs == 1U && reg_ctx == &vm[1] && reg_base == BOARD_VPCI_ECAM &&
                reg_len == BOARD_VPCI_ECAM_SIZE);
    /* Its own function. */
    TEST_ASSERT(rd(&vm[1], own, 4) == 0x11E81234U && rd(&vm[1], own + 2, 2) == 0x11E8U);
    wr(&vm[1], own + 0x10, 4, 0xFFFFFFFFU);
    TEST_ASSERT(rd(&vm[1], own + 0x10, 4) == 0xFFF00000U);
    wr(&vm[1], own + 0x10, 4, BOARD_PCIE_MMIO + 0x100000UL);        /* onto VM0's BAR */
    TEST_ASSERT(rd(&vm[1], own + 0x10, 4) == BOARD_PCIE_MMIO && reg(0x10, 0x10) == BOARD_PCIE_MMIO);
    wr(&vm[1], own + 0x04, 2, 0x6);
    TEST_ASSERT((reg(0x10, 0x04) & 0xFFFFU) == 0x6U);
    /* Not its own, or not what pci_vdev answers: all ones, nothing written. */
    n = cfg_writes;
    TEST_ASSERT(rd(&vm[1], other, 4) == 0xFFFFFFFFU && rd(&vm[1], other, 1) == 0xFFU &&
                rd(&vm[1], other + 2, 2) == 0xFFFFU);
    wr(&vm[1], other + 0x10, 4, BOARD_PCIE_MMIO);                    /* VM0's BAR onto VM1's */
    wr(&vm[1], other + 0x04, 2, 0);
    TEST_ASSERT(rd(&vm[1], 0, 4) == 0xFFFFFFFFU);                    /* the host bridge */
    TEST_ASSERT(rd(&vm[1], (0x100UL << 12), 4) == 0xFFFFFFFFU);      /* bus 1 */
    TEST_ASSERT(rd(&vm[1], own + 0x100, 4) == 0xFFFFFFFFU);          /* extended space */
    wr(&vm[1], own + 0x140, 4, 0);
    TEST_ASSERT(rd(&vm[1], own, 8) == ~0ULL);                        /* 8 bytes */
    wr(&vm[1], own + 0x10, 8, 0);
    TEST_ASSERT(rd(&vm[1], own + 2, 4) == 0xFFFFFFFFU);              /* unaligned */
    wr(&vm[1], own + 0x06, 4, 0);
    TEST_ASSERT(rd(&vm[0], own, 4) == 0xFFFFFFFFU);                  /* another VM's view */
    TEST_ASSERT(cfg_writes == n && reg(0x18, 0x10) == BOARD_PCIE_MMIO + 0x100000UL);
    /* 02:00.0, behind the root port at 00:08.0, is seen at
     * 00:08.0 -- not at its host BDF -- and named back to the host BDF. */
    TEST_ASSERT(assign(0x200, 0) == 0);
    TEST_ASSERT(rd(&vm[1], 0x40UL << 12, 4) == 0x0002ABCDU && rd(&vm[1], 0x200UL << 12, 4) == 0xFFFFFFFFU);
    TEST_ASSERT(pt_pci_host_bdf(&vm[1], 0x40) == 0x200 && pt_pci_host_bdf(&vm[1], 0x200) == -1 &&
                pt_pci_host_bdf(&vm[0], 0x40) == -1);
    TEST_ASSERT(assign(0x10, 0) == 0 && pt_pci_host_bdf(&vm[1], 0x10) == 0x10);
    /* 03:00.0, behind the other port in that slot, would be seen at
     * 00:08.0 too: refused next to 02:00.0 (the caller undoes the first),
     * taken alone. */
    TEST_ASSERT(assign(0x200, 0x300) == -1 && pt_pci_host_bdf(&vm[1], 0x40) == 0x200);
    TEST_ASSERT(assign(0x300, 0) == 0 && pt_pci_host_bdf(&vm[1], 0x40) == 0x300);
}

/* run-time assignment, to VM2 (no static configuration, as
 * a DM-launched VM). */
static void test_runtime(void)
{
    static struct vm_config cfg2;
    struct vm *m = &vm[2];
    const u32 virtio_ecam = 0x08U << 12;

    m->id = 2;
    m->config = &cfg2;
    iommu_dev = 0;
    maps = unmaps = 0;
    /* pt_check's answers, then a VM's static configuration: refused before
     * the IOMMU, the Stage-2 or the bus are touched. */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x48) == VM_DEV_ENODEV);
    TEST_ASSERT(pt_pci_dev_assign(m, 0x0A) == VM_DEV_EPERM);         /* the hypervisor's */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x38) == VM_DEV_EBUSY);         /* ECAM page raw in VM0 */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x18) == VM_DEV_EBUSY);         /* BAR raw in VM0 */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x10) == VM_DEV_EBUSY);         /* VM1's pt_bdf */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x28) == VM_DEV_EINVAL);        /* under a page */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x30) == VM_DEV_EINVAL);        /* never placed */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x40) == VM_DEV_EPERM);         /* a bridge */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x100) == VM_DEV_EINVAL);       /* behind a PCI bridge */
    iommu_on = false;
    TEST_ASSERT(pt_pci_dev_assign(m, 0x08) == VM_DEV_EINVAL);        /* no SMMU */
    iommu_on = true;
    TEST_ASSERT(iommu_dev == 0U && maps == 0U && !win[2]);
    /* Taken: the SMMU's owner record, both memory BARs (BAR4 but for its
     * MSI-X page, which is trapped), the window. */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x08) == 0 && iommu_dev == 0x08U && maps == 2U);
    TEST_ASSERT(map_ipa == pdev(0x08)->bar[4].base + 0x1000U && map_len == 0x3000U);
    TEST_ASSERT(ntraps == 1U && trap_base == pdev(0x08)->bar[4].base && trap_len == 0x1000U);
    TEST_ASSERT(rd(m, virtio_ecam + 0x42, 2) == 0x0002U);
    TEST_ASSERT(win[2] && reg_ctx == m && reg_base == BOARD_VPCI_ECAM &&
                reg_len == BOARD_VPCI_ECAM_SIZE);
    TEST_ASSERT(rd(m, virtio_ecam, 4) == 0x10001AF4U && rd(m, 0x10UL << 12, 4) == 0xFFFFFFFFU);
    /* Held by someone (the SMMU says): no slot taken, the window stays. */
    iommu_rc = -1;
    TEST_ASSERT(pt_pci_dev_assign(m, 0x08) == VM_DEV_EBUSY && win[2] && maps == 2U);
    iommu_rc = 0;
    /* Quiesced: no decoding, no mastering, INTx off, no sizing pending. */
    wr(m, virtio_ecam + 0x04, 2, 0x6);
    wr(m, virtio_ecam + 0x14, 4, 0xFFFFFFFFU);
    wr(m, virtio_ecam + 0x42, 2, 0x8000);                           /* MSI-X on */
    TEST_ASSERT(reg(0x08, 0x40) >> 16 == 0x8002U);
    pt_pci_vm_quiesce(m);
    TEST_ASSERT((reg(0x08, 0x04) & 0x407U) == 0x400U);
    TEST_ASSERT(reg(0x08, 0x40) >> 16 == 0x4002U && msi_released == 0x08U);   /* off, masked */
    TEST_ASSERT(rd(m, virtio_ecam + 0x14, 4) == (u32)(BOARD_PCIE_MMIO + 0x206000U));
    /* Deassign: only what it holds; quiet, unmapped, released, no window. */
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x10) == VM_DEV_ENODEV && unmaps == 0U);
    wr(m, virtio_ecam + 0x04, 2, 0x6);
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0 && unmaps == 2U && released == 0x08U);
    TEST_ASSERT((reg(0x08, 0x04) & 0x407U) == 0x400U && !win[2] && ntraps == 0U);
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == VM_DEV_ENODEV);
    /* A BAR the Stage-2 refuses: released, no window left -- and nothing
     * unmapped, since nothing was mapped (another mapping may sit there). */
    map_rc = -1;
    released = 0;
    TEST_ASSERT(pt_pci_dev_assign(m, 0x08) == VM_DEV_EBUSY && released == 0x08U &&
                unmaps == 2U && !win[2]);
    map_rc = 0;
    /* Destroy: the run-time window goes; a static one (VM1's) stays. */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x08) == 0 && win[2]);
    pt_pci_vm_release(m);
    TEST_ASSERT(!win[2]);
    /* Its MSI-X page stays on the bus until the next create drops it. */
    TEST_ASSERT(ntraps == 1U && pt_pci_vm_assign(m) == 0 && ntraps == 0U);
    pt_pci_vm_release(&vm[1]);
    TEST_ASSERT(win[1]);
    /* VM1's static function is not deassigned at run time. */
    TEST_ASSERT(assign(0x10, 0) == 0 && pt_pci_dev_deassign(&vm[1], 0x10) == VM_DEV_ENODEV);
}

/* VM2 holds the PF (seen at 00:01.0): its SR-IOV capability alone in its
 * extended space; VFs on through it, seen read-only at 00:01.0 + 0x80 +
 * 2i; refusals; off again, and off when the VM is quiesced. */
static void test_sriov_view(void)
{
    const u64 pf = 0x08UL << 12, vf0 = 0x88UL << 12, vf1 = 0x8AUL << 12;
    struct pci_sriov *s = &pci_sriovs[0];
    u32 n, pdevs;

    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x100) == 0 && pt_pci_host_bdf(&vm[2], 0x08) == 0x100);
    TEST_ASSERT(rd(&vm[2], pf + 0x100, 4) == 0x16000000U);          /* -> 0x160 */
    TEST_ASSERT(rd(&vm[2], pf + 0x160, 4) == 0x00010010U);          /* the last */
    TEST_ASSERT(rd(&vm[2], pf + 0x150, 4) == ~0U && rd(&vm[2], pf + 0x1A0, 4) == ~0U);
    TEST_ASSERT(rd(&vm[2], pf + 0x16E, 2) == 7U && rd(&vm[2], pf + 0x17A, 2) == 0x10CAU);
    put32(lookup(0x100)->cs, 0x170, 0x00010000U);                   /* FDL: function 1 */
    TEST_ASSERT(rd(&vm[2], pf + 0x172, 1) == 0x09U);                 /* as 00:01.1 */
    put32(lookup(0x100)->cs, 0x170, 0);
    TEST_ASSERT(rd(&vm[2], pf + 0x172, 1) == 0x08U && rd(&vm[2], pf + 0x170, 2) == 0U);
    /* VF BARs: sized as hardware answers, never moved. */
    wr(&vm[2], pf + 0x184, 4, ~0U);
    wr(&vm[2], pf + 0x188, 4, ~0U);
    TEST_ASSERT(rd(&vm[2], pf + 0x184, 4) == 0xFFFFC004U && rd(&vm[2], pf + 0x188, 4) == ~0U);
    wr(&vm[2], pf + 0x184, 4, 0);
    wr(&vm[2], pf + 0x188, 4, 0);
    TEST_ASSERT(rd(&vm[2], pf + 0x184, 4) == (u32)s->vf_bar[0].base + 4U &&
                reg(0x100, 0x184) == (u32)s->vf_bar[0].base + 4U);
    wr(&vm[2], pf + 0x180, 4, 2);                                    /* 8 KB pages */
    TEST_ASSERT(reg(0x100, 0x180) == 1U);
    n = cfg_writes;
    wr(&vm[2], pf + 0x140, 4, 0);                                    /* outside it */
    wr(&vm[2], pf + 0x174, 4, 0);                                    /* read-only */
    TEST_ASSERT(cfg_writes == n && reg(0x100, 0x174) == 0x00020080U);

    /* Refused: no VFs, more than TotalVFs, an array not placed, VF RIDs
     * past the PF's bus (host or VM): VF Enable stays clear. */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    wr(&vm[2], pf + 0x170, 2, 8);
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    wr(&vm[2], pf + 0x170, 2, 2);
    s->vf_bar[3].base = 0;
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    s->vf_bar[3].base = BOARD_PCIE_MMIO + 0x40000U;
    pci_sriov_ctl(s, 0xF8, 0x19);                                    /* 0xF8 + 0x82 */
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    put32(lookup(0x100)->cs, 0x174, 0x000200FFU);                    /* 0x1FF + 2 */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    put32(lookup(0x100)->cs, 0x174, 0x00020080U);
    put32(lookup(0x100)->cs, 0x174, 0x00020000U);                    /* Offset 0 */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    put32(lookup(0x100)->cs, 0x174, 0x00000080U);                    /* Stride 0, two VFs */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    put32(lookup(0x100)->cs, 0x174, 0x00020080U);
    s->vf_bar[3].base += 0x800U;                                     /* not whole pages */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    s->vf_bar[3].base -= 0x800U;
    n = pci_pdevs[1].bdf;
    pci_pdevs[1].bdf = 0x182;                                        /* VF 1's RID taken */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on);
    pci_pdevs[1].bdf = (u16)n;
    pdevs = pci_n_pdevs;
    pci_n_pdevs = PCI_PDEV_MAX - 6U;                                 /* room for six */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(reg(0x100, 0x168) == 0x18U && !s->on && s->vfs == 0U);
    pci_n_pdevs = pdevs;
    TEST_ASSERT(rd(&vm[2], vf0, 4) == ~0U);

    /* On (a dword write: the Status half untouched): two VFs recorded
     * (room for all seven), VF BARs written back, seen read-only. */
    put32(lookup(0x100)->cs, 0x184, 0x4U);                           /* as a reset leaves them */
    put32(lookup(0x100)->cs, 0x190, 0);
    lookup(0x100)->cs[0x16A] = 1;                                    /* VF Migration Status */
    wr(&vm[2], pf + 0x168, 4, 0xFFFF0019U);
    TEST_ASSERT(reg(0x100, 0x168) == 0x00010019U && s->on && s->num == 2U && s->offset == 0x80U &&
                s->stride == 2U && pci_n_pdevs == pdevs + 7U && s->vfs == pdevs);
    TEST_ASSERT(pci_pdevs[pdevs].bdf == 0x180U && pci_pdevs[pdevs].vendor == 0x8086U &&
                pci_pdevs[pdevs].device == 0x10CAU && pci_pdevs[pdevs].vf == 1U &&
                pci_pdevs[pdevs].bar[0].base == s->vf_bar[0].base && pci_pdevs[pdevs].bar[0].is64);
    TEST_ASSERT(pci_pdevs[pdevs + 1U].bdf == 0x182U &&
                pci_pdevs[pdevs + 1U].bar[3].base == s->vf_bar[3].base + 0x4000U &&
                pci_pdevs[pdevs + 2U].bdf == 0xFFFFU && pci_pdevs[pdevs + 2U].vf == 1U);
    TEST_ASSERT(reg(0x100, 0x184) == (u32)s->vf_bar[0].base + 4U && reg(0x100, 0x190) == (u32)s->vf_bar[3].base);
    TEST_ASSERT(rd(&vm[2], vf0, 4) == 0x10CA8086U && rd(&vm[2], vf1 + 2, 2) == 0x10CAU);
    TEST_ASSERT(rd(&vm[2], vf0 + 0x0A, 2) == 0x0200U && rd(&vm[2], vf1 + 0x2C, 1) == 0xA1U);
    TEST_ASSERT(rd(&vm[2], vf0 + 0x10, 4) == 0U && rd(&vm[2], vf0 + 0x30, 4) == 0U &&
                rd(&vm[2], vf0 + 0x100, 4) == ~0U);
    TEST_ASSERT(rd(&vm[2], 0x8CUL << 12, 4) == ~0U && rd(&vm[2], 0x89UL << 12, 4) == ~0U);
    TEST_ASSERT(rd(&vm[1], vf0, 4) == ~0U);                          /* another VM */
    n = cfg_writes;
    wr(&vm[2], vf0 + 0x04, 2, 6);
    wr(&vm[2], vf0 + 0x10, 4, ~0U);
    TEST_ASSERT(cfg_writes == n);
    /* Not to the PF's own VM; NumVFs and ARI fixed while on. */
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x180) == VM_DEV_EPERM);
    wr(&vm[2], pf + 0x170, 2, 5);
    wr(&vm[2], pf + 0x170, 4, 5);
    wr(&vm[2], pf + 0x180, 2, 2);
    wr(&vm[2], pf + 0x168, 2, 0x09);
    TEST_ASSERT(reg(0x100, 0x170) == 2U && (reg(0x100, 0x168) & 0xFFFFU) == 0x19U &&
                reg(0x100, 0x180) == 1U);

    /* Off; ARI stays the device's either way; byte writes (the high
     * byte reaches nothing); on again into the same records. */
    lookup(0x100)->cs[0x16A] = 0;
    wr(&vm[2], pf + 0x168, 2, 0x00);
    TEST_ASSERT(reg(0x100, 0x168) == 0x10U && !s->on && rd(&vm[2], vf0, 4) == ~0U);
    lookup(0x100)->cs[0x168] = 0;
    wr(&vm[2], pf + 0x168, 2, 0x10);
    TEST_ASSERT(reg(0x100, 0x168) == 0U);
    lookup(0x100)->cs[0x168] = 0x10;
    wr(&vm[2], pf + 0x169, 1, 0xFF);
    TEST_ASSERT(reg(0x100, 0x168) == 0x10U);
    wr(&vm[2], pf + 0x168, 1, 0x19);
    TEST_ASSERT(s->on && pci_n_pdevs == pdevs + 7U && rd(&vm[2], vf1, 4) == 0x10CA8086U);
    /* A Function Level Reset takes them away first. */
    wr(&vm[2], pf + 0x48, 2, 0x8000);
    TEST_ASSERT((reg(0x100, 0x168) & 9U) == 0U && !s->on && (reg(0x100, 0x48) & 0x8000U) != 0U);
    /* One VF, Stride 0: there at the offset only. */
    put32(lookup(0x100)->cs, 0x174, 0x00000080U);
    wr(&vm[2], pf + 0x170, 2, 1);
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(s->on && s->num == 1U && rd(&vm[2], vf0, 4) == 0x10CA8086U && rd(&vm[2], vf1, 4) == ~0U);
    wr(&vm[2], pf + 0x168, 2, 0x10);
    put32(lookup(0x100)->cs, 0x174, 0x00020080U);
    wr(&vm[2], pf + 0x170, 2, 2);
    /* Off when VM2 is quiesced, and when the PF is taken back. */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    pt_pci_vm_quiesce(&vm[2]);
    TEST_ASSERT((reg(0x100, 0x168) & 9U) == 0U && !s->on && rd(&vm[2], vf0, 4) == ~0U);
    wr(&vm[2], pf + 0x170, 2, 2);                                   /* the reset cleared it */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(s->on && pt_pci_dev_deassign(&vm[2], 0x100) == 0);
    TEST_ASSERT((reg(0x100, 0x168) & 9U) == 0U && !s->on);
}

/* A VF lent to VM1 and back: VM2 (the PF's) sees it no more and cannot
 * turn the VFs off or reset the PF meanwhile; VM1 reads its ID and BARs
 * from the record. Back at deassign and at VM1's destroy; never by a
 * static configuration. */
static void test_vf_lend(void)
{
    const u64 pf = 0x08UL << 12, vf0 = 0x88UL << 12, vf1 = 0x8AUL << 12;
    struct pci_sriov *s = &pci_sriovs[0];

    TEST_ASSERT(assign(0, 0) == 0);                                  /* VM1 holds nothing */
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x180) == VM_DEV_EBUSY);   /* VFs off */
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x100) == 0);
    wr(&vm[2], pf + 0x170, 2, 2);                                    /* NumVFs, as a boot */
    wr(&vm[2], pf + 0x168, 2, 0x11);                                 /* VF MSE off */
    TEST_ASSERT(s->on && pt_pci_dev_assign(&vm[1], 0x180) == VM_DEV_EBUSY && s->lent == 0U);
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(s->on && s->num == 2U && s->lent == 0U);
    maps = 0;
    pci_cfg_write(0x180, 0x42, 2, 0x8002U);                          /* MSI-X left on */
    TEST_ASSERT(reg(0x180, 0x40) == 0x80020011U);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x180) == 0 && iommu_dev == 0x180U && s->lent == 1U);
    TEST_ASSERT(reg(0x180, 0x40) == 0x00020011U && "a VF is lent with MSI-X Enable still on");
    TEST_ASSERT(pdev(0x180)->msix == 0x40U && pdev(0x180)->msix_n == 3U && maps == 3U);
    TEST_ASSERT(pt_pci_dev_intx(&vm[1], 0x180) == VM_DEV_ENODEV && bound_vm == NULL);  /* a VF */
    TEST_ASSERT(rd(&vm[2], vf0, 4) == ~0U && rd(&vm[2], vf1, 4) == 0x10CA8086U);
    /* VM1 sees it at 00:01.0, its root port's slot */
    TEST_ASSERT(rd(&vm[1], pf, 4) == 0x10CA8086U && rd(&vm[1], pf + 0x2C, 1) == 0xA0U);
    TEST_ASSERT(rd(&vm[1], pf + 0x10, 4) == (u32)s->vf_bar[0].base + 4U &&
                rd(&vm[1], pf + 0x14, 4) == (u32)(s->vf_bar[0].base >> 32) &&
                rd(&vm[1], pf + 0x1C, 4) == (u32)s->vf_bar[3].base + 0x0U);
    wr(&vm[1], pf + 0x10, 4, ~0U);
    TEST_ASSERT(rd(&vm[1], pf + 0x10, 4) == 0xFFFFC004U);
    wr(&vm[1], pf + 0x10, 4, 0);
    TEST_ASSERT(pci_vf_lend(pdev(0x180), true) == -1);              /* lent already */
    /* VM2 keeps the PF, not the say over VF Enable, VF MSE or its reset */
    put32(lookup(0x100)->cs, 0x48, 0);
    wr(&vm[2], pf + 0x168, 2, 0x10);
    TEST_ASSERT((reg(0x100, 0x168) & 9U) == 9U && s->on && s->off_due);
    wr(&vm[2], pf + 0x168, 2, 0x19);                                 /* on again: kept on */
    TEST_ASSERT(!s->off_due);
    wr(&vm[2], pf + 0x168, 2, 0x10);
    wr(&vm[2], pf + 0x64, 2, 3);                                     /* D3hot */
    wr(&vm[2], pf + 0x74, 1, 1);                                     /* AF FLR */
    TEST_ASSERT((reg(0x100, 0x64) & 3U) == 0U && (reg(0x100, 0x74) & 1U) == 0U);
    wr(&vm[2], pf + 0x48, 2, 0x8000);
    wr(&vm[2], pf + 0x49, 1, 0x80);
    TEST_ASSERT((reg(0x100, 0x48) & 0x8000U) == 0U && s->on);
    pt_pci_vm_quiesce(&vm[2]);
    TEST_ASSERT((reg(0x100, 0x168) & 9U) == 9U && s->on);
    /* Back at deassign, and off then, as VM2 asked meanwhile. */
    TEST_ASSERT(s->off_due && pt_pci_dev_deassign(&vm[1], 0x180) == 0 && released == 0x180U);
    TEST_ASSERT(s->lent == 0U && !s->off_due && !s->on && (reg(0x100, 0x168) & 9U) == 0U);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x180) == VM_DEV_EBUSY);
    /* Back at destroy: quiet, blocked, its traps gone; VM2 sees it again. */
    wr(&vm[2], pf + 0x168, 2, 0x19);
    /* VF 1 (function 2) is seen at function 0, where Linux looks: 00:01.0;
     * VF 0 then goes to the next slot VM1 has free, 00:02.0. */
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x182) == 0 && s->lent == 2U);
    TEST_ASSERT(rd(&vm[1], pf, 4) == 0x10CA8086U && rd(&vm[1], 0x0AUL << 12, 4) == ~0U);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x180) == 0 && s->lent == 3U);
    TEST_ASSERT(rd(&vm[1], 0x10UL << 12, 4) == 0x10CA8086U && pt_pci_host_bdf(&vm[1], 0x10) == 0x180U &&
                pt_pci_host_bdf(&vm[1], 0x08) == 0x182U);
    msi_released = 0;
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0x180) == 0 && msi_released == 0x10U && s->lent == 2U);
    pt_pci_vm_release(&vm[1]);
    TEST_ASSERT(s->lent == 0U && released == 0x182U && msi_released == 0x08U && ntraps == 0U &&
                rd(&vm[2], vf1, 4) == 0x10CA8086U);
    /* None lent, the PF's power state is VM2's; a record past NumVFs is not lent. */
    wr(&vm[2], pf + 0x64, 2, 3);
    TEST_ASSERT((reg(0x100, 0x64) & 3U) == 3U);
    wr(&vm[2], pf + 0x64, 2, 0);
    wr(&vm[2], pf + 0x168, 2, 0x10);
    wr(&vm[2], pf + 0x170, 2, 1);
    wr(&vm[2], pf + 0x168, 2, 0x19);
    TEST_ASSERT(s->on && s->num == 1U && pt_pci_dev_assign(&vm[1], 0x182) == VM_DEV_EBUSY);
    wr(&vm[2], pf + 0x168, 2, 0x10);
    wr(&vm[2], pf + 0x170, 2, 2);
    wr(&vm[2], pf + 0x168, 2, 0x19);
    /* Refused by the SMMU: not lent. */
    iommu_rc = -1;
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x180) == VM_DEV_EBUSY && s->lent == 0U);
    iommu_rc = 0;
    /* Nor in a static configuration; VM2 lets the PF go. */
    TEST_ASSERT(assign(0x180, 0) == -1 && assign(0, 0) == 0);
    TEST_ASSERT(pt_pci_dev_deassign(&vm[2], 0x100) == 0 && !s->on);
}

/* INTx: the line the board wires the function's pin to -- behind a root
 * port, the port's slot names it -- which its VM sees too; INTx Disable
 * is no longer forced once it is bound; deassign gives the line back. */
static void test_intx(void)
{
    const u64 pf = 0x08UL << 12;                                    /* VM2 sees 01:00.0 at 00:01.0 */

    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x100) == 0);
    TEST_ASSERT(pt_pci_dev_intx(&vm[1], 0x100) == VM_DEV_EINVAL && bound_vm == NULL);  /* not VM1's */
    lookup(0x100)->cs[0x3D] = 0;
    TEST_ASSERT(pt_pci_dev_intx(&vm[2], 0x100) == VM_DEV_ENODEV && bound_vm == NULL);  /* no pin */
    lookup(0x100)->cs[0x3D] = 5;
    TEST_ASSERT(pt_pci_dev_intx(&vm[2], 0x100) == VM_DEV_ENODEV && bound_vm == NULL);
    /* unbound: INTx Disable forced, its port's line may be another VM's */
    wr(&vm[2], pf + 0x04, 2, 0x0002);
    TEST_ASSERT((reg(0x100, 0x04) & 0x400U) != 0U);
    lookup(0x100)->cs[0x3D] = 2;                                    /* INTB */
    ptdev_rc = -1;
    TEST_ASSERT(pt_pci_dev_intx(&vm[2], 0x100) == VM_DEV_EINVAL && bound_line == 37U);
    wr(&vm[2], pf + 0x04, 2, 0x0002);
    TEST_ASSERT((reg(0x100, 0x04) & 0x400U) != 0U);                 /* refused: still forced */
    ptdev_rc = 0;
    lookup(0x100)->cs[0x3D] = 1;                                    /* INTA of port slot 1 */
    TEST_ASSERT(pt_pci_dev_intx(&vm[2], 0x100) == 0 && bound_vm == &vm[2] && bound_line == 36U &&
                bound_virt == 36U && bound_level);
    wr(&vm[2], pf + 0x04, 2, 0x0002);
    TEST_ASSERT((reg(0x100, 0x04) & 0x400U) == 0U);
    released_line = 0;
    TEST_ASSERT(pt_pci_dev_deassign(&vm[2], 0x100) == 0 && released_line == 36U);
    /* a bus-0 function: its own slot (VM1's static 00:02.0, INTA) */
    TEST_ASSERT(assign(0x10, 0) == 0);
    lookup(0x10)->cs[0x3D] = 1;
    TEST_ASSERT(pt_pci_dev_intx(&vm[1], 0x10) == 0 && bound_vm == &vm[1] && bound_line == 37U);
    TEST_ASSERT(assign(0, 0) == 0);
    bound_vm = NULL;
}

/* `f` a PCIe port of Device/Port Type `type`. */
static void pcie(struct fn *f, u32 type)
{
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, (0x02U | type << 4) << 16 | 0x10U);
}

/* A switch behind a root port at 00:09.0: upstream port 01:00.0,
 * downstream ports 02:00.0 (with ACS) and 02:01.0 (without), a function
 * below each. The ACS one's isolation is turned on; a function passes
 * through PCIe ports only, each forwarding; while one downstream port
 * lacks ACS, its group is the root port's subtree; its INTx is swizzled
 * up to the root port's slot, and its VM's line is its own slot's. */
static void test_switch(void)
{
    struct pci_pdev *dn1;
    struct fn *f;
    u32 lo, hi, slot = 0;

    nfns = 0;
    add(PCI_BDF(0, 0, 0), 0x00081B36U, 0x0600U, 0);
    pcie(add(PCI_BDF(0, 9, 0), 0x000C1B36U, 0x0604U, 1), PCI_PORT_ROOT);
    pcie(add(PCI_BDF(1, 0, 0), 0x8232104CU, 0x0604U, 1), PCI_PORT_UP);
    f = add(PCI_BDF(2, 0, 0), 0x8233104CU, 0x0604U, 1);
    pcie(f, PCI_PORT_DOWN);
    put32(f->cs, 0x100, 0x0001000DU);                       /* ACS */
    put32(f->cs, 0x104, 0x0000005FU);                       /* SV TB RR CR UF DT; control 0 */
    pcie(add(PCI_BDF(2, 1, 0), 0x8233104CU, 0x0604U, 1), PCI_PORT_DOWN);
    for (u32 b = 3; b <= 4U; b++) {
        f = add(PCI_BDF(b, 0, 0), 0x11E81234U, 0x00FFU, 0);
        bar(f, 0, 0x100000, 0);
        f->cs[0x3D] = 1;                                    /* INTA */
    }
    pt_pci_init();
    dn1 = (struct pci_pdev *)pdev(0x208);
    TEST_ASSERT(pdev(0x200)->acs && reg(0x200, 0x104) >> 16 == 0x1DU && !dn1->acs);
    TEST_ASSERT(pdev(0x200)->sec == 3U && dn1->sec == 4U && pdev(0x48)->sub == 4U);
    TEST_ASSERT(pci_pt_upstream_ok(pdev(0x300)) && pci_pt_upstream_ok(pdev(0x400)));
    pci_pt_group(pdev(0x300), &lo, &hi);
    TEST_ASSERT(lo == 0x100U && hi == 0x4FFU);
    dn1->acs = true;
    pci_pt_group(pdev(0x400), &lo, &hi);
    TEST_ASSERT(lo == 0x400U && hi == 0x400U);
    pci_pt_group(pdev(0x48), &lo, &hi);                     /* bus 0: alone */
    TEST_ASSERT(lo == 0x48U && hi == 0x48U);
    dn1->acs = false;
    /* INTA below device 1 arrives as INTB; below device 0 as INTA */
    TEST_ASSERT(pci_intx_route(0x400, 1, &slot) == 2U && slot == 9U);
    TEST_ASSERT(pci_intx_route(0x300, 4, &slot) == 4U && slot == 9U);
    TEST_ASSERT(pci_intx_route(0x48, 3, &slot) == 3U && slot == 9U);
    /* a bridge not forwarding, a downstream port's parent not an
     * upstream port, a root port off bus 0, a PCIe-to-PCI bridge: refused */
    lookup(0x100)->cs[0x04] &= (u8)~2U;
    TEST_ASSERT(!pci_pt_upstream_ok(pdev(0x400)));
    lookup(0x100)->cs[0x04] |= 2U;
    for (u32 t = 0; t < 4U; t++) {
        static const u8 bad[] = { PCI_PORT_DOWN, PCI_PORT_ROOT, 7U, 0U };

        ((struct pci_pdev *)pdev(0x100))->port = bad[t];
        TEST_ASSERT(!pci_pt_upstream_ok(pdev(0x400)));
    }
    ((struct pci_pdev *)pdev(0x100))->port = PCI_PORT_UP;
    dn1->port = PCI_PORT_UP;                                /* a function right under an upstream port */
    TEST_ASSERT(!pci_pt_upstream_ok(pdev(0x400)));
    dn1->port = PCI_PORT_ROOT;                              /* a root port off bus 0 */
    TEST_ASSERT(!pci_pt_upstream_ok(pdev(0x400)));
    dn1->port = PCI_PORT_DOWN;
    pt_pci_vm_release(&vm[2]);                              /* what the earlier cases left */
    TEST_ASSERT(pt_pci_vm_assign(&vm[2]) == 0);
    /* 04:00.0's BAR is under VM0's device window: VM0 drives it raw, so
     * no peer in its group goes anywhere while 02:01.0 lacks ACS. With
     * ACS, VM2 takes 03:00.0 alone, sees it at 00:00.0; its INTx is line
     * 36 (slot 9, INTA) on the host, 35 (slot 0) in VM2. */
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x400) == VM_DEV_EBUSY);
    iommu_dev = 0;
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x300) == VM_DEV_EBUSY && iommu_dev == 0U);
    dn1->acs = true;
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x300) == 0 && iommu_dev == 0x300U &&
                grp_lo == 0x300U && grp_hi == 0x300U);
    TEST_ASSERT(rd(&vm[2], 0, 4) == 0x11E81234U);
    TEST_ASSERT(pt_pci_dev_intx(&vm[2], 0x300) == 0 && bound_vm == &vm[2] && bound_line == 36U &&
                bound_virt == 35U);
    released_line = 0;
    TEST_ASSERT(pt_pci_dev_deassign(&vm[2], 0x300) == 0 && released_line == 36U);
    bound_vm = NULL;
}

/* A board whose root bus is not 0 (built with CONFIG_PCI_ROOT_BUS
 * 0x40, RK3588's pcie2x1l2): the scan starts there and numbers the root
 * port's secondary 0x41, the RID its msi-map expects; the function below
 * passes through by its host RID and is seen by its VM at 00:00.0, its
 * INTx at the root port's slot; one on the root bus itself is seen at
 * its own slot of bus 0. Built with last bus 0x41 too: a second root
 * port finds no bus number left and is not walked. An SMMU or ITS must
 * cover 15 RID bits. */
static void test_root_bus(void)
{
    static struct vm_config cfg2;      /* a DM-launched VM's: none */
    struct fn *f;
    u32 slot = 9;

    vm[2].id = 2;
    vm[2].config = &cfg2;

    nfns = 0;
    pcie(add(PCI_BDF(0x40, 0, 0), 0x35881D87U, 0x0604U, 1), PCI_PORT_ROOT);
    f = add(PCI_BDF(0x41, 0, 0), 0x812510ECU, 0x0200U, 0);
    bar(f, 2, 0x10000, 0x4);                                /* 64-bit memory */
    f->cs[0x3D] = 1;
    f = add(PCI_BDF(0x40, 1, 0), 0x11E81234U, 0x00FFU, 0);  /* an endpoint on the root bus */
    bar(f, 0, 0x100000, 0);
    f = add(PCI_BDF(0x40, 2, 0), 0x11E81234U, 0x00FFU, 0);  /* takes VM0's raw MB */
    bar(f, 0, 0x100000, 0);
    pcie(add(PCI_BDF(0x40, 3, 0), 0x35881D87U, 0x0604U, 1), PCI_PORT_ROOT);
    pt_pci_init();
    TEST_ASSERT(pdev(0x4000) != NULL && pdev(0x4008) != NULL && pdev(0x4018) != NULL);
    TEST_ASSERT(pdev(0x4018)->sec == 0U && reg(0x4018, 0x18) == 0U);   /* past the last bus */
    TEST_ASSERT(pci_rid_min_bits() == 15U);
    TEST_ASSERT(pdev(0x4000)->sec == 0x41U && pdev(0x4000)->sub == 0x41U);
    TEST_ASSERT(reg(0x4000, 0x18) == 0x00414140U);          /* primary, secondary, subordinate */
    TEST_ASSERT(pdev(0x4100) != NULL && pci_pt_upstream_ok(pdev(0x4100)));
    TEST_ASSERT(pci_intx_route(0x4100, 1, &slot) == 1U && slot == 0U);
    TEST_ASSERT(pt_pci_vm_assign(&vm[2]) == 0);
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x4100) == 0 && iommu_dev == 0x4100U);
    /* the VM's ECAM, not the host's (this build tells them apart). */
    TEST_ASSERT(win[2] && reg_base == BOARD_VPCI_ECAM && reg_len == BOARD_VPCI_ECAM_SIZE);
    TEST_ASSERT(rd(&vm[2], 0, 4) == 0x812510ECU);
    TEST_ASSERT(pt_pci_dev_deassign(&vm[2], 0x4100) == 0 && !win[2]);
    TEST_ASSERT(pci_pt_upstream_ok(pdev(0x4008)));
    TEST_ASSERT(pt_pci_dev_assign(&vm[2], 0x4008) == 0 && iommu_dev == 0x4008U);
    TEST_ASSERT(rd(&vm[2], 0x08U << 12, 4) == 0x11E81234U);   /* 00:01.0 */
    TEST_ASSERT(pt_pci_dev_deassign(&vm[2], 0x4008) == 0);
}

/* `f` a PCIe endpoint (its capability at 0x40, Function Level Reset
 * capable), MSI-X at 0x70 with its table in BAR `bir`; Device Control
 * and Device Control 2 as firmware set them (256 B payload, completion
 * timeout off): what the hypervisor puts back after a reset. */
static void flr_fn(struct fn *f, u32 bir)
{
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x00027010U);                         /* PCIe endpoint, next 0x70 */
    put32(f->cs, 0x44, 1U << 28);                            /* DevCap: FLR */
    put32(f->cs, 0x48, 0x2830U);
    put32(f->cs, 0x68, 0x0010U);
    put32(f->cs, 0x70, 0x00020011U);                         /* MSI-X, 3 vectors, last */
    put32(f->cs, 0x74, bir);                                 /* table at 0 */
    put32(f->cs, 0x78, 0x800U | bir);                        /* PBA */
    f->cs[0x0C] = 0x10;                                      /* as firmware set them */
    f->cs[0x3C] = 0x2B;
    f->pcie = 0x40;
    f->msix = 0x70;
}

/* Bus 0 for the resets: two 1 MB functions first (00:01.1's BAR lands in
 * VM0's raw window), then a NIC at 00:03.0, one with AF FLR only at
 * 00:04.0, one with no reset at all (edu) at 00:05.0, and a PF at 00:06.0
 * whose VFs (00:16.0, 00:16.2) have FLR too. */
static void flr_board(void)
{
    struct fn *f;

    nfns = 0;
    add(PCI_BDF(0, 0, 0), 0x00081B36U, 0x0600U, 0);
    bar(add(PCI_BDF(0, 1, 0), 0x0001ABCDU, 0x0880U, 0x80), 0, 0x100000, 0);
    bar(add(PCI_BDF(0, 1, 1), 0x0001ABCDU, 0x0880U, 0), 0, 0x100000, 0);
    f = add(PCI_BDF(0, 3, 0), 0x10D38086U, 0x0200U, 0);
    bar(f, 0, 0x20000, 0);
    bar(f, 3, 0x4000, 0);
    flr_fn(f, 3);
    f = add(PCI_BDF(0, 4, 0), 0x0004ABCDU, 0x0880U, 0);
    bar(f, 0, 0x10000, 4);                                   /* 64-bit */
    bar(f, 2, 0x100, 1);                                     /* I/O */
    f->cs[0x06] = 0x10;
    f->cs[0x34] = 0x40;
    put32(f->cs, 0x40, 0x03060013U);                         /* AF: TP, FLR; last */
    f->af = 0x40;
    bar(add(PCI_BDF(0, 5, 0), 0x11E81234U, 0x00FFU, 0), 0, 0x10000, 0);
    f = pf(PCI_BDF(0, 6, 0), 0x100U, 2U);
    bar(f, 0, 0x20000, 0);
    bar(f, 3, 0x4000, 0);
    flr_fn(f, 3);
    put32(f->cs, 0x114, 0x00020080U);                        /* First VF Offset 0x80, Stride 2 */
    put32(f->cs, 0x118, 0x10CA0000U);
    put32(f->cs, 0x120, 1U);
    f->cs[0x108] = 0x10;                                     /* ARI Capable Hierarchy */
    f->vf_size[0] = 0x4000;                                  /* 64-bit */
    put32(f->cs, 0x124, 0x4);
    for (u32 i = 0; i < 2U; i++) {
        struct fn *v = add((u16)(0xB0U + 2U * i), 0xFFFFFFFFU, 0x0200U, 0);

        v->vf_of = 0x30;
        flr_fn(v, 0);
        put32(v->cs, 0x78, 0x2000U);                         /* PBA at BAR0 + 0x2000 */
    }
    pt_pci_init();
}

/* Past the window in which a function's last reset spares the next
 * quiesce one (nine of its durations, 1.8 s at most). */
static void later(void) { now_t += 20000000U; }

/* where `m` sees host function `host` */
static u64 seen(const struct vm *m, u16 host)
{
    for (u32 v = 0; v < 0x100U; v++)
        if (pt_pci_host_bdf(m, (u16)v) == host)
            return (u64)v << 12;
    TEST_ASSERT(!"seen by the VM");
    return 0;
}

/* `f` reset once more since `n` resets: the ring the last guest left is
 * gone, bus mastering was off and nothing pending when the reset began,
 * no access came within 100 ms of it; decoding and mastering off again,
 * INTx Disable set, Device Control (2) as firmware set them. */
static bool reset_ok(const struct fn *f, u32 n)
{
    bool ok = f->flr_n == n + 1U && !f->armed;

    TEST_ASSERT(ok && "the function the last guest left running is reset");
    if (!ok)
        return false;
    TEST_ASSERT((f->flr_cmd & 7U) == 0U && !f->trpnd_at_flr);
    TEST_ASSERT(f->early == 0U && f->first_after >= f->flr_t + FLR_WAIT);
    TEST_ASSERT((get32(f->cs, 0x04) & 0x7FFU) == 0x400U);
    if (f->pcie != 0U)
        TEST_ASSERT((get32(f->cs, f->pcie + 8U) & 0xFFFFU) == 0x2830U &&
                    (get32(f->cs, f->pcie + 0x28U) & 0xFFFFU) == 0x0010U);
    return true;
}

/* A passed-through function the last guest left with a DMA ring running
 * keeps it through the quiesce alone: the next guest's driver turns bus
 * mastering on (igb, e1000e, igbvf and nvme before their own reset) and
 * the device writes into that guest's RAM -- another VM's, once the
 * function is given to one. So each time it stops for its VM (the VM's
 * reboot or destroy, pt_pci_vm_quiesce), goes back (deassign), or a lent
 * VF goes back (deassign, pt_pci_vm_release), the function is reset
 * (Function Level Reset, else Advanced Features FLR) after its
 * transactions drain, left 100 ms and until it answers again (at most
 * about a second), and its Device Control put back; its BARs come back
 * when its next guest turns Memory Space on. A function with neither
 * reset is only quiesced; a PF whose VF is lent is not reset (that would
 * take the VF from its VM). */
static void test_flr(void)
{
    static struct vm_config dm = { .load_order = VM_LOAD_POST_LAUNCHED };
    struct vm *m = &vm[2];
    struct fn *nic, *af, *edu, *pff, *vf;
    struct pci_pdev *rec, keep;
    struct pci_sriov *s;
    u64 at, t0;
    u32 n, pn;

    flr_board();
    m->config = &dm;
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0);
    nic = lookup(0x18);
    af = lookup(0x20);
    edu = lookup(0x28);
    pff = lookup(0x30);
    /* the reboot: a guest that left MSE, bus mastering, MSI-X and a ring on */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x18) == 0);
    n = nic->flr_n;
    at = seen(m, 0x18);
    wr(m, at + 0x04, 2, 0x6);
    wr(m, at + 0x72, 2, 0x8000);
    nic->armed = true;
    nic->trpnd = now_t + 250000U;                            /* pending for 250 ms */
    pt_pci_vm_quiesce(m);
    if (reset_ok(nic, n)) {
        /* right after it, decoding still off, the BARs read their
         * addresses, and the registers a guest cannot write theirs */
        TEST_ASSERT((reg(0x18, 0x04) & 2U) == 0U && rd(m, at + 0x10, 4) == (u32)pdev(0x18)->bar[0].base &&
                    rd(m, at + 0x1C, 4) == (u32)pdev(0x18)->bar[3].base &&
                    (reg(0x18, 0x0C) & 0xFFU) == 0x10U && (reg(0x18, 0x3C) & 0xFFU) == 0x2BU);
        /* its next guest: Memory Space on puts the BARs back first */
        wr(m, at + 0x04, 2, 0x2);
        TEST_ASSERT(reg(0x18, 0x10) == (u32)pdev(0x18)->bar[0].base &&
                    reg(0x18, 0x1C) == (u32)pdev(0x18)->bar[3].base && (reg(0x18, 0x70) >> 30) == 0U);
    }
    /* answering again 150 ms late (Configuration RRS): waited for */
    later();
    nic->armed = true;
    nic->extra = 150000U;
    n = nic->flr_n;
    pt_pci_vm_quiesce(m);
    if (reset_ok(nic, n))
        TEST_ASSERT(now_t >= nic->flr_t + FLR_WAIT + nic->extra);
    /* never again: given up on within two seconds */
    nic->extra = ~0ULL;
    later();
    t0 = now_t;
    pt_pci_vm_quiesce(m);
    TEST_ASSERT(now_t - t0 < 2000000U && "a function that never answers again is given up on");
    nic->extra = 0;
    nic->ready_at = 0;
    /* that try's nine durations on, the next quiesce is skipped: owed */
    now_t += 9U * (now_t - t0) - 100000U;
    n = nic->flr_n;
    nic->armed = true;
    pt_pci_vm_quiesce(m);
    TEST_ASSERT(nic->flr_n == n && nic->armed && pdev(0x18)->owed == m);
    now_t += 200000U;
    pt_pci_vm_quiesce(m);
    TEST_ASSERT(reset_ok(nic, n) && pdev(0x18)->owed == NULL);
    /* deassign: reset before the SMMU lets it go to another VM */
    later();
    nic->armed = true;
    n = nic->flr_n;
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x18) == 0 && released == 0x18U);
    TEST_ASSERT(released_armed == 0 && "reset before it can go to another VM");
    if (reset_ok(nic, n))
        TEST_ASSERT(released_at >= nic->flr_t + FLR_WAIT);
    /* AF FLR only (no PCIe capability): its TP drains first */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x20) == 0);
    n = af->flr_n;
    af->armed = true;
    af->trpnd = now_t + 150000U;
    /* a 64-bit BAR above 4 GB and an I/O BAR, as x86 firmware may place
     * them (the record only, for the reset to write back) */
    rec = (struct pci_pdev *)pdev(0x20);
    keep = *rec;
    rec->bar[0].base = 0x812340000ULL;
    rec->bar[2].base = 0x1200;
    pt_pci_vm_quiesce(m);
    if (reset_ok(af, n))        /* both back too */
        TEST_ASSERT(reg(0x20, 0x10) == 0x12340004U && reg(0x20, 0x14) == 8U && reg(0x20, 0x18) == 0x1201U);
    *rec = keep;
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x20) == 0);
    /* no reset at all: quiesced only, its ring left (a known gap) */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x28) == 0);
    edu->armed = true;
    n = cfg_writes;
    pt_pci_vm_quiesce(m);
    TEST_ASSERT(edu->flr_n == 0U && edu->armed && (reg(0x28, 0x04) & 0x7FFU) == 0x400U);
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x28) == 0);
    /* and another VM gets it so (decided: as Linux's vfio, ADR-0043) */
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x28) == 0 && edu->flr_n == 0U && edu->armed);
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0x28) == 0);

    /* the PF in VM2, its VF 0 lent to VM1 */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x30) == 0);
    pn = pff->flr_n;
    at = seen(m, 0x30);
    s = pci_sriov_of(0x30);
    wr(m, at + 0x110, 2, 2);                                 /* NumVFs */
    wr(m, at + 0x108, 2, 0x19);
    TEST_ASSERT(s != NULL && s->on && pt_pci_dev_assign(&vm[1], 0xB0) == 0);
    vf = lookup(0xB0);
    TEST_ASSERT(vf != NULL);
    if (s == NULL || vf == NULL)
        return;
    vf->armed = true;
    pff->armed = true;
    /* VM2 reboots: the PF is not reset under the lent VF */
    pt_pci_vm_quiesce(m);
    TEST_ASSERT(pff->flr_n == pn && s->on && lookup(0xB0) == vf && vf->armed && vf->flr_n == 0U);
    /* the VF back from VM1 (deassign, then VM1's destroy): reset before
     * the VFs go off as VM2's reboot asked; the PF not */
    TEST_ASSERT(s->off_due && pt_pci_dev_deassign(&vm[1], 0xB0) == 0 && released == 0xB0U);
    TEST_ASSERT(released_armed == 0 && "a lent VF is reset before it goes back");
    (void)reset_ok(vf, 0);
    TEST_ASSERT(pff->flr_n == pn && !s->on);
    wr(m, at + 0x108, 2, 0x19);
    n = vf->flr_n;
    vf->armed = true;
    TEST_ASSERT(s->on && pt_pci_dev_assign(&vm[1], 0xB0) == 0);
    /* VM1 (DM-launched now) destroyed right after the reset: none now,
     * the VF owed one by VM1; VM2 sees it back, read-only; the next
     * borrower's assign, a new VM1's, resets it */
    vm[1].config = &dm;
    pt_pci_vm_release(&vm[1]);
    TEST_ASSERT(released == 0xB0U && released_armed == 1 && vf->flr_n == n &&
                pdev(0xB0)->owed == &vm[1]);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0xB0) == 0 && pdev(0xB0)->owed == NULL);
    (void)reset_ok(vf, n);
    later();
    n = vf->flr_n;
    vf->armed = true;
    pt_pci_vm_release(&vm[1]);
    TEST_ASSERT(released == 0xB0U && released_armed == 0);
    (void)reset_ok(vf, n);
    vm[1].config = &cfg;
    /* none lent: VM2's reboot turns the VFs off and resets the PF; a VF
     * BAR above 4 GB, as x86 firmware may place it (the record only) */
    s->vf_bar[0].base = 0x812300000ULL;
    pt_pci_vm_quiesce(m);
    (void)reset_ok(pff, pn);
    /* back as scanned, VFs still off: ARI Capable Hierarchy (the VFs'
     * RIDs depend on it) and the VF BARs, which the VM reads (Linux
     * reassigns them otherwise); NumVFs 0 as at a boot */
    TEST_ASSERT(!s->on && (reg(0x30, 0x108) & 0x19U) == 0x10U);
    TEST_ASSERT(rd(m, at + 0x124, 4) == 0x12300004U && rd(m, at + 0x128, 4) == 8U &&
                rd(m, at + 0x110, 2) == 0U);
    /* scanned without ARI: not set by the reset */
    later();
    s->ari = false;
    pt_pci_vm_quiesce(m);
    (void)reset_ok(pff, pn + 1U);
    TEST_ASSERT((reg(0x30, 0x108) & 0x10U) == 0U && rd(m, at + 0x124, 4) == 0x12300004U);
    s->ari = true;
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x30) == 0);

    /* Given up on at deassign: no VM gets it, its DM-launched one again
     * neither, while it does not answer; each assign tries the reset
     * again, and one that finishes puts Device Control back as scanned. */
    TEST_ASSERT(pt_pci_dev_assign(m, 0x18) == 0);
    nic->armed = true;
    nic->extra = ~0ULL;
    later();
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x18) == 0);
    released = 0;
    TEST_ASSERT(pt_pci_dev_assign(m, 0x18) == VM_DEV_EBUSY && released == 0x18U);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x18) == VM_DEV_EBUSY);
    nic->extra = 0;
    nic->ready_at = 0;
    n = nic->flr_n;
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x18) == 0);
    (void)reset_ok(nic, n);
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0x18) == 0);
    /* VM1's static one: its next create takes it back as it is */
    TEST_ASSERT(assign(0x18, 0) == 0);
    nic->armed = true;
    nic->extra = ~0ULL;
    later();
    pt_pci_vm_quiesce(&vm[1]);
    n = nic->flr_n;
    TEST_ASSERT(assign(0x18, 0) == 0 && nic->flr_n == n);
    nic->extra = 0;
    nic->ready_at = 0;
    later();
    pt_pci_vm_quiesce(&vm[1]);
    (void)reset_ok(nic, n);
    TEST_ASSERT(assign(0, 0) == 0);

    /* A guest rebooting in a loop (20 ms a boot): a reset at most every
     * ten of its durations; one in between leaves the function owed by
     * its VM, which goes on with it, and the next VM's assign resets it
     * first -- after a skipped deassign too. */
    later();
    TEST_ASSERT(pt_pci_dev_assign(m, 0x18) == 0);
    n = nic->flr_n;
    t0 = now_t;
    for (u32 i = 0; i < 100U; i++) {
        nic->armed = true;
        pt_pci_vm_quiesce(m);
        now_t += 20000U;
    }
    TEST_ASSERT(nic->flr_n - n >= 2U && (nic->flr_n - n - 1U) * 10U * FLR_WAIT <= now_t - t0 &&
                "a reboot loop costs the pCPU about a tenth at most");
    later();
    pt_pci_vm_quiesce(m);
    n = nic->flr_n;
    nic->armed = true;
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x18) == 0 && released_armed == 1 && nic->flr_n == n &&
                pdev(0x18)->owed == m);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0x18) == 0);
    (void)reset_ok(nic, n);
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0x18) == 0);
}

/* A clock just started and flr_board() scanned again, no VM holding
 * anything: `bdf` with the ring firmware left running (a NIC after a
 * network boot), not reset by the scan. */
static struct fn *fw_board(u16 bdf)
{
    struct fn *f;

    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(&vm[2]) == 0);
    now_t = 0;
    flr_board();
    f = lookup(bdf);
    f->armed = true;
    TEST_ASSERT(f->flr_n == 0U);
    return f;
}

/* `bdf` to VM1, whose static one it is, or at run time to VM2 */
static int give(bool run, u16 bdf)
{
    return run ? pt_pci_dev_assign(&vm[2], bdf) : assign(bdf, 0);
}

/* `f`, just given to a VM, was reset once since the boot, its old ring
 * gone: that VM's driver may turn bus mastering on. */
static bool first_ok(const struct fn *f, int rc, const char *what)
{
    bool ok = rc == 0 && f->flr_n == 1U && !f->armed;

    TEST_ASSERT(ok && "a function reaches its first VM with the DMA ring firmware left running");
    if (!ok)
        printf("  %s: assign %d, %u resets, ring %s\n", what, rc, f->flr_n, f->armed ? "on" : "off");
    return ok;
}

/* The first VM given a function, a static one at boot too, gets it reset:
 * the scan turned bus mastering off, but the VM's driver turns it on
 * before its own reset. Once only, whatever refuses it on the way; the
 * device's registers read as the scan left them. One that does not answer
 * after the reset goes to no VM until it does, tried again at each assign.
 * One without a reset is given as it is (as in test_flr). */
static void test_first_reset(void)
{
    static struct vm_config dm = { .load_order = VM_LOAD_POST_LAUNCHED };
    static const struct { u16 bdf; const char *what; } t[] = {
        { 0x18, "PCIe FLR" }, { 0x20, "AF FLR" }, { 0x30, "PF" },
    };
    static u8 was[4096];
    struct fn *f, *g;
    struct pci_sriov *s;
    u64 t0;
    u32 n;
    int rc;

    vm[1].config = &cfg;
    vm[2].config = &dm;
    for (u32 run = 0; run < 2U; run++) {
        for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            f = fw_board(t[i].bdf);
            memcpy(was, f->cs, sizeof(was));
            rc = give(run != 0U, t[i].bdf);
            for (n = 0; n < sizeof(was) && was[n] == f->cs[n]; n++)
                ;
            TEST_ASSERT(n == sizeof(was) && "a register the first assign did not put back as scanned");
            if (n != sizeof(was))
                printf("  %s, VM%u: %x at %x, scanned %x\n", t[i].what, run + 1U, f->cs[n], n, was[n]);
            if (!first_ok(f, rc, t[i].what) || !reset_ok(f, 0))
                continue;
            /* back at once (the static one: at VM1's reboot, VM1 then
             * without it): its VM's reset; none at the next assign */
            f->armed = true;
            if (run == 0U)
                pt_pci_vm_quiesce(&vm[1]);
            TEST_ASSERT((run == 0U ? assign(0, 0) : pt_pci_dev_deassign(&vm[2], t[i].bdf)) == 0 &&
                        f->flr_n == 2U && !f->armed &&
                        "a function given back soon after its first assign keeps its old DMA ring running");
            TEST_ASSERT(give(run == 0U, t[i].bdf) == 0 && f->flr_n == 2U &&
                        "a function reset when it went back is reset again as if firmware had left it");
        }
        /* no reset to do: given all the same */
        f = fw_board(0x28);
        TEST_ASSERT(give(run != 0U, 0x28) == 0 && f->flr_n == 0U && f->armed);
    }

    /* the scan resets nothing, nor does lending a VF, which VF Enable made */
    f = fw_board(0x30);
    for (u32 i = 0; i < nfns; i++)
        TEST_ASSERT(fns[i].flr_n == 0U && "a function reset though no VM is given it");
    TEST_ASSERT(give(true, 0x30) == 0);
    s = pci_sriov_of(0x30);
    TEST_ASSERT(s != NULL);
    if (s == NULL)
        return;
    n = f->flr_n;
    wr(&vm[2], seen(&vm[2], 0x30) + 0x110, 2, 2);
    wr(&vm[2], seen(&vm[2], 0x30) + 0x108, 2, 0x19);
    TEST_ASSERT(s->on && give(false, 0) == 0 && pt_pci_dev_assign(&vm[1], 0xB0) == 0 && s->lent == 1U);
    g = lookup(0xB0);
    TEST_ASSERT(g != NULL && g->flr_n == 0U && f->flr_n == n && "a VF reset at its first lending");
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0xB0) == 0);

    /* Never answering, transactions pending for good: no VM gets it, the
     * static one neither, each try over in two seconds. Once it answers
     * the next assign, right after, resets it. */
    f = fw_board(0x18);
    f->extra = f->trpnd = ~0ULL;
    for (u32 run = 0; run < 2U; run++) {
        bool ok;

        released = 0;
        t0 = now_t;
        rc = give(run != 0U, 0x18);
        ok = rc != 0 && released == 0x18U;
        TEST_ASSERT(ok && "a function not answering after its first reset is given to a VM");
        if (!ok)
            printf("  VM%u: assign %d, SMMU released %x\n", run + 1U, rc, released);
        TEST_ASSERT(now_t - t0 < 2000000U);
        f->armed = true;
    }
    f->extra = f->trpnd = f->ready_at = 0;
    n = f->flr_n;
    rc = give(true, 0x18);
    TEST_ASSERT(rc == 0 && f->flr_n == n + 1U && !f->armed &&
                "a function that answers again is not reset at the next assign");

    /* Refused on the way: by the SMMU, before anything touched it; for a
     * BAR (no memory); as its VM's second function is refused. The VM that
     * gets it then finds no ring. */
    for (u32 how = 0; how < 3U; how++) {
        static const char *const why[] = { "SMMU refused", "BAR not mapped", "second function refused" };

        f = fw_board(0x18);
        iommu_rc = how == 0U ? -1 : 0;
        map_rc = how == 1U ? -1 : 0;
        TEST_ASSERT((how == 2U ? assign(0x18, 0x09) : give(true, 0x18)) != 0);
        iommu_rc = map_rc = 0;
        if (how == 0U)
            TEST_ASSERT(f->flr_n == 0U && f->armed && "a function reset before the SMMU holds its DMA");
        if (how == 2U)
            TEST_ASSERT(assign(0, 0) == 0);
        (void)first_ok(f, give(true, 0x18), why[how]);
    }

    /* Two functions of one device: each its own reset. And an IOMMU that
     * is a function with one: never touched. */
    f = fw_board(0x18);
    f->cs[0x0E] = 0x80;
    g = add(PCI_BDF(0, 3, 1), 0x10D38086U, 0x0200U, 0);
    bar(g, 0, 0x20000, 0);
    bar(g, 3, 0x4000, 0);
    flr_fn(g, 3);
    flr_fn(add(PCI_BDF(0, 9, 0), 0x14191022U, 0x0806U, 0), 3);
    pt_pci_init();
    g->armed = true;
    rc = give(false, 0x18);
    TEST_ASSERT(g->flr_n == 0U && g->armed && "a function reset for its neighbour's VM");
    (void)first_ok(f, rc, "function 0");
    (void)first_ok(g, give(true, 0x19), "function 1");
    TEST_ASSERT(f->flr_n <= 1U && "a function a VM holds is reset for its neighbour's");
    TEST_ASSERT(give(true, 0x48) != 0 && lookup(0x48)->flr_n == 0U);

    /* Firmware left it decoding, with MSI-X on, and a PF with its VFs on:
     * the scan turns those off and keeps no VFs. Bus mastering is off as
     * the reset starts (decoding need not be), all of Command but INTx
     * Disable after it. */
    for (u32 i = 0; i < 2U; i++) {
        const u16 bdf = i == 0U ? 0x18 : 0x30;

        f = fw_board(bdf);
        f->cs[0x04] = 0x47;
        f->cs[0x05] = 0x01;
        f->cs[0x73] = 0x80;
        if (i != 0U) {
            f->cs[0x108] = 0x19;
            f->cs[0x110] = 2;
        }
        pt_pci_init();
        TEST_ASSERT(pci_sriov_of(0x30) == NULL || i == 0U);
        if (first_ok(f, give(false, bdf), i == 0U ? "decoding" : "VFs on"))
            TEST_ASSERT((f->flr_cmd & 0x404U) == 0x400U && (reg(bdf, 0x04) & 0xFFFFU) == 0x400U);
        TEST_ASSERT((reg(bdf, 0x04) & 0x404U) == 0x400U && (reg(bdf, 0x70) >> 31) == 0U &&
                    reg(bdf, 0x10) == (u32)pdev(bdf)->bar[0].base &&
                    reg(bdf, 0x1C) == (u32)pdev(bdf)->bar[3].base && (reg(0x30, 0x108) & 9U) == 0U);
    }
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(&vm[2]) == 0);
}

/* VM1's reboot, which takes its static `bdf` again, or HC_VM_RESET of
 * VM2: no assign */
static void reboot(bool run, u16 bdf)
{
    pt_pci_vm_quiesce(&vm[run ? 2 : 1]);
    TEST_ASSERT(run || assign(bdf, 0) == 0);
}

/* A VM that reboots soon after its first assign, whose reset may have been
 * slow (`extra` ms more to answer): the ring its driver has set up by then
 * stops, the assign's reset not counting for the rate limit. That holds
 * from one reboot to the next. */
static void test_early_reboot(void)
{
    static const struct { u32 extra, at; } t[] = {
        { 0, 300 }, { 0, 850 }, { 900, 300 }, { 900, 850 }, { 900, 5000 },
    };

    for (u32 run = 0; run < 2U; run++)
        for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            struct fn *f = fw_board(0x18);
            u64 t0;
            bool ok;

            f->extra = t[i].extra * 1000U;
            if (!first_ok(f, give(run != 0U, 0x18), "early reboot"))
                continue;
            f->armed = true;
            now_t += t[i].at * 1000U;
            t0 = now_t;
            reboot(run != 0U, 0x18);
            ok = f->flr_n == 2U && !f->armed;
            TEST_ASSERT(ok && "a VM rebooted soon after its first assign keeps its old DMA ring running");
            if (!ok) {
                printf("  VM%u, %u ms after a first reset %u ms slow: %u resets, ring %s\n", run + 1U, t[i].at,
                       t[i].extra, f->flr_n, f->armed ? "on" : "off");
                continue;
            }
            t0 = now_t - t0;                                /* that reset's duration, about */
            f->armed = true;
            now_t += 7U * t0;
            reboot(run != 0U, 0x18);
            TEST_ASSERT(f->flr_n == 2U && f->armed && "a second reboot within the rate limit resets again");
            now_t += 3U * t0;
            reboot(run != 0U, 0x18);
            TEST_ASSERT(f->flr_n == 3U && !f->armed && "a reboot past the rate limit does not reset");
        }
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(&vm[2]) == 0);
}

/* Firmware left every function decoding and mastering (a NIC after a
 * network boot). Off from the scan on, before its BARs are sized: until
 * the IOMMU is on nothing holds its DMA, and its first VM would find the
 * old ring running. The hypervisor's own keep it: a bridge forwards by
 * it. INTx Disable goes on; all other command bits stay as they were. */
static void test_fw_master(void)
{
    static const u32 seen_n[2] = { 13, 15 };    /* one port not numbered: 2 fewer */
    struct vm *m = &vm[2];
    u64 at;

    for (u32 number = 0; number < 2U; number++) {
        board();
        add(PCI_BDF(0, 9, 0), 0x14191022U, 0x0806U, 0);         /* an IOMMU */
        put32(lookup(0x20)->cs, 0x08, 0);                       /* a bridge that gives no class */
        for (u32 i = 0; i < nfns; i++)                          /* 00:01.0: I/O, parity, SERR# too */
            put32(fns[i].cs, 0x04, (get32(fns[i].cs, 0x04) & 0xFFFF0000U) | (i == 1U ? 0x0147U : 6U));
        sizings = sizings_on = 0;
        pci_scan(number != 0U);
        TEST_ASSERT(pci_n_pdevs == seen_n[number] && pdev(0x48) != NULL && pdev(0x100) != NULL);
        for (u32 i = 0; i < nfns; i++) {
            u32 was = i == 1U ? 0x0147U : 6U, now = get32(fns[i].cs, 0x04) & 0xFFFFU;
            u32 want = hyp_cls(&fns[i]) || pdev(fns[i].bdf) == NULL ? was : (was & ~4U) | 0x0400U;

            TEST_ASSERT(now == want && "bus mastering off after the scan, but for bridges and IOMMUs");
            if (now != want)
                printf("  %x:%x.%u class %02x%02x: command %x, want %x\n", fns[i].bdf >> 8,
                       (fns[i].bdf >> 3) & 0x1FU, fns[i].bdf & 7U, fns[i].cs[0x0B], fns[i].cs[0x0A], now, want);
        }
        TEST_ASSERT(sizings != 0U);
        TEST_ASSERT(sizings_on == 0U && "a BAR sized while its function decodes or masters the bus");
    }

    /* given to a VM: off until its driver turns it on */
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0 && pt_pci_dev_assign(m, 0x08) == 0);
    at = seen(m, 0x08);
    TEST_ASSERT((rd(m, at + 0x04, 2) & 4U) == 0U && "a VM's first look finds the firmware's bus mastering on");
    wr(m, at + 0x04, 2, 0x6);
    TEST_ASSERT((reg(0x08, 0x04) & 6U) == 6U && (rd(m, at + 0x04, 2) & 6U) == 6U);
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0);
}

/* Firmware left MSI and MSI-X on. Off from the scan on, all other bits of
 * Message Control kept: a guest's shadow of them starts off, so its
 * driver never turns them off, and with either on the device sends no
 * INTx. So for MSI-X the scan does not record (table outside its BAR) and for a
 * bridge's MSI. Where firmware left them off, nothing is written. */
static void test_fw_msi(void)
{
    static const struct { u16 bdf; u8 i, cap; u16 was, want; const char *what; } f[] = {
        { 0x08, 0, 0x40, 0x8002, 0x0002, "MSI-X" },
        { 0x08, 1, 0x50, 0x00F1, 0x00F0, "MSI" },               /* 64-bit, Multiple Message Enable 7 */
        { 0x18, 0, 0x40, 0xC000, 0x4000, "MSI-X outside its BAR" },
        { 0x40, 0, 0x44, 0x0081, 0x0080, "a bridge's MSI" },
        { 0x10, 0, 0x40, 0x0070, 0x0070, "MSI" },               /* the last two off */
        { 0x38, 0, 0x40, 0x4000, 0x4000, "MSI-X" },
    };
    struct vm *m = &vm[2];
    u64 at;

    for (u32 number = 0; number < 2U; number++) {
        board();
        put32(lookup(0x40)->cs, 0x40, 0x00424410U);             /* the port's PCIe, then its MSI */
        put32(lookup(0x40)->cs, 0x44, 0x00000005U);
        put32(lookup(0x40)->cs, 0x04, 0x00100006U);
        put32(lookup(0x38)->cs, 0x04, 0x00100000U);
        put32(lookup(0x38)->cs, 0x34, 0x40U);
        put32(lookup(0x38)->cs, 0x40, 0x00000011U);             /* table and PBA in BAR0 */
        put32(lookup(0x38)->cs, 0x48, 0x00000800U);
        for (u32 i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
            struct fn *d = lookup(f[i].bdf);

            d->ctl[f[i].i] = (u8)(f[i].cap + 2U);
            pci_cfg_write(f[i].bdf, f[i].cap + 2U, 2, f[i].was);
            TEST_ASSERT(reg(f[i].bdf, f[i].cap) >> 16 == f[i].was && d->ctl_w[f[i].i] == 1U);
            d->ctl_w[f[i].i] = 0;
        }
        pci_scan(number != 0U);
        for (u32 i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
            u32 now = reg(f[i].bdf, f[i].cap) >> 16, w = lookup(f[i].bdf)->ctl_w[f[i].i];
            bool ok = now == f[i].want && (w != 0U) == (f[i].was != f[i].want);

            if (f[i].was != f[i].want)
                TEST_ASSERT(ok && "MSI and MSI-X Enable, and only they, off after the scan");
            else
                TEST_ASSERT(ok && "Message Control written though firmware left it off");
            if (!ok)
                printf("  %x:%x.%u %s: Message Control %x, want %x, %u writes\n", f[i].bdf >> 8,
                       (f[i].bdf >> 3) & 0x1FU, f[i].bdf & 7U, f[i].what, now, f[i].want, w);
        }
        /* each capability was found; the record starts off as well */
        TEST_ASSERT(pdev(0x08)->msi == 0x50U && pdev(0x08)->msix == 0x40U && pdev(0x08)->msix_n == 3U &&
                    pdev(0x40)->msi == 0x44U && pdev(0x10)->msi == 0x40U && pdev(0x38)->msix == 0x40U);
        TEST_ASSERT(pdev(0x18)->msix == 0U && (reg(0x40, 0x04) & 0xFFFFU) == 6U);
        TEST_ASSERT(pdev(0x08)->msi_ctl == 0x00F0U && pdev(0x40)->msi_ctl == 0x0080U &&
                    "the record of MSI's Message Control keeps Enable");
    }

    /* given to a VM whose driver only uses INTx: it reads both off, writes
     * neither, and turns bus mastering on */
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0 && pt_pci_dev_assign(m, 0x08) == 0);
    at = seen(m, 0x08);
    TEST_ASSERT((rd(m, at + 0x42, 2) & 0x8000U) == 0U && (rd(m, at + 0x52, 2) & 1U) == 0U);
    wr(m, at + 0x04, 2, 0x6);
    TEST_ASSERT((reg(0x08, 0x04) & 6U) == 6U);
    TEST_ASSERT((reg(0x08, 0x40) >> 31) == 0U && (reg(0x08, 0x50) & 0x10000U) == 0U &&
                "MSI or MSI-X on in the device, off to its VM: no INTx reaches it");
    wr(m, at + 0x42, 2, 0x8000);
    TEST_ASSERT((reg(0x08, 0x40) >> 31) == 1U && (rd(m, at + 0x42, 2) & 0x8000U) != 0U);
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0);
}

/* the first capability `id` a guest finds along the chain, 0: none */
static u32 vcap(struct vm *m, u64 at, u32 id)
{
    u32 c = (u32)rd(m, at + 0x34, 1) & 0xFCU;

    for (u32 n = 0; c >= 0x40U && n < 48U; n++) {
        if (rd(m, at + c, 1) == id)
            return c;
        c = (u32)rd(m, at + c + 1U, 1) & 0xFCU;
    }
    return 0;
}

/* The header of the capability at `c`, which the scan did not record: a
 * Null Capability at every width, its Next pointer the device's; and no
 * write of the VM's, at any width and place that touches it, one that
 * begins in the capability before it too, changes it in the device. */
static void null_cap(struct vm *m, u64 at, struct fn *f, u32 c, const char *what)
{
    u32 hdr = get32(f->cs, c), next = (hdr >> 8) & 0xFFU, hits = 0;
    bool bad;

    TEST_ASSERT(((hdr & 0xFFU) == 0x05U || (hdr & 0xFFU) == 0x11U) && (hdr & 0x80000000U) == 0U);
    bad = rd(m, at + c, 4) != next << 8 || rd(m, at + c, 2) != next << 8 || rd(m, at + c + 2U, 2) != 0U ||
          rd(m, at + c, 1) != 0U || rd(m, at + c + 1U, 1) != next || rd(m, at + c + 2U, 1) != 0U ||
          rd(m, at + c + 3U, 1) != 0U;
    TEST_ASSERT(!bad && "a VM sees an MSI or MSI-X capability nothing virtualizes");
    if (bad)
        printf("  %s: at %x the VM reads %x, want %x\n", what, c, (u32)rd(m, at + c, 4), next << 8);
    for (u32 size = 1; size <= 8U; size *= 2U)
        for (u32 off = c - 7U; off < c + 4U; off++) {
            if (off + size <= c)
                continue;
            wr(m, at + off, (u8)size, ~0ULL);
            if (get32(f->cs, c) != hdr && hits++ == 0U)
                printf("  %s: %u bytes written at %x: %x in the device, was %x\n", what, size, off,
                       get32(f->cs, c), hdr);
            put32(f->cs, c, hdr);
        }
    TEST_ASSERT(hits == 0U && "a VM writes the header of an MSI or MSI-X capability nothing virtualizes");
    /* as a driver does it, left for the next VM */
    wr(m, at + c + 2U, 2, (hdr >> 16) | ((hdr & 0xFFU) == 0x05U ? 0x0001U : 0x8000U));
    TEST_ASSERT(get32(f->cs, c) == hdr && "a VM turns on an MSI or MSI-X capability nothing virtualizes");
    TEST_ASSERT(rd(m, at + c + 4U, 4) == get32(f->cs, c + 4U) && "more than the header is hidden");
}

/* An MSI or MSI-X capability the scan does not record -- a table or a PBA
 * outside its BAR, a second one -- first, in the middle, last or alone in
 * the chain: its VM sees a Null Capability it cannot write and finds what
 * follows; the recorded ones work as ever. Nothing is left on for the
 * next VM, in a function with no reset. */
static void test_null_cap(void)
{
    static const struct { const char *what; u32 cap[4][3]; u8 c, msi, msix; } t[] = {
        { "MSI-X, table past its BAR, first",
          { { 0x40, 0x00025011U, 0x00100004U }, { 0x50, 0x01807005U, 0 }, { 0x70, 0x00100009U, 0 } }, 0x40, 0x50, 0 },
        { "MSI-X, only the PBA past its BAR",
          { { 0x40, 0x00025011U, 4U }, { 0x48, 0x00100804U, 0 }, { 0x50, 0x01800005U, 0 } }, 0x40, 0x50, 0 },
        { "a second MSI, last",
          { { 0x50, 0x0180E005U, 0 }, { 0xE0, 0x01800005U, 0 } }, 0xE0, 0x50, 0x40 },
        { "a second MSI, in the middle",
          { { 0x40, 0x01806005U, 0 }, { 0x60, 0x00808005U, 0 }, { 0x80, 0x00020011U, 4U } }, 0x60, 0x40, 0x80 },
        { "MSI-X past its BAR, alone",
          { { 0x40, 0x00020011U, 0x00100004U } }, 0x40, 0, 0 },
        { "MSI-X past its BAR, last, a vendor capability before it",
          { { 0x40, 0x01806005U, 0 }, { 0x60, 0x00107009U, 0 }, { 0x70, 0x00020011U, 0x00100004U } }, 0x70, 0x40, 0 },
        { "a second MSI-X, the first good",
          { { 0x50, 0x00020011U, 0x1004U } }, 0x50, 0, 0x40 },
        { "MSI-X past its BAR, a good one next",
          { { 0x44, 0x00100004U, 0 }, { 0x50, 0x00020011U, 0x1004U } }, 0x40, 0, 0x50 },
    };
    struct vm *m = &vm[2];

    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        const struct pci_pdev *p;
        struct fn *f;
        u32 hdr;

        board();
        f = lookup(0x08);
        put32(f->cs, 0x58, 0x00001804U);                    /* a PBA, for the MSI-X at 0x50 */
        put32(f->cs, 0x88, 0x00000804U);                    /* ... at 0x80 */
        for (u32 k = 0; k < 4U && t[i].cap[k][0] != 0U; k++) {
            put32(f->cs, t[i].cap[k][0], t[i].cap[k][1]);
            if (t[i].cap[k][2] != 0U)
                put32(f->cs, t[i].cap[k][0] + 4U, t[i].cap[k][2]);
        }
        hdr = get32(f->cs, t[i].c);
        pci_scan(true);
        pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
        p = pdev(0x08);
        TEST_ASSERT(p->msi == t[i].msi && p->msix == t[i].msix && t[i].c != p->msi && t[i].c != p->msix);
        TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0);
        for (u32 round = 0; round < 2U; round++) {
            u64 at;
            bool ok;

            TEST_ASSERT(pt_pci_dev_assign(m, 0x08) == 0);
            at = seen(m, 0x08);
            ok = vcap(m, at, 0x05) == p->msi && vcap(m, at, 0x11) == p->msix;
            TEST_ASSERT(ok && "a VM finds the MSI and MSI-X the scan recorded, and only them");
            if (!ok)
                printf("  %s: MSI at %x, MSI-X at %x, want %x, %x\n", t[i].what, vcap(m, at, 0x05),
                       vcap(m, at, 0x11), p->msi, p->msix);
            null_cap(m, at, f, t[i].c, t[i].what);
            if (p->msi != 0U) {
                wr(m, at + p->msi + 2U, 2, 1);
                TEST_ASSERT((rd(m, at + p->msi + 2U, 2) & 1U) == 1U);
            }
            if (p->msix != 0U) {
                wr(m, at + p->msix + 2U, 2, 0x8000);
                TEST_ASSERT((rd(m, at + p->msix + 2U, 2) & 0x8000U) != 0U && (reg(0x08, p->msix) >> 31) == 1U);
            }
            if (i == 5U) {                                  /* its neighbour is the device's own */
                wr(m, at + 0x6C, 4, 0x11223344U);
                TEST_ASSERT(reg(0x08, 0x6C) == 0x11223344U && rd(m, at + 0x6C, 4) == 0x11223344U);
            }
            TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0 && f->flr_n == 0U);
            TEST_ASSERT(reg(0x08, t[i].c) == hdr && "left on for the next VM");
            put32(f->cs, t[i].c, hdr);
        }
    }
}

/* The same in a VF, read anew at each lend: one lent with its MSI-X table
 * outside its BAR, then with a table that fits, then with another
 * capability in its place. */
static void test_null_cap_vf(void)
{
    struct vm *m = &vm[2];
    struct fn *vf;
    u64 at;

    flr_board();
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0 && pt_pci_dev_assign(m, 0x30) == 0);
    at = seen(m, 0x30);
    wr(m, at + 0x110, 2, 2);                                /* NumVFs */
    wr(m, at + 0x108, 2, 0x19);
    vf = lookup(0xB0);
    TEST_ASSERT(vf != NULL);
    if (vf == NULL)
        return;
    put32(vf->cs, 0x74, 0x4000U);                           /* its slice: 16 KB */
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0xB0) == 0 && pdev(0xB0)->msix == 0U && pdev(0xB0)->msix_n == 3U);
    at = seen(&vm[1], 0xB0);
    TEST_ASSERT(vcap(&vm[1], at, 0x10) == 0x40U);
    null_cap(&vm[1], at, vf, 0x70, "a lent VF's MSI-X past its BAR");
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0xB0) == 0);
    put32(vf->cs, 0x70, 0x00040011U);                       /* 5 vectors */
    put32(vf->cs, 0x74, 0);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0xB0) == 0 && pdev(0xB0)->msix == 0x70U && pdev(0xB0)->msix_n == 5U);
    at = seen(&vm[1], 0xB0);
    TEST_ASSERT(vcap(&vm[1], at, 0x11) == 0x70U && rd(&vm[1], at + 0x70, 4) == 0x00040011U &&
                "a VF's MSI-X that fits is still hidden from an earlier lend");
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0xB0) == 0);
    put32(vf->cs, 0x70, 0x00109009U);                       /* a vendor's; MSI-X after it */
    put32(vf->cs, 0x90, 0x00020011U);
    put32(vf->cs, 0x98, 0x2000U);
    TEST_ASSERT(pt_pci_dev_assign(&vm[1], 0xB0) == 0 && pdev(0xB0)->msix == 0x90U);
    at = seen(&vm[1], 0xB0);
    wr(&vm[1], at + 0x72, 2, 0x1234);
    TEST_ASSERT(rd(&vm[1], at + 0x70, 4) == 0x12349009U && reg(0xB0, 0x70) == 0x12349009U &&
                "a VF's capability is still hidden from an earlier lend");
    TEST_ASSERT(pt_pci_dev_deassign(&vm[1], 0xB0) == 0 && pt_pci_dev_deassign(m, 0x30) == 0);
}

/* Firmware left a function decoding, MSI and MSI-X on and maybe an
 * interrupt pending: with those off it would assert INTx, on a pin another
 * VM's function may share. So INTx Disable goes on in the scan, before
 * them; the hypervisor's own functions keep theirs. */
static void test_fw_intx(void)
{
    for (u32 number = 0; number < 2U; number++) {
        board();
        add(PCI_BDF(0, 9, 0), 0x14191022U, 0x0806U, 0);         /* an IOMMU */
        for (u32 i = 0; i < nfns; i++)
            put32(fns[i].cs, 0x04, (get32(fns[i].cs, 0x04) & 0xFFFF0000U) | (i == 1U ? 0x0147U : 6U));
        put32(lookup(0x08)->cs, 0x40, 0x80025011U);
        put32(lookup(0x08)->cs, 0x50, 0x00810005U);
        put32(lookup(0x10)->cs, 0x40, 0x00010005U);
        put32(lookup(0x18)->cs, 0x40, 0x80005011U);             /* neither of the two recorded */
        put32(lookup(0x18)->cs, 0x50, 0x80000011U);
        msi_offs = msi_offs_intx = 0;
        pci_scan(number != 0U);
        for (u32 i = 0; i < nfns; i++) {
            u32 now = get32(fns[i].cs, 0x04) & 0xFFFFU;
            bool want = !hyp_cls(&fns[i]) && pdev(fns[i].bdf) != NULL, ok = ((now & 0x400U) != 0U) == want;

            TEST_ASSERT(ok && "INTx off after the scan, but for the hypervisor's own functions");
            if (!ok)
                printf("  %x:%x.%u class %02x%02x: command %x\n", fns[i].bdf >> 8, (fns[i].bdf >> 3) & 0x1FU,
                       fns[i].bdf & 7U, fns[i].cs[0x0B], fns[i].cs[0x0A], now);
        }
        TEST_ASSERT(msi_offs == 5U);
        TEST_ASSERT(msi_offs_intx == 0U && "the scan turns MSI or MSI-X off while the function may send INTx");
    }
}

/* A VM's first look at Command since the function came to it (`what`), at
 * each width: INTx Disable 0, as after a reset, the status half the
 * device's; its reads leave the device's bit, `dis`. */
static void intx_seen_on(struct vm *m, u64 at, const struct fn *f, bool dis, const char *what)
{
    u32 d = (u32)rd(m, at + 0x04, 4), w = (u32)rd(m, at + 0x04, 2), b = (u32)rd(m, at + 0x05, 1);
    bool ok = (d & 0x400U) == 0U && (w & 0x400U) == 0U && (b & 4U) == 0U, dev = (f->cs[0x05] & 4U) != 0U;

    TEST_ASSERT(ok && "a VM that has not written Command reads INTx Disable set");
    TEST_ASSERT(d >> 16 == get32(f->cs, 0x04) >> 16 && w == (d & 0xFFFFU) && b == w >> 8);
    TEST_ASSERT(dev == dis && "INTx on in a device whose VM has not written Command");
    if (!ok || dev != dis)
        printf("  %s: the VM reads %x, %x, %x; the device has %x\n", what, d, w, b, get32(f->cs, 0x04) & 0xFFFFU);
}

/* Memory Space and Bus Master on as a driver does that never heard of
 * INTx Disable: read and or, 2 or 4 bytes wide, or the low byte alone. */
static void cmd_on(struct vm *m, u64 at, u32 how)
{
    if (how == 0U)
        wr(m, at + 0x04, 2, rd(m, at + 0x04, 2) | 6U);
    else if (how == 1U)
        wr(m, at + 0x04, 1, 6);
    else
        wr(m, at + 0x04, 4, rd(m, at + 0x04, 4) | 6U);
}

/* INTx Disable as a VM sees it each time a function comes to it or its VM
 * starts over. Off in the device until the VM writes Command, 0 to the
 * VM, so that a driver which only turns decoding on gets its INTx. */
static void test_cmd_view(void)
{
    static const char *const when[] = { "first assign", "VM rebooted", "assigned again" };
    struct vm *m = &vm[2];
    struct fn *f;
    u64 at;
    u32 n;

    for (u32 how = 0; how < 3U; how++) {
        board();
        f = lookup(0x08);
        pci_scan(true);
        pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
        TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0 && pt_pci_dev_assign(m, 0x08) == 0);
        for (u32 w = 0; w < 3U; w++) {
            bool ok;

            if (w == 1U)
                pt_pci_vm_quiesce(m);
            else if (w == 2U)
                TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0 && (reg(0x08, 0x04) & 0x407U) == 0x400U &&
                            pt_pci_dev_assign(m, 0x08) == 0);
            at = seen(m, 0x08);
            intx_seen_on(m, at, f, true, when[w]);
            wr(m, at + 0x06, 2, 0xFFFF);                    /* status alone: not a write of Command */
            intx_seen_on(m, at, f, true, when[w]);
            cmd_on(m, at, how);
            ok = (reg(0x08, 0x04) & 0x406U) == 6U && (rd(m, at + 0x04, 2) & 0x406U) == 6U;
            TEST_ASSERT(ok && "a driver that only turns decoding on gets no INTx");
            if (!ok)
                printf("  %s, write %u: command %x\n", when[w], how, reg(0x08, 0x04) & 0xFFFFU);
            wr(m, at + 0x04, 2, 0x406);                     /* the VM's own: it reads what it wrote */
            TEST_ASSERT((reg(0x08, 0x04) & 0x406U) == 0x406U && (rd(m, at + 0x04, 2) & 0x406U) == 0x406U &&
                        (rd(m, at + 0x05, 1) & 4U) != 0U);
            wr(m, at + 0x04, 1, 2);                         /* and keeps it on a write of the low byte */
            TEST_ASSERT((reg(0x08, 0x04) & 0x406U) == 0x402U);
        }
        TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0 && f->flr_n == 0U);
    }

    /* the guest's own reset, of a function slow to answer after it: all
     * ones until then, which Linux's pci_dev_wait polls Command for; a
     * capability not recorded (its table past its BAR) too */
    flr_board();
    f = lookup(0x18);
    put32(f->cs, 0x74, 0x00100003U);
    pt_pci_init();
    TEST_ASSERT(pt_pci_vm_assign(m) == 0 && pt_pci_dev_assign(m, 0x18) == 0);
    at = seen(m, 0x18);
    TEST_ASSERT(pdev(0x18)->msix == 0U && rd(m, at + 0x70, 4) == 0U);
    wr(m, at + 0x04, 2, 0x406);
    f->extra = 1000000U;
    n = f->flr_n;
    wr(m, at + 0x48, 2, 0xA830);                            /* Initiate FLR */
    TEST_ASSERT(f->flr_n == n + 1U && now_t < f->ready_at);
    TEST_ASSERT(rd(m, at + 0x04, 4) == 0xFFFFFFFFU && rd(m, at + 0x04, 2) == 0xFFFFU &&
                rd(m, at + 0x05, 1) == 0xFFU && rd(m, at + 0x70, 4) == 0xFFFFFFFFU && now_t < f->ready_at &&
                "a function not answering yet reads as if it did");
    now_t = f->ready_at;
    f->extra = 0;
    intx_seen_on(m, at, f, false, "after its own reset");
    cmd_on(m, at, 0);
    TEST_ASSERT((reg(0x18, 0x04) & 0x406U) == 6U);
    TEST_ASSERT(pt_pci_dev_deassign(m, 0x18) == 0);
}

/* A function behind a root port, seen away from its BDF: the line its
 * port is wired to may be another VM's, so INTx stays off in the device
 * until the line is bound to its VM; then, over a reboot too, its driver
 * turns it on. */
static void test_cmd_view_away(void)
{
    struct vm *m = &vm[2];
    struct fn *f;
    u64 at;

    board();
    f = lookup(0x200);
    f->cs[0x3D] = 1;
    pci_scan(true);
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    bound_vm = NULL;
    TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0);
    for (u32 round = 0; round < 2U; round++) {
        TEST_ASSERT(pt_pci_dev_assign(m, 0x200) == 0);
        at = seen(m, 0x200);
        TEST_ASSERT(at != 0x200UL << 12);
        intx_seen_on(m, at, f, true, "behind a port, not bound");
        wr(m, at + 0x04, 2, 6);
        TEST_ASSERT((reg(0x200, 0x04) & 0x406U) == 0x406U && (rd(m, at + 0x04, 2) & 0x406U) == 0x406U &&
                    "INTx on, or shown on, with its line not the VM's");
        TEST_ASSERT(pt_pci_dev_intx(m, 0x200) == 0 && bound_vm == m);
        wr(m, at + 0x04, 2, 6);
        TEST_ASSERT((reg(0x200, 0x04) & 0x406U) == 6U && (rd(m, at + 0x04, 2) & 0x406U) == 6U);
        pt_pci_vm_quiesce(m);
        intx_seen_on(m, at, f, true, "behind a port, bound, VM rebooted");
        cmd_on(m, at, round);
        TEST_ASSERT((reg(0x200, 0x04) & 0x406U) == 6U && "a rebooted VM's driver gets no INTx");
        TEST_ASSERT(pt_pci_dev_deassign(m, 0x200) == 0);
    }
    bound_vm = NULL;
}

/* MSI's Mask Bits are the device's own: the last VM's go when it stops or
 * gives the function back (one with no reset), 32- and 64-bit; without
 * per-vector masking nothing past the message is written. */
static void test_mask_bits(void)
{
    static const struct { u32 hdr, mask; const char *what; } t[] = {
        { 0x01800005U, 0x60, "64-bit" }, { 0x01000005U, 0x5C, "32-bit" },
        { 0x00800005U, 0, "64-bit, no masking" }, { 0x00000005U, 0, "32-bit, no masking" },
    };
    struct vm *m = &vm[2];

    for (u32 i = 0; i < 4U; i++)
        for (u32 back = 0; back < 2U; back++) {
            struct fn *f;

            board();
            f = lookup(0x08);
            put32(f->cs, 0x50, t[i].hdr);
            for (u32 o = 0x54; o < 0x70U; o += 4U)
                put32(f->cs, o, 0xA5000000U + o);
            pci_scan(true);
            pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
            TEST_ASSERT(pdev(0x08)->msi == 0x50U);
            TEST_ASSERT(assign(0, 0) == 0 && pt_pci_vm_assign(m) == 0 && pt_pci_dev_assign(m, 0x08) == 0);
            if (t[i].mask != 0U) {
                wr(m, seen(m, 0x08) + t[i].mask, 4, ~0U);
                TEST_ASSERT(reg(0x08, t[i].mask) == ~0U);
            }
            if (back != 0U)
                TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0 && pt_pci_dev_assign(m, 0x08) == 0);
            else
                pt_pci_vm_quiesce(m);
            for (u32 o = 0x54; o < 0x70U; o += 4U) {
                u32 want = o == t[i].mask ? 0U : 0xA5000000U + o;
                bool ok = reg(0x08, o) == want;

                TEST_ASSERT(ok && "MSI Mask Bits, and only they, cleared when a VM lets the function go");
                if (!ok)
                    printf("  %s, %s: %x at %x, want %x\n", t[i].what, back != 0U ? "deassigned" : "VM rebooted",
                           reg(0x08, o), o, want);
            }
            if (t[i].mask != 0U)
                TEST_ASSERT(rd(m, seen(m, 0x08) + t[i].mask, 4) == 0U && "a VM reads the last one's MSI Mask Bits");
            TEST_ASSERT(pt_pci_dev_deassign(m, 0x08) == 0 && f->flr_n == 0U);
        }
}

int main(void)
{
    TEST_ASSERT(CONFIG_PCI_ROOT_BUS != 0U || pci_rid_min_bits() == 8U);
    if (CONFIG_PCI_ROOT_BUS != 0U) {    /* the cases below build bus 0 */
        test_root_bus();
        goto out;
    }
    test_scan();
    test_place();
    test_place_4g();
    test_assign();
    test_ecam();
    test_runtime();
    test_sriov();
    test_sriov_view();
    test_vf_lend();
    test_intx();
    test_switch();
    test_flr();
    test_first_reset();
    test_early_reboot();
    test_fw_master();
    test_fw_msi();
    test_null_cap();
    test_null_cap_vf();
    test_fw_intx();
    test_cmd_view();
    test_cmd_view_away();
    test_mask_bits();
out:
    printf("pt_pci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

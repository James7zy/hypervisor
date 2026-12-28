/* SPDX-License-Identifier: BSD-3-Clause */
/* BAR sizing from the all-ones read-back, the static VMs'
 * passthrough tables checked against the devices found at boot, the
 * configuration access (mechanism one below 0x100, the MCFG's ECAM above)
 * and the bus mastering, MSI and MSI-X firmware left on. */
#define _GNU_SOURCE                     /* REG_RIP */
#include <signal.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include "host_test.h"
#include <vm_config.h>
#include "../../hypervisor/arch/x86/common/pci.h"
#include "../../hypervisor/arch/x86/common/acpi.h"

int tests_run;
int tests_failed;

/* the hypervisor's log, kept (cleared by the test that reads it) */
static char log_buf[4096];

int printk(const char *fmt, ...)
{
    size_t n = strlen(log_buf);
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(log_buf + n, sizeof(log_buf) - n, fmt, ap);
    va_end(ap);
    return r;
}

/* A fake ECAM (below 4 GB, as the hypervisor's identity map needs): bus
 * b's function at its bdf << 12, absent ones all ones. */
#define ECAM_BUSES 8U
static u8 *ecam_mem;
static bool bus_fake;           /* the common code scans ecam_mem */

static u8 *cs_of(u16 bdf) { return ecam_mem + ((u32)bdf << 12); }

/* BARs and VF BARs that decode (a VF BAR: at 0x184-0x19B, after an
 * SR-IOV capability at 0x160): their size. */
struct sized { u16 bdf; u32 reg; u64 size; };
static struct sized sized[16];
static u32 n_sized;

/* A write to a BAR or VF BAR register: one that decodes keeps the
 * address bits its size decodes and its type bits (its upper half: the
 * bits above 4 GB); the others stay 0. */
static void bar_reg_write(u16 bdf, u32 off, u32 val)
{
    u8 *cs = cs_of(bdf);
    u32 lo, v = 0;

    for (u32 i = 0; i < n_sized; i++) {
        memcpy(&lo, cs + sized[i].reg, 4);
        if (sized[i].bdf == bdf && off == sized[i].reg)
            v = (val & (u32)~(sized[i].size - 1U) & ~0xFU) | (lo & 0xFU);
        else if (sized[i].bdf == bdf && off == sized[i].reg + 4U && (lo & 6U) == 4U)
            v = val & (u32)(~(sized[i].size - 1U) >> 32);
        else
            continue;
        memcpy(cs + off, &v, 4);
        return;
    }
}

/* The common code's configuration access (linked with --wrap). With
 * bus_fake, below 0x100 as mechanism one would, from the bytes the ECAM
 * shows (BARs: bar_reg_write), and 0x100 up through the real code.
 * Otherwise every bridge forwards (Memory Space, Bus Master). */
u32 __real_pci_cfg_read(u16 bdf, u32 off, u32 size);
void __real_pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);
u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size);
void __wrap_pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);

/* The hypervisor keeps it: a bridge, by class or by header type, an IOMMU. */
static bool hyp_cls(u16 bdf)
{
    const u8 *cs = cs_of(bdf);

    return (cs[0x0E] & 0x7FU) == 1U || cs[0x0B] == 0x06U || (cs[0x0B] == 0x08U && cs[0x0A] == 0x06U);
}
/* BARs of the others written all ones (sized), and how many of those
 * writes found I/O, Memory Space or Bus Master still on */
static u32 sizings, sizings_on;
static bool bar_ones[ECAM_BUSES << 8];  /* by BDF: a BAR was written all ones */
/* MSI or MSI-X Enables turned off in the others, and how many of those
 * writes found INTx Disable clear */
static u32 msi_offs, msi_offs_intx;

/* the capability header at `dw` is an MSI's or MSI-X's, its Enable on */
static bool msi_en(u16 bdf, u32 dw)
{
    const u8 *h = cs_of(bdf) + dw;

    return (h[0] == 0x05U && (h[2] & 1U) != 0U) || (h[0] == 0x11U && (h[3] & 0x80U) != 0U);
}

u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    u32 v = 0;

    if (!bus_fake)
        return off == 0x04U ? 6U : 0U;
    if (off >= 0x100U)
        return __real_pci_cfg_read(bdf, off, size);
    memcpy(&v, cs_of(bdf) + off, size);
    return v;
}

void __wrap_pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    if (!bus_fake)
        return;
    if (off >= 0x184U && off < 0x19CU)
        bar_reg_write(bdf, off, val);
    else if (off >= 0x100U)
        __real_pci_cfg_write(bdf, off, size, val);
    else if (off < 0x10U || off >= ((cs_of(bdf)[0x0E] & 0x7FU) == 1U ? 0x18U : 0x28U)) {
        bool en = off >= 0x40U && !hyp_cls(bdf) && msi_en(bdf, off & ~3U);

        memcpy(cs_of(bdf) + off, &val, size);
        if (en && !msi_en(bdf, off & ~3U)) {
            msi_offs++;
            msi_offs_intx += (cs_of(bdf)[0x05] & 4U) == 0U;
        }
    } else {
        if (val == ~0U)
            bar_ones[bdf] = true;
        if (val == ~0U && !hyp_cls(bdf)) {
            sizings++;
            sizings_on += (cs_of(bdf)[0x04] & 7U) != 0U;
        }
        bar_reg_write(bdf, off, val);
    }
}

/* Mechanism one, caught: port I/O faults in user mode, so each in / out
 * is stepped over here. An out to 0xCF8 sets the latch; an in reads
 * CF8_DATA. */
#define CF8_DATA 0x5A5AC3C3U
static u32 cf8_latch, cf8_ios;

static void on_io(int sig, siginfo_t *si, void *ctx)
{
    greg_t *g = ((ucontext_t *)ctx)->uc_mcontext.gregs;
    const u8 *ip = (const u8 *)g[REG_RIP];
    u32 pre = ip[0] == 0x66U ? 1U : 0U, op = ip[pre];

    (void)si;
    if ((op & 0xF4U) != 0xE4U) {        /* not in / out (E4-E7, EC-EF): a real fault */
        signal(sig, SIG_DFL);
        return;
    }
    if ((op & 2U) != 0U && ((op & 8U) != 0U ? (u16)g[REG_RDX] : ip[pre + 1U]) == 0xCF8U)
        cf8_latch = (u32)g[REG_RAX];
    else if ((op & 2U) == 0U)
        g[REG_RAX] = (greg_t)(((u64)g[REG_RAX] & ~0xFFFFFFFFULL) | CF8_DATA);
    cf8_ios++;
    g[REG_RIP] += (greg_t)(pre + ((op & 8U) != 0U ? 1U : 2U));
}

static void test_bar_size(void)
{
    TEST_ASSERT(pci_bar_size(0xFFF00000U, 0, false, false) == 0x100000U);   /* 32-bit, 1 MB */
    TEST_ASSERT(pci_bar_size(0xFFFFC00CU, 0xFFFFFFFFU, true, false) == 0x4000U);
    TEST_ASSERT(pci_bar_size(0x0000000CU, 0xFFFFFFFFU, true, false) == 0x100000000ULL);
    TEST_ASSERT(pci_bar_size(0xFFFFFF01U, 0, false, true) == 0x100U);       /* io, 256 B */
    TEST_ASSERT(pci_bar_size(0x0000FF01U, 0, false, true) == 0x100U);       /* 16-bit decoder */
    /* Not implemented: everything reads back 0. */
    TEST_ASSERT(pci_bar_size(0, 0, false, false) == 0U);
    TEST_ASSERT(pci_bar_size(0x4U, 0, true, false) == 0U);
    TEST_ASSERT(pci_bar_size(0x1U, 0, false, true) == 0U);
}

#define EDU PCI_BDF(0, 4, 0)
#define NIC PCI_BDF(0, 7, 0)

static const struct pci_pdev devs[] = {
    { .bdf = EDU, .vendor = 0x1234, .device = 0x11e8,
      .bar = { { 0xFEA00000U, 0x100000U, false } } },
    { .bdf = NIC, .bar = { { 0xC000U, 0x20U, true }, { 0xFEB00000U, 0x1000U, false } } },
};

static struct vm_config cfg[2];

static void reset(void)
{
    for (u32 i = 0; i < 2U; i++)
        cfg[i] = (struct vm_config){ .load_order = VM_LOAD_STATIC,
                                     .mem_base = 0x1000000U, .mem_size = 0x200000U };
}

static int check(u32 id)
{
    return pci_pt_check(cfg, 2, id, devs, 2);
}

static void test_pt_check(void)
{
    reset();
    TEST_ASSERT(check(0) == 0 && check(1) == 0);            /* empty tables */
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    cfg[1].arch.pt[1] = (struct x86_pt_dev){ NIC, 17, 0 };
    TEST_ASSERT(check(1) == 0);
    /* An io BAR is not in the guest's memory space, whatever its number. */
    cfg[1].mem_base = 0xC000U;
    TEST_ASSERT(check(1) == 0);

    reset();
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ PCI_BDF(0, 5, 0), 16, 0 };
    TEST_ASSERT(check(1) == PCI_PT_ENODEV);

    /* Twice: in two VMs (each one is refused), or twice in one VM. */
    reset();
    cfg[0].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    cfg[1].arch.pt[1] = (struct x86_pt_dev){ EDU, 16, 0 };
    TEST_ASSERT(check(0) == PCI_PT_ETAKEN && check(1) == PCI_PT_ETAKEN);
    reset();
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    cfg[1].arch.pt[1] = (struct x86_pt_dev){ EDU, 17, 0 };
    TEST_ASSERT(check(1) == PCI_PT_ETAKEN);

    /* A BAR over the VM's RAM, or over one of its device windows; the
     * edges just touching are fine. */
    reset();
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    cfg[1].mem_base = 0xFEAFF000U;
    TEST_ASSERT(check(1) == PCI_PT_EOVERLAP);
    cfg[1].mem_base = 0xFE800000U;                           /* ends at the BAR */
    TEST_ASSERT(check(1) == 0);
    cfg[1].mem_base = 0x1000000U;
    cfg[1].dev_win[0] = (struct vm_dev_window){ 0xFEA80000U, 0x1000U };
    TEST_ASSERT(check(1) == PCI_PT_EOVERLAP);
    cfg[1].dev_win[0] = (struct vm_dev_window){ 0xFEB00000U, 0x1000U };
    TEST_ASSERT(check(1) == 0);
    /* Another VM's windows are its own business. */
    cfg[0].mem_base = 0xFEA00000U;
    TEST_ASSERT(check(1) == 0);

    /* A memory BAR the firmware never placed; an empty BAR is ignored. */
    {
        struct pci_pdev d[1] = { { .bdf = EDU, .bar = { { 0, 0x1000U, false },
                                                        { 0, 0, false } } } };

        reset();
        cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_EUNSET);
        d[0].bar[0].base = 0xFEA00000U;
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == 0);
        /* Over the I/O APIC or the local APIC page. */
        d[0].bar[0].base = 0xFEC00000U;
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_EOVERLAP);
        d[0].bar[0] = (struct pci_bar){ 0xFE000000U, 0x2000000U, false, false };
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_EOVERLAP);
        /* Not whole pages: a neighbour's registers may share the page. */
        d[0].bar[0] = (struct pci_bar){ 0xFEA00000U, 0x100U, false, false };
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_EPAGE);
        d[0].bar[0] = (struct pci_bar){ 0xFEA00800U, 0x1000U, false, false };
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_EPAGE);
        /* Over a static VM's backing RAM (the HPA side), or over another
         * function's BAR. */
        d[0].bar[0] = (struct pci_bar){ 0xFEA00000U, 0x100000U, false, false };
        cfg[0].ram_pa = 0xFE000000U;
        cfg[0].mem_size = 0x1000000U;
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_EOVERLAP);
        cfg[0].load_order = VM_LOAD_POST_LAUNCHED;              /* not its RAM */
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == 0);
        reset();
        cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
        {
            struct pci_pdev two[2] = { d[0], { .bdf = NIC,
                .bar = { { 0xFEAFF000U, 0x1000U, false, false } } } };

            TEST_ASSERT(pci_pt_check(cfg, 2, 1, two, 2) == PCI_PT_EOVERLAP);
            two[1].bar[0].base = 0xFEB00000U;
            TEST_ASSERT(pci_pt_check(cfg, 2, 1, two, 2) == 0);
        }
        /* An io BAR is not mapped: any size. */
        d[0].bar[0] = (struct pci_bar){ 0xC000U, 0x20U, true, false };
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == 0);
    }

    /* A post-launched VM's RAM is not known at boot. */
    reset();
    cfg[1].load_order = VM_LOAD_POST_LAUNCHED;
    TEST_ASSERT(check(1) == 0);                              /* no table */
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    TEST_ASSERT(check(1) == PCI_PT_ELATE);

    /* A VF in a static table: refused, it comes and goes with its PF's
     * VF Enable; as an ordinary function the same entry is fine. */
    reset();
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    {
        struct pci_pdev vf[1] = { devs[0] };

        vf[0].vf = 1;
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, vf, 1) == PCI_PT_EVF);
        vf[0].vf = 0;
        TEST_ASSERT(pci_pt_check(cfg, 2, 1, vf, 1) == 0);
    }
}

/* a run-time assignment takes the same BAR checks, and refuses
 * an unknown function, the hypervisor's own (host / ISA bridge, IOMMU) and
 * one any static table names -- the target's own included. */
static void test_dyn_check(void)
{
    struct pci_pdev d[4] = { devs[0], devs[1],
                             { .bdf = PCI_BDF(0, 1, 0), .cls = 0x0806 },    /* AMD-Vi */
                             { .bdf = PCI_BDF(0, 31, 0), .cls = 0x0601 } }; /* LPC */

    reset();
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, EDU) == 0);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, PCI_BDF(0, 9, 0)) == PCI_PT_ENODEV);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, PCI_BDF(0, 1, 0)) == PCI_PT_EHYP);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, PCI_BDF(0, 31, 0)) == PCI_PT_EHYP);
    d[0].cls = 0x0600;                                  /* a host bridge */
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, EDU) == PCI_PT_EHYP);
    d[0].cls = 0x0C05;                                  /* SMBus: a device like any */
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, EDU) == 0);
    /* a VF: the same checks at run time (vm_arch_dev_assign lends it) */
    d[0].vf = 1;
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, EDU) == 0);
    d[0].cls = 0x0600;
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, EDU) == PCI_PT_EHYP);
    d[0].cls = 0x0C05;
    d[0].vf = 0;
    /* The static check refuses the hypervisor's too. */
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ PCI_BDF(0, 1, 0), 16, 0 };
    TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 4) == PCI_PT_EHYP);
    reset();
    cfg[0].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, EDU) == PCI_PT_ETAKEN);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 0, d, 4, EDU) == PCI_PT_ETAKEN);   /* its own too */
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, NIC) == 0);
    cfg[1].mem_base = 0xFEB00000U;                      /* NIC's BAR over its RAM */
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, NIC) == PCI_PT_EOVERLAP);
    /* a post-launched VM takes one at run time, its BARs kept off
     * its RAM window; its static table still cannot name one. */
    reset();
    cfg[1].load_order = VM_LOAD_POST_LAUNCHED;
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, NIC) == 0);
    cfg[1].mem_base = 0xFEB00000U;
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 4, NIC) == PCI_PT_EOVERLAP);
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ EDU, 16, 0 };
    TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 4) == PCI_PT_ELATE);
}

/* behind a bridge: only under a forwarding PCIe root port (the common
 * pci_pt_upstream_ok); with none recorded above it, refused. */
static void test_topology(void)
{
    struct pci_pdev d[1] = { { .bdf = PCI_BDF(1, 0, 0), .vendor = 0x1234, .device = 0x11e8,
                               .bar = { { 0xFE800000U, 0x100000U, false } } } };

    reset();
    pci_n_pdevs = 0;
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, d, 1, PCI_BDF(1, 0, 0)) == PCI_PT_ETOPO);
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ PCI_BDF(1, 0, 0), 16, 0 };
    TEST_ASSERT(pci_pt_check(cfg, 2, 1, d, 1) == PCI_PT_ETOPO);
}

/* behind a switch: x86 assigns one requester, so a function passes only
 * if it is its own isolation group (pci_pt_group) -- every downstream
 * port under its root port with ACS on; one directly below a root port
 * always is. As arm64's pt_pci_test topology. */
static void test_switch(void)
{
    static const struct pci_bar b1m[6] = { { 0xFE800000U, 0x100000U, false, false } };
    struct pci_pdev *dn1 = &pci_pdevs[3];

    pci_pdevs[0] = (struct pci_pdev){ .bdf = PCI_BDF(0, 8, 0), .cls = 0x0604, .sec = 1, .sub = 4,
                                      .port = PCI_PORT_ROOT };
    pci_pdevs[1] = (struct pci_pdev){ .bdf = PCI_BDF(1, 0, 0), .cls = 0x0604, .sec = 2, .sub = 4,
                                      .port = PCI_PORT_UP };
    pci_pdevs[2] = (struct pci_pdev){ .bdf = PCI_BDF(2, 0, 0), .cls = 0x0604, .sec = 3, .sub = 3,
                                      .port = PCI_PORT_DOWN, .acs = true };
    pci_pdevs[3] = (struct pci_pdev){ .bdf = PCI_BDF(2, 1, 0), .cls = 0x0604, .sec = 4, .sub = 4,
                                      .port = PCI_PORT_DOWN };
    pci_pdevs[4] = (struct pci_pdev){ .bdf = PCI_BDF(3, 0, 0), .cls = 0x00FF };
    pci_pdevs[5] = (struct pci_pdev){ .bdf = PCI_BDF(4, 0, 0), .cls = 0x00FF };
    pci_pdevs[6] = (struct pci_pdev){ .bdf = PCI_BDF(0, 9, 0), .cls = 0x0604, .sec = 5, .sub = 5,
                                      .port = PCI_PORT_ROOT };
    pci_pdevs[7] = (struct pci_pdev){ .bdf = PCI_BDF(5, 0, 0), .cls = 0x00FF };
    __builtin_memcpy(pci_pdevs[4].bar, b1m, sizeof(b1m));
    __builtin_memcpy(pci_pdevs[5].bar, b1m, sizeof(b1m));
    pci_pdevs[5].bar[0].base = 0xFE900000U;
    __builtin_memcpy(pci_pdevs[7].bar, b1m, sizeof(b1m));
    pci_pdevs[7].bar[0].base = 0xFEA00000U;
    pci_n_pdevs = 8;

    /* 2:1.0 lacks ACS: both functions of the switch share one group. */
    reset();
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, pci_pdevs, 8, PCI_BDF(3, 0, 0)) == PCI_PT_ETOPO);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, pci_pdevs, 8, PCI_BDF(4, 0, 0)) == PCI_PT_ETOPO);
    cfg[1].arch.pt[0] = (struct x86_pt_dev){ PCI_BDF(3, 0, 0), 16, 0 };
    TEST_ASSERT(pci_pt_check(cfg, 2, 1, pci_pdevs, 8) == PCI_PT_ETOPO);
    /* directly below another root port: alone, whatever the switch has */
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 0, pci_pdevs, 8, PCI_BDF(5, 0, 0)) == 0);
    /* every downstream port with ACS: each function is its own group */
    dn1->acs = true;
    TEST_ASSERT(pci_pt_check(cfg, 2, 1, pci_pdevs, 8) == 0);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 0, pci_pdevs, 8, PCI_BDF(4, 0, 0)) == 0);
    pci_n_pdevs = 0;
}

static void put16(u8 *p, u16 v) { memcpy(p, &v, 2); }
static void put32(u8 *p, u32 v) { memcpy(p, &v, 4); }

/* function `bdf` of class `cls`, header type `hdr`; a bridge also a
 * PCIe port of `type`, forwarding, buses pri / sec / sub */
static u8 *fn(u16 bdf, u32 cls, u8 hdr)
{
    u8 *cs = cs_of(bdf);

    memset(cs, 0, 4096);
    put32(cs, 0x11E81234U);
    put32(cs + 0x08, cls << 16);
    cs[0x0E] = hdr;
    return cs;
}

static u8 *port(u16 bdf, u32 type, u8 sec, u8 sub)
{
    u8 *cs = fn(bdf, 0x0604U, 1);

    cs[0x04] = 6;
    cs[0x06] = 0x10;                                    /* capabilities */
    cs[0x34] = 0x40;
    cs[0x40] = 0x10;                                    /* PCIe, last */
    put16(cs + 0x42, (u16)(type << 4));
    cs[0x18] = (u8)(bdf >> 8);
    cs[0x19] = sec;
    cs[0x1A] = sub;
    return cs;
}

/* An MCFG of one segment-0 entry: bus 0 at `base`, buses lo-hi. */
static u8 mcfg[60];

static const u8 *mcfg_of(u64 base, u8 lo, u8 hi)
{
    u8 s = 0;

    memset(mcfg, 0, sizeof(mcfg));
    memcpy(mcfg, "MCFG", 4);
    put32(mcfg + 4, sizeof(mcfg));
    put32(mcfg + 44, (u32)base);
    put32(mcfg + 48, (u32)(base >> 32));
    mcfg[54] = lo;
    mcfg[55] = hi;
    for (u32 i = 0; i < sizeof(mcfg); i++)
        s = (u8)(s + mcfg[i]);
    mcfg[9] = (u8)(0x100U - s);
    return mcfg;
}

/* A root port (0:8.0), a switch's upstream port (1:0.0) and its
 * downstream port (2:0.0, ACS), an SR-IOV endpoint behind (3:0.0: AER,
 * then SR-IOV at 0x160, 8 VFs, VF MSE on). The scan reads the extended
 * space only through the ECAM; ACS and SR-IOV are what it finds there. */
static void ecam_board(void)
{
    u8 *cs;

    memset(ecam_mem, 0xFF, (size_t)ECAM_BUSES << 20);
    fn(PCI_BDF(0, 0, 0), 0x0600U, 0);
    port(PCI_BDF(0, 8, 0), PCI_PORT_ROOT, 1, 3);
    port(PCI_BDF(1, 0, 0), PCI_PORT_UP, 2, 3);
    cs = port(PCI_BDF(2, 0, 0), PCI_PORT_DOWN, 3, 3);
    put32(cs + 0x100, 0x0001000DU);                     /* ACS, last */
    put32(cs + 0x104, 0x0000005FU);                     /* SV TB RR CR UF DT; control 0 */
    cs = fn(PCI_BDF(3, 0, 0), 0x0200U, 0);
    put32(cs + 0x100, 0x16010001U);                     /* AER, next 0x160 */
    put32(cs + 0x160, 0x00010010U);                     /* SR-IOV, last */
    put16(cs + 0x168, 0x0008U);                         /* VF MSE */
    put16(cs + 0x16E, 8U);                              /* TotalVFs */
}

/* x86's configuration access: below 0x100 always mechanism one; from
 * 0x100 the MCFG's ECAM, for the buses it decodes, or all ones read and
 * the write dropped -- never mechanism one, which would alias it. And
 * the scan finds ACS and SR-IOV once the ECAM is there. */
static void test_ecam(void)
{
    const u16 ep = PCI_BDF(3, 0, 0), dn = PCI_BDF(2, 0, 0);
    u32 ios;

    bus_fake = true;
    ecam_board();
    /* no ECAM (no MCFG, a malformed one; past 4 GB: at the end) */
    TEST_ASSERT(x86_pci_ecam_init(NULL) == -1);
    mcfg_of((u64)(uintptr_t)ecam_mem, 1, 3);
    mcfg[20]++;                                         /* checksum */
    TEST_ASSERT(x86_pci_ecam_init(mcfg) == -1);
    ios = cf8_ios;
    TEST_ASSERT(__real_pci_cfg_read(ep, 0x160, 4) == ~0U && __real_pci_cfg_read(ep, 0x160, 2) == 0xFFFFU &&
                __real_pci_cfg_read(ep, 0x161, 1) == 0xFFU);
    __real_pci_cfg_write(ep, 0x168, 2, 0);
    TEST_ASSERT(cs_of(ep)[0x168] == 8U && cf8_ios == ios);
    pci_scan(false);
    reset();
    TEST_ASSERT(pci_n_sriovs == 0U && cs_of(ep)[0x168] == 8U);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, pci_pdevs, pci_n_pdevs, ep) == PCI_PT_ETOPO);

    /* the ECAM: bus 0 at ecam_mem, buses 1-3 decoded */
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of((u64)(uintptr_t)ecam_mem, 1, 3)) == 0);
    put32(cs_of(PCI_BDF(0, 0, 0)) + 0x100, 0x12345678U);    /* outside the window */
    put32(cs_of(PCI_BDF(4, 0, 0)) + 0x100, 0x12345678U);
    TEST_ASSERT(__real_pci_cfg_read(ep, 0x160, 4) == 0x00010010U && __real_pci_cfg_read(ep, 0x16E, 2) == 8U &&
                __real_pci_cfg_read(ep, 0x162, 1) == 1U && cf8_ios == ios);
    TEST_ASSERT(__real_pci_cfg_read(PCI_BDF(0, 0, 0), 0x100, 4) == ~0U &&
                __real_pci_cfg_read(PCI_BDF(4, 0, 0), 0x100, 4) == ~0U);
    /* each size reads and writes its own bytes only */
    put32(cs_of(ep) + 0x170, 0xA1B2C3D4U);
    TEST_ASSERT(__real_pci_cfg_read(ep, 0x171, 1) == 0xC3U && __real_pci_cfg_read(ep, 0x172, 2) == 0xA1B2U);
    __real_pci_cfg_write(ep, 0x170, 2, 0xBEEFU);
    __real_pci_cfg_write(PCI_BDF(4, 0, 0), 0x100, 4, 0);
    __real_pci_cfg_write(PCI_BDF(4, 0, 0), 0x101, 1, 0);
    TEST_ASSERT(cs_of(ep)[0x170] == 0xEFU && cs_of(ep)[0x171] == 0xBEU && cs_of(ep)[0x172] == 0xB2U &&
                cs_of(ep)[0x173] == 0xA1U && cf8_ios == ios &&
                cs_of(PCI_BDF(4, 0, 0))[0x100] == 0x78U && cs_of(PCI_BDF(4, 0, 0))[0x101] == 0x56U);
    /* past the function's 4 KB (a capability pointer near 0xFFF): not
     * the next function's */
    put32(cs_of(ep + 1U), 0x12345678U);
    TEST_ASSERT(__real_pci_cfg_read(ep, 0x1000, 4) == ~0U && __real_pci_cfg_read(ep, 0x1001, 1) == 0xFFU);
    __real_pci_cfg_write(ep, 0x1000, 4, 0);
    TEST_ASSERT(cs_of(ep + 1U)[0] == 0x78U && cf8_ios == ios);
    memset(cs_of(ep + 1U), 0xFF, 4);
    /* below 0x100: mechanism one, never the ECAM */
    TEST_ASSERT(__real_pci_cfg_read(ep, 0x08, 4) == CF8_DATA && cf8_ios == ios + 2U &&
                cf8_latch == (0x80000000U | (u32)ep << 8 | 0x08U));
    __real_pci_cfg_write(ep, 0xFC, 4, 0);
    TEST_ASSERT(cf8_ios == ios + 4U && cf8_latch == (0x80000000U | (u32)ep << 8 | 0xFCU) &&
                cs_of(ep)[0xFC] == 0U);
    cs_of(ep)[0xFC] = 0;

    /* the scan: VFs off and the PF recorded; ACS on, so 3:0.0 is its own
     * group and may go */
    pci_scan(false);
    reset();
    TEST_ASSERT(pci_n_sriovs == 1U && pci_sriovs[0].pf == ep && pci_sriovs[0].cap == 0x160U &&
                pci_sriovs[0].total == 8U && cs_of(ep)[0x168] == 0U);
    TEST_ASSERT(cs_of(dn)[0x106] == 0x1DU);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, pci_pdevs, pci_n_pdevs, ep) == 0);
    /* a downstream port without ACS: refused */
    put32(cs_of(dn) + 0x100, 0);
    pci_scan(false);
    TEST_ASSERT(pci_pt_dyn_check(cfg, 2, 1, pci_pdevs, pci_n_pdevs, ep) == PCI_PT_ETOPO);
    bus_fake = false;
    pci_n_pdevs = 0;
    /* a window past the identity map's 4 GB is not used (last: one that
     * were would be read at an address the host has not mapped) */
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of(0xF0100000U, 0, 255)) == -1);   /* ends 1 MB past */
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of(0x100000000ULL, 0, 0)) == -1);
    /* 0 (none, here) and a base off a bus's 1 MB */
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of(0, 0, 0)) == -1);
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of(0xB0001000U, 0, 0)) == -1);
    /* a base whose window wraps past 2^64 to below 4 GB */
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of(0xFFFFFFFFFFF00000ULL, 0, 0)) == -1);
}

/* As arm64's pt_pci_test: firmware left every function decoding and
 * mastering; the scan turns mastering off, before it sizes the BARs, but
 * for the hypervisor's own (a bridge forwards by it, AMD's IOMMU is a
 * function too). INTx Disable goes on; all other command bits stay. */
static void test_fw_master(void)
{
    static const struct { u16 bdf, cmd, want; } f[] = {
        { PCI_BDF(0, 0, 0), 6, 6 },                     /* host bridge */
        { PCI_BDF(0, 1, 0), 6, 6 },                     /* ISA bridge */
        { PCI_BDF(0, 2, 0), 6, 6 },                     /* IOMMU */
        { PCI_BDF(0, 3, 0), 0x0147, 0x0543 },           /* I/O, parity, SERR# too */
        { PCI_BDF(0, 8, 0), 6, 6 },                     /* the ports; this one gives no class */
        { PCI_BDF(1, 0, 0), 6, 6 },
        { PCI_BDF(2, 0, 0), 6, 6 },
        { PCI_BDF(3, 0, 0), 6, 0x0402 },                /* behind them */
    };
    const u32 n = sizeof(f) / sizeof(f[0]);

    bus_fake = true;
    ecam_board();
    fn(PCI_BDF(0, 1, 0), 0x0601U, 0);
    fn(PCI_BDF(0, 2, 0), 0x0806U, 0);
    fn(PCI_BDF(0, 3, 0), 0x0200U, 0);
    put32(cs_of(PCI_BDF(0, 8, 0)) + 0x08, 0);
    for (u32 i = 0; i < n; i++)
        put16(cs_of(f[i].bdf) + 0x04, f[i].cmd);
    sizings = sizings_on = 0;
    pci_scan(false);
    TEST_ASSERT(pci_n_pdevs == n);
    for (u32 i = 0; i < n; i++) {
        const u8 *cs = cs_of(f[i].bdf);
        u32 now = cs[0x04] | (u32)cs[0x05] << 8;

        TEST_ASSERT(now == f[i].want && "bus mastering off after the scan, but for bridges and IOMMUs");
        if (now != f[i].want)
            printf("  %x:%x.%u class %02x%02x: command %x, want %x\n", f[i].bdf >> 8,
                   (f[i].bdf >> 3) & 0x1FU, f[i].bdf & 7U, cs[0x0B], cs[0x0A], now, f[i].want);
    }
    TEST_ASSERT(sizings != 0U);
    TEST_ASSERT(sizings_on == 0U && "a BAR sized while its function decodes or masters the bus");
    bus_fake = false;
    pci_n_pdevs = 0;
}

/* BAR (or VF BAR) register `reg` of `bdf`: `size`, type bits `flags`
 * (0x4 64-bit, 0x8 prefetchable), at `at` (its upper half: `hi`). */
static void sized_bar(u16 bdf, u32 reg, u64 size, u32 flags, u32 at, u32 hi)
{
    TEST_ASSERT(n_sized < sizeof(sized) / sizeof(sized[0]));
    sized[n_sized++] = (struct sized){ bdf, reg, size };
    put32(cs_of(bdf) + reg, at | flags);
    if ((flags & 4U) != 0U)
        put32(cs_of(bdf) + reg + 4U, hi);
}

/* `cs` as firmware left it: decoding, mastering, MSI (at 0x60, Multiple
 * Message Enable 7) and MSI-X (at 0x70, 3 vectors, in BAR0) on. */
static void fw_on(u8 *cs)
{
    cs[0x04] = 6;
    cs[0x06] = 0x10;
    cs[cs[0x34] != 0U ? cs[0x34] + 1U : 0x34U] = 0x60;
    put32(cs + 0x60, 0x00F17005U);
    put32(cs + 0x70, 0x80020011U);
    put32(cs + 0x78, 0x00000800U);
}

/* `bdf`'s MSI and MSI-X Enable off, all else in both Message Controls kept. */
static bool msi_off(u16 bdf)
{
    u32 msi, msix;

    memcpy(&msi, cs_of(bdf) + 0x60, 4);
    memcpy(&msix, cs_of(bdf) + 0x70, 4);
    if (msi == 0x00F07005U && msix == 0x00020011U)
        return true;
    printf("  %x:%x.%u: MSI Message Control %x, want f0, MSI-X %x, want 2\n", bdf >> 8,
           (bdf >> 3) & 0x1FU, bdf & 7U, msi >> 16, msix >> 16);
    return false;
}

/* As arm64's pt_pci_test: MSI and MSI-X firmware left on are off after the
 * scan, a bridge's too. */
static void test_fw_msi(void)
{
    const u16 dev = PCI_BDF(0, 3, 0), br = PCI_BDF(0, 8, 0);

    bus_fake = true;
    ecam_board();
    n_sized = 0;
    fw_on(fn(dev, 0x0200U, 0));
    sized_bar(dev, 0x10, 0x1000, 0, 0xFE000000U, 0);
    fw_on(cs_of(br));
    pci_scan(false);
    TEST_ASSERT(pci_n_pdevs == 6U && pci_pdevs[1].bdf == dev && pci_pdevs[1].msi == 0x60U &&
                pci_pdevs[1].msix == 0x70U && pci_pdevs[1].msix_n == 3U && pci_pdevs[2].bdf == br &&
                pci_pdevs[2].msi == 0x60U);
    TEST_ASSERT(msi_off(dev) && "MSI and MSI-X Enable, and only they, off after the scan");
    TEST_ASSERT(msi_off(br) && "a bridge's MSI Enable, and only it, off after the scan");
    TEST_ASSERT(cs_of(br)[0x04] == 6U);
    TEST_ASSERT(pci_pdevs[1].msi_ctl == 0x00F0U && "the record of MSI's Message Control keeps Enable");
    n_sized = 0;
    bus_fake = false;
    pci_n_pdevs = 0;
}

/* More functions than pci_pdevs holds. No VM is given one it has no room
 * for, but AMD-Vi lets that one's MSIs pass and nothing holds its DMA
 * before the IOMMU is on: it loses bus mastering, INTx, then MSI and MSI-X
 * as the others do; a bridge and an IOMMU keep the first two. Its BARs are
 * left alone. */
static void test_fw_full(void)
{
    static const struct { u16 bdf; u32 cls; } late[] = {        /* in the scan's order */
        { PCI_BDF(0, 5, 0), 0x0200U },
        { PCI_BDF(0, 6, 0), 0x0604U },
        { PCI_BDF(1, 0, 0), 0x0200U },                          /* behind it */
        { PCI_BDF(0, 7, 0), 0x0806U },
    };
    const u32 n = sizeof(late) / sizeof(late[0]);
    u8 bars[sizeof(late) / sizeof(late[0])][0x18];
    u32 on = 0;

    bus_fake = true;
    memset(ecam_mem, 0xFF, (size_t)ECAM_BUSES << 20);
    n_sized = 0;
    for (u32 i = 0; i < PCI_PDEV_MAX; i++)                      /* 0:1.0 up: these fill it */
        fw_on(fn((u16)(8U + i), 0x0200U, 0x80));
    for (u32 i = 0; i < n; i++) {
        fw_on(late[i].cls == 0x0604U ? port(late[i].bdf, PCI_PORT_ROOT, 1, 1) : fn(late[i].bdf, late[i].cls, 0));
        sized_bar(late[i].bdf, 0x10, 0x1000, 0, 0xFE000000U + 0x1000U * i, 0);
        memcpy(bars[i], cs_of(late[i].bdf) + 0x10, sizeof(bars[i]));
    }
    memset(bar_ones, 0, sizeof(bar_ones));
    msi_offs = msi_offs_intx = 0;
    pci_scan(false);
    TEST_ASSERT(pci_n_pdevs == PCI_PDEV_MAX && pci_pdevs[PCI_PDEV_MAX - 1U].bdf == 7U + PCI_PDEV_MAX &&
                bar_ones[8]);
    TEST_ASSERT(msi_offs == 2U * (PCI_PDEV_MAX + 2U));
    TEST_ASSERT(msi_offs_intx == 0U && "the scan turns MSI or MSI-X off while the function may send INTx");
    for (u32 i = 0; i < PCI_PDEV_MAX; i++)
        on += (cs_of((u16)(8U + i))[0x05] & 4U) == 0U;
    TEST_ASSERT(on == 0U && "INTx off after the scan in every function recorded");
    for (u32 i = 0; i < n; i++) {
        const u8 *cs = cs_of(late[i].bdf);
        u32 now = cs[0x04] | (u32)cs[0x05] << 8, want = late[i].cls == 0x0200U ? 0x0402U : 6U;

        TEST_ASSERT(now == want &&
                    "bus mastering and INTx off where the table is full too, but for bridges and IOMMUs");
        if (now != want)
            printf("  %x:%x.%u class %04x, not recorded: command %x, want %x\n", late[i].bdf >> 8,
                   (late[i].bdf >> 3) & 0x1FU, late[i].bdf & 7U, late[i].cls, now, want);
        TEST_ASSERT(msi_off(late[i].bdf) && "MSI and MSI-X Enable off where the table is full too");
        TEST_ASSERT(!bar_ones[late[i].bdf] && memcmp(bars[i], cs_of(late[i].bdf) + 0x10, sizeof(bars[i])) == 0 &&
                    "a function not recorded had its BARs sized");
    }
    n_sized = 0;
    bus_fake = false;
    pci_n_pdevs = 0;
}

/* A PF: AER, then SR-IOV at 0x160, TotalVFs `total`. */
static u8 *pf(u16 bdf, u8 hdr, u16 total)
{
    u8 *cs = fn(bdf, 0x0200U, hdr);

    put32(cs + 0x100, 0x16010001U);
    put32(cs + 0x160, 0x00010010U);
    put16(cs + 0x16E, total);
    return cs;
}

static u32 vf_reg(u16 bdf, u32 b) { u32 v; memcpy(&v, cs_of(bdf) + 0x184 + 4U * b, 4); return v; }

/*
 * The firmware's layout (SeaBIOS: every BAR and bridge window, no VF
 * BAR): VF BAR arrays above what each root port's window holds.
 * 0:8.0's window 0xFE000000-0xFE3FFFFF: 1:0.0 (BAR0 64 KB, BAR3 16 KB;
 * 8 VFs: VF BAR0 64-bit 16 KB unset, VF BAR3 64-bit 16 KB the firmware
 * put at 0xFE020000), 1:0.1 (BAR0 4 KB at 0xFE041000), and two bridges
 * with nothing behind them: 1:1.0, its memory window 0xFE100000-
 * 0xFE1FFFFF and a 64-bit prefetchable one above 4 GB (0x1FE300000-
 * 0x1FE3FFFFF), and 1:2.0, only a 64-bit prefetchable window,
 * 0xFE200000-0xFE2FFFFF (SeaBIOS: in the parent's memory window).
 * 0:9.0's window 0xFE400000-0xFE4FFFFF: 4:0.0 (BAR0 512 KB, BAR1 4 KB
 * after it; 8 VFs: VF BAR0 64-bit 16 KB, its upper half junk; VF BAR2
 * 4 KB; VF BAR3 256 KB: 2 MB in all, too big; VF BAR4 4 KB the firmware
 * put at 0xFE4FC000, its 32 KB past the window's end).
 * `more`: functions 0:10.0 up (0:10.0 has 8), past the scan's table.
 */
static void vf_board(bool more)
{
    const u16 a = PCI_BDF(1, 0, 0), b = PCI_BDF(4, 0, 0);
    u8 *cs;

    memset(ecam_mem, 0xFF, (size_t)ECAM_BUSES << 20);
    n_sized = 0;
    fn(PCI_BDF(0, 0, 0), 0x0600U, 0);
    put32(port(PCI_BDF(0, 8, 0), PCI_PORT_ROOT, 1, 3) + 0x20, 0xFE30FE00U);
    put32(port(PCI_BDF(0, 9, 0), PCI_PORT_ROOT, 4, 4) + 0x20, 0xFE40FE40U);
    cs = port(PCI_BDF(1, 1, 0), PCI_PORT_DOWN, 2, 2);
    put32(cs + 0x20, 0xFE10FE10U);
    put32(cs + 0x24, 0xFE31FE31U);
    put32(cs + 0x28, 1);
    put32(cs + 0x2C, 1);
    cs = port(PCI_BDF(1, 2, 0), PCI_PORT_DOWN, 3, 3);
    put32(cs + 0x20, 0x0000FFF0U);                      /* closed */
    put32(cs + 0x24, 0xFE21FE21U);
    pf(a, 0x80, 8);
    sized_bar(a, 0x10, 0x10000, 0, 0xFE000000U, 0);
    sized_bar(a, 0x1C, 0x4000, 0, 0xFE010000U, 0);
    sized_bar(a, 0x184, 0x4000, 0xC, 0, 0);
    sized_bar(a, 0x190, 0x4000, 0xC, 0xFE020000U, 0);
    fn(PCI_BDF(1, 0, 1), 0x0200U, 0);
    sized_bar(PCI_BDF(1, 0, 1), 0x10, 0x1000, 0, 0xFE041000U, 0);
    pf(b, 0, 8);
    sized_bar(b, 0x10, 0x80000, 0, 0xFE400000U, 0);
    sized_bar(b, 0x14, 0x1000, 0, 0xFE480000U, 0);
    sized_bar(b, 0x184, 0x4000, 0xC, 0, 1);
    sized_bar(b, 0x18C, 0x1000, 0, 0, 0);
    sized_bar(b, 0x190, 0x40000, 0, 0, 0);
    sized_bar(b, 0x194, 0x1000, 0, 0xFE4FC000U, 0);
    for (u32 d = 10; more && d < 32U; d++)
        for (u32 f = 0; f < (d == 10U ? 8U : 1U); f++)
            fn(PCI_BDF(0, d, f), 0x0200U, d == 10U ? 0x80 : 0);
}

static void test_vf_bars(void)
{
    const u16 a = PCI_BDF(1, 0, 0), b = PCI_BDF(4, 0, 0);
    const struct pci_sriov *sa, *sb;

    bus_fake = true;
    vf_board(false);
    TEST_ASSERT(x86_pci_ecam_init(mcfg_of((u64)(uintptr_t)ecam_mem, 0, ECAM_BUSES - 1U)) == 0);
    pci_scan(false);
    log_buf[0] = 0;
    pci_place_vf_bars();
    sa = pci_sriov_of(a);
    sb = pci_sriov_of(b);
    TEST_ASSERT(sa != NULL && sb != NULL && pci_n_pdevs == 8U);
    if (sa == NULL || sb == NULL)
        return;
    /* a PF, and one that is not, owe a reset before their first VM */
    TEST_ASSERT(pci_pdevs[2].bdf == a && pci_pdevs[2].fw && pci_pdevs[7].bdf == b && pci_pdevs[7].fw &&
                "a PF scanned is not marked as firmware left it");
    TEST_ASSERT(pci_pdevs[3].bdf == PCI_BDF(1, 0, 1) && pci_pdevs[3].fw &&
                "a function scanned is not marked as firmware left it");
    /* the firmware's VF BAR3 kept; VF BAR0 above everything: past 1:1.0's
     * memory window and 1:2.0's prefetchable one (it ends at 0xFE300000);
     * 1:1.0's prefetchable window is above 4 GB, not in it */
    TEST_ASSERT(sa->vf_bar[3].base == 0xFE020000U && vf_reg(a, 3) == 0xFE02000CU);
    TEST_ASSERT(sa->vf_bar[0].base == 0xFE300000U && sa->vf_bar[0].size == 0x4000U &&
                vf_reg(a, 0) == 0xFE30000CU && vf_reg(a, 1) == 0U);
    /* 4:0.0: VF BAR3's 2 MB does not fit in 0:9.0's 1 MB and is left
     * unset; then VF BAR0 (128 KB), VF BAR2 and VF BAR4 (32 KB each; the
     * firmware's VF BAR4 is not wholly inside, so it is placed again),
     * largest first, above BAR1 (it ends at 0xFE481000), each aligned to
     * its size, inside the window; VF BAR0's upper half written 0 */
    TEST_ASSERT(sb->vf_bar[3].base == 0U && vf_reg(b, 3) == 0U);
    TEST_ASSERT(sb->vf_bar[0].base == 0xFE484000U && vf_reg(b, 0) == 0xFE48400CU && vf_reg(b, 1) == 0U);
    TEST_ASSERT(sb->vf_bar[2].base == 0xFE4A4000U && vf_reg(b, 2) == 0xFE4A4000U);
    TEST_ASSERT(sb->vf_bar[4].base == 0xFE4AC000U && vf_reg(b, 4) == 0xFE4AC000U);
    /* the PFs' own BARs untouched */
    TEST_ASSERT(pci_pdevs[2].bar[0].base == 0xFE000000U && pci_pdevs[7].bar[0].base == 0xFE400000U);
    /* each one logged with its window and what that held before */
    TEST_ASSERT(strstr(log_buf, "PCI: 1:0.0 VF BAR3 0xfe020000, 8 x 0x4000, in 0:8.0's window "
                                "0xfe000000-0xfe3fffff used to 0xfe300000: kept\n") != NULL);
    TEST_ASSERT(strstr(log_buf, "PCI: 1:0.0 VF BAR0 0xfe300000, 8 x 0x4000, in 0:8.0's window "
                                "0xfe000000-0xfe3fffff used to 0xfe300000: placed\n") != NULL);
    TEST_ASSERT(strstr(log_buf, "PCI: 4:0.0 VF BAR4 0xfe4ac000, 8 x 0x1000, in 0:9.0's window "
                                "0xfe400000-0xfe4fffff used to 0xfe481000: placed\n") != NULL);
    TEST_ASSERT(strstr(log_buf, "PCI: 4:0.0 VF BAR3 (0x200000) does not fit, left unset\n") != NULL);

    /* the scan's table filled: a function left out decodes what the
     * firmware gave it, so nothing is placed */
    vf_board(true);
    pci_scan(false);
    log_buf[0] = 0;
    pci_place_vf_bars();
    TEST_ASSERT(strcmp(log_buf, "PCI: table full: VF BARs not placed\n") == 0);
    sa = pci_sriov_of(a);
    TEST_ASSERT(pci_n_pdevs == PCI_PDEV_MAX && sa != NULL && pci_sriov_of(b) != NULL);
    TEST_ASSERT(sa != NULL && sa->vf_bar[0].base == 0U && vf_reg(a, 0) == 0xCU && vf_reg(b, 0) == 0xCU &&
                vf_reg(b, 2) == 0U && vf_reg(b, 4) == 0xFE4FC000U);
    bus_fake = false;
    pci_n_pdevs = 0;
}

/* where a VM sees a function (pci_pt_vbdf): on bus 0, at its own slot on
 * the root bus, else at the slot of the bridge right above it, with its
 * own function. */
static void test_vbdf(void)
{
    const struct pci_pdev fn3 = { .bdf = PCI_BDF(1, 0, 3) }, top = { .bdf = PCI_BDF(0, 6, 2) },
                          deep = { .bdf = PCI_BDF(2, 5, 1) };

    pci_pdevs[0] = (struct pci_pdev){ .bdf = PCI_BDF(0, 8, 0), .cls = 0x0604, .sec = 1, .sub = 2,
                                      .port = PCI_PORT_ROOT };
    pci_pdevs[1] = (struct pci_pdev){ .bdf = PCI_BDF(1, 3, 0), .cls = 0x0604, .sec = 2, .sub = 2,
                                      .port = PCI_PORT_DOWN };
    pci_n_pdevs = 2;
    TEST_ASSERT(pci_pt_vbdf(&fn3) == PCI_BDF(0, 8, 3));
    TEST_ASSERT(pci_pt_vbdf(&top) == PCI_BDF(0, 6, 2));
    TEST_ASSERT(pci_pt_vbdf(&deep) == PCI_BDF(0, 3, 1));   /* the bridge right above */
    pci_n_pdevs = 0;
}

/* the slot a VM sees a function at, as both arches ask: a VF moves on
 * past the VM's slots, by slot whatever their function, and the reserved
 * ones (x86: 0 and the watchdog's 30; arm64: none), wrapping at 32; any
 * other function stays where pci_pt_vbdf puts it, taken or not. */
static void test_vbdf_free(void)
{
    const struct pci_pdev vf9 = { .bdf = PCI_BDF(0, 9, 2), .vf = 1 },
                          vf29 = { .bdf = PCI_BDF(0, 29, 4), .vf = 1 },
                          vf0 = { .bdf = PCI_BDF(0, 0, 1), .vf = 1 },
                          fn = { .bdf = PCI_BDF(0, 9, 3) }, other = { .bdf = PCI_BDF(0, 7, 0) };
    const u32 x86 = 1U | 1U << 30;
    struct pci_vdev held[2] = { { 0 } };

    pci_n_pdevs = 0;
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf9, x86) == PCI_BDF(0, 9, 0));
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf0, 0U) == PCI_BDF(0, 0, 0));      /* arm64 */
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf0, x86) == PCI_BDF(0, 1, 0));
    held[0] = (struct pci_vdev){ .p = &other, .vbdf = PCI_BDF(0, 9, 5) };     /* slot 9 */
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf9, x86) == PCI_BDF(0, 10, 0));
    held[1] = (struct pci_vdev){ .p = &other, .vbdf = PCI_BDF(0, 10, 0) };
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf9, x86) == PCI_BDF(0, 11, 0));
    TEST_ASSERT(pci_pt_vbdf_free(held, 1, &vf9, x86) == PCI_BDF(0, 10, 0));    /* only n looked at */
    held[1].p = NULL;                                                          /* a free entry */
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf9, x86) == PCI_BDF(0, 10, 0));
    held[0].vbdf = held[1].vbdf = PCI_BDF(0, 29, 0);
    held[1].p = &other;
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf29, x86) == PCI_BDF(0, 31, 0));   /* past 30 */
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf29, 0U) == PCI_BDF(0, 30, 0));
    held[1].vbdf = PCI_BDF(0, 31, 0);
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf29, x86) == PCI_BDF(0, 1, 0));    /* past 0 */
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf29, 0U) == PCI_BDF(0, 30, 0));
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &vf9, 0xFFFFFFFFU) == -1);           /* none free */
    /* not a VF: where pci_pt_vbdf puts it, its caller's to refuse */
    held[0].vbdf = PCI_BDF(0, 9, 0);
    TEST_ASSERT(pci_pt_vbdf_free(held, 2, &fn, 0xFFFFFFFFU) == PCI_BDF(0, 9, 3));
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = on_io, .sa_flags = SA_SIGINFO };

    sigaction(SIGSEGV, &sa, NULL);
    ecam_mem = mmap(NULL, (size_t)ECAM_BUSES << 20, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    TEST_ASSERT(ecam_mem != MAP_FAILED);
    test_bar_size();
    test_pt_check();
    test_dyn_check();
    test_topology();
    test_vbdf();
    test_vbdf_free();
    test_switch();
    if (ecam_mem != MAP_FAILED)
        test_ecam();
    if (ecam_mem != MAP_FAILED)
        test_fw_master();
    if (ecam_mem != MAP_FAILED)
        test_fw_msi();
    if (ecam_mem != MAP_FAILED)
        test_fw_full();
    if (ecam_mem != MAP_FAILED)
        test_vf_bars();
    printf("x86_pci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

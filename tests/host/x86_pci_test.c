/* SPDX-License-Identifier: BSD-3-Clause */
/* BAR sizing from the all-ones read-back, the static VMs'
 * passthrough tables checked against the devices found at boot, and the
 * configuration access: mechanism one below 0x100, the MCFG's ECAM above. */
#define _GNU_SOURCE                     /* REG_RIP */
#include <signal.h>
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

int printk(const char *fmt, ...) { (void)fmt; return 0; }

/* A fake ECAM (below 4 GB, as the hypervisor's identity map needs): bus
 * b's function at its bdf << 12, absent ones all ones. */
#define ECAM_BUSES 8U
static u8 *ecam_mem;
static bool bus_fake;           /* the common code scans ecam_mem */

static u8 *cs_of(u16 bdf) { return ecam_mem + ((u32)bdf << 12); }

/* The common code's configuration access (linked with --wrap). With
 * bus_fake, below 0x100 as mechanism one would, from the bytes the ECAM
 * shows (a BAR reads 0: no size), and 0x100 up through the real code.
 * Otherwise every bridge forwards (Memory Space, Bus Master). */
u32 __real_pci_cfg_read(u16 bdf, u32 off, u32 size);
void __real_pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);
u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size);
void __wrap_pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);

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
    if (off >= 0x100U)
        __real_pci_cfg_write(bdf, off, size, val);
    else if (off < 0x10U || off >= ((cs_of(bdf)[0x0E] & 0x7FU) == 1U ? 0x18U : 0x28U))
        memcpy(cs_of(bdf) + off, &val, size);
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
    test_switch();
    if (ecam_mem != MAP_FAILED)
        test_ecam();
    printf("x86_pci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

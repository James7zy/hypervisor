/* SPDX-License-Identifier: BSD-3-Clause */
/* BAR sizing from the all-ones read-back, and the static VMs'
 * passthrough tables checked against the devices found at boot. */
#include <stdarg.h>
#include "host_test.h"
#include <vm_config.h>
#include "../../hypervisor/arch/x86/common/pci.h"

int tests_run;
int tests_failed;

int printk(const char *fmt, ...) { (void)fmt; return 0; }

/* the common code's configuration reads (linked with --wrap: the real
 * one is port I/O): every bridge forwards (Memory Space, Bus Master). */
u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size);
u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    (void)bdf; (void)size;
    return off == 0x04U ? 6U : 0U;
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
    test_bar_size();
    test_pt_check();
    test_dyn_check();
    test_topology();
    test_vbdf();
    test_switch();
    printf("x86_pci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

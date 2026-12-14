/* SPDX-License-Identifier: BSD-3-Clause */
/* guest/pci_dwc.c over two fake memories standing for the DBI and the
 * config window (pci_dwc_fake.h), built for root bus 0x40. */
#include <string.h>
#include "host_test.h"
#include <board.h>
#include <pci.h>
#include "../../hypervisor/arch/arm64/guest/pci_dwc.h"

int tests_run;
int tests_failed;
u8 fake_dbi[0x300000 + 0x400];
u8 fake_cfg[0x80000];
int fake_stuck;

unsigned long fake_dbi_addr(void)
{
    if (fake_stuck)
        memset(&fake_dbi[0x300000 + 0x200 + 0x04], 0, 4);
    return (unsigned long)fake_dbi;
}

/* outbound iATU region r's register `reg` */
static u32 atu_r(u32 r, u32 reg)
{
    u32 v;

    memcpy(&v, &fake_dbi[0x300000 + r * 0x200 + reg], 4);
    return v;
}

static u32 atu(u32 reg)
{
    return atu_r(1U, reg);
}

static bool untouched(u8 fill)
{
    for (size_t i = 0; i < sizeof(fake_dbi); i++)
        if (fake_dbi[i] != fill)
            return false;
    for (size_t i = 0; i < sizeof(fake_cfg); i++)
        if (fake_cfg[i] != fill)
            return false;
    return true;
}

int main(void)
{
    const u16 rp = 0x4000, ep = 0x4100;

    memset(fake_dbi, 0x5A, sizeof(fake_dbi));
    memset(fake_cfg, 0x5A, sizeof(fake_cfg));
    /* link down: nothing present, no register touched. */
    TEST_ASSERT(pci_cfg_read(rp, 0, 4) == ~0U && pci_cfg_read(ep, 0, 2) == 0xFFFFU &&
                pci_cfg_read(ep, 0, 1) == 0xFFU);
    pci_cfg_write(rp, 0x18, 4, 0x00414140U);
    pci_cfg_write(ep, 0x10, 4, 0xF4200000U);
    TEST_ASSERT(untouched(0x5A));

    /* a region that does not enable keeps access closed. */
    fake_stuck = 1;
    TEST_ASSERT(!pci_dwc_start());
    fake_stuck = 0;
    memset(fake_dbi, 0x5A, sizeof(fake_dbi));
    TEST_ASSERT(pci_cfg_read(rp, 0, 4) == ~0U && pci_cfg_read(ep, 0, 4) == ~0U);
    pci_cfg_write(ep, 0x10, 4, 0U);
    TEST_ASSERT(untouched(0x5A));

    /* the config region: CFG0 over the window, bus 0x41. */
    TEST_ASSERT(pci_dwc_start());
    TEST_ASSERT(atu(0x08) == (u32)(uintptr_t)fake_cfg &&
                atu(0x0C) == (u32)((u64)(uintptr_t)fake_cfg >> 32));
    TEST_ASSERT(atu(0x10) == (u32)((uintptr_t)fake_cfg + 0x7FFFFU) &&
                atu(0x20) == (u32)((u64)((uintptr_t)fake_cfg + 0x7FFFFU) >> 32));
    TEST_ASSERT(atu(0x14) == 0x41000000U && atu(0x18) == 0U);
    TEST_ASSERT(atu(0x00) == 4U && atu(0x04) == 0x80000000U);
    /* and region 0 (qemu_virt's board.h window; a region 0 that does not
     * enable is not modelled): MEM over the BAR window, 1:1 (a passed-through BAR's
     * GPA = HPA reaches the device). */
    TEST_ASSERT(atu_r(0U, 0x08) == (u32)BOARD_PCIE_MMIO && atu_r(0U, 0x0C) == 0U &&
                atu_r(0U, 0x10) == (u32)(BOARD_PCIE_MMIO + BOARD_PCIE_MMIO_SIZE - 1U) &&
                atu_r(0U, 0x20) == 0U);
    TEST_ASSERT(atu_r(0U, 0x14) == (u32)BOARD_PCIE_MMIO && atu_r(0U, 0x18) == 0U &&
                atu_r(0U, 0x00) == 0U && atu_r(0U, 0x04) == 0x80000000U);

    /* the root port is the DBI; bus 0x41 dev 0 fn n is the window at n << 16. */
    memset(fake_dbi, 0, 0x1000);
    pci_cfg_write(rp, 0x18, 4, 0x00414140U);
    TEST_ASSERT(fake_dbi[0x19] == 0x41 && pci_cfg_read(rp, 0x18, 4) == 0x00414140U);
    pci_cfg_write(ep, 0x04, 2, 0x0006U);
    pci_cfg_write(0x4103, 0x3C, 1, 0x7FU);
    TEST_ASSERT(fake_cfg[0x04] == 0x06 && fake_cfg[0x05] == 0x00 &&
                fake_cfg[(3U << 16) + 0x3C] == 0x7F);
    TEST_ASSERT(pci_cfg_read(ep, 0x04, 2) == 0x0006U && pci_cfg_read(0x4103, 0x3C, 1) == 0x7FU);

    /* every other function is absent: reads all ones, writes dropped. */
    memset(fake_dbi, 0x5A, sizeof(fake_dbi));
    memset(fake_cfg, 0x5A, sizeof(fake_cfg));
    const u16 absent[] = { 0x4001, 0x4008, 0x40F8, 0x4108, 0x4200, 0x0000, 0x3F00 };
    for (size_t i = 0; i < sizeof(absent) / sizeof(absent[0]); i++) {
        TEST_ASSERT(pci_cfg_read(absent[i], 0, 4) == ~0U);
        pci_cfg_write(absent[i], 0, 4, 0U);
    }
    TEST_ASSERT(untouched(0x5A));

    printf("pci_dwc %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

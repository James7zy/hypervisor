/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * <pci.h>'s configuration access on a DesignWare root port with no ECAM
 * (RK3588): the root port's own header is its DBI, and the bus below it
 * is reached through outbound iATU region 1, fixed as CFG0 over the
 * board's config window; region 0 maps the BAR window 1:1. One load or store per access, so no lock.
 * Until pci_dwc_start, nothing is present and no register is touched:
 * the controller's clocks may be off.
 */
#include <board.h>
#include <pci.h>
#include "pci_dwc.h"

#define DWC_ATU_MEM      0U         /* outbound region for the BAR window */
#define DWC_ATU_CFG      1U         /* outbound region for configuration */
#define DWC_ATU(r, reg)  (BOARD_PCIE_DBI + 0x300000UL + (r) * 0x200UL + (reg))
#define ATU_CTRL1        0x00U
#define ATU_CTRL2        0x04U
#define ATU_LOWER_BASE   0x08U
#define ATU_UPPER_BASE   0x0CU
#define ATU_LOWER_LIMIT  0x10U
#define ATU_LOWER_TARGET 0x14U
#define ATU_UPPER_TARGET 0x18U
#define ATU_UPPER_LIMIT  0x20U
#define ATU_TYPE_MEM     0U
#define ATU_TYPE_CFG0    4U
#define ATU_ENABLE       (1U << 31)
#define DWC_CFG_SIZE     0x80000UL  /* dev 0, fn 0-7, 64 KB each */

static bool up;

static void atu_write(u32 r, u32 reg, u32 val)
{
    *(volatile u32 *)DWC_ATU(r, reg) = val;
}

/* Outbound region r: [base, base + size) to `target`, of `type`; true
 * once it reads back enabled.
 * shortcut: a few reads, no wait (Linux waits up to 5 x 9 ms); add a
 * delay if the board needs it. */
static bool atu_region(u32 r, u32 type, u64 base, u64 size, u64 target)
{
    const u64 limit = base + size - 1U;

    atu_write(r, ATU_LOWER_BASE, (u32)base);
    atu_write(r, ATU_UPPER_BASE, (u32)(base >> 32));
    atu_write(r, ATU_LOWER_LIMIT, (u32)limit);
    atu_write(r, ATU_UPPER_LIMIT, (u32)(limit >> 32));
    atu_write(r, ATU_LOWER_TARGET, (u32)target);
    atu_write(r, ATU_UPPER_TARGET, (u32)(target >> 32));
    atu_write(r, ATU_CTRL1, type);
    atu_write(r, ATU_CTRL2, ATU_ENABLE);
    for (u32 i = 0U; i < 5U; i++) {
        if ((*(volatile u32 *)DWC_ATU(r, ATU_CTRL2) & ATU_ENABLE) != 0U) {
            return true;
        }
    }
    return false;
}

bool pci_dwc_start(void)
{
    /* the BAR window 1:1 (its DT ranges), so a passed-through BAR's
     * GPA = HPA reaches the device; configuration, bus below the root,
     * dev 0, fn 0-7. */
    up = atu_region(DWC_ATU_MEM, ATU_TYPE_MEM, BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE,
                    BOARD_PCIE_MMIO) &&
         atu_region(DWC_ATU_CFG, ATU_TYPE_CFG0, BOARD_PCIE_CFG, DWC_CFG_SIZE,
                    (u64)(CONFIG_PCI_ROOT_BUS + 1U) << 24);
    return up;
}

/* The root port (dev 0 fn 0 of the root bus) and dev 0 of the bus below
 * it; NULL for every other function, as for a link that is down.
 * shortcut: one bus below the root (the board's RTL8125); a switch there
 * needs CFG1 reprogrammed per access, under a lock. */
static volatile u8 *cfg(u16 bdf, u32 off)
{
    if (!up)
        return NULL;
    if (bdf == (u16)(CONFIG_PCI_ROOT_BUS << 8))
        return (volatile u8 *)(BOARD_PCIE_DBI + off);
    if ((bdf >> 3) == (u16)((CONFIG_PCI_ROOT_BUS + 1U) << 5))
        return (volatile u8 *)(BOARD_PCIE_CFG + ((uintptr_t)(bdf & 7U) << 16) + off);
    return NULL;
}

u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    volatile u8 *a = cfg(bdf, off);

    if (a == NULL)
        return size == 4U ? ~0U : (1U << (8U * size)) - 1U;
    return size == 1U ? *a : size == 2U ? *(volatile u16 *)a : *(volatile u32 *)a;
}

void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    volatile u8 *a = cfg(bdf, off);

    if (a == NULL)
        return;
    if (size == 1U)
        *a = (u8)val;
    else if (size == 2U)
        *(volatile u16 *)a = (u16)val;
    else
        *(volatile u32 *)a = val;
}

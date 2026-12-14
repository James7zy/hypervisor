/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pcie2x1l2's link, which U-Boot leaves down (no CONFIG_PCI): clocks,
 * combphy0 in PCIe mode on a 100 MHz PPLL reference, the controller out of
 * reset in RC mode, then LTSSM with PERST# released after 100 ms. Order
 * and values from Linux 6.12's pcie-dw-rockchip.c,
 * phy-rockchip-naneng-combphy.c and clk-rk3588.c, the open ones read on
 * the board (the rk3588 PCIe passthrough spec). Before touching the
 * controller's own APB/DBI its clocks and power domain must be on: those
 * are read first, and a link that does not come up leaves PCIe alone.
 * CRU, GRF, GPIO and the PCIe client registers are hiword writes: the high
 * half is the write mask.
 */
#include <board.h>
#include <cpu.h>
#include <printk.h>
#include <types.h>
#include "../../guest/pci_dwc.h"

#define PMU_REPAIR_STATUS 0xFD8D8290UL   /* PD_PCIE on: bit 22 */
#define CRU               0xFD7C0000UL
#define CRU_GATE(n)       (CRU + 0x800UL + 4UL * (n))
#define CRU_SEL(n)        (CRU + 0x300UL + 4UL * (n))
#define CRU_RST(n)        (CRU + 0xA00UL + 4UL * (n))
#define PHP_GATE(n)       (CRU + 0x8800UL + 4UL * (n))
#define PHP_RST(n)        (CRU + 0x8A00UL + 4UL * (n))
#define COMBPHY0          0xFEE00000UL
#define COMBPHY0_GRF      0xFD5BC000UL
#define PPLL_CON0         (CRU + 0x8200UL)
#define PPLL_CON1         (CRU + 0x8204UL)
#define GPIO3D_IOMUX_L    0xFD5F8078UL   /* GPIO3_D1's function: bits 7:4 */
#define GPIO3             0xFEC40000UL
#define GPIO_DR_H         0x04UL
#define GPIO_DDR_H        0x0CUL
#define PERST_BIT         9U             /* GPIO3_D1: pin 25, high half */
#define APB               0xFE190000UL   /* pcie2x1l2's client registers */
#define APB_GENERAL       0x000UL
#define APB_HOT_RESET     0x180UL
#define APB_LTSSM         0x300UL
#define LINK_UP           (3U << 16)     /* SMLH and RDLH link up */
#define DBI_CLASS_REV     0x08UL
#define DBI_BAR0          0x10UL
#define DBI_BAR1          0x14UL
#define DBI_RO_WR_EN      0x8BCUL

static u32 rd(u64 a)
{
    return *(volatile u32 *)(uintptr_t)a;
}

static void wr(u64 a, u32 v)
{
    *(volatile u32 *)(uintptr_t)a = v;
}

/* bits `mask` of hiword register a to `val` (already shifted) */
static void hiword(u64 a, u32 mask, u32 val)
{
    wr(a, (mask << 16) | (val & mask));
}

static void delay_us(u64 us)
{
    const u64 end = cpu_arch_now() + us * cpu_arch_timer_freq() / 1000000U;

    while (cpu_arch_now() < end) {
    }
}

/* Each gate bit open, as the board was found (a 0 is open). */
static void clocks_on(void)
{
    static const struct { u64 reg; u32 bits; } gate[] = {
        { CRU_GATE(17), 1U << 2 },                                  /* PCLK_GPIO3: PERST# */
        { CRU_GATE(32), 1U << 0 },                                  /* PCLK_PHP_ROOT */
        { CRU_GATE(33), (1U << 1) | (1U << 6) | (1U << 11) },       /* ACLK_PCIE_1L2_DBI/MSTR/SLV */
        { CRU_GATE(34), (1U << 0) | (1U << 5) | (1U << 7) },        /* PCLK_PCIE_1L2, AUX4, MMU_PCIE */
        { CRU_GATE(38), (1U << 3) | (1U << 13) },                   /* PIPEPHY0_PIPE_G, PCIE1L2_PIPE */
        { CRU_GATE(77), 1U << 3 },                                  /* REF_PIPE_PHY0_PLL_SRC */
        { PHP_GATE(0), 1U << 5 },                                   /* PCLK_PCIE_COMBO_PIPE_PHY0 */
    };

    for (u32 i = 0; i < sizeof(gate) / sizeof(gate[0]); i++) {
        if ((rd(gate[i].reg) & gate[i].bits) != 0U) {
            hiword(gate[i].reg, gate[i].bits, 0U);
        }
    }
}

/* combphy0 for PCIe on a 100 MHz reference: PPLL (1100 MHz on this
 * board) / 11, then its GRF and PLL tuning as rk3588_combphy_cfg. */
static void combphy_pcie(void)
{
    hiword(CRU_RST(77), 1U << 6, 1U << 6);   /* SRST_REF_PIPE_PHY0 held while it is set up */
    hiword(CRU_SEL(176), 0x3FU, 10U);        /* clk_ref_pipe_phy0_pll_src: PPLL / 11 */
    hiword(CRU_SEL(177), 1U << 6, 1U << 6);  /* clk_ref_pipe_phy0: the PLL source */
    hiword(PHP_RST(0), 1U << 5, 0U);         /* SRST_P_PCIE2_PHY0 released: its APB */
    hiword(COMBPHY0_GRF + 0x0U, 0xFFFFU, 0x1000U);
    hiword(COMBPHY0_GRF + 0x4U, 0xFFFFU, 0x0000U);
    hiword(COMBPHY0_GRF + 0x8U, 0xFFFFU, 0x0101U);
    hiword(COMBPHY0_GRF + 0xCU, 0xFFFFU, 0x0200U);
    hiword(COMBPHY0_GRF + 0x4U, 3U << 13, 2U << 13);   /* pipe_clk_100m */
    wr(COMBPHY0 + 0x80U, (rd(COMBPHY0 + 0x80U) & ~(7U << 2)) | (4U << 2));   /* PLL KVCO */
    wr(COMBPHY0 + 0x2CU, 4U);                /* PLL LPF: random jitter */
    wr(COMBPHY0 + 0x6CU, 0x4CU);             /* rx_trim */
    wr(COMBPHY0 + 0x28U, 0xF0U);             /* su_trim */
    hiword(CRU_RST(77), 1U << 6, 0U);        /* SRST_REF_PIPE_PHY0 released */
}

static void perst(bool high)
{
    hiword(GPIO3 + GPIO_DR_H, 1U << PERST_BIT, high ? 1U << PERST_BIT : 0U);
    hiword(GPIO3 + GPIO_DDR_H, 1U << PERST_BIT, 1U << PERST_BIT);   /* output */
}

/* The root port as Linux's dw_pcie_setup_rc leaves it: BAR0/1 cleared
 * (their size still comes from the DBI2 mask), a PCI-to-PCI bridge's
 * class with prog-if and revision kept. */
static void rc_setup(void)
{
    wr(BOARD_PCIE_DBI + DBI_RO_WR_EN, rd(BOARD_PCIE_DBI + DBI_RO_WR_EN) | 1U);
    wr(BOARD_PCIE_DBI + DBI_BAR0, 0U);
    wr(BOARD_PCIE_DBI + DBI_BAR1, 0U);
    wr(BOARD_PCIE_DBI + DBI_CLASS_REV,
       (rd(BOARD_PCIE_DBI + DBI_CLASS_REV) & 0xFFFFU) | (0x0604U << 16));
    wr(BOARD_PCIE_DBI + DBI_RO_WR_EN, rd(BOARD_PCIE_DBI + DBI_RO_WR_EN) & ~1U);
}

bool board_pcie_link_up(void)
{
    u32 st = 0U;

    printk("[hv] PCIe: PD_PCIE %s, PPLL con 0x%x/0x%x, resets 0x%x 0x%x 0x%x\n",
           (rd(PMU_REPAIR_STATUS) & (1U << 22)) != 0U ? "on" : "off",
           rd(PPLL_CON0), rd(PPLL_CON1), rd(CRU_RST(33)), rd(CRU_RST(34)),
           rd(CRU_RST(77)));
    /* shortcut: PD_PCIE on, PPLL at 1100 MHz and PERST# muxed as GPIO
     * are how U-Boot left the board (read 2026-12-13); anything else is
     * refused, not set up. Power, PLL and iomux code comes with a boot
     * path that leaves them otherwise. */
    if (((rd(PMU_REPAIR_STATUS) & (1U << 22)) == 0U) || (rd(PPLL_CON0) != 0x226U) ||
        (rd(PPLL_CON1) != 0x83U) || ((rd(GPIO3D_IOMUX_L) & 0xF0U) != 0U)) {
        printk("[hv] PCIe: power, PPLL or PERST# mux not as expected, PCIe left down\n");
        return false;
    }
    clocks_on();
    hiword(CRU_RST(33), 1U << 1, 1U << 1);   /* SRST_PCIE4_POWER_UP asserted */
    hiword(CRU_RST(34), 1U << 0, 1U << 0);   /* SRST_P_PCIE4 asserted */
    combphy_pcie();
    hiword(CRU_RST(33), 1U << 1, 0U);
    hiword(CRU_RST(34), 1U << 0, 0U);
    hiword(APB + APB_HOT_RESET, 1U << 4, 1U << 4);   /* LTSSM_ENABLE_ENHANCE */
    hiword(APB + APB_GENERAL, 0xF0U, 0x40U);         /* RC mode */
    rc_setup();
    perst(false);
    hiword(APB + APB_GENERAL, 0x0CU, 0x0CU);         /* LTSSM on */
    delay_us(100000U);                               /* PERST# low 100 ms */
    perst(true);
    for (u32 i = 0; i < 10U; i++) {                  /* Linux: 10 x 90 ms, 0.9 s */
        st = rd(APB + APB_LTSSM);
        if ((st & LINK_UP) == LINK_UP)
            break;
        delay_us(90000U);
    }
    printk("[hv] PCIe: link %s, LTSSM 0x%x\n",
           (st & LINK_UP) == LINK_UP ? "up" : "down", st & 0x3FU);
    return (st & LINK_UP) == LINK_UP;
}

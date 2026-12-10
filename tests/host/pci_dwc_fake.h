/* SPDX-License-Identifier: BSD-3-Clause */
/* pci_dwc_test's stand-ins for the board's DBI and config window. */
extern unsigned char fake_dbi[], fake_cfg[];
/* With fake_stuck set, the iATU config region's enable bit never sticks:
 * every DBI address computed clears CTRL2 first. */
extern int fake_stuck;
unsigned long fake_dbi_addr(void);
#define BOARD_PCIE_DBI (fake_dbi_addr())
#define BOARD_PCIE_CFG ((unsigned long)fake_cfg)

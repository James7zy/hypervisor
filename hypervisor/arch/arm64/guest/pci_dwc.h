/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_ARM64_PCI_DWC_H
#define HV_ARCH_ARM64_PCI_DWC_H

#include <types.h>

/* Once the board has brought the link up: program the iATU's BAR window
 * and config regions and open configuration access (pci_dwc.c). False if
 * either does not enable; access then stays closed. */
bool pci_dwc_start(void);

/* The board's link bring-up before it (board/<board>/pcie_link.c): true
 * once the link is up; false leaves the controller alone. */
bool board_pcie_link_up(void);

#endif

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_ARM64_PCI_DWC_H
#define HV_ARCH_ARM64_PCI_DWC_H

#include <types.h>

/* Once the board has brought the link up: program the iATU's config
 * region and open configuration access (pci_dwc.c). False if the region
 * does not enable; access then stays closed. */
bool pci_dwc_start(void);

#endif

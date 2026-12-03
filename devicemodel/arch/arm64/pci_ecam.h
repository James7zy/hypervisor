/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_ARM64_PCI_ECAM_H
#define DM_ARM64_PCI_ECAM_H

#include "vmmapi.h"

/* DM-012/ARM: the arm64 guest's PCI -- bus 0 over the layout's MMIO
 * window, the host bridge at slot 0, configuration space through the ECAM
 * window (guest_layout.h). 0 or a negative errno. */
int arm64_pci_init(struct vmctx *ctx);

#endif

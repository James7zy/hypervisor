/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_X86_PCI_CONF1_H
#define DM_X86_PCI_CONF1_H

#include "vmmapi.h"

/* DM-012/AMD: the x86 guest's PCI -- bus 0 over the layout's PCI hole, the
 * host bridge at slot 0, configuration mechanism #1 at CF8 / CFC-CFF.
 * 0 or a negative errno. */
int x86_pci_init(struct vmctx *ctx);

#endif

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_XHCI_H
#define DM_XHCI_H
/* an xHCI USB host controller the DM emulates (ACRN's pci_ops_xhci):
 * put it on the bus with pci_emul_add(ctx, slot, &pci_ops_xhci, NULL,
 * &dev). Four root ports, 1-2 USB 2.0 and 3-4 USB 3.0, no device on any.
 * Its interrupt is one MSI-X vector where the arch takes MSIs, else INTx.
 * vdev_init fails with -ENOMEM, -ENOSPC when a BAR does not fit the PCI
 * window, or -EBUSY when its INTx line is another device's. */
#include "pci_core.h"

extern struct pci_vdev_ops pci_ops_xhci;
/* Commands run, events written, interrupts sent (MSI-X messages, or
 * INTx raised), since the device was made. */
void xhci_counts(const struct pci_vdev *dev, unsigned long long *commands,
                 unsigned long long *events, unsigned long long *interrupts);
#endif /* DM_XHCI_H */

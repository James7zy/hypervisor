/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_XHCI_H
#define DM_XHCI_H
/* an xHCI USB host controller the DM emulates (ACRN's pci_ops_xhci):
 * put it on the bus with pci_emul_add(ctx, slot, &pci_ops_xhci, NULL,
 * &dev), then xhci_attach its devices. Four root ports, 1-2 USB 2.0 and
 * 3-4 USB 3.0.
 * Its interrupt is one MSI-X vector where the arch takes MSIs, else INTx.
 * vdev_init fails with -ENOMEM, -ENOSPC when a BAR does not fit the PCI
 * window, or -EBUSY when its INTx line is another device's. */
#include "pci_core.h"

extern struct pci_vdev_ops pci_ops_xhci;

struct usb_dev;
/* Attach device u to root port `port` (1-2 USB 2.0, 3-4 SuperSpeed),
 * before the guest runs, and set its wake: 0, -EINVAL (no such port, or
 * the wrong speed for it) or -EBUSY (taken, or left by another device
 * until it comes back). An absent u leaves the port empty until u
 * attaches. */
int xhci_attach(struct pci_vdev *d, int port, struct usb_dev *u);
/* xhci_attach u to the first port of its speed's two that is free (not
 * taken, nor left by another device): that port, or -EBUSY with u on no
 * controller. */
int xhci_attach_free(struct pci_vdev *d, struct usb_dev *u);

/* Commands run, events written, interrupts sent (MSI-X messages, or
 * INTx raised), since the device was made. */
void xhci_counts(const struct pci_vdev *dev, unsigned long long *commands,
                 unsigned long long *events, unsigned long long *interrupts);
#endif /* DM_XHCI_H */

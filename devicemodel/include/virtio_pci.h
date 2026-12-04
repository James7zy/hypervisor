/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_PCI_H
#define DM_VIRTIO_PCI_H

/*
 * DM-006/AMD: the virtio-pci transport, modern only (virtio 1.x 4.1, no
 * legacy I/O BAR, ADR-0011), INTx only (no MSI-X). One 64-bit memory BAR
 * holds the four structures the vendor capabilities point at -- ACRN
 * virtio.c's modern layout: common, ISR, device and notify configuration,
 * a page each. virtio_attach (virtio.h) puts a device on a bus-0 slot.
 */
#include <stdint.h>
#include "pci_core.h"
#include "virtio.h"

#define VIRTIO_PCI_VENDOR       0x1AF4U
#define VIRTIO_PCI_DEVICE_BASE  0x1040U     /* + the virtio device ID */
#define VIRTIO_PCI_BAR          4           /* ACRN's modern BAR */
#define VIRTIO_PCI_CAP_COMMON   0x0000U     /* offsets in the BAR */
#define VIRTIO_PCI_CAP_ISR      0x1000U
#define VIRTIO_PCI_CAP_DEVICE   0x2000U
#define VIRTIO_PCI_CAP_NOTIFY   0x3000U
#define VIRTIO_PCI_CAP_SIZE     0x1000U
#define VIRTIO_PCI_BAR_SIZE     0x4000U
#define VIRTIO_PCI_NOTIFY_MULT  4U          /* queue n notifies at NOTIFY + 4n */
#define VIRTIO_PCI_MAX_QUEUES   8
#define VIRTIO_PCI_MAX_DEVS     8

struct virtio_pci_dev {
    struct virtio_base *base;
    struct pci_vdev *pi;
    uint32_t device_id;
    uint32_t dev_feat_sel, drv_feat_sel;
    uint16_t queue_sel;
    uint64_t drv_features;          /* assembled from both driver windows */
    uint16_t qmax[VIRTIO_PCI_MAX_QUEUES];   /* backend's ring maxima */
    /* HSM-010/AMD (virtio_where.eventfds): once set, kick_fd[q] is queue
     * q's ioeventfd -- on its doorbell while the BAR decodes -- and the
     * line has an irqfd (pi->lintr.irqfd). */
    int eventfds;
    int kick_fd[VIRTIO_PCI_MAX_QUEUES];
    /* Doorbell writes that still came as io_reqs, ioeventfd signals taken
     * (devices on eventfds only). */
    unsigned long long io_notifies, kicks;
};

/* HSM-010/AMD: as virtio_mmio_eventfd_counts, over the devices on
 * eventfds; irqfds is their lines' irqfd writes. */
void virtio_pci_eventfd_counts(unsigned long long *io_notifies,
                               unsigned long long *kicks, unsigned long long *irqfds);

#endif /* DM_VIRTIO_PCI_H */

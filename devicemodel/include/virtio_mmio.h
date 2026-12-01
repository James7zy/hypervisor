/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_MMIO_H
#define DM_VIRTIO_MMIO_H

/* DM-006/ARM: the virtio-mmio v2 transport (virtio 1.x 4.2.2, modern only,
 * ADR-0011). One instance per device; its registers are a DM-010 range. */
#include <stdint.h>
#include "virtio.h"

/* Older uapi headers (the cross sysroot's) lack the shared memory
 * registers; offsets per virtio 1.x 4.2.2. */
#ifndef VIRTIO_MMIO_SHM_LEN_LOW
#define VIRTIO_MMIO_SHM_LEN_LOW   0x0b0
#define VIRTIO_MMIO_SHM_LEN_HIGH  0x0b4
#endif

#define VIRTIO_MMIO_WINDOW      0x200U
#define VIRTIO_MMIO_MAX_QUEUES  8
#define DM_VIRTIO_VENDOR        0x52505948U     /* "HYPR" */

struct virtio_mmio_dev {
    struct virtio_base *base;
    uint32_t device_id;
    uint64_t ipa;                   /* register window in the guest */
    uint32_t irq;                   /* the guest's virq line */
    uint32_t dev_feat_sel, drv_feat_sel, queue_sel;
    uint64_t drv_features;          /* assembled from both driver windows */
    uint16_t qmax[VIRTIO_MMIO_MAX_QUEUES];  /* backend's ring maxima */
};

/* Take the backend's queue sizes as maxima, become base's transport and
 * register the window. 0, or a register_mem() error (nothing changed). */
int virtio_mmio_init(struct virtio_mmio_dev *t, struct virtio_base *base,
                     uint32_t device_id, uint64_t ipa, uint32_t irq);

/* DM-003 (ADR-0040, ACRN vm_reset_vdevs): put every registered device back
 * to status 0, as a guest reset leaves them. */
void virtio_mmio_reset_all(void);

#endif /* DM_VIRTIO_MMIO_H */

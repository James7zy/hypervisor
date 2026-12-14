/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_MMIO_H
#define DM_VIRTIO_MMIO_H

/* the virtio-mmio v2 transport (virtio 1.x 4.2.2, modern only,
 * ADR-0011). One instance per device; its registers are an MMIO range. */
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
    /* virtio_where.eventfds: -1, or the irqfd of `irq`; then
     * kick_fd[q] is queue q's ioeventfd, which the DM loop waits on. */
    int irq_fd;
    int kick_fd[VIRTIO_MMIO_MAX_QUEUES];
    /* QueueNotify writes that still came as io_reqs, ioeventfd signals
     * taken, irqfd signals sent (devices on eventfds only). */
    unsigned long long io_notifies, kicks, irqfds;
};

/* Take the backend's queue sizes as maxima, become base's transport and
 * register the window. 0, or a register_mem() error (nothing changed). */
int virtio_mmio_init(struct virtio_mmio_dev *t, struct virtio_base *base,
                     uint32_t device_id, uint64_t ipa, uint32_t irq);
/* the three counts above, summed over the devices of that virtio
 * device ID on eventfds. */
void virtio_mmio_eventfd_counts(uint32_t device_id, unsigned long long *io_notifies,
                                unsigned long long *kicks, unsigned long long *irqfds);

#endif /* DM_VIRTIO_MMIO_H */

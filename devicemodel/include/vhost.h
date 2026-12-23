/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VHOST_H
#define DM_VHOST_H

/* A virtio device's rings handed to a Service VM kernel vhost driver
 * (ACRN devicemodel/hw/pci/virtio/vhost.c, struct vhost_dev): the first
 * `nvqs` queues of `base`. The DM keeps the interrupt status register:
 * vhost signals each ring's completion eventfd, which the DM turns into
 * that queue's interrupt (its own MSI-X vector, if it has one). The
 * driver-specific ioctls (a backend, a CID, running) are the backend's,
 * around vhost_dev_start() / vhost_dev_stop(). */
#include <stdint.h>
#include "virtio.h"

#define VHOST_MAX_VQS 2

struct vhost_dev;
struct vhost_ring {                 /* a completion eventfd's callback argument */
    struct vhost_dev *v;
    int q;
};

struct vhost_dev {
    struct virtio_base *base;
    int fd;                         /* /dev/vhost-*, -1: not in use */
    int nvqs;
    uint64_t caps;                  /* vhost's features */
    int kick[VHOST_MAX_VQS];        /* the transport's ioeventfds */
    int call[VHOST_MAX_VQS];        /* each ring's completion eventfd */
    struct vhost_ring ring[VHOST_MAX_VQS];
    int running;                    /* vhost has the rings */
};

/* Own `fd` (SET_OWNER), read its features (VERSION_1 needed) and watch
 * a new completion eventfd per ring. Before virtio_attach. 0 or a negative errno. */
int vhost_dev_init(struct vhost_dev *v, struct virtio_base *base, int fd, int nvqs);
/* After virtio_attach: take the transport's ioeventfds of the vhost
 * queues and stop the DM waiting on them. -ENOTSUP without ioeventfds. */
int vhost_dev_kicks(struct vhost_dev *v);
/* Give vhost the negotiated features, the VM's RAM and the rings: only
 * once the driver set FEATURES_OK and DRIVER_OK and every vhost queue is
 * up. 1: not now (nothing done), 0: given, negative errno: refused
 * (vhost_dev_stop() it). */
int vhost_dev_start(struct vhost_dev *v, uint64_t status);
/* Take the rings back (GET_VRING_BASE), keeping where vhost got to in
 * each queue's last_avail; after the backend's own stop. */
void vhost_dev_stop(struct vhost_dev *v);
/* A notify of queue q that came as an io_req: on to vhost if it has the
 * rings. */
void vhost_dev_notify(struct vhost_dev *v, int q);

#endif /* DM_VHOST_H */

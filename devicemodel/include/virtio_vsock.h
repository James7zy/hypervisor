/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_VSOCK_H
#define DM_VIRTIO_VSOCK_H

/* a virtio-vsock device (virtio 1.x 5.10) whose rings the Service VM's
 * vhost-vsock serves: the VM's sockets reach the Service VM (CID 2). */
#include <stdint.h>
#include "virtio.h"

/* Register it on this arch's transport at `w` (virtio_attach; it needs
 * w->eventfds) with guest CID `cid` (3 .. 0xfffffffe, not another VM's),
 * on `vhostfd`, an open /dev/vhost-vsock. 0, or a negative errno. */
int virtio_vsock_init(struct vmctx *ctx, const struct virtio_where *w, uint64_t cid, int vhostfd);

#endif /* DM_VIRTIO_VSOCK_H */

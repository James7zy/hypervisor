/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_RND_H
#define DM_VIRTIO_RND_H

/* DM-019: the virtio entropy device (virtio 1.x 5.4), ACRN's virtio_rnd
 * (third_party/acrn/devicemodel/virtio_rnd.c): one request queue whose
 * device-writable buffers are filled from an entropy source. */
#include "virtio.h"

/* Register the device on this arch's transport at `w` (virtio_attach),
 * filling buffers from `fd` (the DM passes /dev/urandom). 0, or a
 * negative errno. */
int virtio_rnd_init(struct vmctx *ctx, const struct virtio_where *w, int fd);
/* Bytes given to the guest; chains refused for a device-readable buffer. */
void virtio_rnd_counts(unsigned long long *bytes, unsigned long long *refused);

#endif /* DM_VIRTIO_RND_H */

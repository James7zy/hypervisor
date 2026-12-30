/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_RND_H
#define DM_VIRTIO_RND_H

/* the virtio entropy device (virtio 1.x 5.4), a port of ACRN's virtio_rnd
 * (devicemodel/hw/virtio_rnd.c): one request queue whose
 * device-writable buffers are filled from an entropy source. */
#include "virtio.h"

/* The DM's entropy source, /dev/urandom, once the kernel's generator is
 * seeded; waits until it is. The fd, or a negative errno (-EINTR: a signal). */
int virtio_rnd_open(void);
/* Register the device on this arch's transport at `w` (virtio_attach),
 * filling buffers from `fd` (which must not block). 0, or a
 * negative errno. */
int virtio_rnd_init(struct vmctx *ctx, const struct virtio_where *w, int fd);
/* Bytes given to the guest; chains refused for a device-readable buffer. */
void virtio_rnd_counts(unsigned long long *bytes, unsigned long long *refused);

#endif /* DM_VIRTIO_RND_H */

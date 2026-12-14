/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_NET_H
#define DM_VIRTIO_NET_H

/* a virtio-net device whose other end is a tap (virtio 1.x 5.1):
 * no offloads, no mergeable buffers, one RX and one TX queue. */
#include <stdint.h>
#include "virtio.h"

/* Register the NIC on this arch's transport at `w` (virtio_attach), with
 * frames going to and from `tapfd` (non-blocking, one frame per read and
 * write, no packet-info header). `vhostfd`, an open /dev/vhost-net or -1:
 * that kernel moves the frames instead of the DM; it needs w->eventfds.
 * 0, or a negative errno. */
int virtio_net_init(struct vmctx *ctx, const struct virtio_where *w, int tapfd, int vhostfd);
/* Open (creating if needed) the tap called `name`: a non-blocking fd for
 * virtio_net_init, or a negative errno. */
int virtio_net_tap_open(const char *name);
/* Frames sent by the guest, delivered to it, and dropped either way, by
 * the DM (none with vhost-net). */
void virtio_net_counts(unsigned long long *tx, unsigned long long *rx,
                       unsigned long long *dropped);

#endif /* DM_VIRTIO_NET_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_BLOCK_H
#define DM_VIRTIO_BLOCK_H

/* a virtio-blk device backed by a regular file (virtio 1.x 5.2),
 * one queue; its I/O runs on the disk's own worker thread, answered on the
 * main loop. */
#include <stdint.h>
#include "virtio.h"

/* disks one VM takes: with every other device their queues fill the 8
 * ioeventfds the HSM has per VM (hsm_eventfd.c) */
#define VIRTIO_BLOCK_MAX 2U

/* Register the disk on this arch's transport at `w` (virtio_attach), backed by
 * the file at `path` (opened read-write; its size must be a multiple of
 * 512, and no other disk may have it: -EBUSY). 0, or a negative errno. */
int virtio_block_init(struct vmctx *ctx, const struct virtio_where *w, const char *path);
/* Requests of disk k (in the order registered) completed: reads, writes,
 * flushes, and requests refused (IOERR, UNSUPP, no usable status byte, or a
 * chain the ring code rejected). */
void virtio_block_counts(unsigned int k, unsigned long long *rd, unsigned long long *wr,
                         unsigned long long *flush, unsigned long long *err);

#endif /* DM_VIRTIO_BLOCK_H */

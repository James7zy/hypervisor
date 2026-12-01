/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_CONSOLE_H
#define DM_VIRTIO_CONSOLE_H

/* DM-007: a single-port virtio-console whose port echoes: bytes the guest
 * transmits come back as its input. Real pty/socket ports belong to DM-011. */
#include <stdint.h>
#include "vmmapi.h"

#define VTCON_PENDING 4096U     /* transmitted bytes waiting for receive buffers */

/* Register the console on a virtio-mmio window at `ipa`, line `irq`. */
int virtio_console_init(struct vmctx *ctx, uint64_t ipa, uint32_t irq);
/* Bytes taken from the guest, given back to it, and dropped (no room). */
void virtio_console_counts(unsigned long long *tx, unsigned long long *rx,
                           unsigned long long *dropped);

#endif /* DM_VIRTIO_CONSOLE_H */

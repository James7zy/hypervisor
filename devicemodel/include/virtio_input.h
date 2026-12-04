/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_INPUT_H
#define DM_VIRTIO_INPUT_H

/* DM-020: a virtio-input device (virtio 1.x 5.8) that is one Service VM
 * evdev device: its config answers come from the evdev's EVIOCG* ioctls,
 * its events go to the event queue, and the driver's status events (LEDs,
 * sounds) are written back to the evdev. */
#include "virtio.h"

/* Open an evdev device for virtio_input_init: read-write, non-blocking,
 * grabbed (EVIOCGRAB) so the Service VM's own readers stop seeing it. An
 * fd, or a negative errno (also when it is not an evdev or is grabbed). */
int virtio_input_open(const char *path);
/* Register the device on this arch's transport at `w` (virtio_attach),
 * forwarding `fd`; `serial` (may be NULL) is the ID_SERIAL answer, as in
 * ACRN's `virtio-input,/dev/input/eventN,serial`. 0, or a negative errno. */
int virtio_input_init(struct vmctx *ctx, const struct virtio_where *w, int fd,
                      const char *serial);
/* Events given to the guest; status events written to the evdev; chains
 * and status events refused (malformed, or a type not passed back). */
void virtio_input_counts(unsigned long long *events, unsigned long long *status,
                         unsigned long long *refused);

#endif /* DM_VIRTIO_INPUT_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_GPIO_H
#define DM_VIRTIO_GPIO_H

/* DM-022: the virtio GPIO controller (virtio 1.2 5.20): lines of one
 * Service VM gpiochip forwarded under an allow-list, with edge interrupts
 * on the eventq (devicemodel/hw/virtio_gpio.c). */
#include <stdint.h>
#include "virtio.h"

#define VIRTIO_GPIO_LINES 64    /* allow[] by line offset; one v2 line request holds them all */

/* CHIP:LINE[,LINE...] -- decimal gpiochip number, distinct decimal line
 * offsets below VIRTIO_GPIO_LINES -- into *chip and allow[]. 0 or -EINVAL. */
int virtio_gpio_parse(const char *opt, int *chip, uint8_t allow[VIRTIO_GPIO_LINES]);
/* Register the device on this arch's transport at `w` (virtio_attach),
 * taking the allowed lines of the gpiochip open on `fd` as inputs. The
 * guest sees lines 0 to the highest allowed one at their Service VM
 * offsets. 0, or a negative errno: -EBUSY (a second device, or a line the
 * Service VM uses), -EINVAL (a line the chip does not have). */
int virtio_gpio_init(struct vmctx *ctx, const struct virtio_where *w, int fd,
                     const uint8_t allow[VIRTIO_GPIO_LINES]);
/* Requests done; failed by the Service VM chip; refused (a line off the
 * list, or a request or value not supported); malformed chains; edge
 * interrupts delivered. */
void virtio_gpio_counts(unsigned long long *ok, unsigned long long *failed,
                        unsigned long long *refused, unsigned long long *malformed,
                        unsigned long long *events);

#endif /* DM_VIRTIO_GPIO_H */

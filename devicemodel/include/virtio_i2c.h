/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_I2C_H
#define DM_VIRTIO_I2C_H

/* DM-021: the virtio I2C adapter (virtio 1.2 5.21), ACRN's virtio_i2c
 * (third_party/acrn/devicemodel/virtio_i2c.c): one Service VM adapter
 * forwarded under an allow-list of 7-bit slave addresses. */
#include <stdint.h>
#include "virtio.h"

#define VIRTIO_I2C_ADDRS 128    /* allow[] is indexed by 7-bit address */

/* BUS:ADDR[:ADDR...] -- decimal adapter number, distinct hex addresses in
 * 0x08-0x77 -- into *bus and allow[]. 0 or -EINVAL. */
int virtio_i2c_parse(const char *opt, int *bus, uint8_t allow[VIRTIO_I2C_ADDRS]);
/* Register the device on this arch's transport at `w` (virtio_attach),
 * forwarding the allowed addresses to the adapter open on `fd` with
 * I2C_RDWR. 0, or a negative errno: -EBUSY (a second device, or an address
 * a Service VM driver owns), -EOPNOTSUPP (the adapter is not plain I2C). */
int virtio_i2c_init(struct vmctx *ctx, const struct virtio_where *w, int fd,
                    const uint8_t allow[VIRTIO_I2C_ADDRS]);
/* Requests completed OK; failed by the adapter or by FAIL_NEXT; denied for
 * an address off the list; chains refused as malformed. */
void virtio_i2c_counts(unsigned long long *ok, unsigned long long *failed,
                       unsigned long long *denied, unsigned long long *refused);

#endif /* DM_VIRTIO_I2C_H */

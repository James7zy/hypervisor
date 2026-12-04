/*
 * Copyright (C) 2019-2022 Intel Corporation.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 */

/*
 * virtio I2C adapter emulation (virtio 1.2 5.21): one Service VM adapter,
 * /dev/i2c-N, forwarded to the guest under a slave-address allow-list.
 *
 * Vendored from Project ACRN, devicemodel/hw/pci/virtio/virtio_i2c.c at
 * upstream commit 14d244b99. Modified for this project:
 *  - registered through virtio_attach() on whichever transport the arch
 *    links (virtio-mmio or virtio-pci), not as a PCI vdev type; no ACPI
 *    (no DSDT nodes, no @node option);
 *  - one adapter. The caller parses BUS:ADDR[:ADDR...] (upstream:
 *    <bus>:<addr>[@<node>]... with several buses), opens /dev/i2c-BUS and
 *    passes the fd; upstream opened it itself;
 *  - the allow-list takes 7-bit addresses 0x08-0x77 only: upstream masked
 *    any number to 7 bits, which let 0x00 (general call: every device on
 *    the bus) and 0x78-0x7b (a 10-bit address prefix) through;
 *  - requests are served inline in qnotify, which runs on the DM's io_req
 *    loop: no request thread, mutexes or condition variable;
 *  - the guest is untrusted: a chain that is not out_hdr (8 bytes,
 *    device-readable), an optional buffer (1-8192 bytes, device-writable
 *    exactly when M_RD is set), in_hdr (1 byte, device-writable), or that
 *    sets unknown flags, is returned with used length 0 and nothing
 *    written or sent to the adapter. Upstream skipped such a chain without
 *    returning it, read the headers in place, and took the buffer's
 *    direction from the flag alone;
 *  - an address not on the list completes with VIRTIO_I2C_MSG_ERR without
 *    an ioctl (as upstream, now counted);
 *  - the used length counts the bytes written: the status, plus the
 *    buffer of a read that succeeded (upstream: always 1);
 *  - FAIL_NEXT is tracked within one notify: the Linux driver queues a
 *    whole transfer before it kicks. Upstream kept it across notifies;
 *  - VIRTIO_I2C_MSG_ERR and VIRTIO_I2C_F_ZERO_LENGTH_REQUEST named as in
 *    the specification and Linux's uapi, which the cross sysroot lacks;
 *  - counters for the DM's exit report.
 */

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#include "virtio.h"
#include "virtio_i2c.h"

#define VIRTIO_ID_I2C_ADAPTER	34

#define VIRTIO_I2C_MSG_OK	0
#define VIRTIO_I2C_MSG_ERR	1

#define VIRTIO_I2C_FLAGS_FAIL_NEXT	(1U << 0)
#define VIRTIO_I2C_FLAGS_M_RD		(1U << 1)

#define VIRTIO_I2C_F_ZERO_LENGTH_REQUEST 0
#define VIRTIO_I2C_HOSTCAPS   ((1ULL << VIRTIO_F_VERSION_1) | \
			       (1ULL << VIRTIO_I2C_F_ZERO_LENGTH_REQUEST))

#define VIRTIO_I2C_RINGSZ	64
#define VIRTIO_I2C_MAXLEN	8192	/* i2c-dev's I2C_RDWR limit per message */

struct virtio_i2c_out_hdr {
	uint16_t addr;      /* client address */
	uint16_t padding;
	uint32_t flags;
};

/*
 * Per-device struct
 */
static struct virtio_i2c {
	struct virtio_base base;	/* first: the backend's handle */
	struct virtio_vq_info vq;
	int fd;
	uint8_t allow[VIRTIO_I2C_ADDRS];
	unsigned long long ok, failed, denied, refused;
} vi2c = { .fd = -1 };

/*
 * One request: its status, or -1 for a malformed chain. *h is the out_hdr
 * once it is known to be one (its flags decide FAIL_NEXT), *used the bytes
 * written for the guest.
 */
static int
virtio_i2c_proc(struct iovec *iov, const uint16_t *flags, int n, int fail_next,
		struct virtio_i2c_out_hdr *h, uint32_t *used)
{
	struct i2c_msg msg = { 0 };
	struct i2c_rdwr_ioctl_data work_queue = { &msg, 1 };
	int rd;

	if (n < 2 || (flags[0] & VRING_DESC_F_WRITE) || iov[0].iov_len != sizeof(*h))
		return -1;
	memcpy(h, iov[0].iov_base, sizeof(*h));	/* once, little-endian as are we */
	rd = (h->flags & VIRTIO_I2C_FLAGS_M_RD) != 0;
	if ((h->flags & ~(VIRTIO_I2C_FLAGS_FAIL_NEXT | VIRTIO_I2C_FLAGS_M_RD)) ||
	    !(flags[n - 1] & VRING_DESC_F_WRITE) || iov[n - 1].iov_len != 1 ||
	    (n == 3 && (iov[1].iov_len == 0 || iov[1].iov_len > VIRTIO_I2C_MAXLEN ||
			!(flags[1] & VRING_DESC_F_WRITE) != !rd))) {
		h->flags = 0;	/* not a request: no FAIL_NEXT either */
		return -1;
	}
	*used = 1;
	/*
	 * From v1.2-cs01 virtio spec:
	 * VIRTIO_I2C_FLAGS_FAIL_NEXT(0) is used to group the requests. For a group requests,
	 * a driver clears this bit on the final request and sets it on the other requests.
	 * If this bit is set and a device fails to process the current request, it needs to
	 * fail the next request instead of attempting to execute it.
	 */
	if (fail_next) {
		vi2c.failed++;
		return VIRTIO_I2C_MSG_ERR;
	}
	/* From v1.2-cs01 virtio spec, 7-bit address is defined as:
	 * -----------------------------------------------------------
	 *  Bits 	|15|14|13|12|11|10|9|8|7 |6 |5 |4 |3 |2 |1 |0|
	 * -------------+--+--+--+--+--+--+-+-+--+--+--+--+--+--+--+-+
	 * 7-bit address|0 |0 |0 |0 |0 |0 |0|0|A6|A5|A4|A3|A2|A1|A0|0|
	 * -------------+--+--+--+--+--+--+-+-+--+--+--+--+--+--+--+-+
	 */
	if ((h->addr & ~0xFEU) || !vi2c.allow[h->addr >> 1]) {
		vi2c.denied++;
		return VIRTIO_I2C_MSG_ERR;
	}
	msg.addr = h->addr >> 1;
	msg.flags = rd ? I2C_M_RD : 0;
	if (n == 3) {
		msg.buf = iov[1].iov_base;
		msg.len = (uint16_t)iov[1].iov_len;
	}
	if (ioctl(vi2c.fd, I2C_RDWR, &work_queue) < 0) {
		vi2c.failed++;
		return VIRTIO_I2C_MSG_ERR;
	}
	vi2c.ok++;
	if (rd)
		*used += msg.len;
	return VIRTIO_I2C_MSG_OK;
}

static void
virtio_i2c_notify(void *base, struct virtio_vq_info *vq)
{
	struct iovec iov[3];
	uint16_t idx, flags[3], before;
	struct virtio_i2c_out_hdr h;
	uint32_t used;
	int n, status, fail_next = 0, any = 0;

	(void)base;
	while (vq_has_descs(vq)) {
		before = vq->last_avail;
		n = vq_getchain(vq, &idx, iov, 3, flags);
		if (n < 1 && vq->last_avail == before)
			break;		/* the ring itself is bad: no chain to return */
		h.flags = 0;
		used = 0;
		status = virtio_i2c_proc(iov, flags, n, fail_next, &h, &used);
		if (status < 0)
			vi2c.refused++;	/* n = -1: over 3 descriptors, or outside RAM */
		else
			*(uint8_t *)iov[n - 1].iov_base = (uint8_t)status;
		fail_next = (h.flags & VIRTIO_I2C_FLAGS_FAIL_NEXT) && status != VIRTIO_I2C_MSG_OK;
		vq_relchain(vq, idx, used);
		any = 1;
	}
	if (any)
		vq_endchains(vq, 0);
}

static struct virtio_ops virtio_i2c_ops = {
	.name = "virtio_i2c", .nvq = 1, .qnotify = virtio_i2c_notify,
};

int
virtio_i2c_parse(const char *opt, int *bus, uint8_t allow[VIRTIO_I2C_ADDRS])
{
	char *t;
	long v;
	int n = 0;

	/*
	 * <bus>:<client_addr>[:<client_addr>]...
	 *
	 * bus (dec): native adapter bus number, e.g. 2 for /dev/i2c-2
	 * client_addr (hex): 7-bit address of a native client device,
	 *	e.g. 0x1C or 1C
	 *
	 * Note: client address can not repeat.
	 */
	memset(allow, 0, VIRTIO_I2C_ADDRS);
	errno = 0;
	v = strtol(opt, &t, 10);
	if (errno != 0 || t == opt || v < 0 || v > 0xFFFF)
		return -EINVAL;
	*bus = (int)v;
	while (*t == ':') {
		opt = t + 1;
		v = strtol(opt, &t, 16);
		if (errno != 0 || t == opt || v < 0x08 || v > 0x77 || allow[v])
			return -EINVAL;
		allow[v] = 1;
		n++;
	}
	return *t == '\0' && n > 0 ? 0 : -EINVAL;
}

int
virtio_i2c_init(struct vmctx *ctx, const struct virtio_where *w, int fd,
		const uint8_t allow[VIRTIO_I2C_ADDRS])
{
	unsigned long funcs;
	int addr, rc;

	if (vi2c.fd >= 0)
		return -EBUSY;		/* one device */
	if (ioctl(fd, I2C_FUNCS, &funcs) < 0)
		return -errno;
	if (!(funcs & I2C_FUNC_I2C))
		return -EOPNOTSUPP;	/* plain i2c-level commands only */
	/* An address a Service VM driver owns is EBUSY: not ours to give. */
	for (addr = 0; addr < VIRTIO_I2C_ADDRS; addr++)
		if (allow[addr] && ioctl(fd, I2C_SLAVE, (unsigned long)addr) < 0)
			return -errno;
	memcpy(vi2c.allow, allow, VIRTIO_I2C_ADDRS);
	vi2c.fd = fd;
	virtio_linkup(&vi2c.base, &virtio_i2c_ops, NULL, ctx, &vi2c.vq);
	vi2c.base.device_caps = VIRTIO_I2C_HOSTCAPS;
	vi2c.vq.qsize = VIRTIO_I2C_RINGSZ;
	rc = virtio_attach(&vi2c.base, VIRTIO_ID_I2C_ADAPTER, w);
	if (rc != 0)
		vi2c.fd = -1;
	return rc;
}

void
virtio_i2c_counts(unsigned long long *ok, unsigned long long *failed,
		  unsigned long long *denied, unsigned long long *refused)
{
	*ok = vi2c.ok;
	*failed = vi2c.failed;
	*denied = vi2c.denied;
	*refused = vi2c.refused;
}

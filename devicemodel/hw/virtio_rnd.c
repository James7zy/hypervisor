/* SPDX-License-Identifier: BSD-2-Clause */
/*-
 * Copyright (c) 2014 Nahanni Systems Inc.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer
 *    in this position and unchanged.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * virtio entropy device emulation.
 *
 * Ported from Project ACRN, devicemodel/hw/pci/virtio/virtio_rnd.c at
 * upstream commit 14d244b99 (VBS-U path). Modified for this project:
 *  - registered through virtio_attach() on whichever transport the arch
 *    links (virtio-mmio or virtio-pci), not as a PCI vdev type;
 *  - the caller opens the entropy source and passes the fd (the DM's is
 *    virtio_rnd_open()'s): upstream opened /dev/random itself;
 *  - requests are served inline in qnotify, which runs on the DM's io_req
 *    loop: no rx thread, mutexes or VBS-K. /dev/urandom does not block
 *    once the kernel's generator is seeded: virtio_rnd_open() waits;
 *  - a chain may have several descriptors, filled with one readv();
 *    upstream took one and passed no flags to vq_getchain;
 *  - the guest is untrusted: a chain with a device-readable descriptor
 *    is returned with used length 0 and nothing written;
 *  - one chain gets at most VIRTIO_RND_MAXBYTES, so a guest cannot hold
 *    the DM's loop in a 2 GB readv per chain; Linux asks 32 to 128 bytes,
 *    and the device may fill less than the buffer (virtio 1.x 5.4.6.2);
 *  - a failed or empty read returns the chain with what was read (maybe
 *    0) instead of vq_retchain(): upstream's thread retried on the next
 *    notify, which a driver waiting on this buffer never sends;
 *  - virtio_rnd_reset() was virtio_reset_dev() plus VBS-K: dropped, the
 *    core resets the base when a backend has no reset;
 *  - counters for the DM's exit report.
 */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/random.h>
#include <linux/virtio_ids.h>

#include "virtio.h"
#include "virtio_rnd.h"

#define VIRTIO_RND_RINGSZ	64
#define VIRTIO_RND_MAXSEG	16	/* descriptors per chain */
#define VIRTIO_RND_MAXBYTES	4096	/* filled per chain */

/*
 * Per-device struct
 */
static struct virtio_rnd {
	struct virtio_base base;	/* first: the backend's handle */
	struct virtio_vq_info vq;
	int fd;
	unsigned long long bytes, refused;
} rnd = { .fd = -1 };

static void
virtio_rnd_notify(void *base, struct virtio_vq_info *vq)
{
	struct iovec iov[VIRTIO_RND_MAXSEG];
	uint16_t flags[VIRTIO_RND_MAXSEG], idx;
	ssize_t len;
	size_t room;
	int i, n, any = 0;

	(void)base;
	while (vq_has_descs(vq)) {
		n = vq_getchain(vq, &idx, iov, VIRTIO_RND_MAXSEG, flags);
		if (n < 1) {
			fprintf(stderr, "%s: fail to getchain!\n", __func__);
			break;
		}
		for (i = 0; i < n && (flags[i] & VRING_DESC_F_WRITE); i++)
			;
		len = 0;
		if (i < n) {
			rnd.refused++;
		} else {
			/* the first VIRTIO_RND_MAXBYTES of the chain */
			for (i = 0, room = VIRTIO_RND_MAXBYTES; i < n && room > 0; i++) {
				if (iov[i].iov_len > room)
					iov[i].iov_len = room;
				room -= iov[i].iov_len;
			}
			if ((len = readv(rnd.fd, iov, i)) < 0)
				len = 0;
		}
		rnd.bytes += (unsigned long long)len;

		/* release this chain and handle more */
		vq_relchain(vq, idx, (uint32_t)len);
		any = 1;
	}
	if (any)
		vq_endchains(vq, 1);
}

static struct virtio_ops virtio_rnd_ops = {
	.name = "virtio_rnd", .nvq = 1, .qnotify = virtio_rnd_notify,
};

/*
 * Before the guest runs, so never on the DM's loop: until this kernel's
 * generator is seeded a read of /dev/urandom takes seconds, then may
 * give weak numbers. Seeded once, it stays so.
 */
int
virtio_rnd_open(void)
{
	char b;
	int fd;

	if (getrandom(&b, 1, GRND_NONBLOCK) < 0) {
		if (errno == EAGAIN)
			fprintf(stderr, "virtio_rnd: waiting for the kernel's random number generator\n");
		if (getrandom(&b, 1, 0) < 0)
			return -errno;		/* EINTR: the DM is told to stop */
	}
	fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	return fd < 0 ? -errno : fd;
}

int
virtio_rnd_init(struct vmctx *ctx, const struct virtio_where *w, int fd)
{
	int rc;

	if (rnd.fd >= 0)
		return -EBUSY;		/* one device */
	rnd.fd = fd;
	virtio_linkup(&rnd.base, &virtio_rnd_ops, NULL, ctx, &rnd.vq);
	rnd.base.device_caps = 1ULL << VIRTIO_F_VERSION_1;
	rnd.vq.qsize = VIRTIO_RND_RINGSZ;
	rc = virtio_attach(&rnd.base, VIRTIO_ID_RNG, w);
	if (rc != 0)
		rnd.fd = -1;
	return rc;
}

void
virtio_rnd_counts(unsigned long long *bytes, unsigned long long *refused)
{
	*bytes = rnd.bytes;
	*refused = rnd.refused;
}

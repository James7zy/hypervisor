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
 * Ported from Project ACRN, devicemodel/hw/pci/virtio/virtio_i2c.c at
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
 *  - requests run on a worker thread of the device's own, one job at a
 *    time: the chains the loop took off the ring together, in order. The
 *    loop reads the headers, writes the status bytes and answers from an
 *    eventfd callback; the worker sends a message from its own bounce
 *    buffer and copies between it and the guest only under `lock` and
 *    while the job is of the device's generation. A reset or a stopped
 *    queue bumps the generation and returns, without waiting for the
 *    adapter: nothing of an older job reaches the adapter after the
 *    message in flight, nor the guest or the used ring. Chains kicked
 *    while a job is out wait on the ring until it is answered (upstream:
 *    one request thread, served inline under a mutex);
 *  - the guest is untrusted: a chain that is not out_hdr (8 bytes,
 *    device-readable), an optional buffer (1-8192 bytes, device-writable
 *    exactly when M_RD is set), in_hdr (1 byte, device-writable), or that
 *    sets unknown flags, is returned with used length 0 and nothing
 *    written or sent to the adapter. Upstream skipped such a chain without
 *    returning it, read the headers in place, and took the buffer's
 *    direction from the flag alone. A chain the ring code refuses (-1:
 *    the device then needs a reset) stops the loop unanswered;
 *  - an address not on the list completes with VIRTIO_I2C_MSG_ERR without
 *    an ioctl (as upstream, now counted);
 *  - the used length counts the bytes written: the status, plus the
 *    buffer of a read that succeeded (upstream: always 1);
 *  - a failed FAIL_NEXT request fails the next one in the next job too
 *    if that one was on the ring before the answer (Linux publishes each
 *    request as it adds it: the loop can take part of a group), else not
 *    (Linux queues the next transfer only once this one is answered, and
 *    a transfer it could queue only in part ends in FAIL_NEXT). Upstream
 *    kept it across notifies, past a reset too;
 *  - VIRTIO_I2C_MSG_ERR and VIRTIO_I2C_F_ZERO_LENGTH_REQUEST named as in
 *    the specification and Linux's uapi, which the cross sysroot lacks;
 *  - counters for the DM's exit report.
 */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#include "dm.h"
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

/* One chain of a job. The loop fills it and reads its header; the worker
 * sets status, used and count. */
struct virtio_i2c_req {
	struct iovec iov[3];
	uint16_t flags[3];
	int n;
	uint16_t idx;
	struct virtio_i2c_out_hdr h;
	int status;			/* -1: a malformed chain */
	uint32_t used;
	unsigned long long *count;	/* ok, failed or denied */
};

/*
 * Per-device struct. todo and done hand a job over and back, under
 * `lock`, as gen's writes (the loop's) and the worker's reads of it.
 * jfail is a failed FAIL_NEXT pending at the job's start, then at its
 * end: the worker's under `lock` while a job is out, else the loop's,
 * as are busy, jgen, njob and job[]. The counters are the loop's,
 * counted as it answers.
 */
static struct virtio_i2c {
	struct virtio_base base;	/* first: the backend's handle */
	struct virtio_vq_info vq;
	int fd;
	int evfd;			/* the worker's "done" to the loop */
	uint8_t allow[VIRTIO_I2C_ADDRS];
	unsigned long long ok, failed, denied, refused;
	pthread_mutex_t lock;
	pthread_cond_t cv;		/* todo set */
	int todo, done, busy;
	unsigned int gen;		/* bumped by a reset or a stop */
	unsigned int jgen;		/* gen when the job went out */
	unsigned int njob;
	int jfail;
	struct virtio_i2c_req job[VIRTIO_I2C_RINGSZ];
} vi2c = { .fd = -1, .evfd = -1, .lock = PTHREAD_MUTEX_INITIALIZER,
	   .cv = PTHREAD_COND_INITIALIZER };
static uint8_t bounce[VIRTIO_I2C_MAXLEN];	/* the worker's */

/*
 * A chain off the ring, on the loop: 0, or -1 for a malformed one. r->h is
 * the out_hdr once it is known to be one (its flags decide FAIL_NEXT).
 */
static int
virtio_i2c_check(struct virtio_i2c_req *r)
{
	const struct iovec *iov = r->iov;
	const uint16_t *flags = r->flags;
	struct virtio_i2c_out_hdr *h = &r->h;
	int n = r->n, rd;

	h->flags = 0;
	r->used = 0;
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
	return 0;
}

/*
 * Copy r's buffer between the guest and the bounce buffer, if it goes
 * that way, under the lock and only while the job is of the device's
 * generation: 0 if it is not, and nothing was copied.
 */
static int
virtio_i2c_copy(const struct virtio_i2c_req *r, int to_guest)
{
	int ok;

	pthread_mutex_lock(&vi2c.lock);
	ok = vi2c.jgen == vi2c.gen;
	if (ok && r->n == 3 && !!(r->h.flags & VIRTIO_I2C_FLAGS_M_RD) == to_guest)
		memcpy(to_guest ? r->iov[1].iov_base : bounce,
		       to_guest ? bounce : r->iov[1].iov_base, r->iov[1].iov_len);
	pthread_mutex_unlock(&vi2c.lock);
	return ok;
}

/*
 * One checked request, on the worker: its status; r->used the bytes
 * written for the guest. One of an older generation sends nothing.
 */
static int
virtio_i2c_proc(struct virtio_i2c_req *r, int fail_next)
{
	const struct virtio_i2c_out_hdr *h = &r->h;
	struct i2c_msg msg = { 0 };
	struct i2c_rdwr_ioctl_data work_queue = { &msg, 1 };
	int rd = (h->flags & VIRTIO_I2C_FLAGS_M_RD) != 0;

	r->used = 1;
	r->count = &vi2c.failed;
	/*
	 * From v1.2-cs01 virtio spec:
	 * VIRTIO_I2C_FLAGS_FAIL_NEXT(0) is used to group the requests. For a group requests,
	 * a driver clears this bit on the final request and sets it on the other requests.
	 * If this bit is set and a device fails to process the current request, it needs to
	 * fail the next request instead of attempting to execute it.
	 */
	if (fail_next)
		return VIRTIO_I2C_MSG_ERR;
	/* From v1.2-cs01 virtio spec, 7-bit address is defined as:
	 * -----------------------------------------------------------
	 *  Bits 	|15|14|13|12|11|10|9|8|7 |6 |5 |4 |3 |2 |1 |0|
	 * -------------+--+--+--+--+--+--+-+-+--+--+--+--+--+--+--+-+
	 * 7-bit address|0 |0 |0 |0 |0 |0 |0|0|A6|A5|A4|A3|A2|A1|A0|0|
	 * -------------+--+--+--+--+--+--+-+-+--+--+--+--+--+--+--+-+
	 */
	if ((h->addr & ~0xFEU) || !vi2c.allow[h->addr >> 1]) {
		r->count = &vi2c.denied;
		return VIRTIO_I2C_MSG_ERR;
	}
	msg.addr = h->addr >> 1;
	msg.flags = rd ? I2C_M_RD : 0;
	if (r->n == 3) {
		msg.buf = bounce;
		msg.len = (uint16_t)r->iov[1].iov_len;
	}
	if (!virtio_i2c_copy(r, 0) || ioctl(vi2c.fd, I2C_RDWR, &work_queue) < 0 ||
	    !virtio_i2c_copy(r, 1))
		return VIRTIO_I2C_MSG_ERR;
	r->count = &vi2c.ok;
	if (rd)
		r->used += msg.len;
	return VIRTIO_I2C_MSG_OK;
}

static void *
virtio_i2c_worker(void *arg)
{
	static const uint64_t one = 1;

	(void)arg;
	pthread_mutex_lock(&vi2c.lock);
	for (;;) {
		while (!vi2c.todo)
			pthread_cond_wait(&vi2c.cv, &vi2c.lock);
		vi2c.todo = 0;

		int fail_next = vi2c.jfail;

		pthread_mutex_unlock(&vi2c.lock);

		for (unsigned int i = 0; i < vi2c.njob; i++) {
			struct virtio_i2c_req *r = &vi2c.job[i];

			if (r->status >= 0)
				r->status = virtio_i2c_proc(r, fail_next);
			fail_next = (r->h.flags & VIRTIO_I2C_FLAGS_FAIL_NEXT) &&
				    r->status != VIRTIO_I2C_MSG_OK;
		}
		pthread_mutex_lock(&vi2c.lock);
		vi2c.jfail = fail_next;
		vi2c.done = 1;
		if (write(vi2c.evfd, &one, sizeof(one)) != (ssize_t)sizeof(one))
			fprintf(stderr, "virtio_i2c: completion eventfd: %s\n", strerror(errno));
	}
	return NULL;
}

/* Take what the ring holds as one job, unless one is out. */
static void
virtio_i2c_notify(void *base, struct virtio_vq_info *vq)
{
	unsigned int n = 0;

	(void)base;
	if (vi2c.busy)
		return;		/* left on the ring: virtio_i2c_complete comes back */
	while (n < VIRTIO_I2C_RINGSZ && vq_has_descs(vq)) {
		struct virtio_i2c_req *r = &vi2c.job[n];

		r->n = vq_getchain(vq, &r->idx, r->iov, 3, r->flags);
		if (r->n < 1)
			break;		/* refused: the device now needs a reset */
		r->status = virtio_i2c_check(r);
		n++;
	}
	if (n == 0)
		return;
	vi2c.busy = 1;
	vi2c.njob = n;
	vi2c.jgen = vi2c.gen;
	pthread_mutex_lock(&vi2c.lock);
	vi2c.todo = 1;
	pthread_cond_broadcast(&vi2c.cv);
	pthread_mutex_unlock(&vi2c.lock);
}

/* The eventfd's callback: answer the job, in order, if it is of this
 * generation, then take up what waited on the ring. */
static void
virtio_i2c_complete(void *arg)
{
	struct virtio_vq_info *vq = &vi2c.vq;
	uint64_t v;
	int done;

	(void)arg;
	if (read(vi2c.evfd, &v, sizeof(v)) < 0 && errno != EAGAIN)
		fprintf(stderr, "virtio_i2c: completion eventfd: %s\n", strerror(errno));
	pthread_mutex_lock(&vi2c.lock);
	done = vi2c.done;
	vi2c.done = 0;
	pthread_mutex_unlock(&vi2c.lock);
	if (!done)
		return;
	vi2c.busy = 0;
	/* checked before the answers: what is on the ring now was queued
	 * before the driver saw them, so belongs to the same transfer */
	vi2c.jfail = vi2c.jgen == vi2c.gen && vi2c.jfail && vq_has_descs(vq);
	if (vi2c.jgen == vi2c.gen) {
		for (unsigned int i = 0; i < vi2c.njob; i++) {
			const struct virtio_i2c_req *r = &vi2c.job[i];

			if (r->status < 0) {
				vi2c.refused++;
			} else {
				*(volatile uint8_t *)r->iov[r->n - 1].iov_base = (uint8_t)r->status;
				(*r->count)++;
			}
			vq_relchain(vq, r->idx, r->used);
		}
		vq_endchains(vq, 0);
	}
	/* as the transports' queue notify */
	if ((vi2c.base.status & VIRTIO_CONFIG_S_DRIVER_OK) && vq->enabled)
		virtio_i2c_notify(&vi2c.base, vq);
}

/*
 * A reset or a stop: a new generation, without waiting for the adapter
 * (one memcpy at most). The job out is answered by nobody; its worker
 * sends no further message of it. A message held by the bus ends with the
 * adapter's timeout; a worker stuck past that holds the job, never the
 * loop, and the process's exit waits for it as for blk's (drain).
 */
static void
virtio_i2c_stop(void)
{
	pthread_mutex_lock(&vi2c.lock);
	vi2c.gen++;
	vi2c.jfail = 0;
	pthread_mutex_unlock(&vi2c.lock);
}

static void
virtio_i2c_reset(void *base)
{
	virtio_i2c_stop();
	virtio_reset_dev(base);
}

static void
virtio_i2c_qstop(void *base, struct virtio_vq_info *vq)
{
	(void)base; (void)vq;
	virtio_i2c_stop();
}

static struct virtio_ops virtio_i2c_ops = {
	.name = "virtio_i2c", .nvq = 1, .qnotify = virtio_i2c_notify,
	.reset = virtio_i2c_reset, .qstop = virtio_i2c_qstop,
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
	pthread_t t;
	sigset_t all, old;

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
	if (rc != 0) {
		vi2c.fd = -1;
		return rc;
	}
	/* As blk's: only now, and a failure here ends the DM (main.c). */
	vi2c.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (vi2c.evfd < 0)
		return -errno;
	if ((rc = dm_add_fd(vi2c.evfd, virtio_i2c_complete, NULL)) != 0)
		return rc;
	dm_enable_fd(vi2c.evfd, 1);
	/* ADR-0040: SIGTERM / SIGINT may reach only the loop's thread, in ppoll. */
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &old);
	rc = pthread_create(&t, NULL, virtio_i2c_worker, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (rc != 0)
		return -rc;
	pthread_detach(t);	/* idle, or harmless, after launch_stop's reset */
	return 0;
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

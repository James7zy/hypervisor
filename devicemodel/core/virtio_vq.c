/* SPDX-License-Identifier: BSD-2-Clause */
/*-
 * Copyright (c) 2013  Chris Torek <torek @ torek net>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Ported from Project ACRN, devicemodel/hw/pci/virtio/virtio.c at
 * upstream commit 14d244b99 (functions _vq_record, vq_getchain,
 * vq_retchain, vq_relchain, vq_endchains). Modified for this project:
 *  - guest memory through paddr_guest2host(base->ctx, ...) instead of the
 *    PCI device's vmctx;
 *  - arm64 memory ordering: ACRN relies on x86 TSO. An acquire after
 *    reading avail->idx, a release before publishing used->idx, and a full
 *    fence (seq_cst) in vq_endchains;
 *  - 64-bit feature words;
 *  - pr_err replaced by fprintf(stderr);
 *  - every guest descriptor is read once into a local copy before it is
 *    checked and used: the guest can rewrite a descriptor at any time, and
 *    upstream re-read `len` after validating the mapping (a guest could
 *    then make the device touch memory past the checked range);
 *  - an indirect descriptor is refused unless INDIRECT_DESC was negotiated,
 *    not merely offered (upstream checks device_caps);
 *  - a chain it refuses (-1) puts the device in NEEDS_RESET (virtio 1.x
 *    2.1.2): upstream's body is vq_parsechain(), vq_getchain() wraps it.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "virtio.h"

/*
 * Helper inline for vq_getchain(): record the i'th "real"
 * descriptor.
 * Return 0 on success and -1 when i is out of range  or mapping
 *        fails.
 */
static inline int
_vq_record(int i, const struct vring_desc *vd, struct vmctx *ctx,
	   struct iovec *iov, int n_iov, uint16_t *flags) {

	void *host_addr;

	if (i >= n_iov)
		return -1;
	host_addr = paddr_guest2host(ctx, vd->addr, vd->len);
	if (!host_addr)
		return -1;
	iov[i].iov_base = host_addr;
	iov[i].iov_len = vd->len;
	if (flags != NULL)
		flags[i] = vd->flags;
	return 0;
}

/* One read of a descriptor the guest may be rewriting, into a copy. Any
 * alignment: virtio 1.x 2.7.5.3 asks none of an indirect table. */
static inline struct vring_desc
_vq_snap(volatile const struct vring_desc *vd)
{
	struct vring_desc d;

	memcpy(&d, (const void *)vd, sizeof(d));
	__asm__ volatile("" : : : "memory");	/* d is the only fetch */
	return d;
}
#define	VQ_MAX_DESCRIPTORS	512	/* see below */

/*
 * Examine the chain of descriptors starting at the "next one" to
 * make sure that they describe a sensible request.  If so, return
 * the number of "real" descriptors that would be needed/used in
 * acting on this request.  This may be smaller than the number of
 * available descriptors, e.g., if there are two available but
 * they are two separate requests, this just returns 1.  Or, it
 * may be larger: if there are indirect descriptors involved,
 * there may only be one descriptor available but it may be an
 * indirect pointing to eight more.  We return 8 in this case,
 * i.e., we do not count the indirect descriptors, only the "real"
 * ones.
 *
 * As we process each descriptor, we copy and adjust it (guest to
 * host address wise) into the given iov[] array (of the given size).
 * A chain longer than iov[] is an error (-1).
 *
 * If you want to verify the WRITE flag on each descriptor, pass a
 * non-NULL "flags" pointer to an array of "uint16_t" of the same size
 * as n_iov and we'll copy each flags field after unwinding any
 * indirects.
 *
 * If some descriptor(s) are invalid, this prints a diagnostic message
 * and returns -1.  If no descriptors are ready now it simply returns 0.
 */
static int
vq_parsechain(struct virtio_vq_info *vq, uint16_t *pidx,
	    struct iovec *iov, int n_iov, uint16_t *flags)
{
	int i;
	unsigned int ndesc, n_indir;
	unsigned int idx, next;

	volatile struct vring_desc *vindir;
	struct vring_desc vdir, vp;
	struct vmctx *ctx;
	struct virtio_base *base;
	const char *name;

	base = vq->base;
	name = base->vops->name;

	/*
	 * Note: it's the responsibility of the guest not to
	 * update vq->avail->idx until all of the descriptors
	 * the guest has written are valid (including all their
	 * next fields and vd_flags).
	 *
	 * Compute (last_avail - idx) in integers mod 2**16.  This is
	 * the number of descriptors the device has made available
	 * since the last time we updated vq->last_avail.
	 */
	idx = vq->last_avail;
	ndesc = (uint16_t)((unsigned int)vq->avail->idx - idx);
	if (ndesc == 0)
		return 0;
	/* arm64: the ring entries and descriptors are read after avail->idx. */
	atomic_thread_fence(memory_order_acquire);
	if (ndesc > vq->qsize) {
		fprintf(stderr, "%s: ndesc (%u) out of range, driver confused?\n",
		    name, ndesc);
		return -1;
	}

	/*
	 * Now count/parse "involved" descriptors starting from
	 * the head of the chain.
	 *
	 * To prevent loops, we could be more complicated and
	 * check whether we're re-visiting a previously visited
	 * index, but we just abort if the count gets excessive.
	 */
	ctx = base->ctx;
	*pidx = next = vq->avail->ring[idx & (vq->qsize - 1)];
	vq->last_avail++;
	for (i = 0; i < VQ_MAX_DESCRIPTORS; next = vdir.next) {
		if (next >= vq->qsize) {
			fprintf(stderr, "%s: descriptor index %u out of range, "
			    "driver confused?\n", name, next);
			return -1;
		}
		vdir = _vq_snap(&vq->desc[next]);
		if ((vdir.flags & VRING_DESC_F_INDIRECT) == 0) {
			if (_vq_record(i, &vdir, ctx, iov, n_iov, flags)) {
				fprintf(stderr, "%s: mapping to host failed\n", name);
				return -1;
			}
			i++;
		} else if ((base->negotiated_caps &
		    (1ULL << VIRTIO_RING_F_INDIRECT_DESC)) == 0) {
			fprintf(stderr, "%s: descriptor has forbidden INDIRECT flag, "
			    "driver confused?\n", name);
			return -1;
		} else {
			n_indir = vdir.len / 16;
			if ((vdir.len & 0xf) || n_indir == 0) {
				fprintf(stderr, "%s: invalid indir len 0x%x, "
				    "driver confused?\n", name, (unsigned int)vdir.len);
				return -1;
			}
			vindir = paddr_guest2host(ctx, vdir.addr, vdir.len);

			if (!vindir) {
				fprintf(stderr, "%s cannot get host memory\n", name);
				return -1;
			}
			/*
			 * Indirects start at the 0th, then follow
			 * their own embedded "next"s until those run
			 * out.  Each one's indirect flag must be off
			 * (we don't really have to check, could just
			 * ignore errors...).
			 */
			next = 0;
			for (;;) {
				vp = _vq_snap(&vindir[next]);
				if (vp.flags & VRING_DESC_F_INDIRECT) {
					fprintf(stderr, "%s: indirect desc has INDIR flag,"
					    " driver confused?\n", name);
					return -1;
				}
				if (_vq_record(i, &vp, ctx, iov, n_iov, flags)) {
					fprintf(stderr, "%s: mapping to host failed\n", name);
					return -1;
				}
				if (++i > VQ_MAX_DESCRIPTORS)
					goto loopy;
				if ((vp.flags & VRING_DESC_F_NEXT) == 0)
					break;
				next = vp.next;
				if (next >= n_indir) {
					fprintf(stderr, "%s: invalid next %u > %u, "
					    "driver confused?\n", name, next, n_indir);
					return -1;
				}
			}
		}
		if ((vdir.flags & VRING_DESC_F_NEXT) == 0)
			return i;
	}
loopy:
	fprintf(stderr, "%s: descriptor loop? count > %d - driver confused?\n",
	    name, i);
	return -1;
}

/*
 * vq_parsechain(), and a refused chain puts the device in NEEDS_RESET.
 * shortcut: a chain longer than the caller's iov[] (n_iov) is refused
 * too, so it also needs a reset -- the devices' arrays cover what Linux
 * posts (blk announces seg_max); give a device a bigger array if a real
 * driver posts longer chains.
 */
int
vq_getchain(struct virtio_vq_info *vq, uint16_t *pidx,
	    struct iovec *iov, int n_iov, uint16_t *flags)
{
	int n = vq_parsechain(vq, pidx, iov, n_iov, flags);

	if (n != 0)
		vq->taken++;		/* bounded in vq_has_descs */
	if (n < 0)
		virtio_needs_reset(vq->base);
	return n;
}

/*
 * Return the currently-first request chain back to the available queue.
 *
 * (This chain is the one you handled when you called vq_getchain()
 * and used its positive return value.)
 */
void
vq_retchain(struct virtio_vq_info *vq)
{
	vq->last_avail--;
}

/*
 * Return specified request chain to the guest, setting its I/O length
 * to the provided value.
 *
 * (This chain is the one you handled when you called vq_getchain()
 * and used its positive return value.)
 */
void
vq_relchain(struct virtio_vq_info *vq, uint16_t idx, uint32_t iolen)
{
	uint16_t uidx, mask;
	volatile struct vring_used *vuh;
	volatile struct vring_used_elem *vue;

	/*
	 * Notes:
	 *  - mask is N-1 where N is a power of 2 so computes x % N
	 *  - vuh points to the "used" data shared with guest
	 *  - vue points to the "used" ring entry we want to update
	 *
	 * (I apologize for the two fields named idx; the
	 * virtio spec calls the one that vue points to, "id"...)
	 */
	/* a stopped queue's rings may be the driver's again (virtio_vq_disable) */
	if (!vq_ring_ready(vq))
		return;
	mask = vq->qsize - 1;
	vuh = vq->used;

	uidx = vuh->idx;
	vue = &vuh->ring[uidx++ & mask];
	vue->id = idx;
	vue->len = iolen;
	/* arm64: the element must be visible before the index that publishes it. */
	atomic_thread_fence(memory_order_release);
	vuh->idx = uidx;
}

/*
 * Driver has finished processing "available" chains and calling
 * vq_relchain on each one.  If driver used all the available
 * chains, used_all should be set.
 *
 * If the "used" index moved we may need to inform the guest, i.e.,
 * deliver an interrupt.  Even if the used index did NOT move we
 * may need to deliver an interrupt, if the avail ring is empty and
 * we are supposed to interrupt on empty.
 *
 * Note that used_all_avail is provided by the caller because it's
 * a snapshot of the ring state when he decided to finish interrupt
 * processing -- it's possible that descriptors became available after
 * that point.  (It's also typically a constant 1/True as well.)
 */
void
vq_endchains(struct virtio_vq_info *vq, int used_all_avail)
{
	struct virtio_base *base;
	uint16_t event_idx, new_idx, old_idx;
	int intr;

	if (!vq || !vq_ring_ready(vq))
		return;

	/*
	 * Interrupt generation: if we're using EVENT_IDX,
	 * interrupt if we've crossed the event threshold.
	 * Otherwise interrupt is generated if we added "used" entries,
	 * but suppressed by VRING_AVAIL_F_NO_INTERRUPT.
	 *
	 * In any case, though, if NOTIFY_ON_EMPTY is set and the
	 * entire avail was processed, we need to interrupt always.
	 */

	atomic_thread_fence(memory_order_seq_cst);

	base = vq->base;
	old_idx = vq->save_used;
	vq->save_used = new_idx = vq->used->idx;
	if (used_all_avail &&
	    (base->negotiated_caps & (1ULL << VIRTIO_F_NOTIFY_ON_EMPTY)))
		intr = 1;
	else if (base->negotiated_caps & (1ULL << VIRTIO_RING_F_EVENT_IDX)) {
		event_idx = VQ_USED_EVENT_IDX(vq);
		/*
		 * This calculation is per docs and the kernel
		 * (see src/sys/dev/virtio/virtio_ring.h).
		 */
		intr = (uint16_t)(new_idx - event_idx - 1) <
			(uint16_t)(new_idx - old_idx);
	} else {
		intr = new_idx != old_idx &&
		    !(vq->avail->flags & VRING_AVAIL_F_NO_INTERRUPT);
	}
	if (intr)
		vq_interrupt(base, vq);
}

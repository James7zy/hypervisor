/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-blk backend (virtio 1.x 5.2), one queue, a regular file,
 * synchronous preadv / pwritev / fdatasync. Not ACRN's block_if: its
 * worker threads and completion queue wait for a multi-threaded DM.
 * ponytail: synchronous I/O in the DM's one thread. On arm64 the queue's
 * notify is an ioeventfd, so the vCPU goes on while the DM reads or
 * writes; on x86 (virtio-pci, no eventfds for it) a request's file time
 * is still the time its vCPU waits on the io_req. Move to a
 * block_if-style worker when throughput or a slow backing store makes
 * that matter. One thread also means a guest reset never races a request
 * in flight. */
#define _GNU_SOURCE             /* preadv, pwritev */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_ids.h>
#include "virtio.h"
#include "virtio_block.h"

#define VTBLK_RINGSZ  64
#define VTBLK_SEG_MAX 32                    /* data segments per request */
#define VTBLK_MAXIOV  (VTBLK_SEG_MAX + 2)   /* plus header and status */
#define VTBLK_SECTOR  512U
#define VTBLK_ID      "hyper-vblk"

static struct vtblk {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[1];
    int fd;
    uint64_t sectors;
    uint8_t config[16];          /* capacity (le64), size_max (le32), seg_max (le32) */
    unsigned long long reads, writes, flushes, errors;
} blk = { .fd = -1 };

static size_t total_len(const struct iovec *iov, int n)
{
    size_t t = 0;

    for (int i = 0; i < n; i++)
        t += iov[i].iov_len;     /* each <= 4 GB, at most 32 of them */
    return t;
}

/* All data segments the device may write (IN, GET_ID) or only read (OUT). */
static int all_dir(const uint16_t *flags, int n, int writable)
{
    for (int i = 0; i < n; i++)
        if (!!(flags[i] & VRING_DESC_F_WRITE) != writable)
            return 0;
    return 1;
}

/* One request: iov[0] the header, iov[1..n-2] data, iov[n-1] the status
 * (checked by the caller). Returns the status; *wrote gets the data bytes
 * written into the guest. */
static uint8_t do_request(struct iovec *iov, const uint16_t *flags, int n, uint32_t *wrote)
{
    struct virtio_blk_outhdr h;     /* a copy: the guest may rewrite its own */
    struct iovec *data = iov + 1;
    int nd = n - 2;

    *wrote = 0;
    if ((flags[0] & VRING_DESC_F_WRITE) || iov[0].iov_len < sizeof(h))
        return VIRTIO_BLK_S_IOERR;
    memcpy(&h, iov[0].iov_base, sizeof(h));     /* little-endian, as are we */

    switch (h.type) {
    case VIRTIO_BLK_T_IN:
    case VIRTIO_BLK_T_OUT: {
        int in = h.type == VIRTIO_BLK_T_IN;
        size_t len = total_len(data, nd);
        uint64_t nsec = len / VTBLK_SECTOR;

        if (!all_dir(flags + 1, nd, in) || len % VTBLK_SECTOR != 0 ||
            h.sector > blk.sectors || nsec > blk.sectors - h.sector)
            return VIRTIO_BLK_S_IOERR;          /* never past the file's end */
        if (len == 0)
            return VIRTIO_BLK_S_OK;
        off_t off = (off_t)(h.sector * VTBLK_SECTOR);
        ssize_t r = in ? preadv(blk.fd, data, nd, off) : pwritev(blk.fd, data, nd, off);
        if (r != (ssize_t)len)
            return VIRTIO_BLK_S_IOERR;          /* a partial write stays in the file */
        if (in) {
            *wrote = (uint32_t)len;
            blk.reads++;
        } else {
            blk.writes++;
        }
        return VIRTIO_BLK_S_OK;
    }
    case VIRTIO_BLK_T_FLUSH:                    /* sector and data ignored */
        if (fdatasync(blk.fd) != 0)
            return VIRTIO_BLK_S_IOERR;
        blk.flushes++;
        return VIRTIO_BLK_S_OK;
    case VIRTIO_BLK_T_GET_ID: {
        char id[VIRTIO_BLK_ID_BYTES] = VTBLK_ID;    /* NUL-padded */
        size_t left = sizeof(id);

        if (nd == 0 || !all_dir(flags + 1, nd, 1))
            return VIRTIO_BLK_S_IOERR;          /* somewhere to put it */
        for (int i = 0; i < nd && left > 0; i++) {
            size_t k = data[i].iov_len < left ? data[i].iov_len : left;

            memcpy(data[i].iov_base, id + (sizeof(id) - left), k);
            left -= k;
        }
        *wrote = (uint32_t)(sizeof(id) - left);
        return VIRTIO_BLK_S_OK;
    }
    default:
        return VIRTIO_BLK_S_UNSUPP;
    }
}

static void blk_qnotify(void *dev, struct virtio_vq_info *vq)
{
    struct iovec iov[VTBLK_MAXIOV];
    uint16_t flags[VTBLK_MAXIOV], idx;
    int n, any = 0;

    (void)dev;
    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTBLK_MAXIOV, flags);
        if (n < 0) {
            /* Already taken off the ring; nothing to answer (vq_getchain
             * logged why). */
            blk.errors++;
            break;
        }
        if (n == 0)
            break;
        /* The status: the last segment, exactly one writable byte. */
        if (n < 2 || !(flags[n - 1] & VRING_DESC_F_WRITE) || iov[n - 1].iov_len != 1) {
            blk.errors++;
            vq_relchain(vq, idx, 0);
            any = 1;
            continue;
        }
        uint32_t wrote;
        uint8_t st = do_request(iov, flags, n, &wrote);

        if (st != VIRTIO_BLK_S_OK)
            blk.errors++;
        *(volatile uint8_t *)iov[n - 1].iov_base = st;
        vq_relchain(vq, idx, wrote + 1);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

static int blk_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    (void)dev;
    *val = 0;
    memcpy(val, blk.config + offset, (size_t)size);     /* bounded by the transport */
    return 0;
}

static int blk_cfgwrite(void *dev, int offset, int size, uint32_t val)
{
    (void)dev; (void)offset; (void)size; (void)val;
    return 0;                   /* nothing writable: no CONFIG_WCE */
}

static struct virtio_ops blk_ops = {
    .name = "virtio-blk", .nvq = 1, .cfgsize = sizeof(blk.config),
    .qnotify = blk_qnotify, .cfgread = blk_cfgread, .cfgwrite = blk_cfgwrite,
};

int virtio_block_init(struct vmctx *ctx, const struct virtio_where *w, const char *path)
{
    struct stat st;
    uint32_t seg_max = VTBLK_SEG_MAX;
    int rc;

    if (blk.fd >= 0)
        return -EBUSY;          /* one disk */
    blk.fd = open(path, O_RDWR | O_CLOEXEC);
    if (blk.fd < 0)
        return -errno;
    if (fstat(blk.fd, &st) != 0)
        rc = -errno;
    else if (!S_ISREG(st.st_mode) || st.st_size == 0 || st.st_size % VTBLK_SECTOR != 0)
        rc = -EINVAL;
    else
        rc = 0;
    if (rc != 0) {
        close(blk.fd);
        blk.fd = -1;
        return rc;
    }
    blk.sectors = (uint64_t)st.st_size / VTBLK_SECTOR;
    memcpy(blk.config, &blk.sectors, 8);        /* capacity, little-endian */
    memcpy(blk.config + 12, &seg_max, 4);       /* size_max (8..11) stays 0 */
    virtio_linkup(&blk.base, &blk_ops, NULL, ctx, blk.vq);
    blk.base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_BLK_F_FLUSH) |
                           (1ULL << VIRTIO_BLK_F_SEG_MAX);
    blk.vq[0].qsize = VTBLK_RINGSZ;
    rc = virtio_attach(&blk.base, VIRTIO_ID_BLOCK, w);
    if (rc != 0) {
        close(blk.fd);
        blk.fd = -1;
    }
    return rc;
}

void virtio_block_counts(unsigned long long *rd, unsigned long long *wr,
                         unsigned long long *flush, unsigned long long *err)
{
    *rd = blk.reads;
    *wr = blk.writes;
    *flush = blk.flushes;
    *err = blk.errors;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-blk backend (virtio 1.x 5.2), one queue, a regular file. As in
 * ACRN's block_if, the notify only takes the chains off the ring: a worker
 * thread runs preadv / pwritev / fdatasync and writes the status byte, and
 * the DM's loop answers them on the used ring from an eventfd callback.
 * The vq is touched only on the loop's thread; the worker sees a request's
 * iovecs and the file. A reset or a stopped queue takes back what the
 * worker has not started, waits for the one it runs and drops what it
 * finished: the guest's RAM may be unmapped right after a reset, its
 * rings and buffers reused after a stop.
 * shortcut: one worker, FIFO (a flush follows every earlier write without
 * a barrier), where ACRN runs 8; go to several workers with flush
 * barriers when one disk's throughput or a slow backing store needs it. */
#define _GNU_SOURCE             /* preadv, pwritev */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_ids.h>
#include "dm.h"
#include "virtio.h"
#include "virtio_block.h"

#define VTBLK_RINGSZ  64
#define VTBLK_SEG_MAX 32                    /* data segments per request */
#define VTBLK_MAXIOV  (VTBLK_SEG_MAX + 2)   /* plus header and status */
#define VTBLK_SECTOR  512U
#define VTBLK_ID      "hyper-vblk"

/* One chain taken off the ring: what the worker runs and the loop answers. */
struct vtblk_req {
    struct iovec iov[VTBLK_MAXIOV];
    uint16_t flags[VTBLK_MAXIOV];
    int n;
    uint16_t idx;
    uint8_t st;
    uint32_t wrote;
};

/* slot[] is a FIFO: [get, run) done and not yet answered, [run, put) for
 * the worker. put and get move only on the loop's thread, run only on the
 * worker's, under `lock`. A driver keeps at most qsize <= VTBLK_RINGSZ
 * chains out, so the slots never run out but for a broken one. Counters:
 * reads, writes and flushes are written by whoever runs do_request (the
 * worker, or the loop once the worker is idle) and read after a reset's
 * drain; errors only on the loop's thread. */
static struct vtblk {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[1];
    int fd;
    int evfd;                    /* the worker's "done" to the loop */
    uint64_t sectors;
    uint8_t config[16];          /* capacity (le64), size_max (le32), seg_max (le32) */
    unsigned long long reads, writes, flushes, errors;
    pthread_mutex_t lock;
    pthread_cond_t cv;           /* run or put moved */
    unsigned int put, run, get;
    unsigned int busy;           /* the worker runs slot[run] */
    struct vtblk_req slot[VTBLK_RINGSZ];
} blk = { .fd = -1, .evfd = -1, .lock = PTHREAD_MUTEX_INITIALIZER,
          .cv = PTHREAD_COND_INITIALIZER };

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

/* Run one request where the caller is, status byte included. */
static void serve(struct vtblk_req *r)
{
    r->st = do_request(r->iov, r->flags, r->n, &r->wrote);
    *(volatile uint8_t *)r->iov[r->n - 1].iov_base = r->st;
}

/* Answer a served request on the used ring (loop thread). */
static void answer(struct virtio_vq_info *vq, const struct vtblk_req *r)
{
    if (r->st != VIRTIO_BLK_S_OK)
        blk.errors++;
    vq_relchain(vq, r->idx, r->wrote + 1);
}

static void wait_idle(void)
{
    pthread_mutex_lock(&blk.lock);
    while (blk.run != blk.put)
        pthread_cond_wait(&blk.cv, &blk.lock);
    pthread_mutex_unlock(&blk.lock);
}

static void *blk_worker(void *arg)
{
    static const uint64_t one = 1;

    (void)arg;
    pthread_mutex_lock(&blk.lock);
    for (;;) {
        while (blk.run == blk.put)
            pthread_cond_wait(&blk.cv, &blk.lock);
        struct vtblk_req *r = &blk.slot[blk.run % VTBLK_RINGSZ];

        blk.busy = 1;
        pthread_mutex_unlock(&blk.lock);
        serve(r);
        pthread_mutex_lock(&blk.lock);
        blk.busy = 0;
        blk.run++;
        pthread_cond_broadcast(&blk.cv);
        if (write(blk.evfd, &one, sizeof(one)) != (ssize_t)sizeof(one))
            fprintf(stderr, "virtio-blk: completion eventfd: %s\n", strerror(errno));
    }
    return NULL;
}

/* The eventfd's callback: answer what the worker finished. */
static void blk_complete(void *arg)
{
    struct virtio_vq_info *vq = &blk.vq[0];
    unsigned int run;
    uint64_t v;
    int any = 0;

    (void)arg;
    /* Read before looking at run: a later completion's write then calls
     * us again instead of being lost. Empty after a reset: EAGAIN. */
    if (read(blk.evfd, &v, sizeof(v)) < 0 && errno != EAGAIN)
        fprintf(stderr, "virtio-blk: completion eventfd: %s\n", strerror(errno));
    pthread_mutex_lock(&blk.lock);
    run = blk.run;
    pthread_mutex_unlock(&blk.lock);
    for (; blk.get != run; blk.get++) {
        answer(vq, &blk.slot[blk.get % VTBLK_RINGSZ]);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

static void blk_qnotify(void *dev, struct virtio_vq_info *vq)
{
    struct vtblk_req spare;
    int n, any = 0;

    (void)dev;
    while (vq_has_descs(vq)) {
        int full = blk.put - blk.get == VTBLK_RINGSZ;
        struct vtblk_req *r = full ? &spare : &blk.slot[blk.put % VTBLK_RINGSZ];

        n = vq_getchain(vq, &r->idx, r->iov, VTBLK_MAXIOV, r->flags);
        if (n < 0) {
            /* Already taken off the ring; nothing to answer (vq_getchain
             * logged why and put the device in NEEDS_RESET). */
            blk.errors++;
            break;
        }
        if (n == 0)
            break;
        /* The status: the last segment, exactly one writable byte.
         * Answered here, maybe ahead of requests in flight (virtio allows
         * any completion order). */
        if (n < 2 || !(r->flags[n - 1] & VRING_DESC_F_WRITE) || r->iov[n - 1].iov_len != 1) {
            blk.errors++;
            vq_relchain(vq, r->idx, 0);
            any = 1;
            continue;
        }
        r->n = n;
        if (full) {
            /* More chains out than the ring holds: a broken driver. Never
             * dropped: run here once the worker's are done and answered,
             * so in order. */
            fprintf(stderr, "virtio-blk: %u requests in flight, one run synchronously\n",
                    blk.put - blk.get);
            blk.errors++;
            wait_idle();
            blk_complete(NULL);
            serve(r);
            answer(vq, r);
            any = 1;
            continue;
        }
        pthread_mutex_lock(&blk.lock);
        blk.put++;
        pthread_cond_broadcast(&blk.cv);
        pthread_mutex_unlock(&blk.lock);
    }
    if (any)
        vq_endchains(vq, 1);
}

/* A reset or a stop: take back what the worker has not started, wait for
 * the one it runs, drop what it finished -- none of them is answered.
 * shortcut: a backing file that does not return holds the DM's loop here
 * (and in blk_qnotify's full path, which waits for every request); cancel
 * or time out the request, with NEEDS_RESET, once a backing store that can
 * stall (NFS, a failing disk) is used. */
static void drain(void)
{
    pthread_mutex_lock(&blk.lock);
    blk.put = blk.run + blk.busy;
    while (blk.run != blk.put)
        pthread_cond_wait(&blk.cv, &blk.lock);
    pthread_mutex_unlock(&blk.lock);
    blk.get = blk.put;
}

/* Nothing may touch the guest after this returns (launch_stop clears and
 * unmaps its RAM next). */
static void blk_reset(void *dev)
{
    drain();
    virtio_reset_dev(dev);
}

static void blk_qstop(void *dev, struct virtio_vq_info *vq)
{
    (void)dev; (void)vq;
    drain();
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
    .reset = blk_reset, .qnotify = blk_qnotify, .cfgread = blk_cfgread, .cfgwrite = blk_cfgwrite,
    .qstop = blk_qstop,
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
                           (1ULL << VIRTIO_BLK_F_SEG_MAX) | VQ_RING_FEATURES;
    blk.vq[0].qsize = VTBLK_RINGSZ;
    rc = virtio_attach(&blk.base, VIRTIO_ID_BLOCK, w);
    if (rc != 0) {
        close(blk.fd);
        blk.fd = -1;
        return rc;
    }
    /* Only now: the loop has no way to drop a source again. A failure
     * here ends the DM (main.c), so nothing is unwound. */
    pthread_t t;
    sigset_t all, old;

    blk.evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (blk.evfd < 0)
        return -errno;
    if ((rc = dm_add_fd(blk.evfd, blk_complete, NULL)) != 0)
        return rc;
    dm_enable_fd(blk.evfd, 1);
    /* ADR-0040: SIGTERM / SIGINT may reach only the loop's thread, in ppoll. */
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    rc = pthread_create(&t, NULL, blk_worker, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != 0)
        return -rc;
    /* detached: every exit path resets the devices first (launch_stop),
     * which leaves the worker idle */
    pthread_detach(t);
    return 0;
}

void virtio_block_counts(unsigned long long *rd, unsigned long long *wr,
                         unsigned long long *flush, unsigned long long *err)
{
    *rd = blk.reads;
    *wr = blk.writes;
    *flush = blk.flushes;
    *err = blk.errors;
}

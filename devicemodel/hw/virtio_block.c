/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-blk backend (virtio 1.x 5.2), one queue, a regular file; two
 * disks share nothing. As in ACRN's block_if, the notify only takes the
 * chains off the ring: the disk's worker thread runs preadv / pwritev /
 * fdatasync, and the DM's loop writes the status byte and answers
 * on the used ring from an eventfd callback.
 * The vq is touched only on the loop's thread. The worker does its I/O on
 * its own bounce buffer, a chunk at a time, and copies a chunk between it
 * and the guest only under `lock` and while the request is of the
 * device's generation. A reset or a stopped queue bumps the generation,
 * takes back what the worker has not started and returns: it waits for
 * one memcpy at most, never for the file. The guest's RAM may be unmapped
 * right after a reset, its rings and buffers reused after a stop; a
 * request of an older generation reaches neither, nor the used ring. A
 * write cut by a reset may be in the file in part, as at a power cut.
 * shortcut: one worker a disk, FIFO (a flush follows every earlier write
 * without a barrier), where ACRN runs 8; go to several workers with flush
 * barriers when one disk's throughput or a slow backing store needs it. */
#define _GNU_SOURCE             /* preadv, pwritev */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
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
#define VTBLK_CHUNK   (256U * 1024U)          /* the worker's bounce buffer */

/* One chain taken off the ring: what the worker runs and the loop answers.
 * The loop fills it before `put` moves past it; the worker reads the
 * guest's buffers only through guest_copy(). */
struct vtblk_req {
    struct iovec iov[VTBLK_MAXIOV];
    uint16_t flags[VTBLK_MAXIOV];
    int n;
    uint16_t idx;
    uint8_t st;
    uint32_t wrote;
    unsigned int gen;                   /* the disk's gen when it was queued */
    struct virtio_blk_outhdr h;         /* a copy: the guest may rewrite its own */
    unsigned long long *count;          /* reads, writes or flushes, if OK */
};

/* slot[] is a FIFO: [get, run) done and not yet answered, [run, put) for
 * the worker. put, get and gen move only on the loop's thread, run only
 * on the worker's, under `lock` (get alone without it: only the loop
 * reads it). A driver keeps at most qsize <= VTBLK_RINGSZ chains out, but
 * a request of an older generation may still hold a slot: when they are
 * all taken the chains wait on the ring (`stalled`) until one frees. The
 * counters are the loop's, counted as it answers. */
static struct vtblk {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[1];
    int fd;
    int evfd;                    /* the worker's "done" to the loop */
    uint64_t sectors;
    uint8_t config[16];          /* capacity (le64), size_max (le32), seg_max (le32) */
    unsigned long long reads, writes, flushes, errors;
    pthread_mutex_t lock;
    pthread_cond_t cv;           /* put moved */
    unsigned int put, run, get;
    unsigned int busy;           /* the worker runs slot[run] */
    unsigned int gen;            /* bumped by a reset or a stop */
    int stalled;                 /* chains left on the ring, the slots taken */
    struct vtblk_req slot[VTBLK_RINGSZ];
    uint8_t bounce[VTBLK_CHUNK]; /* the worker's */
} disks[VIRTIO_BLOCK_MAX];
static unsigned int ndisks;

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

/* Copy len bytes between the bounce buffer and r's data from byte pos,
 * to the guest or from it, under the lock and only while r is of the
 * device's generation: 0 if it is not, and nothing was copied. */
static int guest_copy(struct vtblk *d, const struct vtblk_req *r, size_t pos, size_t len,
                      int to_guest)
{
    const struct iovec *v = r->iov + 1;
    uint8_t *b = d->bounce;
    int ok;

    pthread_mutex_lock(&d->lock);
    ok = r->gen == d->gen;
    for (; ok && len > 0; v++) {     /* the caller keeps pos + len within the data */
        if (pos >= v->iov_len) {
            pos -= v->iov_len;
            continue;
        }
        size_t k = v->iov_len - pos < len ? v->iov_len - pos : len;
        uint8_t *g = (uint8_t *)v->iov_base + pos;

        memcpy(to_guest ? g : b, to_guest ? b : g, k);
        b += k;
        len -= k;
        pos = 0;
    }
    pthread_mutex_unlock(&d->lock);
    return ok;
}

/* One request on the worker: iov[0] the header (h its copy), iov[1..n-2]
 * data, iov[n-1] the status (checked by the loop). Returns the status;
 * r->wrote gets the data bytes written into the guest. A request whose
 * generation went by stops at its next chunk; what it returns is dropped. */
static uint8_t do_request(struct vtblk *d, struct vtblk_req *r)
{
    const struct iovec *data = r->iov + 1;
    const uint16_t *flags = r->flags;
    int nd = r->n - 2;

    r->wrote = 0;
    r->count = NULL;
    if ((flags[0] & VRING_DESC_F_WRITE) || r->iov[0].iov_len < sizeof(r->h))
        return VIRTIO_BLK_S_IOERR;

    switch (r->h.type) {
    case VIRTIO_BLK_T_IN:
    case VIRTIO_BLK_T_OUT: {
        int in = r->h.type == VIRTIO_BLK_T_IN;
        size_t len = total_len(data, nd), k;
        uint64_t nsec = len / VTBLK_SECTOR;

        if (!all_dir(flags + 1, nd, in) || len % VTBLK_SECTOR != 0 ||
            r->h.sector > d->sectors || nsec > d->sectors - r->h.sector)
            return VIRTIO_BLK_S_IOERR;          /* never past the file's end */
        if (len == 0)
            return VIRTIO_BLK_S_OK;
        off_t off = (off_t)(r->h.sector * VTBLK_SECTOR);
        for (size_t pos = 0; pos < len; pos += k) {
            struct iovec b = { d->bounce, len - pos < VTBLK_CHUNK ? len - pos : VTBLK_CHUNK };

            k = b.iov_len;
            if (!in && !guest_copy(d, r, pos, k, 0))
                return VIRTIO_BLK_S_IOERR;      /* reset: no later chunk goes out */
            ssize_t got = in ? preadv(d->fd, &b, 1, off + (off_t)pos)
                             : pwritev(d->fd, &b, 1, off + (off_t)pos);
            if (got != (ssize_t)k)
                return VIRTIO_BLK_S_IOERR;      /* a partial write stays in the file */
            if (in && !guest_copy(d, r, pos, k, 1))
                return VIRTIO_BLK_S_IOERR;      /* a read reaches the guest whole-chunk only */
        }
        if (in)
            r->wrote = (uint32_t)len;
        r->count = in ? &d->reads : &d->writes;
        return VIRTIO_BLK_S_OK;
    }
    case VIRTIO_BLK_T_FLUSH:                    /* sector and data ignored */
        if (fdatasync(d->fd) != 0)
            return VIRTIO_BLK_S_IOERR;
        r->count = &d->flushes;
        return VIRTIO_BLK_S_OK;
    case VIRTIO_BLK_T_GET_ID: {
        char id[VIRTIO_BLK_ID_BYTES] = VTBLK_ID;    /* NUL-padded */
        size_t k = total_len(data, nd);

        if (d != disks)
            id[sizeof(VTBLK_ID) - 1] = (char)('0' + (d - disks));   /* "hyper-vblk1" */
        if (nd == 0 || !all_dir(flags + 1, nd, 1))
            return VIRTIO_BLK_S_IOERR;          /* somewhere to put it */
        k = k < sizeof(id) ? k : sizeof(id);
        memcpy(d->bounce, id, k);
        if (!guest_copy(d, r, 0, k, 1))
            return VIRTIO_BLK_S_IOERR;
        r->wrote = (uint32_t)k;
        return VIRTIO_BLK_S_OK;
    }
    default:
        return VIRTIO_BLK_S_UNSUPP;
    }
}

/* Answer a served request (loop thread): its status byte, its count, the
 * used ring. */
static void answer(struct vtblk *d, struct virtio_vq_info *vq, const struct vtblk_req *r)
{
    *(volatile uint8_t *)r->iov[r->n - 1].iov_base = r->st;
    if (r->st != VIRTIO_BLK_S_OK)
        d->errors++;
    else if (r->count != NULL)
        (*r->count)++;
    vq_relchain(vq, r->idx, r->wrote + 1);
}

static void *blk_worker(void *arg)
{
    static const uint64_t one = 1;
    struct vtblk *d = arg;

    pthread_mutex_lock(&d->lock);
    for (;;) {
        while (d->run == d->put)
            pthread_cond_wait(&d->cv, &d->lock);
        struct vtblk_req *r = &d->slot[d->run % VTBLK_RINGSZ];

        d->busy = 1;
        pthread_mutex_unlock(&d->lock);
        r->st = do_request(d, r);
        pthread_mutex_lock(&d->lock);
        d->busy = 0;
        d->run++;
        if (write(d->evfd, &one, sizeof(one)) != (ssize_t)sizeof(one))
            fprintf(stderr, "virtio-blk: completion eventfd: %s\n", strerror(errno));
    }
    return NULL;
}

static void blk_qnotify(void *dev, struct virtio_vq_info *vq);

/* The eventfd's callback: answer what the worker finished, of this
 * generation, and take up the chains left for want of a slot. */
static void blk_complete(void *arg)
{
    struct vtblk *d = arg;
    struct virtio_vq_info *vq = &d->vq[0];
    unsigned int run;
    uint64_t v;
    int any = 0;

    /* Read before looking at run: a later completion's write then calls
     * us again instead of being lost. Empty after a reset: EAGAIN. */
    if (read(d->evfd, &v, sizeof(v)) < 0 && errno != EAGAIN)
        fprintf(stderr, "virtio-blk: completion eventfd: %s\n", strerror(errno));
    pthread_mutex_lock(&d->lock);
    run = d->run;
    pthread_mutex_unlock(&d->lock);
    for (; d->get != run; d->get++) {
        const struct vtblk_req *r = &d->slot[d->get % VTBLK_RINGSZ];

        if (r->gen == d->gen) {
            answer(d, vq, r);
            any = 1;
        }
    }
    if (any)
        vq_endchains(vq, 1);
    /* as the transports' queue notify */
    if (d->stalled && (d->base.status & VIRTIO_CONFIG_S_DRIVER_OK) && vq->enabled) {
        d->stalled = 0;
        blk_qnotify(&d->base, vq);
    }
}

static void blk_qnotify(void *dev, struct virtio_vq_info *vq)
{
    struct vtblk *d = dev;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        if (d->put - d->get == VTBLK_RINGSZ) {
            d->stalled = 1;     /* left on the ring: blk_complete comes back */
            break;
        }
        struct vtblk_req *r = &d->slot[d->put % VTBLK_RINGSZ];

        n = vq_getchain(vq, &r->idx, r->iov, VTBLK_MAXIOV, r->flags);
        if (n < 0) {
            /* Already taken off the ring; nothing to answer (vq_getchain
             * logged why and put the device in NEEDS_RESET). */
            d->errors++;
            break;
        }
        if (n == 0)
            break;
        /* The status: the last segment, exactly one writable byte.
         * Answered here, maybe ahead of requests in flight (virtio allows
         * any completion order). */
        if (n < 2 || !(r->flags[n - 1] & VRING_DESC_F_WRITE) || r->iov[n - 1].iov_len != 1) {
            d->errors++;
            vq_relchain(vq, r->idx, 0);
            any = 1;
            continue;
        }
        r->n = n;
        r->gen = d->gen;
        if (!(r->flags[0] & VRING_DESC_F_WRITE) && r->iov[0].iov_len >= sizeof(r->h))
            memcpy(&r->h, r->iov[0].iov_base, sizeof(r->h));    /* little-endian, as are we */
        pthread_mutex_lock(&d->lock);
        d->put++;
        pthread_cond_broadcast(&d->cv);
        pthread_mutex_unlock(&d->lock);
    }
    if (any)
        vq_endchains(vq, 1);
}

/* A reset or a stop: a new generation. What the worker has not started is
 * taken back; what it finished and the one it runs blk_complete drops by
 * their generation, and from here on the one it runs copies nothing to or
 * from the guest. None of them is answered. Waits for one memcpy at most.
 * A worker stuck in the file (a backing store that does not return) holds
 * one slot and the file, never the loop: the DM still resets, destroys
 * the VM and hands its RAM back (launch_stop). The process's own exit
 * then waits for that thread: a thread in an uninterruptible wait (D)
 * takes the exit's SIGKILL only once its system call returns, and until
 * then the process, its fds (the HSM's included) and its memory stay --
 * none of it the guest's any more. */
static void drain(struct vtblk *d)
{
    pthread_mutex_lock(&d->lock);
    d->gen++;
    d->put = d->run + d->busy;
    pthread_mutex_unlock(&d->lock);
}

/* Nothing may touch the guest after this returns (launch_stop clears and
 * unmaps its RAM next). */
static void blk_reset(void *dev)
{
    drain(dev);
    virtio_reset_dev(dev);
}

static void blk_qstop(void *dev, struct virtio_vq_info *vq)
{
    (void)vq;
    drain(dev);
}

static int blk_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    const struct vtblk *d = dev;

    *val = 0;
    memcpy(val, d->config + offset, (size_t)size);     /* bounded by the transport */
    return 0;
}

static int blk_cfgwrite(void *dev, int offset, int size, uint32_t val)
{
    (void)dev; (void)offset; (void)size; (void)val;
    return 0;                   /* nothing writable: no CONFIG_WCE */
}

static struct virtio_ops blk_ops = {
    .name = "virtio-blk", .nvq = 1, .cfgsize = sizeof(disks[0].config),
    .reset = blk_reset, .qnotify = blk_qnotify, .cfgread = blk_cfgread, .cfgwrite = blk_cfgwrite,
    .qstop = blk_qstop,
};

int virtio_block_init(struct vmctx *ctx, const struct virtio_where *w, const char *path)
{
    struct stat st;
    uint32_t seg_max = VTBLK_SEG_MAX;
    int rc;

    if (ndisks == VIRTIO_BLOCK_MAX)
        return -EBUSY;

    struct vtblk *d = &disks[ndisks];

    d->fd = open(path, O_RDWR | O_CLOEXEC);
    if (d->fd < 0)
        return -errno;
    if (fstat(d->fd, &st) != 0)
        rc = -errno;
    else if (!S_ISREG(st.st_mode) || st.st_size == 0 || st.st_size % VTBLK_SECTOR != 0)
        rc = -EINVAL;
    else if (flock(d->fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK)
        rc = -EBUSY;            /* another disk's, here or in another DM; a file
                                 * system without locks passes */
    else
        rc = 0;
    if (rc != 0) {
        close(d->fd);
        return rc;
    }
    d->sectors = (uint64_t)st.st_size / VTBLK_SECTOR;
    memcpy(d->config, &d->sectors, 8);      /* capacity, little-endian */
    memcpy(d->config + 12, &seg_max, 4);    /* size_max (8..11) stays 0 */
    virtio_linkup(&d->base, &blk_ops, NULL, ctx, d->vq);
    d->base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_BLK_F_FLUSH) |
                           (1ULL << VIRTIO_BLK_F_SEG_MAX) | VQ_RING_FEATURES;
    d->vq[0].qsize = VTBLK_RINGSZ;
    rc = virtio_attach(&d->base, VIRTIO_ID_BLOCK, w);
    if (rc != 0) {
        close(d->fd);
        return rc;
    }
    ndisks++;
    (void)pthread_mutex_init(&d->lock, NULL);
    (void)pthread_cond_init(&d->cv, NULL);
    /* Only now: the loop has no way to drop a source again. A failure
     * here ends the DM (main.c), so nothing is unwound. */
    pthread_t t;
    sigset_t all, old;

    d->evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (d->evfd < 0)
        return -errno;
    if ((rc = dm_add_fd(d->evfd, blk_complete, d)) != 0)
        return rc;
    dm_enable_fd(d->evfd, 1);
    /* ADR-0040: SIGTERM / SIGINT may reach only the loop's thread, in ppoll. */
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    rc = pthread_create(&t, NULL, blk_worker, d);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != 0)
        return -rc;
    /* detached: every exit path resets the devices first (launch_stop),
     * which leaves the worker idle or, stuck in the file, harmless (drain) */
    pthread_detach(t);
    return 0;
}

void virtio_block_counts(unsigned int k, unsigned long long *rd, unsigned long long *wr,
                         unsigned long long *flush, unsigned long long *err)
{
    const struct vtblk *d = &disks[k];

    *rd = d->reads;
    *wr = d->writes;
    *flush = d->flushes;
    *err = d->errors;
}

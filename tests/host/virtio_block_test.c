/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtio-blk backend driven through the virtio-mmio registers
 * like a guest driver: fake guest memory, a memfd as the disk -- no disk
 * I/O, so only a hang fails a wait. The disk's preadv / pwritev /
 * fdatasync go through a gate (--wrap) that can hold them; fdatasync then
 * returns 0. The backend's completion fd is served the way the DM's loop
 * would serve it. */
#define _GNU_SOURCE             /* memfd_create */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_block.h"
#include "vmmapi.h"

int tests_run;
int tests_failed;

#define GMEM 0x10000U
static _Alignas(4096) uint8_t gmem[GMEM];

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (gpa >= GMEM || len > GMEM - gpa)
        return NULL;
    return gmem + gpa;
}

static int pulses, astray;      /* of the first disk's line, of any other */
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)op;
    if (gsi == 98)
        pulses++;
    else
        astray++;
    return 0;
}

/* The second disk is on eventfds, as the arm64 DM's are; the first's
 * notifies and interrupts take the slow way. */
static struct hv_hsm_ioeventfd iofd;
static struct hv_hsm_irqfd irqfd;
int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx;
    iofd = *a;
    return 0;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx;
    irqfd = *a;
    return 0;
}

/* A file system without locks, or the kernel's. */
static int no_locks;
int flock(int fd, int op)
{
    if (no_locks) {
        errno = ENOLCK;
        return -1;
    }
    return (int)syscall(SYS_flock, fd, op);
}

/* The backend's completion source as dm_run sees it: its callback runs
 * only while enabled, on the loop's (here the main) thread. A later
 * source takes its place; the second disk's kick came just before. */
static int ev_fd = -1, ev_on;
static void (*ev_cb)(void *);
static void *ev_arg;
static struct { int fd; void (*cb)(void *); void *arg; } source[2], kick;

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    kick.fd = ev_fd, kick.cb = ev_cb, kick.arg = ev_arg;
    ev_fd = fd;
    ev_cb = cb;
    ev_arg = arg;
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    if (fd == ev_fd)
        ev_on = on;
}

/* The gate: while `held`, disk I/O off the main thread waits at it. I/O on
 * the main thread never waits (it would hang the test); it is counted in
 * `on_main` instead. `order` logs finished I/O: R read, W write, F flush. */
static pthread_t main_tid;
static pthread_mutex_t gm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc = PTHREAD_COND_INITIALIZER;
static int held, waiting, done, on_main, masked;
static ino_t held_ino;          /* hold this file's I/O only; 0: all of it */
static ino_t flushed;           /* the file of the last fdatasync */
static char order[16];
static unsigned int norder;

static void gate_enter(int fd)
{
    struct stat sb = { 0 };

    (void)fstat(fd, &sb);
    pthread_mutex_lock(&gm);
    if (pthread_equal(pthread_self(), main_tid)) {
        on_main++;
    } else {
        sigset_t m;

        /* SIGTERM / SIGINT must reach only the DM loop's thread (in ppoll). */
        pthread_sigmask(SIG_BLOCK, NULL, &m);
        masked = sigismember(&m, SIGTERM) == 1 && sigismember(&m, SIGINT) == 1;
        waiting++;
        pthread_cond_broadcast(&gc);
        while (held && (held_ino == 0 || held_ino == sb.st_ino))
            pthread_cond_wait(&gc, &gm);
        waiting--;
    }
    pthread_mutex_unlock(&gm);
}

static void gate_leave(char op)
{
    pthread_mutex_lock(&gm);
    if (norder < sizeof(order) - 1)
        order[norder++] = op;
    done++;
    pthread_cond_broadcast(&gc);
    pthread_mutex_unlock(&gm);
}

ssize_t __real_preadv(int fd, const struct iovec *iov, int n, off_t off);
ssize_t __real_pwritev(int fd, const struct iovec *iov, int n, off_t off);
ssize_t __wrap_preadv(int fd, const struct iovec *iov, int n, off_t off);
ssize_t __wrap_pwritev(int fd, const struct iovec *iov, int n, off_t off);
int __wrap_fdatasync(int fd);

ssize_t __wrap_preadv(int fd, const struct iovec *iov, int n, off_t off)
{
    ssize_t r = __real_preadv(fd, iov, n, off);     /* held with its data read, not yet the guest's */
    gate_enter(fd);
    gate_leave('R');
    return r;
}

ssize_t __wrap_pwritev(int fd, const struct iovec *iov, int n, off_t off)
{
    gate_enter(fd);
    ssize_t r = __real_pwritev(fd, iov, n, off);
    gate_leave('W');
    return r;
}

int __wrap_fdatasync(int fd)
{
    struct stat sb = { 0 };

    (void)fstat(fd, &sb);
    gate_enter(fd);
    pthread_mutex_lock(&gm);
    flushed = sb.st_ino;
    pthread_mutex_unlock(&gm);
    gate_leave('F');
    return 0;
}

/* Hold the gate (clearing the logs), or let everything through. */
static void gate_hold(int on)
{
    pthread_mutex_lock(&gm);
    held = on;
    if (on) {
        on_main = 0;
        norder = 0;
        memset(order, 0, sizeof(order));
    }
    pthread_cond_broadcast(&gc);
    pthread_mutex_unlock(&gm);
}

static int gate_get(const int *v)
{
    pthread_mutex_lock(&gm);
    int r = *v;
    pthread_mutex_unlock(&gm);
    return r;
}

/* Wait, 10 s at most, until *v >= want: 1 if it got there. */
static int gate_wait(const int *v, int want)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    pthread_mutex_lock(&gm);
    while (*v < want && pthread_cond_timedwait(&gc, &gm, &ts) == 0)
        ;
    int ok = *v >= want;
    pthread_mutex_unlock(&gm);
    return ok;
}

#define IPA 0x0b000200ULL
static uint32_t at2;            /* the second disk: its registers and guest memory, this far on */
#define SECOND  0x8000U
#define QS  8U
#define DESC(i) (((struct vring_desc *)(gmem + at2))[i])
#define AVAIL   ((struct vring_avail *)(gmem + at2 + 0x100))
#define USED    ((struct vring_used *)(gmem + at2 + 0x200))
#define HDR     0x1000U
#define DATA    0x2000U         /* 4 KB */
#define STATUS  0x3000U
#define SECTORS 128U            /* the 64 KB disk */
#define TABLE   0x4000U         /* indirect tables */
#define RING    ((1U << VIRTIO_RING_F_INDIRECT_DESC) | (1U << VIRTIO_RING_F_EVENT_IDX))
#define USED_EVENT  (AVAIL->ring[QS])
#define AVAIL_EVENT (*(volatile uint16_t *)(gmem + 0x200 + 4 + 8 * QS))

static uint64_t rd(uint64_t off)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = IPA + (at2 ? 0x200 : 0) + off, .size = 4 };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
static void wr(uint64_t off, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = IPA + (at2 ? 0x200 : 0) + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

/* The driver's notify: a trapped write, or the second disk's ioeventfd. */
static void notify(void)
{
    static const uint64_t one = 1;

    if (at2 == 0) {
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        return;
    }
    TEST_ASSERT(write(iofd.fd, &one, 8) == 8);
    kick.cb(kick.arg);
}

struct seg { uint32_t addr, len; uint16_t write; };

/* Offer chain s[0..n) from descriptor `at`; no notify. */
static void offer(int at, const struct seg *s, int n)
{
    for (int i = 0; i < n; i++)
        DESC(at + i) = (struct vring_desc){ .addr = at2 + s[i].addr, .len = s[i].len,
            .flags = (uint16_t)((s[i].write ? VRING_DESC_F_WRITE : 0) |
                                (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(at + i + 1) };
    AVAIL->ring[AVAIL->idx % QS] = (uint16_t)at;
    AVAIL->idx++;
}

/* Wait, 10 s at most, for the worker's completion and serve it once. */
static void complete_once(void)
{
    TEST_ASSERT(poll(&(struct pollfd){ .fd = ev_fd, .events = POLLIN }, 1, 10000) == 1);
    ev_cb(ev_arg);
}

/* Serve the completion source, as dm_run would, until the used ring
 * reaches `want` -- 10 s at most, so a lost completion fails, not hangs. */
static void complete(uint16_t want)
{
    for (int t = 0; t < 100 && USED->idx != want; t++) {
        struct pollfd p = { .fd = ev_on ? ev_fd : -1, .events = POLLIN };

        if (p.fd < 0)
            return;             /* no source: nothing more will come */
        if (poll(&p, 1, 100) == 1)
            ev_cb(ev_arg);
    }
}

/* Post one chain, notify, complete it, return its used.len (and the
 * status byte). */
static uint32_t request(const struct seg *s, int n, uint8_t *status)
{
    uint16_t u = USED->idx;

    gmem[at2 + STATUS] = 0xEE;
    offer(0, s, n);
    notify();
    complete((uint16_t)(u + 1));
    TEST_ASSERT((uint16_t)(USED->idx - u) == 1);
    *status = gmem[at2 + STATUS];
    return USED->ring[u % QS].len;
}

static void header_at(uint32_t at, uint32_t type, uint64_t sector)
{
    struct virtio_blk_outhdr h = { .type = type, .sector = sector };
    memcpy(gmem + at2 + at, &h, sizeof(h));
}

static void header(uint32_t type, uint64_t sector)
{
    header_at(HDR, type, sector);
}

/* A request as one indirect table at `tbl`, notified and completed:
 * its used.len. */
static uint32_t request_indirect(uint32_t tbl, const struct seg *s, int n)
{
    uint16_t u = USED->idx;

    for (int i = 0; i < n; i++)
        ((struct vring_desc *)(gmem + tbl))[i] = (struct vring_desc){ .addr = s[i].addr, .len = s[i].len,
            .flags = (uint16_t)((s[i].write ? VRING_DESC_F_WRITE : 0) |
                                (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(i + 1) };
    gmem[STATUS] = 0xEE;
    DESC(0) = (struct vring_desc){ .addr = tbl, .len = (uint32_t)n * 16, .flags = VRING_DESC_F_INDIRECT };
    AVAIL->ring[AVAIL->idx % QS] = 0;
    AVAIL->idx++;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    complete((uint16_t)(u + 1));
    TEST_ASSERT((uint16_t)(USED->idx - u) == 1);
    return USED->ring[u % QS].len;
}

/* A driver's bring-up with FLUSH and SEG_MAX, and `ring` (ring features). */
static void bringup(uint32_t ring)
{
    memset(gmem + at2, 0, at2 ? SECOND : sizeof(gmem));
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, (1U << VIRTIO_BLK_F_FLUSH) | (1U << VIRTIO_BLK_F_SEG_MAX) | ring);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    wr(VIRTIO_MMIO_QUEUE_SEL, 0);
    wr(VIRTIO_MMIO_QUEUE_NUM, QS);
    wr(VIRTIO_MMIO_QUEUE_DESC_LOW, at2);
    wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, at2 + 0x100);
    wr(VIRTIO_MMIO_QUEUE_USED_LOW, at2 + 0x200);
    wr(VIRTIO_MMIO_QUEUE_READY, 1);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

/* Drive disk k from here on: its registers, memory and completion source. */
static void use(int k)
{
    at2 = k ? SECOND : 0;
    ev_fd = source[k].fd;
    ev_cb = source[k].cb;
    ev_arg = source[k].arg;
}

/* The second disk's interrupts since the last call (its irqfd). */
static uint64_t irqs2(void)
{
    uint64_t n = 0;

    if (poll(&(struct pollfd){ .fd = irqfd.fd, .events = POLLIN }, 1, 0) == 1)
        TEST_ASSERT(read(irqfd.fd, &n, 8) == 8);
    return n;
}

/* A second disk is its own: file, size, ID, ring, slots, worker, kick,
 * interrupt, reset, counts. Each step has one disk at work while the other
 * is in its file. */
static void two_disks(int fd)
{
    int fd2 = memfd_create("vblk-test2", MFD_CLOEXEC), fd3 = memfd_create("vblk-test3", MFD_CLOEXEC);
    static struct vmctx ctx = { .vmid = 2, .abi_minor = 6 };
    const struct virtio_where w2 = { .ipa = IPA + 0x200, .irq = 99, .slot = -1, .eventfds = 1 };
    const struct seg w[] = { { HDR, 16, 0 }, { DATA, 512, 0 }, { STATUS, 1, 1 } };
    const struct seg r[] = { { HDR, 16, 0 }, { DATA, 512, 1 }, { STATUS, 1, 1 } };
    const struct seg f[] = { { HDR, 16, 0 }, { STATUS, 1, 1 } };
    unsigned long long n0[4], n1[4], m0[4];
    uint8_t buf[512], a[512], b[512], c[512], st;
    struct stat s0, s1;
    char path[32], path3[32];
    uint16_t u;
    int dn, p0;

    memset(a, 0xA1, sizeof(a));
    memset(b, 0xB2, sizeof(b));
    memset(c, 0xC3, sizeof(c));
    TEST_ASSERT(fd2 >= 0 && fd3 >= 0 && ftruncate(fd2, 8 * 512) == 0 && ftruncate(fd3, 100) == 0);
    TEST_ASSERT(pwrite(fd2, c, 512, 5 * 512) == 512);
    TEST_ASSERT(fstat(fd, &s0) == 0 && fstat(fd2, &s1) == 0);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd2);
    snprintf(path3, sizeof(path3), "/proc/self/fd/%d", fd3);

    /* Refused, a second disk takes nothing: not its file's lock, not the
     * first's place, no fd. */
    close(dn = dup(fd));
    TEST_ASSERT(flock(fd2, LOCK_EX) == 0);          /* another device model's disk */
    TEST_ASSERT(virtio_block_init(&ctx, &w2, path) == -EBUSY);
    TEST_ASSERT(flock(fd2, LOCK_UN) == 0);
    TEST_ASSERT(virtio_block_init(&ctx, &w2, "/nonexistent/disk") == -ENOENT);
    TEST_ASSERT(virtio_block_init(&ctx, &w2, path3) == -EINVAL);
    TEST_ASSERT(virtio_block_init(&ctx, &(struct virtio_where){ .ipa = IPA, .irq = 99, .slot = -1 },
                                  path) == -EEXIST);                /* the first's registers */
    TEST_ASSERT(flock(fd2, LOCK_EX | LOCK_NB) == 0 && flock(fd2, LOCK_UN) == 0);
    TEST_ASSERT((p0 = dup(fd)) == dn);              /* the lowest free fd still */
    close(p0);
    header(VIRTIO_BLK_T_FLUSH, 0);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK && flushed == s0.st_ino);

    source[0].fd = ev_fd, source[0].cb = ev_cb, source[0].arg = ev_arg;
    no_locks = 1;                                   /* its file system has none: taken as before */
    TEST_ASSERT(virtio_block_init(&ctx, &w2, path) == 0);
    no_locks = 0;
    TEST_ASSERT(ev_fd != source[0].fd && ev_on && kick.fd == iofd.fd && kick.fd != source[0].fd);
    TEST_ASSERT(iofd.addr == w2.ipa + VIRTIO_MMIO_QUEUE_NOTIFY && irqfd.virq == 99);
    source[1].fd = ev_fd, source[1].cb = ev_cb, source[1].arg = ev_arg;
    TEST_ASSERT(ftruncate(fd3, 512) == 0);
    TEST_ASSERT(virtio_block_init(&ctx, &(struct virtio_where){ .ipa = IPA + 0x400, .irq = 100, .slot = -1 },
                                  path3) == -EBUSY);                /* two at most */
    if (tests_failed != 0)
        return;                                     /* no second disk to drive */
    use(1);
    bringup(0);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 8);

    /* Disk 0 in its file with a write, its data already taken; disk 1
     * tells its ID, writes, and its queue stops. */
    use(0);
    virtio_block_counts(0, &n0[0], &n0[1], &n0[2], &n0[3]);
    memcpy(gmem + DATA, a, 512);
    header(VIRTIO_BLK_T_OUT, 3);
    gmem[STATUS] = 0xEE;
    u = USED->idx;
    held_ino = s0.st_ino;
    gate_hold(1);
    offer(0, w, 3);
    notify();
    TEST_ASSERT(gate_wait(&waiting, 1));
    p0 = pulses;
    use(1);
    header(VIRTIO_BLK_T_GET_ID, 0);
    TEST_ASSERT(request(r, 3, &st) == 21 && memcmp(gmem + at2 + DATA, "hyper-vblk1\0", 12) == 0);
    memcpy(gmem + at2 + DATA, b, 512);
    header(VIRTIO_BLK_T_OUT, 3);
    TEST_ASSERT(request(w, 3, &st) == 1 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd2, buf, 512, 3 * 512) == 512 && memcmp(buf, b, 512) == 0);
    header(VIRTIO_BLK_T_OUT, 8);                    /* past its end, not disk 0's */
    TEST_ASSERT(request(w, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    TEST_ASSERT(fstat(fd2, &s1) == 0 && s1.st_size == 8 * 512);
    TEST_ASSERT(irqs2() == 3 && pulses == p0);      /* each interrupt its own disk's */
    wr(VIRTIO_MMIO_QUEUE_READY, 0);                 /* its queue stopped, not disk 0's */
    use(0);
    TEST_ASSERT(USED->idx == u && gmem[STATUS] == 0xEE);
    gate_hold(0);
    complete((uint16_t)(u + 1));
    TEST_ASSERT((uint16_t)(USED->idx - u) == 1 && gmem[STATUS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd, buf, 512, 3 * 512) == 512 && memcmp(buf, a, 512) == 0);
    TEST_ASSERT(irqs2() == 0 && pulses == p0 + 1);

    /* Disk 0 with a read's data in hand; disk 1 reads and flushes its own
     * file, then is reset. */
    memset(gmem + DATA, 0, 512);
    header(VIRTIO_BLK_T_IN, 3);
    gmem[STATUS] = 0xEE;
    u = USED->idx;
    gate_hold(1);
    offer(0, r, 3);
    notify();
    TEST_ASSERT(gate_wait(&waiting, 1));
    use(1);
    wr(VIRTIO_MMIO_STATUS, 0);
    bringup(0);
    header(VIRTIO_BLK_T_IN, 5);
    TEST_ASSERT(request(r, 3, &st) == 513 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(gmem + at2 + DATA, c, 512) == 0);
    header(VIRTIO_BLK_T_FLUSH, 0);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK && flushed == s1.st_ino);
    wr(VIRTIO_MMIO_STATUS, 0);
    use(0);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_DRIVER_OK);
    gate_hold(0);
    complete((uint16_t)(u + 1));
    TEST_ASSERT((uint16_t)(USED->idx - u) == 1 && gmem[STATUS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(gmem + DATA, a, 512) == 0);

    /* Disk 1's 64 slots taken, a 65th chain left on its ring; a request
     * disk 0 completes meanwhile does not take that up in its place. */
    use(1);
    bringup(0);
    header(VIRTIO_BLK_T_FLUSH, 0);
    held_ino = s1.st_ino;
    gate_hold(1);
    dn = gate_get(&done);
    for (int i = 0; i < 65; i++) {
        offer(0, f, 2);
        notify();
    }
    TEST_ASSERT(gate_wait(&waiting, 1) && USED->idx == 0);
    use(0);
    header(VIRTIO_BLK_T_IN, 3);
    TEST_ASSERT(request(r, 3, &st) == 513 && st == VIRTIO_BLK_S_OK);
    use(1);
    gate_hold(0);
    TEST_ASSERT(gate_wait(&done, dn + 1 + 64));     /* then one callback answers them */
    complete(65);
    TEST_ASSERT(USED->idx == 65);

    virtio_block_counts(0, &m0[0], &m0[1], &m0[2], &m0[3]);
    virtio_block_counts(1, &n1[0], &n1[1], &n1[2], &n1[3]);
    TEST_ASSERT(m0[0] == n0[0] + 2 && m0[1] == n0[1] + 1 && m0[2] == n0[2] && m0[3] == n0[3]);
    TEST_ASSERT(n1[0] == 1 && n1[1] == 1 && n1[2] == 66 && n1[3] == 1);

    /* The VM resets with a read of each disk's in its file, both workers
     * at once: neither answers it, and both serve afterwards. */
    held_ino = 0;
    gate_hold(1);
    dn = gate_get(&done);
    for (int k = 0; k < 2; k++) {
        use(k);
        header(VIRTIO_BLK_T_IN, 3);
        memset(gmem + at2 + DATA, 0x55, 512);
        gmem[at2 + STATUS] = 0xEE;
        offer(0, r, 3);
        notify();
    }
    TEST_ASSERT(gate_wait(&waiting, 2));
    (void)irqs2();
    p0 = pulses;
    virtio_reset_all();
    TEST_ASSERT(gate_get(&waiting) == 2);
    gate_hold(0);
    TEST_ASSERT(gate_wait(&done, dn + 2));
    for (int k = 0; k < 2; k++) {
        use(k);
        u = USED->idx;
        complete_once();
        TEST_ASSERT(USED->idx == u && gmem[at2 + STATUS] == 0xEE);
        TEST_ASSERT(gmem[at2 + DATA] == 0x55 && gmem[at2 + DATA + 511] == 0x55);
    }
    TEST_ASSERT(irqs2() == 0 && pulses == p0 && astray == 0);
    for (int k = 0; k < 2; k++) {
        use(k);
        bringup(0);
        header(VIRTIO_BLK_T_IN, 3);
        TEST_ASSERT(request(r, 3, &st) == 513 && st == VIRTIO_BLK_S_OK);
        TEST_ASSERT(memcmp(gmem + at2 + DATA, k ? b : a, 512) == 0);
    }
    use(0);
    /* the first's lock outlives its resets */
    TEST_ASSERT(flock(fd, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    close(fd2);
    close(fd3);
}

int main(void)
{
    int fd = memfd_create("vblk-test", MFD_CLOEXEC);
    char path[32];
    uint8_t disk[SECTORS * 512], st;
    struct stat sb;

    setvbuf(stdout, NULL, _IONBF, 0);       /* FAIL lines survive a crash */
    alarm(60);                              /* a disk waited for on this thread */
    main_tid = pthread_self();
    TEST_ASSERT(fd >= 0);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    for (size_t i = 0; i < sizeof(disk); i++)
        disk[i] = (uint8_t)(i * 7 + 3);
    TEST_ASSERT(write(fd, disk, 100) == 100);           /* not a multiple of 512 */
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }, path) == -EINVAL);
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }, "/nonexistent/disk") == -ENOENT);
    TEST_ASSERT(pwrite(fd, disk, sizeof(disk), 0) == (ssize_t)sizeof(disk));
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 98, .slot = -1 }, path) == 0);
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 99, .slot = -1 }, path) == -EBUSY);   /* that file is a disk already */
    TEST_ASSERT(ev_fd >= 0 && ev_cb != NULL && ev_on);     /* a completion source, enabled */

    /* Identity, features and config: capacity in sectors, seg_max 32. */
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 2);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) ==
                ((1U << VIRTIO_BLK_F_FLUSH) | (1U << VIRTIO_BLK_F_SEG_MAX) | RING));
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == SECTORS && rd(VIRTIO_MMIO_CONFIG + 4) == 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG + 8) == 0 && rd(VIRTIO_MMIO_CONFIG + 12) == 32);

    bringup(0);
    AVAIL_EVENT = 0xA5A5;               /* never written: no EVENT_IDX */

    /* Write two sectors from two segments, read them back as one. */
    for (unsigned i = 0; i < 1024; i++)
        gmem[DATA + i] = (uint8_t)(0xA0 ^ i);
    header(VIRTIO_BLK_T_OUT, 2);
    struct seg w[] = { { HDR, 16, 0 }, { DATA, 512, 0 }, { DATA + 512, 512, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(w, 4, &st) == 1 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd, disk, 1024, 1024) == 1024 && memcmp(disk, gmem + DATA, 1024) == 0);
    memset(gmem + DATA, 0, 1024);
    header(VIRTIO_BLK_T_IN, 2);
    struct seg r[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(r, 3, &st) == 1025 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(disk, gmem + DATA, 1024) == 0);
    TEST_ASSERT(pulses >= 2 && AVAIL_EVENT == 0xA5A5);

    /* Flush; GET_ID whole and cut short; zero-length read. */
    header(VIRTIO_BLK_T_FLUSH, 999);                    /* sector ignored */
    struct seg f[] = { { HDR, 16, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);
    header(VIRTIO_BLK_T_GET_ID, 0);
    struct seg id[] = { { HDR, 16, 0 }, { DATA, 20, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(id, 3, &st) == 21 && st == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(gmem + DATA, "hyper-vblk\0\0\0\0\0\0\0\0\0\0", 20) == 0);
    struct seg id8[] = { { HDR, 16, 0 }, { DATA + 100, 8, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(id8, 3, &st) == 9 && memcmp(gmem + DATA + 100, "hyper-vb", 8) == 0);
    header(VIRTIO_BLK_T_IN, 5);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);
    /* The last two sectors exactly: the bound's other side. */
    struct seg end[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    header(VIRTIO_BLK_T_IN, SECTORS - 2);
    TEST_ASSERT(request(end, 3, &st) == 1025 && st == VIRTIO_BLK_S_OK);

    /* Refused with IOERR, the file untouched: past the end, a sector that
     * would overflow, a length not of whole sectors, wrong data direction,
     * a writable or short header. */
    struct seg big[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    header(VIRTIO_BLK_T_IN, SECTORS - 1);
    TEST_ASSERT(request(big, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_OUT, ~0ULL);
    TEST_ASSERT(request(w, 4, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_IN, 0);
    struct seg odd[] = { { HDR, 16, 0 }, { DATA, 100, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(odd, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_IN, 0);
    struct seg rdonly[] = { { HDR, 16, 0 }, { DATA, 512, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(rdonly, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(VIRTIO_BLK_T_OUT, 0);
    struct seg wronly[] = { { HDR, 16, 0 }, { DATA, 512, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(wronly, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    struct seg whdr[] = { { HDR, 16, 1 }, { DATA, 512, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(whdr, 3, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    struct seg shdr[] = { { HDR, 8, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request(shdr, 2, &st) == 1 && st == VIRTIO_BLK_S_IOERR);
    header(99, 0);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_UNSUPP);
    header(VIRTIO_BLK_T_GET_ID, 0);                 /* nowhere to put the ID */
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_IOERR);

    /* No usable status (two bytes, read-only, or a one-segment chain):
     * returned with nothing written. */
    header(VIRTIO_BLK_T_FLUSH, 0);
    struct seg s2[] = { { HDR, 16, 0 }, { STATUS, 2, 1 } };
    TEST_ASSERT(request(s2, 2, &st) == 0 && st == 0xEE);
    struct seg sro[] = { { HDR, 16, 0 }, { STATUS, 1, 0 } };
    TEST_ASSERT(request(sro, 2, &st) == 0 && st == 0xEE);
    struct seg one[] = { { STATUS, 1, 1 } };
    TEST_ASSERT(request(one, 1, &st) == 0 && st == 0xEE);

    /* A chain the ring code refuses -- its head past the ring, an indirect
     * descriptor without INDIRECT_DESC, more than 34 segments (past
     * seg_max) -- is taken off the ring, never answered, counted, and the
     * device needs a reset (2.1.2); after one the next request works. */
    for (int k = 0; k < 3; k++) {
        uint16_t u = USED->idx;

        if (k == 0)
            AVAIL->ring[AVAIL->idx % QS] = QS;
        else if (k == 1)
            DESC(0) = (struct vring_desc){ .addr = TABLE, .len = 16, .flags = VRING_DESC_F_INDIRECT };
        else
            for (int i = 0; i < 35; i++)
                DESC(i % QS) = (struct vring_desc){ .addr = DATA, .len = 512,
                                                    .flags = VRING_DESC_F_NEXT,
                                                    .next = (uint16_t)((i + 1) % QS) };
        if (k != 0)
            AVAIL->ring[AVAIL->idx % QS] = 0;
        AVAIL->idx++;
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(USED->idx == u);
        TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET);
        TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);
        wr(VIRTIO_MMIO_STATUS, 0);
        bringup(0);
        TEST_ASSERT(!(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
        header(VIRTIO_BLK_T_FLUSH, 0);
        TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);
    }

    /* The file never grew, whatever the guest asked. */
    TEST_ASSERT(fstat(fd, &sb) == 0 && sb.st_size == (off_t)sizeof(disk));
    unsigned long long rdn, wrn, fl, err;
    virtio_block_counts(0, &rdn, &wrn, &fl, &err);
    TEST_ASSERT(rdn == 2 && wrn == 1 && fl == 4 && err == 15);   /* the empty read is not counted */

    /* The notify hands the request over and returns: a read held at the
     * gate, off the notifying thread, leaves the used ring, the interrupt
     * and the status byte alone. */
    struct seg r1[] = { { HDR, 16, 0 }, { DATA, 512, 1 }, { STATUS, 1, 1 } };
    uint16_t u = USED->idx;
    int p0 = pulses;

    memset(gmem + DATA, 0, 512);
    header(VIRTIO_BLK_T_IN, 2);
    gmem[STATUS] = 0xEE;
    gate_hold(1);
    offer(0, r1, 3);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED->idx == u && pulses == p0 && gmem[STATUS] == 0xEE);
    TEST_ASSERT(gate_wait(&waiting, 1));
    TEST_ASSERT(gate_get(&on_main) == 0);
    TEST_ASSERT(gate_get(&masked));        /* the worker blocks the stop signals */

    /* Let go, its completion advances the used ring once, with one
     * interrupt, the status and the data; the callback empties its fd. */
    gate_hold(0);
    complete((uint16_t)(u + 1));
    TEST_ASSERT(USED->idx == (uint16_t)(u + 1) && pulses == p0 + 1);
    TEST_ASSERT(USED->ring[u % QS].id == 0 && USED->ring[u % QS].len == 513);
    TEST_ASSERT(gmem[STATUS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd, disk, 512, 1024) == 512 && memcmp(disk, gmem + DATA, 512) == 0);
    TEST_ASSERT(poll(&(struct pollfd){ .fd = ev_fd, .events = POLLIN }, 1, 0) == 0);

    /* One kick of write, flush, read of one sector: done and answered in
     * that order (the write held while the others queue behind it), the
     * read sees the write. */
    struct seg cw[] = { { HDR, 16, 0 }, { DATA, 512, 0 }, { STATUS, 1, 1 } };
    struct seg cf[] = { { HDR + 0x10, 16, 0 }, { STATUS + 1, 1, 1 } };
    struct seg cr[] = { { HDR + 0x20, 16, 0 }, { DATA + 0x800, 512, 1 }, { STATUS + 2, 1, 1 } };

    u = USED->idx;
    for (unsigned i = 0; i < 512; i++)
        gmem[DATA + i] = (uint8_t)(0x5A + i * 3);
    memset(gmem + DATA + 0x800, 0, 512);
    memset(gmem + STATUS, 0xEE, 3);
    header_at(HDR, VIRTIO_BLK_T_OUT, 10);
    header_at(HDR + 0x10, VIRTIO_BLK_T_FLUSH, 0);
    header_at(HDR + 0x20, VIRTIO_BLK_T_IN, 10);
    gate_hold(1);
    offer(0, cw, 3);
    offer(3, cf, 2);
    offer(5, cr, 3);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED->idx == u);
    TEST_ASSERT(gate_wait(&waiting, 1));
    gate_hold(0);
    complete((uint16_t)(u + 3));
    TEST_ASSERT(USED->idx == (uint16_t)(u + 3));
    TEST_ASSERT(USED->ring[u % QS].id == 0 && USED->ring[(u + 1) % QS].id == 3 &&
                USED->ring[(u + 2) % QS].id == 5);
    TEST_ASSERT(USED->ring[u % QS].len == 1 && USED->ring[(u + 1) % QS].len == 1 &&
                USED->ring[(u + 2) % QS].len == 513);
    TEST_ASSERT(gmem[STATUS] == VIRTIO_BLK_S_OK && gmem[STATUS + 1] == VIRTIO_BLK_S_OK &&
                gmem[STATUS + 2] == VIRTIO_BLK_S_OK);
    pthread_mutex_lock(&gm);
    TEST_ASSERT(strcmp(order, "WFR") == 0);
    pthread_mutex_unlock(&gm);
    TEST_ASSERT(memcmp(gmem + DATA, gmem + DATA + 0x800, 512) == 0);

    int d0;

    /* More chains out than the 64 slots (a broken driver re-offering
     * heads, or a request of an older generation holding a slot): with
     * the 64 held, the 65th stays on the ring -- the notify neither waits
     * nor runs it -- and is taken up once a slot frees; all 65 are
     * answered, in order, by the worker, nothing dropped or overwritten
     * (the 65th, a read, is counted and answered once). */
    {
        unsigned long long rd0, wr0, fl0, err0, fl1, err1;
        int dn;

        virtio_block_counts(0, &rd0, &wr0, &fl0, &err0);
        u = USED->idx;
        header(VIRTIO_BLK_T_FLUSH, 0);
        gate_hold(1);
        dn = gate_get(&done);
        for (int i = 0; i < 64; i++) {
            offer(0, f, 2);
            wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        }
        TEST_ASSERT(gate_wait(&waiting, 1) && USED->idx == u);
        header_at(HDR + 0x10, VIRTIO_BLK_T_IN, 3);
        gmem[STATUS + 1] = 0xEE;
        offer(2, (struct seg[]){ { HDR + 0x10, 16, 0 }, { DATA, 512, 1 }, { STATUS + 1, 1, 1 } }, 3);
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(USED->idx == u && gate_get(&done) == dn && gate_get(&held));
        gate_hold(0);
        TEST_ASSERT(gate_wait(&done, dn + 64));     /* then one callback answers them */
        complete((uint16_t)(u + 65));
        TEST_ASSERT(USED->idx == (uint16_t)(u + 65));
        TEST_ASSERT(gate_get(&done) == dn + 65 && gate_get(&on_main) == 0);
        TEST_ASSERT(USED->ring[(u + 63) % QS].id == 0 && USED->ring[(u + 64) % QS].id == 2 &&
                    USED->ring[(u + 64) % QS].len == 513 && gmem[STATUS + 1] == VIRTIO_BLK_S_OK);
        unsigned long long rd1;

        virtio_block_counts(0, &rd1, &wr0, &fl1, &err1);
        TEST_ASSERT(fl1 == fl0 + 64 && rd1 == rd0 + 1 && err1 == err0);
    }

    /* A reset with a read in flight returns at once, the read still held;
     * once it is done nothing of it reaches the guest -- data, status,
     * used ring, interrupt. */
    u = USED->idx;
    p0 = pulses;
    header(VIRTIO_BLK_T_IN, 2);
    memset(gmem + DATA, 0x55, 512);
    gmem[STATUS] = 0xEE;
    gate_hold(1);
    offer(0, r1, 3);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    d0 = gate_get(&done);
    wr(VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(gate_get(&held) && gate_get(&done) == d0 && rd(VIRTIO_MMIO_STATUS) == 0);
    gate_hold(0);
    complete_once();
    TEST_ASSERT(USED->idx == u && pulses == p0 && gmem[STATUS] == 0xEE);
    {
        int clean = 1;

        for (unsigned i = 0; i < 512; i++)
            clean &= gmem[DATA + i] == 0x55;
        TEST_ASSERT(clean);
    }

    /* The worker outlives the reset: brought up again, a flush works. */
    bringup(0);
    header(VIRTIO_BLK_T_FLUSH, 0);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);

    /* Both ring features negotiated: a read through an indirect table
     * (header, data, status), its interrupt held back while used_event
     * is ahead of it, and let out by the completion that crosses it; the
     * ring drained, avail_event names the next avail index. */
    wr(VIRTIO_MMIO_STATUS, 0);
    bringup(RING);
    p0 = pulses;
    USED_EVENT = 5;
    memset(gmem + DATA, 0, 1024);
    header(VIRTIO_BLK_T_IN, 2);
    struct seg ri[] = { { HDR, 16, 0 }, { DATA, 1024, 1 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request_indirect(TABLE, ri, 3) == 1025 && gmem[STATUS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd, disk, 1024, 1024) == 1024 && memcmp(disk, gmem + DATA, 1024) == 0);
    TEST_ASSERT(pulses == p0 && AVAIL_EVENT == 1);
    USED_EVENT = 1;
    header(VIRTIO_BLK_T_FLUSH, 0);
    struct seg fi[] = { { HDR, 16, 0 }, { STATUS, 1, 1 } };
    TEST_ASSERT(request_indirect(TABLE + 0x40, fi, 2) == 1 && gmem[STATUS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pulses == p0 + 1 && AVAIL_EVENT == 2);

    /* A queue stopped (QUEUE_READY 0) with a read in flight and two flushes
     * queued behind it returns, as a reset does, at once, the read still
     * held: the flushes are taken back, never started, and none of the
     * three is answered once the read is done -- after the read-back the
     * driver may reuse the ring. Resized afterwards, nothing is written past
     * the ring it was enabled with either (QS entries: used ring
     * 0x200..0x246) -- RAM may end right after a guest's used ring. */
    wr(VIRTIO_MMIO_STATUS, 0);
    bringup(0);
    memset(gmem + 0x246, 0xA5, 0x400 - 0x246);
    header(VIRTIO_BLK_T_IN, 2);
    header_at(HDR + 0x40, VIRTIO_BLK_T_FLUSH, 0);
    gmem[STATUS + 1] = 0xEE;
    struct seg fq[] = { { HDR + 0x40, 16, 0 }, { STATUS + 1, 1, 1 } };
    gate_hold(1);
    offer(0, r1, 3);
    offer(3, fq, 2);
    offer(5, fq, 2);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    d0 = gate_get(&done);
    wr(VIRTIO_MMIO_QUEUE_READY, 0);
    TEST_ASSERT(gate_get(&held) && gate_get(&done) == d0 && rd(VIRTIO_MMIO_QUEUE_READY) == 0);
    gate_hold(0);
    TEST_ASSERT(poll(&(struct pollfd){ .fd = ev_fd, .events = POLLIN }, 1, 10000) == 1);
    pthread_mutex_lock(&gm);
    TEST_ASSERT(strcmp(order, "R") == 0);
    pthread_mutex_unlock(&gm);
    TEST_ASSERT(gmem[STATUS + 1] == 0xEE);
    TEST_ASSERT(rd(VIRTIO_MMIO_QUEUE_READY) == 0);
    wr(VIRTIO_MMIO_QUEUE_NUM, 64);
    u = USED->idx = 63;
    if (ev_cb != NULL)
        ev_cb(ev_arg);
    TEST_ASSERT(USED->idx == u);
    {
        int clean = 1;

        for (unsigned i = 0x246; i < 0x400; i++)
            clean &= gmem[i] == 0xA5;
        TEST_ASSERT(clean);
    }
    /* the flushes stay unstarted; reset and up again, the worker serves */
    nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    TEST_ASSERT(gate_get(&done) == d0 + 1);
    wr(VIRTIO_MMIO_STATUS, 0);
    bringup(0);
    header(VIRTIO_BLK_T_FLUSH, 0);
    TEST_ASSERT(request(f, 2, &st) == 1 && st == VIRTIO_BLK_S_OK);

    two_disks(fd);
    close(fd);
    printf("virtio_block %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

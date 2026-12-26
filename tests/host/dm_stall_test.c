/* SPDX-License-Identifier: BSD-3-Clause */
/* A slow backend must not hold the DM's loop: virtio-i2c, virtio-blk and
 * virtio-rnd on one virtio-mmio bus, driven like a guest driver. The
 * adapter's I2C_RDWR (--wrap=ioctl) and the disk's preadv / pwritev /
 * fdatasync go through one gate that can hold them. I/O that reaches the
 * gate on the main thread -- the loop's -- never waits (it would hang
 * the test) and is counted in `on_main`; I/O off it waits while `held`.
 * A request held at the gate stands for a bus that stretches its clock or
 * a backing file that does not return. The completion sources are served
 * the way dm_run serves them. A gate the test forgets is let go after
 * 10 s, so a loop that waits makes the test fail, not hang. The disk is
 * a memfd and fdatasync returns 0 at the gate: no disk I/O, so only a
 * hang runs out a wait. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_block.h"
#include "virtio_i2c.h"
#include "virtio_rnd.h"

int tests_run;
int tests_failed;

#define GMEM 0x100000U
static _Alignas(4096) uint8_t gmem[GMEM];

/* 8 bytes of guest RAM on the heap at TAIL, where RAM ends: ASan sees a
 * read past them. */
#define TAIL 0x200000U
static uint8_t *tail;

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (gpa >= TAIL && gpa - TAIL < 8 && len <= 8 - (gpa - TAIL))
        return tail + (gpa - TAIL);
    if (gpa >= GMEM || len > GMEM - gpa)
        return NULL;
    return gmem + gpa;
}

int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    return 0;
}

int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

/* dm_run's sources: a callback runs only while enabled, on the loop's
 * (here the main) thread. */
#define NSRC 8
struct source { int fd, on; void (*cb)(void *); void *arg; };
static struct source src[NSRC];
static int nsrc;

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    if (nsrc == NSRC)
        return -ENOSPC;
    src[nsrc++] = (struct source){ fd, 0, cb, arg };
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            src[i].on = on;
}

/* One pass of the loop over the sources, 100 ms at most. */
static void loop_pass(void)
{
    struct pollfd p[NSRC];
    int n = 0, which[NSRC];

    for (int i = 0; i < nsrc; i++)
        if (src[i].on) {
            which[n] = i;
            p[n++] = (struct pollfd){ .fd = src[i].fd, .events = POLLIN };
        }
    if (n == 0 || poll(p, (nfds_t)n, 100) <= 0)
        return;
    for (int k = 0; k < n; k++)
        if (p[k].revents & POLLIN)
            src[which[k]].cb(src[which[k]].arg);
}

/* The gate, shared by the adapter and the disk. */
static pthread_t main_tid;
static pthread_mutex_t gm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc = PTHREAD_COND_INITIALIZER;
static int held, waiting, done, on_main;
static char order[32];
static unsigned int norder;

static void gate_enter(void)
{
    pthread_mutex_lock(&gm);
    if (pthread_equal(pthread_self(), main_tid)) {
        on_main++;
    } else {
        waiting++;
        pthread_cond_broadcast(&gc);
        while (held)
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

/* The safety net: lets the gate go 10 s after it was armed, unless the
 * test let it go first. A loop that waits on the gate returns only then,
 * with `held` 0 -- which the cases check. */
static pthread_t net;
static void *net_body(void *arg)
{
    struct timespec ts;

    (void)arg;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    pthread_mutex_lock(&gm);
    while (held && pthread_cond_timedwait(&gc, &gm, &ts) == 0)
        ;
    held = 0;
    pthread_cond_broadcast(&gc);
    pthread_mutex_unlock(&gm);
    return NULL;
}

static void net_arm(void)
{
    TEST_ASSERT(pthread_create(&net, NULL, net_body, NULL) == 0);
}

static void net_done(void)
{
    gate_hold(0);
    pthread_join(net, NULL);
}

/* The adapter on fd ADAPTER: chips at 0x50 / 0x51 answer a read with
 * 0xA0, 0xA1, ...; `nak_next` NAKs that many next messages. `log` keeps
 * the addresses of the messages that reached it. */
#define ADAPTER 77
static int nak_next, rdwr;
static uint8_t alog[32];

int __real_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (fd != ADAPTER)
        return __real_ioctl(fd, req, arg);
    if (req == I2C_FUNCS) {
        *(unsigned long *)arg = I2C_FUNC_I2C;
        return 0;
    }
    if (req == I2C_SLAVE)
        return 0;
    if (req != I2C_RDWR) {
        errno = ENOTTY;
        return -1;
    }
    struct i2c_msg m = ((struct i2c_rdwr_ioctl_data *)arg)->msgs[0];
    int nak;

    gate_enter();
    pthread_mutex_lock(&gm);
    if ((unsigned)rdwr < sizeof(alog))
        alog[rdwr] = (uint8_t)m.addr;
    rdwr++;
    nak = nak_next > 0;
    nak_next -= nak;
    pthread_mutex_unlock(&gm);
    if (!nak && (m.flags & I2C_M_RD))
        for (unsigned i = 0; i < m.len; i++)
            m.buf[i] = (uint8_t)(0xA0 + i);
    gate_leave('I');
    if (nak) {
        errno = ENXIO;
        return -1;
    }
    return 1;
}

ssize_t __real_preadv(int fd, const struct iovec *iov, int n, off_t off);
ssize_t __real_pwritev(int fd, const struct iovec *iov, int n, off_t off);
ssize_t __wrap_preadv(int fd, const struct iovec *iov, int n, off_t off);
ssize_t __wrap_pwritev(int fd, const struct iovec *iov, int n, off_t off);
int __wrap_fdatasync(int fd);

ssize_t __wrap_preadv(int fd, const struct iovec *iov, int n, off_t off)
{
    gate_enter();
    ssize_t r = __real_preadv(fd, iov, n, off);
    gate_leave('R');
    return r;
}

ssize_t __wrap_pwritev(int fd, const struct iovec *iov, int n, off_t off)
{
    gate_enter();
    ssize_t r = __real_pwritev(fd, iov, n, off);
    gate_leave('W');
    return r;
}

int __wrap_fdatasync(int fd)
{
    (void)fd;
    gate_enter();
    gate_leave('F');
    return 0;
}

/* A device on the bus: its registers at ipa, its ring in gmem. */
struct dev {
    uint64_t ipa;
    uint32_t desc, avail, used;
    unsigned qs, next;
};

static struct dev blk = { 0x0b000200ULL, 0x0000, 0x0100, 0x0200, 8, 0 };
static struct dev rnd = { 0x0b000400ULL, 0x0300, 0x0380, 0x0400, 8, 0 };
static struct dev i2c = { 0x0b000800ULL, 0x0500, 0x0600, 0x0700, 16, 0 };

#define AVAIL(d) ((struct vring_avail *)(gmem + (d)->avail))
#define USED(d)  ((volatile struct vring_used *)(gmem + (d)->used))

static uint32_t rd(const struct dev *d, uint64_t off)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = d->ipa + off, .size = 4 };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return (uint32_t)r.value;
}

static void wr(const struct dev *d, uint64_t off, uint32_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = d->ipa + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

static void bringup(struct dev *d)
{
    memset(gmem + d->desc, 0, 16 * d->qs);
    memset(gmem + d->avail, 0, 6 + 2 * d->qs);
    memset(gmem + d->used, 0, 6 + 8 * d->qs);
    d->next = 0;
    wr(d, VIRTIO_MMIO_STATUS, 0);
    wr(d, VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES, 0);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES, 1);              /* VERSION_1 */
    wr(d, VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                              VIRTIO_CONFIG_S_FEATURES_OK);
    wr(d, VIRTIO_MMIO_QUEUE_SEL, 0);
    wr(d, VIRTIO_MMIO_QUEUE_NUM, d->qs);
    wr(d, VIRTIO_MMIO_QUEUE_DESC_LOW, d->desc);
    wr(d, VIRTIO_MMIO_QUEUE_AVAIL_LOW, d->avail);
    wr(d, VIRTIO_MMIO_QUEUE_USED_LOW, d->used);
    wr(d, VIRTIO_MMIO_QUEUE_READY, 1);
    wr(d, VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                              VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(rd(d, VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_DRIVER_OK);
}

struct seg { uint32_t addr, len; uint16_t write; };

/* Offer one chain; no notify. Returns its head. */
static uint16_t offer(struct dev *d, const struct seg *s, int n)
{
    uint16_t head = (uint16_t)(d->next % d->qs);
    struct vring_desc *t = (struct vring_desc *)(gmem + d->desc);

    for (int i = 0; i < n; i++) {
        unsigned k = d->next++ % d->qs;

        t[k] = (struct vring_desc){ .addr = s[i].addr, .len = s[i].len,
            .flags = (uint16_t)((s[i].write ? VRING_DESC_F_WRITE : 0) |
                                (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(d->next % d->qs) };
    }
    AVAIL(d)->ring[AVAIL(d)->idx % d->qs] = head;
    AVAIL(d)->idx++;
    return head;
}

/* Serve the loop until d's used ring reaches want, 10 s at most. */
static void serve_until(const struct dev *d, uint16_t want)
{
    for (int t = 0; t < 100 && USED(d)->idx != want; t++)
        loop_pass();
}

/* i2c buffers: request c's out_hdr, buffer and status. */
#define IH(c) (0x2000U + 0x100U * (c))
#define IB(c) (IH(c) + 0x10U)
#define IS(c) (IH(c) + 0xF0U)
#define A(a)  ((uint16_t)((a) << 1))
#define RDF   2U
#define FN    1U

static uint16_t i2c_req(unsigned c, uint16_t addr, uint32_t flags, uint32_t blen)
{
    uint8_t h[8] = { (uint8_t)addr, (uint8_t)(addr >> 8), 0, 0, (uint8_t)flags, 0, 0, 0 };

    memcpy(gmem + IH(c), h, sizeof(h));
    gmem[IS(c)] = 0xEE;
    return offer(&i2c, (struct seg[]){ { IH(c), 8, 0 }, { IB(c), blen, (flags & RDF) != 0 },
                                       { IS(c), 1, 1 } }, 3);
}

/* blk buffers */
#define BH   0x3000U
#define BD   0x3200U            /* 512 bytes */
#define BS   0x3500U
#define BH2  0x3600U
#define BS2  0x3700U

static void blk_hdr(uint32_t at, uint32_t type, uint64_t sector)
{
    struct virtio_blk_outhdr h = { .type = type, .sector = sector };
    memcpy(gmem + at, &h, sizeof(h));
}

/* The loop goes on while an i2c request is held at the adapter: the
 * notify returns without the request, another device on the same loop
 * is served meanwhile, and once the adapter lets go the request is
 * answered through the loop -- status, data, used length. */
static void i2c_does_not_hold_the_loop(void)
{
    uint16_t u = USED(&i2c)->idx, ur = USED(&rnd)->idx;
    int r0 = rdwr;

    memset(gmem + IB(0), 0x55, 4);
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), RDF, 4);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_get(&on_main) == 0);           /* not run on the loop */
    TEST_ASSERT(gate_wait(&waiting, 1));            /* but off it, at the adapter */
    TEST_ASSERT(USED(&i2c)->idx == u && gmem[IS(0)] == 0xEE);
    TEST_ASSERT(gate_get(&held));

    /* another device meanwhile */
    offer(&rnd, (struct seg[]){ { 0x3800, 16, 1 } }, 1);
    wr(&rnd, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(USED(&rnd)->idx == (uint16_t)(ur + 1) && USED(&rnd)->ring[ur % rnd.qs].len == 16);
    TEST_ASSERT(gate_get(&held));                   /* all while the adapter still holds */

    net_done();
    serve_until(&i2c, (uint16_t)(u + 1));
    TEST_ASSERT(USED(&i2c)->idx == (uint16_t)(u + 1));
    TEST_ASSERT(USED(&i2c)->ring[u % i2c.qs].len == 5 && gmem[IS(0)] == 0);
    TEST_ASSERT(memcmp(gmem + IB(0), "\xa0\xa1\xa2\xa3", 4) == 0);
    TEST_ASSERT(rdwr == r0 + 1);
}

/* With the adapter held, one kick of a group (A: 0x50 write, FAIL_NEXT;
 * B: 0x50 read, its end) and a request alone (C: 0x51 write). A NAKs, so
 * B fails without reaching the adapter and C runs: answered A, B, C in
 * that order, statuses ERR ERR OK, the adapter saw 0x50 then 0x51. */
static void i2c_order_and_fail_next(void)
{
    uint16_t u = USED(&i2c)->idx, h[3];
    int r0 = rdwr;

    gate_hold(1);
    net_arm();
    nak_next = 1;
    gmem[IB(0)] = 0x10;
    h[0] = i2c_req(0, A(0x50), FN, 1);
    h[1] = i2c_req(1, A(0x50), RDF, 2);
    gmem[IB(2)] = 0x77;
    h[2] = i2c_req(2, A(0x51), 0, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_get(&on_main) == 0);
    TEST_ASSERT(USED(&i2c)->idx == u);              /* nothing before the adapter answers */
    net_done();
    serve_until(&i2c, (uint16_t)(u + 3));
    TEST_ASSERT(USED(&i2c)->idx == (uint16_t)(u + 3));
    for (int k = 0; k < 3; k++)
        TEST_ASSERT(USED(&i2c)->ring[(u + k) % i2c.qs].id == h[k]);
    TEST_ASSERT(gmem[IS(0)] == 1 && gmem[IS(1)] == 1 && gmem[IS(2)] == 0);
    TEST_ASSERT(rdwr == r0 + 2 && alog[r0] == 0x50 && alog[r0 + 1] == 0x51);
    nak_next = 0;
}

/* A reset with an i2c read held at the adapter returns at once, status
 * reading 0 (the virtio-mmio driver does not read it back: the write is
 * the reset); once the adapter lets go, nothing it read reaches the
 * guest -- buffer, status, used ring -- and the device, brought up
 * again, serves the next request. */
static void i2c_reset_in_flight(void)
{
    int d0;

    memset(gmem + IB(0), 0x55, 4);
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), RDF, 4);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    d0 = gate_get(&done);
    wr(&i2c, VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(gate_get(&held));                   /* returned before the adapter */
    TEST_ASSERT(rd(&i2c, VIRTIO_MMIO_STATUS) == 0);
    uint16_t u = USED(&i2c)->idx;

    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 1));
    for (int t = 0; t < 3; t++)
        loop_pass();
    TEST_ASSERT(memcmp(gmem + IB(0), "\x55\x55\x55\x55", 4) == 0 && gmem[IS(0)] == 0xEE);
    TEST_ASSERT(USED(&i2c)->idx == u);
    bringup(&i2c);
    memset(gmem + IB(1), 0, 2);
    i2c_req(1, A(0x51), RDF, 2);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&i2c, 1);
    TEST_ASSERT(USED(&i2c)->idx == 1 && gmem[IS(1)] == 0 &&
                memcmp(gmem + IB(1), "\xa0\xa1", 2) == 0);
}

/* A reset (`stop` 0) or a queue stop (`stop` 1) with a blk read held at
 * the disk returns at once -- QUEUE_READY reads 0 right away, as the
 * virtio-mmio driver WARNs otherwise and frees the ring -- and once the
 * disk lets go nothing it read reaches the guest: data, status, used.
 * Brought up again, a flush queued behind the held read is answered on
 * the new ring, alone. */
static void blk_stop_in_flight(int stop)
{
    int d0;
    uint16_t u;

    bringup(&blk);
    memset(gmem + BD, 0x55, 512);
    blk_hdr(BH, VIRTIO_BLK_T_IN, 1);
    gmem[BS] = 0xEE;
    gate_hold(1);
    net_arm();
    offer(&blk, (struct seg[]){ { BH, 16, 0 }, { BD, 512, 1 }, { BS, 1, 1 } }, 3);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    d0 = gate_get(&done);
    u = USED(&blk)->idx;
    if (stop) {
        wr(&blk, VIRTIO_MMIO_QUEUE_READY, 0);
        TEST_ASSERT(gate_get(&held));
        TEST_ASSERT(rd(&blk, VIRTIO_MMIO_QUEUE_READY) == 0);
    } else {
        wr(&blk, VIRTIO_MMIO_STATUS, 0);
        TEST_ASSERT(gate_get(&held));
        TEST_ASSERT(rd(&blk, VIRTIO_MMIO_STATUS) == 0);
        /* up again while the read is still held: the flush waits behind it */
        bringup(&blk);
        u = 0;
        blk_hdr(BH2, VIRTIO_BLK_T_FLUSH, 0);
        gmem[BS2] = 0xEE;
        offer(&blk, (struct seg[]){ { BH2, 16, 0 }, { BS2, 1, 1 } }, 2);
        wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(gate_get(&held));
    }
    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 1));
    if (!stop) {
        serve_until(&blk, 1);
        TEST_ASSERT(USED(&blk)->idx == 1 && USED(&blk)->ring[0].id == 0 &&
                    USED(&blk)->ring[0].len == 1 && gmem[BS2] == VIRTIO_BLK_S_OK);
        u = 1;                  /* the flush alone */
    }
    for (int t = 0; t < 3; t++)
        loop_pass();
    int clean = gmem[BS] == 0xEE;

    for (unsigned i = 0; i < 512; i++)
        clean &= gmem[BD + i] == 0x55;
    TEST_ASSERT(clean);
    TEST_ASSERT(USED(&blk)->idx == u);
}

/* A write held at the disk when the device is reset: the guest may
 * reuse its buffer at once. The file gets what the buffer held when the
 * request was made, or nothing -- never what the next guest put there. */
static void blk_write_reset(int fd)
{
    uint8_t got[512];

    bringup(&blk);
    memset(gmem + BD, 0x11, 512);
    blk_hdr(BH, VIRTIO_BLK_T_OUT, 3);
    gate_hold(1);
    net_arm();
    offer(&blk, (struct seg[]){ { BH, 16, 0 }, { BD, 512, 0 }, { BS, 1, 1 } }, 3);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    int d0 = gate_get(&done);

    wr(&blk, VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(gate_get(&held));
    memset(gmem + BD, 0x22, 512);                   /* the next guest's data */
    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 1));
    TEST_ASSERT(pread(fd, got, 512, 3 * 512) == 512);
    int ok = 1;

    for (unsigned i = 0; i < 512; i++)
        ok &= got[i] == 0x11 || got[i] == 0x00;
    TEST_ASSERT(ok);
}

/* A write and a read of 300 KiB in segments that the worker's 256 KiB
 * chunks cut in the middle: the file and the guest get every byte, in
 * place. */
#define BIG  0x10000U           /* 300 KiB out, then 300 KiB in at BIG2 */
#define BIG2 0x60000U
#define BIGN (300U * 1024U)

static void blk_chunks(int fd)
{
    static uint8_t got[BIGN];
    uint16_t u;

    bringup(&blk);
    for (unsigned i = 0; i < BIGN; i++)
        gmem[BIG + i] = (uint8_t)(i * 7 + i / 4096);
    memset(gmem + BIG2, 0, BIGN);
    blk_hdr(BH, VIRTIO_BLK_T_OUT, 8);
    offer(&blk, (struct seg[]){ { BH, 16, 0 }, { BIG, 100U << 10, 0 }, { BIG + (100U << 10), 150U << 10, 0 },
                                { BIG + (250U << 10), 50U << 10, 0 }, { BS, 1, 1 } }, 5);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&blk, 1);
    TEST_ASSERT(USED(&blk)->idx == 1 && gmem[BS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(pread(fd, got, BIGN, 8 * 512) == (ssize_t)BIGN && memcmp(got, gmem + BIG, BIGN) == 0);
    blk_hdr(BH, VIRTIO_BLK_T_IN, 8);
    offer(&blk, (struct seg[]){ { BH, 16, 0 }, { BIG2, 200U << 10, 1 }, { BIG2 + (200U << 10), 100U << 10, 1 },
                                { BS, 1, 1 } }, 4);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&blk, 2);
    u = USED(&blk)->idx;
    TEST_ASSERT(u == 2 && USED(&blk)->ring[1].len == BIGN + 1 && gmem[BS] == VIRTIO_BLK_S_OK);
    TEST_ASSERT(memcmp(gmem + BIG2, gmem + BIG, BIGN) == 0);
}

/* A write of two chunks held at its first when the device is reset: the
 * second is never written, and the first holds the request's data or
 * nothing -- not what the guest put in the buffer after the reset. */
static void blk_long_write_reset(int fd)
{
    static uint8_t got[BIGN];
    int ok = 1;

    bringup(&blk);
    memset(gmem + BIG, 0x11, BIGN);
    TEST_ASSERT(pwrite(fd, memset(got, 0, BIGN), BIGN, 8 * 512) == (ssize_t)BIGN);
    blk_hdr(BH, VIRTIO_BLK_T_OUT, 8);
    gate_hold(1);
    net_arm();
    offer(&blk, (struct seg[]){ { BH, 16, 0 }, { BIG, BIGN, 0 }, { BS, 1, 1 } }, 3);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    int d0 = gate_get(&done);

    wr(&blk, VIRTIO_MMIO_STATUS, 0);
    TEST_ASSERT(gate_get(&held));
    memset(gmem + BIG, 0x22, BIGN);
    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 1));
    for (int t = 0; t < 3; t++)
        loop_pass();
    TEST_ASSERT(gate_get(&done) == d0 + 1);
    pthread_mutex_lock(&gm);
    TEST_ASSERT(strcmp(order, "W") == 0);
    pthread_mutex_unlock(&gm);
    TEST_ASSERT(pread(fd, got, BIGN, 8 * 512) == (ssize_t)BIGN);
    for (unsigned i = 0; i < BIGN; i++)
        ok &= i < 256U * 1024U ? got[i] == 0x11 || got[i] == 0 : got[i] == 0;
    TEST_ASSERT(ok);
}

/* A job of two i2c requests, the first held at the adapter when the
 * device is reset: the second never reaches the adapter. */
static void i2c_reset_stops_the_job(void)
{
    int r0 = rdwr, d0;

    bringup(&i2c);
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), RDF, 2);
    gmem[IB(1)] = 0x44;
    i2c_req(1, A(0x51), 0, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    d0 = gate_get(&done);
    wr(&i2c, VIRTIO_MMIO_STATUS, 0);
    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 1));
    for (int t = 0; t < 3; t++)
        loop_pass();
    TEST_ASSERT(rdwr == r0 + 1 && alog[r0] == 0x50 && gate_get(&done) == d0 + 1);
    TEST_ASSERT(USED(&i2c)->idx == 0 && gmem[IS(0)] == 0xEE && gmem[IS(1)] == 0xEE);
}

/* An i2c kick while a job is out at the adapter is not taken then; once
 * the job is answered the next one runs, and both are answered in order. */
static void i2c_kick_while_busy(void)
{
    uint16_t h[2];
    int r0 = rdwr;

    bringup(&i2c);
    gate_hold(1);
    net_arm();
    h[0] = i2c_req(0, A(0x50), RDF, 2);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    gmem[IB(1)] = 0x10;
    h[1] = i2c_req(1, A(0x51), 0, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_get(&on_main) == 0 && gate_get(&waiting) == 1 && USED(&i2c)->idx == 0);
    net_done();
    serve_until(&i2c, 2);
    TEST_ASSERT(USED(&i2c)->idx == 2 && USED(&i2c)->ring[0].id == h[0] && USED(&i2c)->ring[1].id == h[1]);
    TEST_ASSERT(gmem[IS(0)] == 0 && gmem[IS(1)] == 0 && rdwr == r0 + 2 && alog[r0 + 1] == 0x51);
}

/* A group the loop took in part: its first request, a FAIL_NEXT write,
 * is held at the adapter when the driver adds the second, without a kick.
 * The write fails; the second is taken up as the first is answered and
 * fails without reaching the adapter. The group ended, the next request
 * runs. */
static void i2c_fail_next_across_jobs(void)
{
    int r0 = rdwr;

    bringup(&i2c);
    nak_next = 1;
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), FN, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    i2c_req(1, A(0x51), RDF, 2);
    net_done();
    serve_until(&i2c, 2);
    TEST_ASSERT(USED(&i2c)->idx == 2 && gmem[IS(0)] == 1 && gmem[IS(1)] == 1);
    TEST_ASSERT(rdwr == r0 + 1 && nak_next == 0);
    i2c_req(2, A(0x51), RDF, 2);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&i2c, 3);
    TEST_ASSERT(USED(&i2c)->idx == 3 && gmem[IS(2)] == 0 && rdwr == r0 + 2);
}

/* A failed FAIL_NEXT request answered with a chain the ring code refuses
 * behind it: the device needs a reset, and after it the first request
 * runs. */
static void i2c_reset_ends_fail_next(void)
{
    int r0 = rdwr;

    bringup(&i2c);
    nak_next = 1;
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), FN, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    AVAIL(&i2c)->ring[AVAIL(&i2c)->idx % i2c.qs] = 0xff;   /* no such descriptor */
    AVAIL(&i2c)->idx++;
    net_done();
    serve_until(&i2c, 1);
    TEST_ASSERT(USED(&i2c)->idx == 1 && gmem[IS(0)] == 1 && nak_next == 0);
    bringup(&i2c);
    i2c_req(0, A(0x51), RDF, 2);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&i2c, 1);
    TEST_ASSERT(USED(&i2c)->idx == 1 && gmem[IS(0)] == 0 && rdwr == r0 + 2);
}

/* A FAIL_NEXT read held at the adapter when the device is reset: the
 * stale job ends failed, and the first request after the reset -- kicked
 * while that job was out -- runs. */
static void i2c_stale_fail_next(void)
{
    int r0 = rdwr;
    uint16_t h;

    bringup(&i2c);
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), RDF | FN, 2);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    bringup(&i2c);
    h = i2c_req(1, A(0x51), RDF, 2);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    net_done();
    serve_until(&i2c, 1);
    TEST_ASSERT(USED(&i2c)->idx == 1 && USED(&i2c)->ring[0].id == h && gmem[IS(1)] == 0);
    TEST_ASSERT(rdwr == r0 + 2 && gmem[IS(0)] == 0xEE);
}

/* A queue stop (QUEUE_READY 0) with an i2c read held returns at once and
 * reads 0; nothing of the read lands once the adapter lets go. */
static void i2c_stop_in_flight(void)
{
    int d0;

    bringup(&i2c);
    memset(gmem + IB(0), 0x55, 4);
    gate_hold(1);
    net_arm();
    i2c_req(0, A(0x50), RDF, 4);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    d0 = gate_get(&done);
    wr(&i2c, VIRTIO_MMIO_QUEUE_READY, 0);
    TEST_ASSERT(gate_get(&held) && rd(&i2c, VIRTIO_MMIO_QUEUE_READY) == 0);
    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 1));
    for (int t = 0; t < 3; t++)
        loop_pass();
    TEST_ASSERT(memcmp(gmem + IB(0), "\x55\x55\x55\x55", 4) == 0 && gmem[IS(0)] == 0xEE);
    TEST_ASSERT(USED(&i2c)->idx == 0);
}

/* A header shorter than one where guest RAM ends: the loop reads nothing
 * past the segment, and the request is answered IOERR. */
static void blk_short_header_at_end(void)
{
    bringup(&blk);
    gmem[BS] = 0xEE;
    offer(&blk, (struct seg[]){ { TAIL, 8, 0 }, { BS, 1, 1 } }, 2);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&blk, 1);
    TEST_ASSERT(USED(&blk)->idx == 1 && gmem[BS] == VIRTIO_BLK_S_IOERR);
}

/* A job that ends in a failed FAIL_NEXT request with nothing more on the
 * ring -- a transfer Linux could queue only in part -- does not fail the
 * next job's first. A write's buffer is the driver's: what the guest puts
 * there while the message is at the adapter stays. */
static void i2c_job_bounds(void)
{
    int r0 = rdwr;

    bringup(&i2c);
    nak_next = 1;
    gmem[IB(0)] = 0x10;
    i2c_req(0, A(0x50), FN, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    serve_until(&i2c, 1);
    TEST_ASSERT(USED(&i2c)->idx == 1 && gmem[IS(0)] == 1 && nak_next == 0);
    gate_hold(1);
    net_arm();
    gmem[IB(1)] = 0x20;
    i2c_req(1, A(0x50), 0, 1);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 1));
    gmem[IB(1)] = 0x99;
    net_done();
    serve_until(&i2c, 2);
    TEST_ASSERT(USED(&i2c)->idx == 2 && gmem[IS(1)] == 0 && gmem[IB(1)] == 0x99 && rdwr == r0 + 2);
}

/* The DM's exit and the guest's reboot reset every device
 * (virtio_reset_all, launch_stop): with an i2c read and a blk read held,
 * it returns at once, and nothing reaches the guest afterwards. */
static void reset_all_in_flight(void)
{
    bringup(&blk);
    bringup(&i2c);
    memset(gmem + BD, 0x55, 512);
    memset(gmem + IB(0), 0x55, 4);
    gmem[BS] = 0xEE;
    blk_hdr(BH, VIRTIO_BLK_T_IN, 1);
    gate_hold(1);
    net_arm();
    offer(&blk, (struct seg[]){ { BH, 16, 0 }, { BD, 512, 1 }, { BS, 1, 1 } }, 3);
    wr(&blk, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    i2c_req(0, A(0x50), RDF, 4);
    wr(&i2c, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    TEST_ASSERT(gate_wait(&waiting, 2));            /* both off the loop, held */
    int d0 = gate_get(&done);

    virtio_reset_all();
    TEST_ASSERT(gate_get(&held));
    net_done();
    TEST_ASSERT(gate_wait(&done, d0 + 2));
    for (int t = 0; t < 3; t++)
        loop_pass();
    int clean = gmem[BS] == 0xEE && gmem[IS(0)] == 0xEE;

    for (unsigned i = 0; i < 512; i++)
        clean &= gmem[BD + i] == 0x55;
    TEST_ASSERT(clean && memcmp(gmem + IB(0), "\x55\x55\x55\x55", 4) == 0);
    TEST_ASSERT(USED(&blk)->idx == 0 && USED(&i2c)->idx == 0);
}

int main(void)
{
    int fd = memfd_create("dmstall-test", MFD_CLOEXEC), rfd[2];
    char path[32];
    uint8_t allow[VIRTIO_I2C_ADDRS] = { 0 };
    static uint8_t zero[1U << 20];

    setvbuf(stdout, NULL, _IONBF, 0);
    main_tid = pthread_self();
    tail = calloc(1, 8);
    TEST_ASSERT(tail != NULL);
    TEST_ASSERT(fd >= 0 && pwrite(fd, zero, sizeof(zero), 0) == (ssize_t)sizeof(zero));
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    TEST_ASSERT(pipe(rfd) == 0 && write(rfd[1], zero, 4096) == 4096);   /* rnd's source */
    allow[0x50] = allow[0x51] = 1;
    TEST_ASSERT(virtio_block_init(NULL, &(struct virtio_where){ .ipa = blk.ipa, .irq = 98, .slot = -1 },
                                  path) == 0);
    TEST_ASSERT(virtio_rnd_init(NULL, &(struct virtio_where){ .ipa = rnd.ipa, .irq = 99, .slot = -1 },
                                rfd[0]) == 0);
    TEST_ASSERT(virtio_i2c_init(NULL, &(struct virtio_where){ .ipa = i2c.ipa, .irq = 101, .slot = -1 },
                                ADAPTER, allow) == 0);
    bringup(&blk);
    bringup(&rnd);
    bringup(&i2c);

    i2c_does_not_hold_the_loop();
    i2c_order_and_fail_next();
    i2c_reset_in_flight();
    blk_stop_in_flight(0);
    blk_stop_in_flight(1);
    blk_write_reset(fd);
    reset_all_in_flight();
    blk_chunks(fd);
    blk_long_write_reset(fd);
    i2c_reset_stops_the_job();
    i2c_kick_while_busy();
    i2c_stop_in_flight();
    i2c_job_bounds();
    i2c_fail_next_across_jobs();
    i2c_reset_ends_fail_next();
    i2c_stale_fail_next();
    blk_short_header_at_end();

    free(tail);
    close(fd);
    printf("dm_stall %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

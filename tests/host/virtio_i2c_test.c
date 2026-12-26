/* SPDX-License-Identifier: BSD-3-Clause */
/* The port of ACRN's virtio-i2c backend driven through the virtio-mmio
 * registers like a guest driver. The adapter is a fake behind ioctl
 * (-Wl,--wrap=ioctl): every message that reaches it is recorded, so what
 * the allow-list and the chain checks let through is known exactly. The
 * backend's worker sends them; its completion fd is served the way the
 * DM's loop would serve it. */
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_i2c.h"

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

static int pulses;
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    pulses++;
    return 0;
}

/* the transport's eventfd path, which this backend does not take. */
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

/* The worker's completion source as dm_run sees it: its callback runs
 * only while enabled, on the loop's (here the main) thread. */
static int ev_fd = -1, ev_on;
static void (*ev_cb)(void *);
static void *ev_arg;

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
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

/* The fake adapter on fd ADAPTER: its functionality, an address a driver
 * owns (I2C_SLAVE says EBUSY), one that NAKs, and the last message. */
#define ADAPTER 77
static unsigned long funcs = I2C_FUNC_I2C;
static int busy = -1, nak = -1, rdwr, multi;
static struct i2c_msg last;
static uint8_t last_buf[16];

int __real_ioctl(int fd, unsigned long req, ...);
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
        *(unsigned long *)arg = funcs;
        return 0;
    }
    if (req == I2C_SLAVE) {
        errno = EBUSY;
        return (long)arg == busy ? -1 : 0;
    }
    if (req != I2C_RDWR) {
        errno = ENOTTY;
        return -1;
    }
    struct i2c_rdwr_ioctl_data *d = arg;
    multi += d->nmsgs != 1;     /* the worker's thread: checked on main's */
    rdwr++;
    last = d->msgs[0];
    if (last.addr == nak) {
        errno = ENXIO;
        return -1;
    }
    for (unsigned i = 0; i < last.len && i < sizeof(last_buf); i++) {
        if (last.flags & I2C_M_RD)
            last.buf[i] = (uint8_t)(0xA0 + i);     /* the chip's registers */
        else
            last_buf[i] = last.buf[i];
    }
    return 1;
}

#define IPA 0x0b000800ULL
#define QS  16U
#define DESC(i) (((struct vring_desc *)gmem)[i])
#define AVAIL   ((struct vring_avail *)(gmem + 0x100))
#define USED    ((struct vring_used *)(gmem + 0x200))
#define BUF     0x4000U                 /* chain c's descriptor i at BUF + 0x400c + 0x100i */
#define AT(c, i) (gmem + BUF + 0x400 * (c) + 0x100 * (i))

static uint64_t rd(uint64_t off)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = IPA + off, .size = 4 };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
static void wr(uint64_t off, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = IPA + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

static void bring_up(void)
{
    wr(VIRTIO_MMIO_STATUS, 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* ZERO_LENGTH_REQUEST */
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* VERSION_1 */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_FEATURES_OK);
    wr(VIRTIO_MMIO_QUEUE_SEL, 0);
    wr(VIRTIO_MMIO_QUEUE_NUM, QS);
    wr(VIRTIO_MMIO_QUEUE_DESC_LOW, 0);
    wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, 0x100);
    wr(VIRTIO_MMIO_QUEUE_USED_LOW, 0x200);
    wr(VIRTIO_MMIO_QUEUE_READY, 1);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

/* Queue chain c of n descriptors (len[i], flags fl[i]) without notifying;
 * `far` moves descriptor 1 outside guest RAM. Returns its head. */
static unsigned next_desc;
static uint16_t queue(unsigned c, unsigned n, const uint32_t *len, const uint16_t *fl, int far)
{
    uint16_t head = (uint16_t)(next_desc % QS);

    for (unsigned i = 0; i < n; i++) {
        unsigned d = next_desc++ % QS;
        DESC(d) = (struct vring_desc){ .addr = (uint64_t)(AT(c, i) - gmem), .len = len[i],
            .flags = (uint16_t)(fl[i] | (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(next_desc % QS) };
        if (far && i == 1)
            DESC(d).addr = GMEM;
    }
    AVAIL->ring[AVAIL->idx % QS] = head;
    AVAIL->idx++;
    return head;
}

/* Chain c's out_hdr, and its status byte (descriptor `last`) set to 0xEE. */
static void hdr(unsigned c, uint16_t addr, uint32_t flags, unsigned last)
{
    uint8_t h[8] = { (uint8_t)addr, (uint8_t)(addr >> 8), 0, 0, (uint8_t)flags,
                     (uint8_t)(flags >> 8), (uint8_t)(flags >> 16), (uint8_t)(flags >> 24) };
    memcpy(AT(c, 0), h, sizeof(h));
    *AT(c, last) = 0xEE;
}

/* Notify and serve the completion source, 10 s at most; `n` used entries
 * must come back, in order, for the heads given. Returns the used length
 * of entry k through len[k]. */
static void notify(unsigned n, const uint16_t *head, uint32_t *len)
{
    uint16_t used0 = USED->idx;

    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    for (int t = 0; t < 100 && USED->idx != (uint16_t)(used0 + n); t++) {
        struct pollfd p = { .fd = ev_on ? ev_fd : -1, .events = POLLIN };

        if (poll(&p, 1, 100) == 1)
            ev_cb(ev_arg);
    }
    TEST_ASSERT(USED->idx == (uint16_t)(used0 + n));
    for (unsigned k = 0; k < n; k++) {
        TEST_ASSERT(USED->ring[(used0 + k) % QS].id == head[k]);
        len[k] = USED->ring[(used0 + k) % QS].len;
    }
}

static const uint16_t R = 0, W = VRING_DESC_F_WRITE;
#define A(a) ((uint16_t)((a) << 1))
#define RDF  2U         /* VIRTIO_I2C_FLAGS_M_RD */
#define FN   1U         /* VIRTIO_I2C_FLAGS_FAIL_NEXT */

/* One request alone: out_hdr, an optional buffer of `blen` bytes (its
 * direction from the flag unless `bfl` overrides), status. */
static uint32_t one(uint16_t addr, uint32_t flags, uint32_t blen)
{
    uint16_t h;
    uint32_t used;

    if (blen) {
        hdr(0, addr, flags, 2);
        h = queue(0, 3, (uint32_t[]){ 8, blen, 1 },
                  (uint16_t[]){ R, (flags & RDF) ? W : R, W }, 0);
    } else {
        hdr(0, addr, flags, 1);
        h = queue(0, 2, (uint32_t[]){ 8, 1 }, (uint16_t[]){ R, W }, 0);
    }
    notify(1, &h, &used);
    return used;
}

/* A malformed chain: returned with used 0, status untouched, no ioctl. */
static void refused(unsigned n, const uint32_t *len, const uint16_t *fl, uint32_t flags, int far)
{
    int before = rdwr;
    uint16_t h;
    uint32_t used = 99;

    hdr(0, A(0x50), flags, n - 1);
    h = queue(0, n, len, fl, far);
    notify(1, &h, &used);
    TEST_ASSERT(used == 0 && *AT(0, n - 1) == 0xEE && rdwr == before);
}

int main(void)
{
    uint8_t allow[VIRTIO_I2C_ADDRS], none[VIRTIO_I2C_ADDRS] = { 0 };
    unsigned long long ok, failed, denied, nref;
    int bus;

    /* The option: decimal bus, distinct hex 7-bit addresses 0x08-0x77. */
    TEST_ASSERT(virtio_i2c_parse("0:50:51", &bus, allow) == 0 && bus == 0);
    for (int a = 0; a < VIRTIO_I2C_ADDRS; a++)
        TEST_ASSERT(allow[a] == (a == 0x50 || a == 0x51));
    TEST_ASSERT(virtio_i2c_parse("12:0x1c:08:77", &bus, allow) == 0 && bus == 12 &&
                allow[0x1c] && allow[0x08] && allow[0x77] && !allow[0x50]);
    static const char *bad[] = { "", "0", "0:", "x:50", "0:50:50", "0:07", "0:78", "0:0",
                                 "0:80", "0:50,1:51", "-1:50", "0:zz", "0:50:", "0::50" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        TEST_ASSERT(virtio_i2c_parse(bad[i], &bus, allow) == -EINVAL);
    TEST_ASSERT(virtio_i2c_parse("0:50:51", &bus, allow) == 0);

    /* Only a plain-I2C adapter, and no address a Service VM driver owns. */
    const struct virtio_where w = { .ipa = IPA, .irq = 101, .slot = -1 };
    funcs = 0x0eff0000UL;                       /* SMBus only, as i2c-stub */
    TEST_ASSERT(virtio_i2c_init(NULL, &w, ADAPTER, allow) == -EOPNOTSUPP);
    funcs = I2C_FUNC_I2C;
    busy = 0x51;
    TEST_ASSERT(virtio_i2c_init(NULL, &w, ADAPTER, allow) == -EBUSY);
    busy = -1;
    TEST_ASSERT(virtio_i2c_init(NULL, &w, ADAPTER, allow) == 0);
    TEST_ASSERT(virtio_i2c_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 102,
                                .slot = -1 }, ADAPTER, none) == -EBUSY);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 34);      /* I2C adapter */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1); /* ZERO_LENGTH_REQUEST */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1); /* VERSION_1 */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 0);           /* no config space */
    bring_up();

    /* A write to an allowed address: one I2C_RDWR message, the guest's
     * bytes, status OK; only the status was written (used 1). */
    memcpy(AT(0, 1), "\x10\x5a", 2);
    TEST_ASSERT(one(A(0x50), 0, 2) == 1 && *AT(0, 2) == 0);
    TEST_ASSERT(rdwr == 1 && last.addr == 0x50 && last.flags == 0 && last.len == 2 &&
                memcmp(last_buf, "\x10\x5a", 2) == 0);
    TEST_ASSERT(pulses == 1 && (rd(VIRTIO_MMIO_INTERRUPT_STATUS) & 1));

    /* A read: the adapter's bytes land in the guest's buffer, used 1 + 4. */
    memset(AT(0, 1), 0, 4);
    TEST_ASSERT(one(A(0x51), RDF, 4) == 5 && *AT(0, 2) == 0);
    TEST_ASSERT(rdwr == 2 && last.addr == 0x51 && last.flags == I2C_M_RD && last.len == 4 &&
                memcmp(AT(0, 1), "\xa0\xa1\xa2\xa3", 4) == 0);

    /* A zero-length request (the feature is offered): a message of 0 bytes. */
    TEST_ASSERT(one(A(0x50), 0, 0) == 1 && *AT(0, 1) == 0);
    TEST_ASSERT(rdwr == 3 && last.addr == 0x50 && last.len == 0 && last.buf == NULL);

    /* Off the list -- another 7-bit address, general call, an odd or a
     * 10-bit encoding -- MSG_ERR, the adapter untouched; a read's buffer
     * too. */
    memset(AT(0, 1), 0x55, 4);
    TEST_ASSERT(one(A(0x52), RDF, 4) == 1 && *AT(0, 2) == 1);
    TEST_ASSERT(memcmp(AT(0, 1), "\x55\x55\x55\x55", 4) == 0);
    TEST_ASSERT(one(A(0x00), 0, 1) == 1 && *AT(0, 2) == 1);
    TEST_ASSERT(one(A(0x50) | 1, 0, 1) == 1 && *AT(0, 2) == 1);
    TEST_ASSERT(one((uint16_t)(A(0x50) | 0x100), 0, 1) == 1 && *AT(0, 2) == 1);
    TEST_ASSERT(one(0xF0A0, 0, 1) == 1 && *AT(0, 2) == 1);
    TEST_ASSERT(rdwr == 3);

    /* The adapter NAKs: MSG_ERR, the read buffer not counted as written. */
    nak = 0x51;
    TEST_ASSERT(one(A(0x51), RDF, 4) == 1 && *AT(0, 2) == 1 && rdwr == 4);
    nak = -1;

    /* A group (FAIL_NEXT on all but the last), queued whole before one
     * notify like the Linux driver: write-then-read both executed; after a
     * denied first request the rest of the group fails without an ioctl,
     * and the request after the group runs again. */
    uint16_t h[3];
    uint32_t used[3];
    hdr(0, A(0x50), FN, 2);
    *AT(0, 1) = 0x10;
    h[0] = queue(0, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, W }, 0);
    hdr(1, A(0x50), RDF, 2);
    h[1] = queue(1, 3, (uint32_t[]){ 8, 2, 1 }, (uint16_t[]){ R, W, W }, 0);
    notify(2, h, used);
    TEST_ASSERT(used[0] == 1 && used[1] == 3 && *AT(0, 2) == 0 && *AT(1, 2) == 0 && rdwr == 6);
    hdr(0, A(0x53), FN, 2);
    h[0] = queue(0, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, W }, 0);
    hdr(1, A(0x50), RDF | FN, 2);
    h[1] = queue(1, 3, (uint32_t[]){ 8, 2, 1 }, (uint16_t[]){ R, W, W }, 0);
    hdr(2, A(0x50), RDF, 2);
    h[2] = queue(2, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, W, W }, 0);
    notify(3, h, used);
    TEST_ASSERT(*AT(0, 2) == 1 && *AT(1, 2) == 1 && *AT(2, 2) == 1 && rdwr == 6);
    TEST_ASSERT(used[0] == 1 && used[1] == 1 && used[2] == 1);
    hdr(0, A(0x53), FN, 2);
    h[0] = queue(0, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, W }, 0);
    hdr(1, A(0x50), 0, 2);
    h[1] = queue(1, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, W }, 0);
    hdr(2, A(0x50), RDF, 2);
    h[2] = queue(2, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, W, W }, 0);
    notify(3, h, used);
    TEST_ASSERT(*AT(0, 2) == 1 && *AT(1, 2) == 1 && *AT(2, 2) == 0 && rdwr == 7);

    /* Malformed chains: refused whole, nothing written or sent. */
    refused(3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ W, R, W }, 0, 0);    /* hdr writable */
    refused(3, (uint32_t[]){ 7, 1, 1 }, (uint16_t[]){ R, R, W }, 0, 0);    /* hdr short */
    refused(3, (uint32_t[]){ 9, 1, 1 }, (uint16_t[]){ R, R, W }, 0, 0);    /* hdr long */
    refused(3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, R }, 0, 0);    /* status readable */
    refused(3, (uint32_t[]){ 8, 1, 2 }, (uint16_t[]){ R, R, W }, 0, 0);    /* status 2 bytes */
    refused(3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, W, W }, 0, 0);    /* write, buf writable */
    refused(3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, W }, RDF, 0);  /* read, buf readable */
    refused(3, (uint32_t[]){ 8, 0, 1 }, (uint16_t[]){ R, R, W }, 0, 0);    /* empty buffer */
    refused(3, (uint32_t[]){ 8, 8193, 1 }, (uint16_t[]){ R, R, W }, 0, 0); /* over 8192 */
    refused(3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, W }, 4, 0);    /* unknown flag */
    refused(1, (uint32_t[]){ 8 }, (uint16_t[]){ W }, 0, 0);                /* one descriptor */
    /* A refused request with FAIL_NEXT is no request: the next one runs. */
    hdr(0, A(0x50), FN, 2);
    h[0] = queue(0, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, R, R }, 0);
    hdr(1, A(0x50), RDF, 2);
    h[1] = queue(1, 3, (uint32_t[]){ 8, 1, 1 }, (uint16_t[]){ R, W, W }, 0);
    notify(2, h, used);
    TEST_ASSERT(used[0] == 0 && used[1] == 2 && *AT(1, 2) == 0 && rdwr == 8);

    /* Biggest buffer i2c-dev takes. */
    TEST_ASSERT(one(A(0x50), RDF, 8192) == 8193 && rdwr == 9 && last.len == 8192);

    virtio_i2c_counts(&ok, &failed, &denied, &nref);
    TEST_ASSERT(ok == 8 && failed == 4 && denied == 7 && nref == 12);

    /* A chain the ring code refuses -- its head past the ring, avail->idx
     * moved past the ring, four descriptors, a buffer outside guest RAM --
     * reaches no adapter and puts the device in NEEDS_RESET with the
     * configuration change raised. The first two leave no used entry:
     * there is no such chain to return. After a reset requests run again. */
    for (int k = 0; k < 4; k++) {
        memset(gmem, 0, 0x300);
        next_desc = 0;
        bring_up();
        hdr(0, A(0x50), 0, 3);
        if (k == 0) {
            AVAIL->ring[0] = QS;
            AVAIL->idx = 1;
        } else if (k == 1) {
            AVAIL->idx = QS + 1;
        } else {
            queue(0, k == 2 ? 4 : 3, (uint32_t[]){ 8, 1, 1, 1 },
                  (uint16_t[]){ R, R, k == 2 ? R : W, W }, k == 3);
        }
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(rdwr == 9 && (rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
        TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);
        TEST_ASSERT(k >= 2 || USED->idx == 0);
    }
    memset(gmem, 0, 0x300);
    next_desc = 0;
    bring_up();
    TEST_ASSERT(!(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(one(A(0x50), RDF, 2) == 3 && rdwr == 10);
    TEST_ASSERT(multi == 0);                    /* one message per I2C_RDWR */

    printf("virtio_i2c %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

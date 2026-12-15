/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtio-input backend driven through the virtio-mmio
 * registers like a guest driver. Its evdev is one end of a socket pair
 * (the test writes struct input_event into the other and reads the
 * status events back), and its EVIOCG* ioctls reach this file's ioctl(),
 * which the link puts before libc's: a keyboard-and-mouse the test
 * describes, answering as evdev does. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/virtio_input.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_input.h"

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

/* The DM's event-source table, as the backend sees it. */
static void (*src_cb)(void *);
static int src_fd = -1, src_on = -1;
int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    (void)arg;
    src_fd = fd;
    src_cb = cb;
    src_on = 0;
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    if (fd == src_fd)
        src_on = on;
}

/* The evdev behind the fd: name, ids, INPUT_PROP_POINTER, KEY_A and
 * BTN_LEFT, REL_X and REL_Y, ABS_X, LED_CAPSL, SW_MACHINE_COVER (the
 * 17th switch: 3 bytes). */
static const char NAME[] = "hyper test input";
static int not_evdev, grabbed, odd_requests;
static unsigned int asked;                  /* event types EVIOCGBIT was sent for */

static void set_bit(uint8_t *b, unsigned int bit)
{
    b[bit / 8] |= (uint8_t)(1U << (bit % 8));
}

int ioctl(int fd, unsigned long req, ...)
{
    uint8_t bits[KEY_CNT / 8] = { 0 };
    unsigned int nr = _IOC_NR(req), len = _IOC_SIZE(req), n = 0;
    va_list ap;
    void *arg = NULL;

    (void)fd;
    va_start(ap, req);
    if (req == EVIOCGRAB)
        grabbed = va_arg(ap, int);              /* an int, not a pointer */
    else
        arg = va_arg(ap, void *);
    va_end(ap);
    if (not_evdev) {
        errno = ENOTTY;
        return -1;
    }
    if (req == EVIOCGRAB)
        return 0;
    if (req == EVIOCGVERSION) {
        *(int *)arg = EV_VERSION;
        return 0;
    }
    if (req == EVIOCGID) {
        *(struct input_id *)arg = (struct input_id){ BUS_VIRTUAL, 0x1234, 0x5678, 0x0102 };
        return 0;
    }
    if (req == EVIOCGABS(ABS_X)) {
        *(struct input_absinfo *)arg = (struct input_absinfo){ .minimum = -100, .maximum = 1023,
            .fuzz = 4, .flat = 8, .resolution = 10 };
        return 0;
    }
    if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGNAME(0))) {
        n = sizeof(NAME) < len ? sizeof(NAME) : len;
        memcpy(arg, NAME, n);
        return (int)n;
    }
    if (_IOC_TYPE(req) == 'E' && _IOC_DIR(req) == _IOC_READ && nr >= _IOC_NR(EVIOCGBIT(0, 0)) &&
        nr < _IOC_NR(EVIOCGBIT(EV_MAX + 1, 0)))
        asked |= 1U << (nr - _IOC_NR(EVIOCGBIT(0, 0)));
    if (_IOC_TYPE(req) != 'E')
        ;                                       /* falls to the odd ones */
    else if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGPROP(0)))
        set_bit(bits, INPUT_PROP_POINTER), n = INPUT_PROP_CNT / 8;
    else if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGBIT(EV_KEY, 0)))
        set_bit(bits, KEY_A), set_bit(bits, BTN_LEFT), n = sizeof(bits);
    else if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGBIT(EV_REL, 0)))
        set_bit(bits, REL_X), set_bit(bits, REL_Y), n = 8;
    else if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGBIT(EV_ABS, 0)))
        set_bit(bits, ABS_X), n = 8;
    else if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGBIT(EV_LED, 0)))
        set_bit(bits, LED_CAPSL), n = 8;
    else if (_IOC_DIR(req) == _IOC_READ && nr == _IOC_NR(EVIOCGBIT(EV_SW, 0)))
        set_bit(bits, SW_MACHINE_COVER), n = 8;
    else if (_IOC_DIR(req) == _IOC_READ && nr >= _IOC_NR(EVIOCGBIT(0, 0)) &&
             nr < _IOC_NR(EVIOCGBIT(EV_MAX + 1, 0)))
        n = 8;                                  /* a type with no codes */
    else {
        odd_requests++;                         /* nothing the backend should send */
        errno = EINVAL;
        return -1;
    }
    n = n < len ? n : len;                      /* evdev copies at most len */
    memcpy(arg, bits, n);
    return (int)n;
}

#define IPA 0x0b000800ULL
#define QS  8U
static const uint64_t ring_base[2] = { 0x0000, 0x1000 };    /* event, status */
#define DESC(q, i) (((struct vring_desc *)(gmem + ring_base[q]))[i])
#define AVAIL(q)   ((struct vring_avail *)(gmem + ring_base[q] + 0x100))
#define USED(q)    ((struct vring_used *)(gmem + ring_base[q] + 0x200))
#define BUF(q, i)  (0x4000U + 0x1000U * (q) + 0x40U * (i))
#define TABLE      0x8000U                  /* indirect tables, 0x40 apart */
#define IBUF       0x9000U                  /* their event buffers, 0x40 apart */
#define RING       ((1U << VIRTIO_RING_F_INDIRECT_DESC) | (1U << VIRTIO_RING_F_EVENT_IDX))
#define USED_EVENT(q)  (AVAIL(q)->ring[QS])
#define AVAIL_EVENT(q) (*(volatile uint16_t *)(gmem + ring_base[q] + 0x200 + 4 + 8 * QS))

static uint64_t mmio(int dir, uint64_t off, int size, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = (uint32_t)dir, .addr = IPA + off, .size = (uint64_t)size,
                               .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
#define rd(off)        mmio(HV_HSM_IO_DIR_READ, (off), 4, 0)
#define wr(off, v)     (void)mmio(HV_HSM_IO_DIR_WRITE, (off), 4, (v))
#define CFG(f)         (VIRTIO_MMIO_CONFIG + offsetof(struct virtio_input_config, f))

/* select / subsel as Linux writes them (a byte each); the size it reads. */
static unsigned int query(uint8_t select, uint8_t subsel)
{
    (void)mmio(HV_HSM_IO_DIR_WRITE, CFG(select), 1, select);
    (void)mmio(HV_HSM_IO_DIR_WRITE, CFG(subsel), 1, subsel);
    return (unsigned int)mmio(HV_HSM_IO_DIR_READ, CFG(size), 1, 0);
}

static uint8_t ubyte(unsigned int i)
{
    return (uint8_t)mmio(HV_HSM_IO_DIR_READ, CFG(u) + i, 1, 0);
}

/* A driver's bring-up, negotiating `ring` (ring feature bits) too. */
static void bring_up(uint32_t ring)
{
    wr(VIRTIO_MMIO_STATUS, 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, ring);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* VERSION_1 */
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK);
    for (unsigned q = 0; q < 2; q++) {
        wr(VIRTIO_MMIO_QUEUE_SEL, q);
        wr(VIRTIO_MMIO_QUEUE_NUM, QS);
        wr(VIRTIO_MMIO_QUEUE_DESC_LOW, ring_base[q]);
        wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, ring_base[q] + 0x100);
        wr(VIRTIO_MMIO_QUEUE_USED_LOW, ring_base[q] + 0x200);
        wr(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                           VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_FEATURES_OK);     /* the features taken */
}

/* The driver adds one buffer of `len` bytes and flags `fl` (a chain of
 * two when `len2` is non-zero) to queue q; notify when asked. */
static unsigned next_desc[2], next_buf[2];
static void post(unsigned q, uint32_t len, uint16_t fl, uint32_t len2, int notify)
{
    uint16_t head = (uint16_t)(next_desc[q] % QS);
    unsigned d = next_desc[q]++ % QS, b = next_buf[q]++ % QS;

    DESC(q, d) = (struct vring_desc){ .addr = BUF(q, b), .len = len, .flags = fl,
                                      .next = (uint16_t)(next_desc[q] % QS) };
    if (len2 != 0) {
        DESC(q, d).flags |= VRING_DESC_F_NEXT;
        d = next_desc[q]++ % QS;
        DESC(q, d) = (struct vring_desc){ .addr = BUF(q, b) + 0x20, .len = len2, .flags = fl };
    }
    memset(gmem + BUF(q, b), 0xEE, 0x40);
    AVAIL(q)->ring[AVAIL(q)->idx % QS] = head;
    AVAIL(q)->idx++;
    if (notify)
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, q);
}

/* One event buffer as an indirect descriptor: table slot `i`, one
 * 8-byte device-writable segment at IBUF + 0x40 * i; notify. */
static void post_indirect(unsigned i)
{
    uint16_t head = (uint16_t)(next_desc[0]++ % QS);

    ((struct vring_desc *)(gmem + TABLE + 0x40 * i))[0] =
        (struct vring_desc){ .addr = IBUF + 0x40 * i, .len = 8, .flags = VRING_DESC_F_WRITE };
    memset(gmem + IBUF + 0x40 * i, 0xEE, 0x40);
    DESC(0, head) = (struct vring_desc){ .addr = TABLE + 0x40 * i, .len = 16,
                                         .flags = VRING_DESC_F_INDIRECT };
    AVAIL(0)->ring[AVAIL(0)->idx % QS] = head;
    AVAIL(0)->idx++;
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
}

/* The event in indirect buffer i is (type, code, value). */
static int got_indirect(unsigned i, uint16_t type, uint16_t code, int32_t value)
{
    struct virtio_input_event v;

    memcpy(&v, gmem + IBUF + 0x40 * i, sizeof(v));
    return v.type == type && v.code == code && (int32_t)v.value == value;
}

static int sent(int s, uint16_t type, uint16_t code, int32_t value)
{
    struct input_event e = { .type = type, .code = code, .value = value };

    return write(s, &e, sizeof(e)) == (ssize_t)sizeof(e);
}

/* Used entry `u` of the event queue holds (type, code, value), length 8. */
static int got(unsigned u, uint16_t type, uint16_t code, int32_t value)
{
    struct vring_used_elem *e = &USED(0)->ring[u % QS];
    struct virtio_input_event v;

    memcpy(&v, gmem + DESC(0, e->id).addr, sizeof(v));
    return e->len == sizeof(v) && v.type == type && v.code == code && (int32_t)v.value == value;
}

int main(void)
{
    static const uint16_t W = VRING_DESC_F_WRITE;
    unsigned long long events, status, refused;
    struct input_event h;
    int s[2];

    /* Opening: an evdev is asked its version and grabbed; anything else is
     * refused with the ioctl's errno. */
    not_evdev = 1;
    TEST_ASSERT(virtio_input_open("/dev/null") == -ENOTTY && grabbed == 0);
    not_evdev = 0;
    int fd = virtio_input_open("/dev/null");
    TEST_ASSERT(fd >= 0 && grabbed == 1 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    close(fd);
    TEST_ASSERT(virtio_input_open("/nonexistent/event0") == -ENOENT);

    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0 &&
                fcntl(s[0], F_SETFL, O_NONBLOCK) == 0 && fcntl(s[1], F_SETFL, O_NONBLOCK) == 0);
    TEST_ASSERT(virtio_input_init(NULL, &(struct virtio_where){ .ipa = IPA, .irq = 101, .slot = -1 },
                                  s[0], "hyper-serial-1") == 0);
    TEST_ASSERT(virtio_input_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 102,
                                                                .slot = -1 }, s[0], NULL) == -EBUSY);
    TEST_ASSERT(src_fd == s[0] && src_cb != NULL && src_on == 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 18);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == RING);   /* the ring features */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);  /* VERSION_1 */

    /* Config: each answer from the evdev, its size the bytes that matter. */
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_ID_NAME, 0) == strlen(NAME));
    char name[sizeof(NAME)] = { 0 };
    for (unsigned i = 0; i < strlen(NAME); i++)
        name[i] = (char)ubyte(i);
    TEST_ASSERT(strcmp(name, NAME) == 0 && ubyte(strlen(NAME)) == 0);
    TEST_ASSERT(mmio(HV_HSM_IO_DIR_READ, CFG(select), 1, 0) == VIRTIO_INPUT_CFG_ID_NAME);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_ID_SERIAL, 0) == 14 && ubyte(0) == 'h' && ubyte(13) == '1');
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_ID_DEVIDS, 0) == 8 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.ids.bustype), 2, 0) == BUS_VIRTUAL &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.ids.vendor), 2, 0) == 0x1234 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.ids.product), 2, 0) == 0x5678 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.ids.version), 2, 0) == 0x0102);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_PROP_BITS, 0) == 1 && ubyte(0) == 1 << INPUT_PROP_POINTER);
    /* KEY_A is bit 6 of byte 3, BTN_LEFT bit 0 of byte 34: 35 bytes. */
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_EV_BITS, EV_KEY) == BTN_LEFT / 8 + 1 &&
                ubyte(3) == 1 << (KEY_A % 8) && ubyte(BTN_LEFT / 8) == 1 && ubyte(4) == 0);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_EV_BITS, EV_REL) == 1 && ubyte(0) == 3);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_EV_BITS, EV_LED) == 1 && ubyte(0) == 1 << LED_CAPSL);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_EV_BITS, EV_SW) == 3 && ubyte(2) == 1);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_EV_BITS, EV_MSC) == 0 && ubyte(0) == 0);
    /* Not asked of the evdev: EV_REP (repeats come from the Service VM),
     * EV_FF, a type past EV_MAX (odd_requests below). */
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_EV_BITS, EV_REP) == 0 &&
                query(VIRTIO_INPUT_CFG_EV_BITS, EV_FF) == 0 &&
                query(VIRTIO_INPUT_CFG_EV_BITS, 0xFF) == 0);
    TEST_ASSERT(!(asked & (1U << EV_REP | 1U << EV_FF)) && (asked & 1U << EV_KEY));
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_ABS_INFO, ABS_X) == 20 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.abs.min), 4, 0) == (uint32_t)-100 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.abs.max), 4, 0) == 1023 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.abs.fuzz), 4, 0) == 4 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.abs.flat), 4, 0) == 8 &&
                mmio(HV_HSM_IO_DIR_READ, CFG(u.abs.res), 4, 0) == 10);
    /* An axis the device lacks, or one past ABS_MAX (EVIOCGABS would be
     * another request): size 0 and nothing left of the last answer. */
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_ABS_INFO, ABS_Y) == 0 && ubyte(0) == 0);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_ABS_INFO, ABS_CNT) == 0 &&
                query(VIRTIO_INPUT_CFG_ABS_INFO, 0xFF) == 0);
    TEST_ASSERT(query(VIRTIO_INPUT_CFG_UNSET, 0) == 0 && query(0x7F, 0) == 0);
    /* One 2-byte write sets select and subsel; the size is read-only; the
     * config ends at 136 bytes. */
    (void)mmio(HV_HSM_IO_DIR_WRITE, CFG(select), 2, VIRTIO_INPUT_CFG_EV_BITS | EV_REL << 8);
    TEST_ASSERT(mmio(HV_HSM_IO_DIR_READ, CFG(size), 1, 0) == 1);
    (void)mmio(HV_HSM_IO_DIR_WRITE, CFG(size), 1, 99);
    TEST_ASSERT(mmio(HV_HSM_IO_DIR_READ, CFG(size), 1, 0) == 1);
    TEST_ASSERT(mmio(HV_HSM_IO_DIR_READ, VIRTIO_MMIO_CONFIG + 136, 1, 0xAB) == 0);
    TEST_ASSERT(odd_requests == 0);

    /* Events: nothing is read until the driver gives buffers and notifies. */
    bring_up(0);
    AVAIL_EVENT(0) = AVAIL_EVENT(1) = 0xA5A5;   /* no EVENT_IDX: never written */
    TEST_ASSERT(src_on == 0);
    for (int i = 0; i < 3; i++)
        post(0, 8, W, 0, i == 2);
    TEST_ASSERT(src_on == 1 && USED(0)->idx == 0 && pulses == 0);

    /* A packet: each event in its own buffer, little-endian, in order; one
     * interrupt for what one wakeup read. */
    TEST_ASSERT(sent(s[1], EV_KEY, KEY_A, 1) && sent(s[1], EV_REL, REL_X, -5) &&
                sent(s[1], EV_SYN, SYN_REPORT, 0));
    src_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 3 && got(0, EV_KEY, KEY_A, 1) && got(1, EV_REL, REL_X, -5) &&
                got(2, EV_SYN, SYN_REPORT, 0) && pulses == 1 && src_on == 1);

    /* Out of buffers: the event read is held, the evdev unwatched; a refill
     * delivers it and the next, nothing lost, order kept. */
    TEST_ASSERT(sent(s[1], EV_KEY, KEY_A, 0) && sent(s[1], EV_SYN, SYN_REPORT, 0));
    src_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 3 && src_on == 0 && pulses == 1);
    post(0, 8, W, 0, 1);
    TEST_ASSERT(USED(0)->idx == 4 && got(3, EV_KEY, KEY_A, 0) && src_on == 0 && pulses == 2);
    post(0, 8, W, 0, 1);
    TEST_ASSERT(USED(0)->idx == 5 && got(4, EV_SYN, SYN_REPORT, 0) && src_on == 1);
    TEST_ASSERT(AVAIL_EVENT(0) == 0xA5A5);

    /* Malformed event buffers are handed back empty and untouched, and the
     * event goes to the next good one: device-readable, 4 bytes, a second
     * segment device-readable. */
    post(0, 8, 0, 0, 0);
    post(0, 4, W, 0, 0);
    post(0, 8, W, 8, 0);
    DESC(0, (next_desc[0] - 1) % QS).flags = 0;
    post(0, 8, W, 0, 1);
    TEST_ASSERT(sent(s[1], EV_REL, REL_Y, 7));
    src_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 9 && USED(0)->ring[5].len == 0 && USED(0)->ring[6].len == 0 &&
                USED(0)->ring[7].len == 0 && got(8, EV_REL, REL_Y, 7));
    TEST_ASSERT(gmem[BUF(0, 5)] == 0xEE && gmem[BUF(0, 6)] == 0xEE && gmem[BUF(0, 7)] == 0xEE);

    /* Status: an LED goes back to the evdev as an input_event; EV_MSC (it
     * would echo back) and a key (input injected by the guest) do not; nor
     * do a device-writable or a short buffer. Used length 0 for all. */
    struct virtio_input_event led = { EV_LED, LED_CAPSL, 1 }, msc = { EV_MSC, MSC_SCAN, 4 },
                              key = { EV_KEY, KEY_A, 1 };
    const struct virtio_input_event *st[5] = { &led, &msc, &key, &led, &led };
    const uint32_t stlen[5] = { 8, 8, 8, 8, 4 };
    const uint16_t stfl[5] = { 0, 0, 0, W, 0 };
    for (unsigned i = 0; i < 5; i++) {
        post(1, stlen[i], stfl[i], 0, 0);
        memcpy(gmem + BUF(1, i), st[i], sizeof(*st[i]));
    }
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    TEST_ASSERT(USED(1)->idx == 5 && pulses == 5);
    for (unsigned i = 0; i < 5; i++)
        TEST_ASSERT(USED(1)->ring[i].len == 0);
    TEST_ASSERT(read(s[1], &h, sizeof(h)) == (ssize_t)sizeof(h) && h.type == EV_LED &&
                h.code == LED_CAPSL && h.value == 1);
    TEST_ASSERT(read(s[1], &h, sizeof(h)) < 0 && errno == EAGAIN);
    TEST_ASSERT(AVAIL_EVENT(0) == 0xA5A5 && AVAIL_EVENT(1) == 0xA5A5);

    /* A reset unwatches the evdev and drops a held event with its ring. */
    TEST_ASSERT(sent(s[1], EV_KEY, BTN_LEFT, 1));
    src_cb(NULL);                       /* no buffers left: held */
    TEST_ASSERT(src_on == 0);
    wr(VIRTIO_MMIO_STATUS, 0);
    memset(gmem, 0, 0x4000);
    next_desc[0] = next_desc[1] = next_buf[0] = next_buf[1] = 0;
    bring_up(0);
    TEST_ASSERT(sent(s[1], EV_KEY, BTN_LEFT, 0));
    post(0, 8, W, 0, 1);
    TEST_ASSERT(USED(0)->idx == 1 && got(0, EV_KEY, BTN_LEFT, 0) && src_on == 1);

    /* Both ring features negotiated, each event buffer one indirect
     * descriptor. The ring runs dry with an event held: avail_event names
     * the next buffer (so its refill kicks) and the evdev is unwatched;
     * that refill delivers the held event and watches it again. used_event
     * lets the first interrupt out and holds the second back. */
    wr(VIRTIO_MMIO_STATUS, 0);
    memset(gmem, 0, 0x4000);
    next_desc[0] = next_desc[1] = next_buf[0] = next_buf[1] = 0;
    bring_up(RING);
    AVAIL_EVENT(0) = AVAIL_EVENT(1) = 0xA5A5;
    int p0 = pulses;

    post_indirect(0);
    TEST_ASSERT(src_on == 1);
    TEST_ASSERT(sent(s[1], EV_KEY, KEY_A, 1) && sent(s[1], EV_SYN, SYN_REPORT, 0));
    src_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 1 && USED(0)->ring[0].id == 0 && USED(0)->ring[0].len == 8 &&
                got_indirect(0, EV_KEY, KEY_A, 1));
    TEST_ASSERT(src_on == 0 && AVAIL_EVENT(0) == AVAIL(0)->idx && AVAIL(0)->idx == 1);
    TEST_ASSERT(pulses == p0 + 1);
    USED_EVENT(0) = 5;
    post_indirect(1);
    TEST_ASSERT(USED(0)->idx == 2 && USED(0)->ring[1].id == 1 && got_indirect(1, EV_SYN, SYN_REPORT, 0));
    TEST_ASSERT(src_on == 1 && pulses == p0 + 1);
    /* The next event finds the ring dry again: held, unwatched, avail_event
     * moved on; delivered by the refill after. */
    TEST_ASSERT(sent(s[1], EV_REL, REL_X, 3));
    src_cb(NULL);
    TEST_ASSERT(USED(0)->idx == 2 && src_on == 0 && AVAIL_EVENT(0) == 2);
    USED_EVENT(0) = 2;
    post_indirect(2);
    TEST_ASSERT(USED(0)->idx == 3 && got_indirect(2, EV_REL, REL_X, 3) && src_on == 1 &&
                pulses == p0 + 2);
    /* The status queue drained under EVENT_IDX: avail_event at its next index. */
    post(1, 8, 0, 0, 0);
    memcpy(gmem + BUF(1, 0), &(struct virtio_input_event){ EV_LED, LED_CAPSL, 0 }, 8);
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    TEST_ASSERT(USED(1)->idx == 1 && AVAIL_EVENT(1) == 1);
    TEST_ASSERT(read(s[1], &h, sizeof(h)) == (ssize_t)sizeof(h) && h.type == EV_LED && h.value == 0);

    /* A chain the ring code refuses (its head past the ring): the event
     * queue's once an event comes for it, the status queue's at its
     * notify. Either puts the device in NEEDS_RESET and raises the
     * configuration change; the event read is held, and dropped by the
     * reset, after which events flow again. */
    for (unsigned q = 0; q < 2; q++) {
        wr(VIRTIO_MMIO_STATUS, 0);
        memset(gmem, 0, 0x4000);
        next_desc[0] = next_desc[1] = next_buf[0] = next_buf[1] = 0;
        bring_up(0);
        AVAIL(q)->ring[0] = QS;
        AVAIL(q)->idx = 1;
        if (q == 0)
            TEST_ASSERT(sent(s[1], EV_KEY, KEY_A, 1));
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, q);
        TEST_ASSERT(USED(q)->idx == 0 && (rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
        TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);
    }
    wr(VIRTIO_MMIO_STATUS, 0);
    memset(gmem, 0, 0x4000);
    next_desc[0] = next_desc[1] = next_buf[0] = next_buf[1] = 0;
    bring_up(0);
    TEST_ASSERT(sent(s[1], EV_KEY, KEY_A, 0));
    post(0, 8, W, 0, 1);
    TEST_ASSERT(USED(0)->idx == 1 && got(0, EV_KEY, KEY_A, 0) && src_on == 1);

    /* The device went away (EOF): stop watching it. */
    close(s[1]);
    src_cb(NULL);
    TEST_ASSERT(src_on == 0);

    virtio_input_counts(&events, &status, &refused);
    TEST_ASSERT(events == 11 && status == 2 && refused == 9);

    printf("virtio_input %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

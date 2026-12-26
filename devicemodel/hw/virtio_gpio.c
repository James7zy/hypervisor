/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * virtio GPIO controller (virtio 1.2 5.20) forwarding allow-listed
 * lines of one Service VM gpiochip. The role follows ACRN's
 * devicemodel/hw/pci/virtio/virtio_gpio.c (a mediator on the Service VM's
 * gpiochip character device, lines the Service VM kernel uses refused);
 * not vendored: ACRN's device is its own protocol (device id 0xFFF7, three
 * queues, IRQ registers in config space) that Linux's gpio-virtio does not
 * drive, and it holds one v1 handle plus one event fd per line, reopened
 * on every direction change. Here:
 *  - the standard device (id 41): requestq, and eventq with
 *    VIRTIO_GPIO_F_IRQ; no line names (gpio_names_size 0);
 *  - one GPIO v2 line request holds every allowed line from init, so the
 *    Service VM cannot take them from under the guest, a direction or edge
 *    change is one SET_CONFIG, and all edge events come on one fd: one
 *    source of the DM's loop however many lines;
 *  - guest line N is Service VM line N; the guest sees lines up to the
 *    highest allowed one, and every request or eventq buffer for a line
 *    off the list is refused without touching the chip;
 *  - edge interrupts only (rising, falling, both); a level type is refused.
 *    An edge that comes while the line has no eventq buffer is latched and
 *    reported when the buffer arrives (edges in between coalesce, as on
 *    an edge-triggered controller);
 *  - everything runs on the DM's io_req loop; the guest is untrusted:
 *    malformed chains are returned with used length 0, nothing written.
 */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/gpio.h>
#include "dm.h"
#include "virtio.h"
#include "virtio_gpio.h"

/* The GPIO v2 uAPI (Linux 5.10) the cross sysroot's 4.20 headers lack. */
#ifndef GPIO_V2_LINES_MAX
#define GPIO_V2_LINES_MAX 64
#define GPIO_V2_LINE_NUM_ATTRS_MAX 10
#define GPIO_V2_LINE_FLAG_INPUT        (1ULL << 2)
#define GPIO_V2_LINE_FLAG_OUTPUT       (1ULL << 3)
#define GPIO_V2_LINE_FLAG_EDGE_RISING  (1ULL << 4)
#define GPIO_V2_LINE_FLAG_EDGE_FALLING (1ULL << 5)
#define GPIO_V2_LINE_ATTR_ID_FLAGS         1
#define GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES 2
struct gpio_v2_line_values {
    __aligned_u64 bits;
    __aligned_u64 mask;
};
struct gpio_v2_line_attribute {
    __u32 id;
    __u32 padding;
    union {
        __aligned_u64 flags;
        __aligned_u64 values;
        __u32 debounce_period_us;
    };
};
struct gpio_v2_line_config_attribute {
    struct gpio_v2_line_attribute attr;
    __aligned_u64 mask;
};
struct gpio_v2_line_config {
    __aligned_u64 flags;
    __u32 num_attrs;
    __u32 padding[5];
    struct gpio_v2_line_config_attribute attrs[GPIO_V2_LINE_NUM_ATTRS_MAX];
};
struct gpio_v2_line_request {
    __u32 offsets[GPIO_V2_LINES_MAX];
    char consumer[32];          /* GPIO_MAX_NAME_SIZE */
    struct gpio_v2_line_config config;
    __u32 num_lines;
    __u32 event_buffer_size;
    __u32 padding[5];
    __s32 fd;
};
struct gpio_v2_line_event {
    __aligned_u64 timestamp_ns;
    __u32 id;
    __u32 offset;
    __u32 seqno;
    __u32 line_seqno;
    __u32 padding[6];
};
#define GPIO_V2_GET_LINE_IOCTL        _IOWR(0xB4, 0x07, struct gpio_v2_line_request)
#define GPIO_V2_LINE_SET_CONFIG_IOCTL _IOWR(0xB4, 0x0D, struct gpio_v2_line_config)
#define GPIO_V2_LINE_GET_VALUES_IOCTL _IOWR(0xB4, 0x0E, struct gpio_v2_line_values)
#define GPIO_V2_LINE_SET_VALUES_IOCTL _IOWR(0xB4, 0x0F, struct gpio_v2_line_values)
#endif
_Static_assert(VIRTIO_GPIO_LINES == GPIO_V2_LINES_MAX, "one line request holds every line");

/* include/uapi/linux/virtio_gpio.h, which the cross sysroot lacks. */
#define VIRTIO_ID_GPIO                 41
#define VIRTIO_GPIO_F_IRQ              0
#define VIRTIO_GPIO_MSG_GET_DIRECTION  0x0002
#define VIRTIO_GPIO_MSG_SET_DIRECTION  0x0003
#define VIRTIO_GPIO_MSG_GET_VALUE      0x0004
#define VIRTIO_GPIO_MSG_SET_VALUE      0x0005
#define VIRTIO_GPIO_MSG_IRQ_TYPE       0x0006
#define VIRTIO_GPIO_STATUS_OK          0
#define VIRTIO_GPIO_STATUS_ERR         1
#define VIRTIO_GPIO_DIRECTION_NONE     0
#define VIRTIO_GPIO_DIRECTION_OUT      1
#define VIRTIO_GPIO_DIRECTION_IN       2
#define VIRTIO_GPIO_IRQ_TYPE_NONE      0
#define VIRTIO_GPIO_IRQ_TYPE_EDGE_BOTH 3    /* rising 1 | falling 2 */
#define VIRTIO_GPIO_IRQ_STATUS_INVALID 0
#define VIRTIO_GPIO_IRQ_STATUS_VALID   1

#define VGPIO_REQQ   0
#define VGPIO_EVQ    1
#define VGPIO_RINGSZ 64     /* the eventq holds a buffer per line, 64 at most */

struct vgpio_request {
    uint16_t type;
    uint16_t gpio;
    uint32_t value;
};

struct vgpio_config {
    uint16_t ngpio;
    uint8_t padding[2];
    uint32_t gpio_names_size;
};

static struct vgpio {
    struct virtio_base base;    /* first: the backend's handle */
    struct virtio_vq_info vq[2];
    int fd;                     /* the line request */
    struct vgpio_config cfg;
    uint16_t ngpio;
    uint8_t allow[VIRTIO_GPIO_LINES];
    uint8_t bit[VIRTIO_GPIO_LINES];     /* line -> its index in the request */
    uint64_t flags[VIRTIO_GPIO_LINES];  /* v2 flags applied: INPUT or OUTPUT, edges */
    uint8_t value[VIRTIO_GPIO_LINES];   /* to drive; kept while the line is an input */
    uint8_t irq[VIRTIO_GPIO_LINES];     /* VIRTIO_GPIO_IRQ_TYPE_ */
    uint8_t pending[VIRTIO_GPIO_LINES]; /* an edge no buffer reported yet */
    int held[VIRTIO_GPIO_LINES];        /* head of the line's eventq buffer, -1 none */
    uint8_t *status[VIRTIO_GPIO_LINES]; /* that buffer's status byte */
    unsigned long long ok, failed, refused, malformed, events;
} g = { .fd = -1 };

static uint64_t edge_flags(uint8_t type)
{
    return ((type & 1) ? GPIO_V2_LINE_FLAG_EDGE_RISING : 0) |
           ((type & 2) ? GPIO_V2_LINE_FLAG_EDGE_FALLING : 0);
}

/* Every line's flags in one SET_CONFIG: input is the default, each other
 * set of flags an attribute (output and three edge sets: 4 of the 10),
 * and the output values one more. */
static int apply(void)
{
    struct gpio_v2_line_config c = { .flags = GPIO_V2_LINE_FLAG_INPUT };
    struct gpio_v2_line_config_attribute *a;
    uint64_t outmask = 0, outvals = 0;
    unsigned int k;

    for (int l = 0; l < g.ngpio; l++) {
        uint64_t m = 1ULL << g.bit[l];

        if (!g.allow[l])
            continue;
        if (g.flags[l] & GPIO_V2_LINE_FLAG_OUTPUT) {
            outmask |= m;
            outvals |= g.value[l] ? m : 0;
        }
        if (g.flags[l] == GPIO_V2_LINE_FLAG_INPUT)
            continue;
        for (k = 0; k < c.num_attrs && c.attrs[k].attr.flags != g.flags[l]; k++)
            ;
        a = &c.attrs[k];
        if (k == c.num_attrs) {
            c.num_attrs++;
            a->attr.id = GPIO_V2_LINE_ATTR_ID_FLAGS;
            a->attr.flags = g.flags[l];
        }
        a->mask |= m;
    }
    if (outmask != 0) {
        a = &c.attrs[c.num_attrs++];
        a->attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        a->attr.values = outvals;
        a->mask = outmask;
    }
    return ioctl(g.fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &c) < 0 ? -1 : 0;
}

/* New flags for line l, or the old ones back if the chip says no. */
static int set_flags(int l, uint64_t flags)
{
    uint64_t old = g.flags[l];

    g.flags[l] = flags;
    if (apply() == 0)
        return 0;
    g.flags[l] = old;
    return -1;
}

/* Return line l's eventq buffer with `status`; 1 if there was one. */
static int complete(int l, uint8_t status)
{
    if (g.held[l] < 0)
        return 0;
    *g.status[l] = status;
    vq_relchain(&g.vq[VGPIO_EVQ], (uint16_t)g.held[l], 1);
    g.held[l] = -1;
    return 1;
}

/* One request on an allowed or not line: its status, *val the answer. */
static uint8_t request(uint16_t type, uint16_t l, uint32_t v, uint8_t *val)
{
    struct gpio_v2_line_values lv;
    int out, rc = 0;

    if (l >= g.ngpio || !g.allow[l]) {
        g.refused++;
        return VIRTIO_GPIO_STATUS_ERR;
    }
    out = (g.flags[l] & GPIO_V2_LINE_FLAG_OUTPUT) != 0;
    lv = (struct gpio_v2_line_values){ .mask = 1ULL << g.bit[l] };
    switch (type) {
    case VIRTIO_GPIO_MSG_GET_DIRECTION:
        *val = out ? VIRTIO_GPIO_DIRECTION_OUT : VIRTIO_GPIO_DIRECTION_IN;
        break;
    case VIRTIO_GPIO_MSG_SET_DIRECTION:
        /* NONE (the guest freed it): an input, the line stays ours. */
        if (v == VIRTIO_GPIO_DIRECTION_OUT)
            rc = set_flags(l, GPIO_V2_LINE_FLAG_OUTPUT);
        else if (v == VIRTIO_GPIO_DIRECTION_IN || v == VIRTIO_GPIO_DIRECTION_NONE)
            rc = set_flags(l, GPIO_V2_LINE_FLAG_INPUT | edge_flags(g.irq[l]));
        else
            goto refuse;
        break;
    case VIRTIO_GPIO_MSG_GET_VALUE:
        rc = ioctl(g.fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &lv) < 0 ? -1 : 0;
        *val = (lv.bits & lv.mask) != 0;
        break;
    case VIRTIO_GPIO_MSG_SET_VALUE:
        /* Linux sets the value before it makes the line an output. */
        if (v > 1)
            goto refuse;
        lv.bits = v ? lv.mask : 0;
        if (out && ioctl(g.fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &lv) < 0)
            rc = -1;
        else
            g.value[l] = (uint8_t)v;
        break;
    case VIRTIO_GPIO_MSG_IRQ_TYPE:
        if (v > VIRTIO_GPIO_IRQ_TYPE_EDGE_BOTH)
            goto refuse;                        /* level, or not a type */
        if (out && v != VIRTIO_GPIO_IRQ_TYPE_NONE) {
            rc = -1;                            /* an output has no edges */
            break;
        }
        if (!out)
            rc = set_flags(l, GPIO_V2_LINE_FLAG_INPUT | edge_flags((uint8_t)v));
        if (rc != 0)
            break;
        g.irq[l] = (uint8_t)v;
        g.pending[l] = 0;                       /* edges from before do not count */
        if (v == VIRTIO_GPIO_IRQ_TYPE_NONE && complete(l, VIRTIO_GPIO_IRQ_STATUS_INVALID))
            vq_endchains(&g.vq[VGPIO_EVQ], 0);
        break;
    default:
        goto refuse;                            /* incl. GET_NAMES: no names */
    }
    if (rc != 0) {
        g.failed++;
        return VIRTIO_GPIO_STATUS_ERR;
    }
    g.ok++;
    return VIRTIO_GPIO_STATUS_OK;
refuse:
    g.refused++;
    return VIRTIO_GPIO_STATUS_ERR;
}

/* requestq: an 8-byte request, then a 2-byte response; used length 2. */
static void requests(struct virtio_vq_info *vq)
{
    struct iovec iov[2];
    uint16_t flags[2], idx;
    struct vgpio_request r;
    uint8_t *rsp;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, 2, flags);
        if (n < 1)
            break;              /* refused: the device now needs a reset */
        any = 1;
        if (n != 2 || (flags[0] & VRING_DESC_F_WRITE) || iov[0].iov_len != sizeof(r) ||
            !(flags[1] & VRING_DESC_F_WRITE) || iov[1].iov_len != 2) {
            g.malformed++;
            vq_relchain(vq, idx, 0);
            continue;
        }
        memcpy(&r, iov[0].iov_base, sizeof(r));  /* once: the guest may change it */
        rsp = iov[1].iov_base;
        rsp[1] = 0;
        rsp[0] = request(le16toh(r.type), le16toh(r.gpio), le32toh(r.value), &rsp[1]);
        vq_relchain(vq, idx, 2);
    }
    if (any)
        vq_endchains(vq, 0);
}

/* eventq: a 2-byte line number, then a 1-byte status, held until the
 * line's edge (or IRQ_TYPE NONE, or a reset). One buffer per line. */
static void irq_buffers(struct virtio_vq_info *vq)
{
    struct iovec iov[2];
    uint16_t flags[2], idx, l;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, 2, flags);
        if (n < 1)
            break;              /* refused: the device now needs a reset */
        if (n != 2 || (flags[0] & VRING_DESC_F_WRITE) || iov[0].iov_len != 2 ||
            !(flags[1] & VRING_DESC_F_WRITE) || iov[1].iov_len != 1) {
            g.malformed++;
            vq_relchain(vq, idx, 0);
            any = 1;
            continue;
        }
        memcpy(&l, iov[0].iov_base, sizeof(l));
        l = le16toh(l);
        if (l >= g.ngpio || !g.allow[l] || g.held[l] >= 0) {
            /* Used length 0, not INVALID: Linux requeues an INVALID buffer
             * for an interrupt it thinks enabled, and would spin. */
            if (l < g.ngpio && g.allow[l])
                g.malformed++;  /* a second buffer for the line */
            else
                g.refused++;
            vq_relchain(vq, idx, 0);
            any = 1;
            continue;
        }
        g.held[l] = idx;
        g.status[l] = iov[1].iov_base;
        if (g.pending[l]) {
            g.pending[l] = 0;
            g.events++;
            any |= complete(l, VIRTIO_GPIO_IRQ_STATUS_VALID);
        }
    }
    if (any)
        vq_endchains(vq, 0);
}

/* The line request's fd is readable: edge events, all lines in one fd.
 * Read them all (the kernel's buffer is bounded); report each on its
 * line's buffer, or latch it until one comes. */
static void line_events(void *arg)
{
    struct gpio_v2_line_event e[16];
    ssize_t r;
    int any = 0;

    (void)arg;
    for (;;) {
        r = read(g.fd, e, sizeof(e));
        if (r < (ssize_t)sizeof(e[0])) {
            if (r >= 0 || errno != EAGAIN)
                dm_enable_fd(g.fd, 0);  /* gone: or ppoll reports it for ever */
            break;
        }
        for (size_t i = 0; i < (size_t)r / sizeof(e[0]); i++) {
            uint32_t l = e[i].offset;

            if (l >= g.ngpio || !g.allow[l] || g.irq[l] == VIRTIO_GPIO_IRQ_TYPE_NONE)
                continue;       /* from an edge setting since turned off */
            if (complete((int)l, VIRTIO_GPIO_IRQ_STATUS_VALID)) {
                g.events++;
                any = 1;
            } else {
                g.pending[l] = 1;
            }
        }
    }
    if (any)
        vq_endchains(&g.vq[VGPIO_EVQ], 0);
}

static void gpio_qnotify(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    if (vq->num == VGPIO_REQQ)
        requests(vq);
    else
        irq_buffers(vq);
}

/* Back to init: every line an input without edges, no buffer held (the
 * driver's rings are gone). */
static void gpio_reset(void *dev)
{
    for (int l = 0; l < VIRTIO_GPIO_LINES; l++) {
        g.flags[l] = GPIO_V2_LINE_FLAG_INPUT;
        g.value[l] = g.irq[l] = g.pending[l] = 0;
        g.held[l] = -1;
    }
    (void)apply();
    virtio_reset_dev(dev);
}

/* The eventq stopped: its buffers are the driver's again, unanswered. */
static void gpio_qstop(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    for (int l = 0; vq->num == VGPIO_EVQ && l < VIRTIO_GPIO_LINES; l++)
        g.held[l] = -1;
}

static int gpio_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    (void)dev;
    *val = 0;
    memcpy(val, (uint8_t *)&g.cfg + offset, (size_t)size);   /* bounded by the transport */
    return 0;
}

static struct virtio_ops gpio_ops = {
    .name = "virtio-gpio", .nvq = 2, .cfgsize = sizeof(struct vgpio_config),
    .reset = gpio_reset, .qnotify = gpio_qnotify, .cfgread = gpio_cfgread, .qstop = gpio_qstop,
};

int virtio_gpio_parse(const char *opt, int *chip, uint8_t allow[VIRTIO_GPIO_LINES])
{
    char *t;
    long v;
    int n = 0;

    memset(allow, 0, VIRTIO_GPIO_LINES);
    errno = 0;
    v = strtol(opt, &t, 10);
    if (errno != 0 || t == opt || v < 0 || v > 0xFFFF || *t != ':')
        return -EINVAL;
    *chip = (int)v;
    do {
        opt = t + 1;
        v = strtol(opt, &t, 10);
        if (errno != 0 || t == opt || v < 0 || v >= VIRTIO_GPIO_LINES || allow[v])
            return -EINVAL;
        allow[v] = 1;
        n++;
    } while (*t == ',');
    return *t == '\0' && n > 0 ? 0 : -EINVAL;
}

int virtio_gpio_init(struct vmctx *ctx, const struct virtio_where *w, int fd,
                     const uint8_t allow[VIRTIO_GPIO_LINES])
{
    struct gpio_v2_line_request req = { .consumer = "hyper-dm",
                                        .config.flags = GPIO_V2_LINE_FLAG_INPUT };
    struct gpiochip_info info;
    int rc;

    if (g.fd >= 0)
        return -EBUSY;          /* one device */
    if (ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) < 0)
        return -errno;
    g.ngpio = 0;
    for (int l = 0; l < VIRTIO_GPIO_LINES; l++) {
        if (!allow[l])
            continue;
        if ((uint32_t)l >= info.lines)
            return -EINVAL;
        g.bit[l] = (uint8_t)req.num_lines;
        req.offsets[req.num_lines++] = (uint32_t)l;
        g.ngpio = (uint16_t)(l + 1);
    }
    if (req.num_lines == 0)
        return -EINVAL;
    /* EBUSY: a line the Service VM uses is not ours to give. */
    if (ioctl(fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0)
        return -errno;
    if (fcntl(req.fd, F_SETFL, O_NONBLOCK) < 0) {
        rc = -errno;
        close(req.fd);
        return rc;
    }
    memcpy(g.allow, allow, VIRTIO_GPIO_LINES);
    g.fd = req.fd;
    g.cfg = (struct vgpio_config){ .ngpio = htole16(g.ngpio) };
    virtio_linkup(&g.base, &gpio_ops, NULL, ctx, g.vq);
    g.base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_GPIO_F_IRQ);
    g.vq[VGPIO_REQQ].qsize = VGPIO_RINGSZ;
    g.vq[VGPIO_EVQ].qsize = VGPIO_RINGSZ;
    for (int l = 0; l < VIRTIO_GPIO_LINES; l++) {
        g.flags[l] = GPIO_V2_LINE_FLAG_INPUT;
        g.held[l] = -1;
    }
    rc = dm_add_fd(g.fd, line_events, NULL);
    if (rc == 0)
        rc = virtio_attach(&g.base, VIRTIO_ID_GPIO, w);
    if (rc != 0) {
        close(g.fd);
        g.fd = -1;
        return rc;
    }
    dm_enable_fd(g.fd, 1);      /* always drained: an edge with no buffer is latched */
    return 0;
}

void virtio_gpio_counts(unsigned long long *ok, unsigned long long *failed,
                        unsigned long long *refused, unsigned long long *malformed,
                        unsigned long long *events)
{
    *ok = g.ok;
    *failed = g.failed;
    *refused = g.refused;
    *malformed = g.malformed;
    *events = g.events;
}

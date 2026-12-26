/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * an emulated USB HID tablet, after ACRN's devicemodel/hw/platform/usb_mouse.c:
 * its report descriptor (three buttons, absolute X and Y, a wheel) and its
 * standard and HID class requests, as a high-speed device with one
 * interrupt IN endpoint (0x81). Its input is a Service VM evdev: buttons
 * (BTN_LEFT, BTN_RIGHT, BTN_MIDDLE), ABS_X and ABS_Y scaled from the
 * evdev's range, REL_WHEEL; each SYN_REPORT that changed them makes a
 * report, which the next transfer on 0x81 takes (until then it NAKs).
 * After SYN_DROPPED it skips to the next SYN_REPORT and takes buttons and
 * axes from the evdev's own state; an evdev gone releases the buttons.
 * ponytail: one report is held, so a guest that stops reading sees only
 * the latest state (a click between two of its reads is lost); queue
 * them if a guest needs every one.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include "dm.h"
#include "usb_dev.h"

#define TABLET_EP_IN    0x81
#define TABLET_MAX      0x7fff  /* X and Y, as the report descriptor says */
#define TABLET_WHEEL    1270    /* wheel steps held at most: ten reports' */

static const uint8_t report_desc[] = {
    0x05, 0x01,             /* USAGE_PAGE (Generic Desktop) */
    0x09, 0x02,             /* USAGE (Mouse) */
    0xa1, 0x01,             /* COLLECTION (Application) */
    0x09, 0x01,             /*   USAGE (Pointer) */
    0xa1, 0x00,             /*   COLLECTION (Physical) */
    0x05, 0x09,             /*     USAGE_PAGE (Button) */
    0x19, 0x01,             /*     USAGE_MINIMUM (Button 1) */
    0x29, 0x03,             /*     USAGE_MAXIMUM (Button 3) */
    0x15, 0x00,             /*     LOGICAL_MINIMUM (0) */
    0x25, 0x01,             /*     LOGICAL_MAXIMUM (1) */
    0x75, 0x01,             /*     REPORT_SIZE (1) */
    0x95, 0x03,             /*     REPORT_COUNT (3) */
    0x81, 0x02,             /*     INPUT (Data,Var,Abs): the buttons */
    0x75, 0x05,             /*     REPORT_SIZE (5) */
    0x95, 0x01,             /*     REPORT_COUNT (1) */
    0x81, 0x03,             /*     INPUT (Cnst,Var,Abs): padding */
    0x05, 0x01,             /*     USAGE_PAGE (Generic Desktop) */
    0x09, 0x30,             /*     USAGE (X) */
    0x09, 0x31,             /*     USAGE (Y) */
    0x35, 0x00,             /*     PHYSICAL_MINIMUM (0) */
    0x46, 0xff, 0x7f,       /*     PHYSICAL_MAXIMUM (0x7fff) */
    0x15, 0x00,             /*     LOGICAL_MINIMUM (0) */
    0x26, 0xff, 0x7f,       /*     LOGICAL_MAXIMUM (0x7fff) */
    0x75, 0x10,             /*     REPORT_SIZE (16) */
    0x95, 0x02,             /*     REPORT_COUNT (2) */
    0x81, 0x02,             /*     INPUT (Data,Var,Abs): X, Y */
    0x05, 0x01,             /*     USAGE_PAGE (Generic Desktop) */
    0x09, 0x38,             /*     USAGE (Wheel) */
    0x35, 0x00,             /*     PHYSICAL_MINIMUM (0) */
    0x45, 0x00,             /*     PHYSICAL_MAXIMUM (0) */
    0x15, 0x81,             /*     LOGICAL_MINIMUM (-127) */
    0x25, 0x7f,             /*     LOGICAL_MAXIMUM (127) */
    0x75, 0x08,             /*     REPORT_SIZE (8) */
    0x95, 0x01,             /*     REPORT_COUNT (1) */
    0x81, 0x06,             /*     INPUT (Data,Var,Rel): the wheel */
    0xc0,                   /*   END_COLLECTION */
    0xc0,                   /* END_COLLECTION */
};

static const uint8_t dev_desc[18] = {
    18, 0x01, 0x00, 0x02,   /* device, USB 2.0 */
    0, 0, 0, 64,            /* class per interface; EP0 64 bytes */
    0x5d, 0xfb, 0x01, 0x00, /* ACRN's tablet IDs: FB5D:0001 */
    0x00, 0x01, 1, 2,       /* bcdDevice 1.00; manufacturer, product */
    3, 1,                   /* serial; one configuration */
};

/* configuration, interface, HID and endpoint descriptors */
static const uint8_t cfg_desc[34] = {
    9, 0x02, 34, 0, 1, 1, 0, 0x80, 50,          /* bus powered, 100 mA */
    9, 0x04, 0, 0, 1, 0x03, 0, 0, 0,            /* HID, no boot protocol */
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof(report_desc), 0,
    7, 0x05, TABLET_EP_IN, 0x03, 8, 0, 4,       /* interrupt, 8 bytes, 1 ms */
};
#define HID_DESC_AT 18

static const char *const strings[] = { NULL, "hyper-dm", "HID Tablet", "1" };

struct tablet {
    struct usb_dev u;
    uint8_t config, idle, protocol;
    uint8_t report[6];          /* buttons, X, Y (little endian), wheel 0 */
    int fd;                     /* the evdev, or -1 */
    struct input_absinfo abs[2];        /* its ABS_X and ABS_Y ranges */
    uint8_t next[6];            /* the state its events build */
    int wheel;                  /* REL_WHEEL steps not yet reported */
    int pending;                /* a report for 0x81 to take */
    int dropped;                /* SYN_DROPPED: the events up to SYN_REPORT are partial */
};

/* Copy `n` bytes of `src` to the data stage: no more than it holds. */
static int reply(uint8_t *data, int len, const void *src, int n)
{
    if (n > len)
        n = len;
    memcpy(data, src, (size_t)n);
    return n;
}

/* String descriptor `i` in UTF-16LE (0: the language list, en-US). */
static int string_desc(uint8_t *data, int len, unsigned i)
{
    uint8_t d[2 + 2 * 16] = { 4, 0x03, 0x09, 0x04 };
    size_t n;

    if (i >= sizeof(strings) / sizeof(strings[0]))
        return -1;
    if (i > 0) {
        n = strlen(strings[i]);
        d[0] = (uint8_t)(2 + 2 * n);
        for (size_t k = 0; k < n; k++) {
            d[2 + 2 * k] = (uint8_t)strings[i][k];
            d[3 + 2 * k] = 0;
        }
    }
    return reply(data, len, d, d[0]);
}

static int tablet_request(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len)
{
    struct tablet *t = (struct tablet *)u;
    unsigned type = setup[0], req = setup[1], value = setup[2] | setup[3] << 8;
    static const uint8_t zero[2];

    switch (type << 8 | req) {
    case 0x8006:                                /* GET_DESCRIPTOR */
        switch (value >> 8) {
        case 1: return reply(data, len, dev_desc, sizeof(dev_desc));
        case 2: return reply(data, len, cfg_desc, sizeof(cfg_desc));
        case 3: return string_desc(data, len, value & 0xff);
        default: return -1;                     /* no qualifier, no BOS: USB 2.0, HS only */
        }
    case 0x8106:                                /* the interface's: report, HID */
        if (value >> 8 == 0x22)
            return reply(data, len, report_desc, sizeof(report_desc));
        if (value >> 8 == 0x21)
            return reply(data, len, cfg_desc + HID_DESC_AT, 9);
        return -1;
    case 0x8008: return reply(data, len, &t->config, 1);    /* GET_CONFIGURATION */
    case 0x0009:                                /* SET_CONFIGURATION */
        if (value > 1)
            return -1;
        t->config = (uint8_t)value;
        return 0;
    case 0x8000: case 0x8100: case 0x8200:      /* GET_STATUS */
        return reply(data, len, zero, 2);
    case 0x0001: case 0x0101: case 0x0201:      /* CLEAR_FEATURE */
    case 0x0003: case 0x0103: case 0x0203:      /* SET_FEATURE */
        return 0;
    case 0x010b: return value == 0 ? 0 : -1;    /* SET_INTERFACE: alternate 0 only */
    case 0x810a: return reply(data, len, zero, 1);          /* GET_INTERFACE */
    case 0xa101: return reply(data, len, t->report, sizeof(t->report));  /* GET_REPORT */
    case 0xa102: return reply(data, len, &t->idle, 1);      /* GET_IDLE */
    case 0xa103: return reply(data, len, &t->protocol, 1);  /* GET_PROTOCOL */
    case 0x2109: return len;                    /* SET_REPORT: no output reports */
    case 0x210a: t->idle = (uint8_t)(value >> 8); return 0; /* SET_IDLE */
    case 0x210b: t->protocol = (uint8_t)(value & 1); return 0;  /* SET_PROTOCOL */
    default:     return -1;
    }
}

/* The report 0x81 sends: the state, and as much of the wheel as one
 * report carries (-127..127); what is left goes in the next. */
static int tablet_data(struct usb_dev *u, int ep, uint8_t *buf, int len)
{
    struct tablet *t = (struct tablet *)u;
    int w = t->wheel < -127 ? -127 : t->wheel > 127 ? 127 : t->wheel;

    if (ep != TABLET_EP_IN)
        return -EPIPE;
    if (!t->pending)
        return -EAGAIN;
    memcpy(t->report, t->next, sizeof(t->report));
    t->wheel -= w;
    t->pending = t->wheel != 0;
    memcpy(buf, t->report, (size_t)(len < 6 ? len : 5));
    if (len >= 6)
        buf[5] = (uint8_t)(int8_t)w;
    return len < 6 ? len : 6;
}

/* An ABS_X or ABS_Y value in the evdev's range, as 0..TABLET_MAX. */
static unsigned scale(const struct input_absinfo *a, int v)
{
    long long span = (long long)a->maximum - a->minimum;

    if (v <= a->minimum || span <= 0)
        return 0;
    if (v >= a->maximum)
        return TABLET_MAX;
    return (unsigned)(((long long)v - a->minimum) * TABLET_MAX / span);
}

static void set_button(struct tablet *t, unsigned code, int down)
{
    uint8_t bit = (uint8_t)(1U << (code - BTN_LEFT));      /* left, right, middle */

    t->next[0] = down ? t->next[0] | bit : t->next[0] & ~bit;
}

static void set_axis(struct tablet *t, unsigned code, int value)
{
    unsigned v = scale(&t->abs[code], value);

    t->next[1 + 2 * code] = (uint8_t)v;
    t->next[2 + 2 * code] = (uint8_t)(v >> 8);
}

/* After SYN_DROPPED: buttons and axes as the evdev has them now. */
static void resync(struct tablet *t)
{
    uint8_t keys[KEY_MAX / 8 + 1] = { 0 };
    struct input_absinfo a;

    if (ioctl(t->fd, EVIOCGKEY(sizeof(keys)), keys) >= 0)
        for (unsigned c = BTN_LEFT; c <= BTN_MIDDLE; c++)
            set_button(t, c, keys[c / 8] >> (c % 8) & 1);
    for (unsigned c = ABS_X; c <= ABS_Y; c++)
        if (ioctl(t->fd, EVIOCGABS(c), &a) == 0)
            set_axis(t, c, a.value);
}

/* A frame ended: if it changed what the tablet reports, a report, and
 * the controller woken for it. */
static void frame(struct tablet *t)
{
    if (t->wheel == 0 && memcmp(t->next, t->report, 5) == 0)
        return;
    t->pending = 1;
    if (t->u.wake != NULL)
        t->u.wake(&t->u, TABLET_EP_IN);
}

/* The evdev's events, until it has none. */
static void tablet_rx(void *arg)
{
    struct tablet *t = arg;
    struct input_event e;
    long long w;

    for (;;) {
        ssize_t r = read(t->fd, &e, sizeof(e));

        if (r != (ssize_t)sizeof(e)) {
            /* EAGAIN: none for now; else it went away: stop watching it,
             * and let go of its buttons */
            if (r >= 0 || errno != EAGAIN) {
                dm_enable_fd(t->fd, 0);
                t->next[0] = 0;
                frame(t);
            }
            return;
        }
        if (e.type == EV_SYN && e.code == SYN_DROPPED) {
            t->dropped = 1;
        } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
            if (t->dropped)
                resync(t);
            t->dropped = 0;
            frame(t);
        } else if (t->dropped) {
            continue;           /* part of a frame the evdev lost the rest of */
        } else if (e.type == EV_KEY && e.code >= BTN_LEFT && e.code <= BTN_MIDDLE) {
            set_button(t, e.code, e.value != 0);
        } else if (e.type == EV_ABS && (e.code == ABS_X || e.code == ABS_Y)) {
            set_axis(t, e.code, e.value);
        } else if (e.type == EV_REL && e.code == REL_WHEEL) {
            w = (long long)t->wheel + e.value;
            t->wheel = w > TABLET_WHEEL ? TABLET_WHEEL : w < -TABLET_WHEEL ? -TABLET_WHEEL : (int)w;
        }
    }
}

/* A port reset: unconfigured, report protocol, idle as it started. */
static int tablet_reset(struct usb_dev *u)
{
    struct tablet *t = (struct tablet *)u;

    t->config = 0;
    t->protocol = 1;
    t->idle = 0;
    return 0;
}

static const struct usb_dev_ops tablet_ops = {
    .request = tablet_request,
    .data    = tablet_data,
    .reset   = tablet_reset,
};

struct usb_dev *usb_tablet_new(int fd)
{
    struct tablet *t = calloc(1, sizeof(*t));
    int rc;

    if (t == NULL)
        return NULL;
    t->u.ops = &tablet_ops;
    t->u.speed = USB_SPEED_HIGH;
    t->protocol = 1;            /* report protocol, as HID 7.2.6 starts */
    t->fd = fd;
    for (int a = ABS_X; a <= ABS_Y; a++)
        if (fd < 0 || ioctl(fd, EVIOCGABS(a), &t->abs[a]) != 0)
            t->abs[a] = (struct input_absinfo){ .maximum = TABLET_MAX };   /* none: as is */
    if (fd >= 0) {
        if ((rc = dm_add_fd(fd, tablet_rx, t)) != 0) {
            free(t);
            errno = -rc;
            return NULL;
        }
        dm_enable_fd(fd, 1);
    }
    return &t->u;
}

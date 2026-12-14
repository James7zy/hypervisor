/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * A Service VM USB device lent to the guest through usbdevfs: the role
 * of ACRN's usb_pmapper.c, which goes through libusb and a thread; here
 * the DM's own loop does it.
 *
 * It takes every interface of the device's active configuration from its
 * Service VM driver (USBDEVFS_DISCONNECT_CLAIM). Control transfers go to
 * the device synchronously (USBDEVFS_CONTROL); bulk and interrupt ones as
 * one URB per endpoint, which the transfer NAKs on until usbfs completes
 * it (its file polls POLLOUT), when the device wakes the controller.
 * Once usbfs answers ENODEV the device is gone: it detaches from the
 * controller and asks usbfs nothing more. On a normal DM exit (atexit:
 * not on SIGKILL or a crash; usb_pt_release_all), and when a lend fails
 * part way, the interfaces it took go back to the Service VM: all
 * released, then each USBDEVFS_CONNECT so its driver probes it again.
 *
 * ponytail: a control transfer holds the DM's loop for up to
 * PT_CTRL_MS; asynchronous control URBs if a device's requests are slow.
 * ponytail: the guest may set the configuration the device has and no
 * other, and isochronous endpoints stall; both when a device needs them.
 * ponytail: every failed URB is a stall to the guest (no babble or
 * transaction error); a device gone keeps its file open and is not lent
 * again when it comes back; both when devices are plugged in while the DM
 * runs.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>

#include "dm.h"
#include "usb_dev.h"

#define PT_EPS          32      /* endpoint addresses: 0-15 OUT, 16-31 IN */
#define PT_CTRL_MS      1000
#define PT_DESC_MAX     4096
#define PT_IFS          32      /* interfaces of a configuration (usbcore's USB_MAXINTERFACES) */

struct pt_ep {
    struct usbdevfs_urb *urb;   /* in flight while busy (its own allocation:
                                 * the struct ends in a flexible array) */
    uint8_t *buf;
    int cap;
    int busy;                   /* submitted, not yet reaped */
    int done;                   /* reaped, for the transfer data() NAKed */
    int drop;                   /* cancelled: reaped for nothing */
};

struct usb_pt {
    struct usb_dev u;
    int fd;
    int cfg;                    /* the configuration the device has */
    int gone;                   /* usbfs said ENODEV: unplugged */
    int released;               /* given back to the Service VM */
    int nifs;
    uint8_t ifs[PT_IFS];        /* the interfaces taken, in the order taken */
    struct usb_pt *next;        /* every device lent */
    uint8_t type[PT_EPS];       /* bmAttributes & 3 of each endpoint; 0 none */
    struct pt_ep ep[PT_EPS];
};

static int ep_index(int ep)
{
    return (ep & 0xf) | (ep & 0x80 ? 16 : 0);
}

/* The device is gone: its file no longer watched, its controller told, once. */
static void pt_lost(struct usb_pt *p)
{
    if (p->gone)
        return;
    p->gone = 1;
    dm_enable_fd(p->fd, 0);
    if (p->u.detach != NULL)
        p->u.detach(&p->u);
}

/* A usbfs call on the lent device: ENODEV means it went away. */
static int pt_ioctl(struct usb_pt *p, unsigned long req, void *arg)
{
    int r = ioctl(p->fd, req, arg);

    if (r < 0 && errno == ENODEV)
        pt_lost(p);
    return r;
}

static int pt_request(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len)
{
    struct usb_pt *p = (struct usb_pt *)u;
    unsigned val = setup[2] | (unsigned)setup[3] << 8, idx = setup[4] | (unsigned)setup[5] << 8;
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = setup[0], .bRequest = setup[1], .wValue = (uint16_t)val,
        .wIndex = (uint16_t)idx, .wLength = (uint16_t)len, .timeout = PT_CTRL_MS, .data = data,
    };
    int r;

    if (p->gone)
        return -1;
    /* the controller addresses the device (Address Device): the Service
     * VM's did, and the guest may not renumber it under it */
    if (setup[0] == 0x00 && setup[1] == 5)             /* SET_ADDRESS */
        return 0;
    /* the requests usbfs wants as its own calls, for its own state */
    if (setup[0] == 0x00 && setup[1] == 9)             /* SET_CONFIGURATION */
        return (int)val == p->cfg ? 0 : -1;
    if (setup[0] == 0x01 && setup[1] == 11) {          /* SET_INTERFACE */
        struct usbdevfs_setinterface si = { .interface = idx, .altsetting = val };

        return pt_ioctl(p, USBDEVFS_SETINTERFACE, &si) == 0 ? 0 : -1;
    }
    if (setup[0] == 0x02 && setup[1] == 1 && val == 0 && (idx & 0xf) != 0) {   /* CLEAR_FEATURE(ENDPOINT_HALT) */
        unsigned ep = idx & 0xff;

        return pt_ioctl(p, USBDEVFS_CLEAR_HALT, &ep) == 0 ? 0 : -1;
    }
    r = pt_ioctl(p, USBDEVFS_CONTROL, &c);
    return r < 0 ? -1 : r;
}

static int pt_data(struct usb_dev *u, int ep, uint8_t *buf, int len)
{
    struct usb_pt *p = (struct usb_pt *)u;
    struct pt_ep *e = &p->ep[ep_index(ep)];
    int t = p->type[ep_index(ep)], n;

    if (p->gone)
        return -EPIPE;
    if (e->done) {
        e->done = 0;
        if (e->urb->status != 0)
            return -EPIPE;
        n = e->urb->actual_length < len ? e->urb->actual_length : len;
        if (ep & 0x80)
            memcpy(buf, e->buf, (size_t)n);
        return n;
    }
    if (e->busy)
        return -EAGAIN;
    if (t != 2 && t != 3)       /* bmAttributes: bulk 2, interrupt 3 */
        return -EPIPE;
    if (e->urb == NULL && (e->urb = calloc(1, sizeof(*e->urb))) == NULL)
        return -EPIPE;
    if (len > e->cap) {
        uint8_t *b = realloc(e->buf, (size_t)len);

        if (b == NULL)
            return -EPIPE;
        e->buf = b;
        e->cap = len;
    }
    if (!(ep & 0x80) && len > 0)
        memcpy(e->buf, buf, (size_t)len);
    memset(e->urb, 0, sizeof(*e->urb));
    e->urb->type = t == 3 ? USBDEVFS_URB_TYPE_INTERRUPT : USBDEVFS_URB_TYPE_BULK;
    e->urb->endpoint = (unsigned char)ep;
    e->urb->buffer = e->buf;
    e->urb->buffer_length = len;
    e->urb->usercontext = e;
    if (pt_ioctl(p, USBDEVFS_SUBMITURB, e->urb) < 0)
        return -EPIPE;
    e->busy = 1;
    return -EAGAIN;
}

static void cancel_one(struct usb_pt *p, struct pt_ep *e)
{
    e->done = 0;
    if (e->busy && !e->drop && !p->gone) {     /* gone: usbfs killed it */
        e->drop = 1;
        (void)pt_ioctl(p, USBDEVFS_DISCARDURB, e->urb);  /* EINVAL: already done, reaped next */
    }
}

static void pt_reap(void *arg);

static void pt_cancel(struct usb_dev *u, int ep)
{
    struct usb_pt *p = (struct usb_pt *)u;

    /* what usbfs finished first completes its transfer, as a real
     * controller's would before the stop: no IN data lost, no OUT sent twice */
    pt_reap(p);
    if (ep >= 0) {
        cancel_one(p, &p->ep[ep_index(ep)]);
        return;
    }
    for (int i = 0; i < PT_EPS; i++)
        cancel_one(p, &p->ep[i]);
}

/* usbfs has completions: each wakes its endpoint -- a cancelled one too,
 * so a transfer queued after the cancel gets its URB -- until there are
 * none, or ENODEV: the device went away. */
static void pt_reap(void *arg)
{
    struct usb_pt *p = arg;
    struct usbdevfs_urb *urb;

    while (!p->gone && pt_ioctl(p, USBDEVFS_REAPURBNDELAY, &urb) == 0) {
        struct pt_ep *e = urb->usercontext;

        e->busy = 0;
        if (e->drop)
            e->drop = 0;
        else
            e->done = 1;
        if (p->u.wake != NULL)
            p->u.wake(&p->u, urb->endpoint);
    }
    if (!p->gone && errno != EAGAIN)
        dm_enable_fd(p->fd, 0);
}

static const struct usb_dev_ops pt_ops = {
    .request = pt_request,
    .data = pt_data,
    .cancel = pt_cancel,
};

/* From the descriptors usbfs reads (the device's, then each
 * configuration's), those of configuration `cfg`: the endpoints' types
 * into p->type, and each interface taken, into p->ifs. 0, or -errno. */
static int take_config(struct usb_pt *p, const uint8_t *d, int n)
{
    int at = d[0], end = 0;

    while (at + 4 <= n && d[at] >= 2 && at + d[at] <= n) {
        const uint8_t *x = d + at;

        if (x[1] == 2) {                               /* a configuration */
            if (at < end || x[0] < 9)
                return -EINVAL;
            end = x[5] == p->cfg ? at + (x[2] | x[3] << 8) : 0;
            at += x[0];
            continue;
        }
        if (at < end && x[1] == 5 && x[0] >= 7)        /* an endpoint */
            p->type[ep_index(x[2])] = x[3] & 3;
        if (at < end && x[1] == 4 && x[0] >= 9 && x[3] == 0) {  /* an interface, alt 0 */
            struct usbdevfs_disconnect_claim dc = { .interface = x[2] };

            if (p->nifs == PT_IFS)
                return -EINVAL;
            if (ioctl(p->fd, USBDEVFS_DISCONNECT_CLAIM, &dc) < 0)
                return -errno;
            p->ifs[p->nifs++] = x[2];
        }
        at += x[0];
    }
    return p->nifs > 0 ? 0 : -EINVAL;
}

static struct usb_pt *pt_lent;

/* The interfaces taken go back to their Service VM drivers: all released
 * first, as a driver's probe may claim its siblings (cdc-acm, uvc,
 * snd-usb-audio). Raw ioctl, not pt_ioctl: an ENODEV now must not detach
 * from a controller that may be torn down. */
static void pt_give_back(struct usb_pt *p)
{
    for (int i = 0; i < p->nifs; i++) {
        unsigned ifno = p->ifs[i];

        if (ioctl(p->fd, USBDEVFS_RELEASEINTERFACE, &ifno) < 0)
            fprintf(stderr, "dm: usb-pt interface %u release: %s\n", ifno, strerror(errno));
    }
    for (int i = 0; i < p->nifs; i++) {
        struct usbdevfs_ioctl io = { .ifno = p->ifs[i], .ioctl_code = USBDEVFS_CONNECT };

        /* 0, or 1: a driver bound; EBUSY: a sibling's driver took it */
        if (ioctl(p->fd, USBDEVFS_IOCTL, &io) < 0 && errno != EBUSY)
            fprintf(stderr, "dm: usb-pt interface %u connect: %s\n", p->ifs[i], strerror(errno));
    }
    p->released = 1;
}

void usb_pt_release_all(void)
{
    for (struct usb_pt *p = pt_lent; p != NULL; p = p->next)
        if (!p->gone && !p->released)
            pt_give_back(p);
}

/* usbfs's speed, as the xHCI port speed it has */
static int pt_speed(int s)
{
    switch (s) {
    case 1:
        return USB_SPEED_LOW;
    case 2:
        return USB_SPEED_FULL;
    case 3:
        return USB_SPEED_HIGH;
    case 5:
    case 6:
        return USB_SPEED_SUPER;
    default:
        return -1;
    }
}

struct usb_dev *usb_pt_new(const char *path)
{
    struct usb_pt *p = calloc(1, sizeof(*p));
    uint8_t d[PT_DESC_MAX], cfg = 0;
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = 0x80, .bRequest = 8, .wLength = 1, .timeout = PT_CTRL_MS, .data = &cfg,
    };  /* GET_CONFIGURATION */
    int n, rc = -EINVAL;

    if (p == NULL)
        return NULL;
    if ((p->fd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
        rc = -errno;
        goto fail;
    }
    n = (int)read(p->fd, d, sizeof(d));
    p->u.speed = pt_speed(ioctl(p->fd, USBDEVFS_GET_SPEED));
    if (n < 18 || d[0] != 18 || d[1] != 1 || p->u.speed < 0 || ioctl(p->fd, USBDEVFS_CONTROL, &c) != 1)
        goto fail;
    /* the Service VM's usbcore configured it: configuration 0 has no
     * interfaces to take */
    p->cfg = cfg;
    if ((rc = take_config(p, d, n)) != 0 ||
        (rc = dm_add_fd_ev(p->fd, POLLOUT, pt_reap, p)) != 0)
        goto fail;
    dm_enable_fd(p->fd, 1);
    p->u.ops = &pt_ops;
    if (pt_lent == NULL)
        (void)atexit(usb_pt_release_all);
    p->next = pt_lent;
    pt_lent = p;
    return &p->u;
fail:
    if (p->nifs > 0)
        pt_give_back(p);
    if (p->fd >= 0)
        close(p->fd);
    free(p);
    errno = -rc;
    return NULL;
}

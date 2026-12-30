/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * A Service VM USB device lent to the guest through usbdevfs: the role
 * of ACRN's usb_pmapper.c, which goes through libusb and a thread; here
 * the DM's own loop does it.
 *
 * It takes every interface of the device's active configuration from its
 * Service VM driver (USBDEVFS_DISCONNECT_CLAIM). Control, bulk and
 * interrupt transfers go to the device as one URB per endpoint (EP0's
 * at 0x80, as the controller cancels and wakes it), which the transfer
 * NAKs on until usbfs completes it (its file polls POLLOUT), when the
 * device wakes the controller; how long a request may take is the
 * guest's to decide (its driver stops the endpoint). SET_INTERFACE and
 * CLEAR_FEATURE(ENDPOINT_HALT) are usbfs's own synchronous calls, for
 * its state: one per pass of the DM's loop, the rest on later passes;
 * so is the device's reset at each of the guest's port resets, its
 * interfaces released around it (pt_reset).
 * Once usbfs answers ENODEV the device is gone: it detaches from the
 * controller and asks usbfs nothing more. From then on the DM hears the
 * kernel's uevents (one netlink socket for every device): a USB device
 * added or bound, whichever finds it configured, on the port a gone
 * device left (the port's sysfs name, as 2-3.4, read when it is lent)
 * is lent in its place -- its new usbfs file on the old one's fd, the
 * same DM source -- and attaches to the controller again. Lent by its
 * usbfs node, only that device comes back (idVendor, idProduct and
 * bcdDevice, and its port's sysfs serial, as at the lend): another one
 * is not lent and the port waits on. It may come back on another port,
 * of its speed class (SuperSpeed or not) and lent by no other device,
 * which is then its port. Lent by its port path, whatever is plugged in
 * there is lent (as ACRN's port mapping), there only. A device lent
 * by its port path whose port is empty starts out gone (absent): no
 * file, no DM source until it comes, its speed its root hub's. On a normal
 * DM exit (atexit; usb_pt_release_all), and when a lend fails part way,
 * the interfaces it took go back to the Service VM: all released, then
 * each USBDEVFS_CONNECT so its driver probes it again. A DM killed
 * (SIGKILL, a crash) gives them back through its keeper, a process
 * forked at the first lend that is told each lent device's usbfs node
 * over a pipe and, at its EOF, once the DM is gone (its files closed,
 * the interfaces released), connects them again.
 *
 * ponytail: a pass waits on its one synchronous call, and so does the
 * vCPU whose MMIO write made it: a SET_INTERFACE or CLEAR_HALT up to
 * usbcore's 5 s (USB_CTRL_SET_TIMEOUT); a reset about 0.1-0.15 s (a
 * 60 ms root port reset, a few control transfers), but about a minute
 * for a device that does not answer (four port inits, each up to five
 * 800 ms resets and 5 s descriptor reads, then SET_CONFIGURATION and
 * each interface's setting at 5 s). A guest that keeps resetting a
 * port gets one real reset a pass, so its own VM's I/O is served about
 * once per 0.15 s, and the Service VM's kernel logs each reset. The vCPU
 * waits inside its PORTSC write -- in Linux with interrupts off -- so a
 * device that does not answer can make the guest report a stall. A
 * worker thread for them once a device answers them slowly, or a rate
 * limit on resets if the Service VM's log matters. The next pass wakes
 * the devices waiting on one in the same order each time, and the first
 * takes the pass's call: a guest that keeps refilling the first one's EP0
 * with them holds off another device's for as long as it does so -- only
 * its own devices, all lent to it; rotate the first device woken once one
 * guest's devices must not hold each other off.
 * ponytail: the guest may set the configuration the device has and no
 * other, and isochronous endpoints stall; both when a device needs them.
 * ponytail: every failed URB is a stall to the guest (no babble or
 * transaction error), when a device needs them.
 * ponytail: a device's identity is what it reports (idVendor, idProduct,
 * bcdDevice, serial): no defence against one that copies another's;
 * when lending must withstand a hostile device.
 * ponytail: a device lent by its port path comes back only on that port
 * (there or absent at start); a gone device keeps its old file open
 * until it is back; up to three devices lent (main.c: three --vusb-pt),
 * as the controller's free ports of their speed allow (two each); when
 * such devices are plugged in on other ports, or more are lent.
 */
#define _GNU_SOURCE             /* dup3, close_range, pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <linux/netlink.h>
#include <linux/usbdevice_fs.h>

#include "dm.h"
#include "usb_dev.h"

#define PT_EPS          32      /* endpoint addresses: 0-15 OUT, 16-31 IN */
#define PT_EP0          0x80    /* the address EP0's control URB is filed at */
#define PT_CTRL_MS      1000    /* pt_take's GET_CONFIGURATION, before the guest */
#define PT_DESC_MAX     4096
#define PT_IFS          32      /* interfaces of a configuration (usbcore's USB_MAXINTERFACES) */
#define PT_KEPT         8       /* devices the keeper holds at once (main.c lends three) */
#define PT_NODE         128     /* a usbfs node's path, as the keeper keeps it */
#define PT_ID_LEN       (6 + 64) /* idVendor, idProduct, bcdDevice; a serial */
#define PT_UEVENT_MAX   8192    /* a uevent: its header and usbcore's 2 KiB of KEY=VALUE */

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
    char port[32];              /* its port's sysfs name (2-3.4); "": not lent again */
    int ided;                   /* lent by node: only a device with id comes back */
    char id[PT_ID_LEN];         /* idVendor, idProduct, bcdDevice; its port's serial */
    uint8_t type[PT_EPS];       /* bmAttributes & 3 of each endpoint; 0 none */
    struct pt_ep ep[PT_EPS];
    int deferred;               /* EP0 waits for the next pass's usbfs call */
    int reset_deferred;         /* and its port's reset (pt_reset) */
};

/* The keeper: a process the DM forks at its first lend, told over a pipe
 * each device lent (its usbfs node, the interfaces taken) and given back
 * (pt_give_back) or gone. When the DM dies holding some (SIGKILL, a
 * crash: the pipe's EOF) the kernel released their interfaces with its
 * files; the keeper connects each to its driver again. */
enum { PT_HOLD = 1, PT_DROP };

static int ep_index(int ep)
{
    return (ep & 0xf) | (ep & 0x80 ? 16 : 0);
}

static int pt_listen(void);
static void pt_give_back(struct usb_pt *p);
static void connect_all(int fd, const uint8_t *ifs, int nifs, int keeper);
static void pt_tell(int op, const struct usb_pt *p, const char *node);
static int is_port_path(const char *s);
static int sys_num(const char *path, long *v);

/* The device is gone: its file no longer watched, its controller told,
 * once; the uevents heard, for its return. */
static void pt_lost(struct usb_pt *p)
{
    if (p->gone)
        return;
    p->gone = 1;
    printf("dm: usb-pt %s gone\n", p->port[0] != '\0' ? p->port : "?");
    dm_enable_fd(p->fd, 0);
    pt_tell(PT_DROP, p, NULL);  /* its old file holds nothing to give back */
    (void)pt_listen();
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

static struct usb_pt *pt_lent;

/* usbfs's own calls this pass: one made, the next waits (pt_spent), and
 * the devices whose EP0 waits are woken on the next pass. */
static int pt_spent;

static void pt_next_pass(void *arg)
{
    (void)arg;
    pt_spent = 0;
    for (struct usb_pt *p = pt_lent; p != NULL; p = p->next) {
        if (p->deferred) {
            p->deferred = 0;
            if (!p->gone && p->u.wake != NULL)
                p->u.wake(&p->u, PT_EP0);
        }
        if (p->reset_deferred) {
            p->reset_deferred = 0;
            if (!p->gone && p->u.wake != NULL)
                p->u.wake(&p->u, USB_WAKE_RESET);
        }
    }
}

static struct dm_later pt_pass = { pt_next_pass, NULL, 0, NULL };

/* Whether one of usbfs's own calls may be made now; else *deferred is
 * set, for the next pass to wake its device. Spent, the pass is queued
 * (dm_later), so the next one (its first callback: dm_later_init before
 * any device) resets it: a call from a callback and one from the io_req
 * after it share a pass. */
static int pt_sync_ok(int *deferred)
{
    if (pt_spent) {
        *deferred = 1;
        return 0;
    }
    pt_spent = 1;
    (void)dm_later(&pt_pass);   /* usb_pt_new made the source */
    return 1;
}

/* A control request as a control URB on p->ep[PT_EP0]: its 8-byte setup
 * packet (wLength as asked: at most the guest's data stage), then the
 * data stage, in the DM's buffer -- IN data reaches the guest's only when
 * the TD ends, so a cancelled one leaves it alone. Bytes moved, -EAGAIN
 * while out, or -1 to stall. */
static int pt_control(struct usb_pt *p, const uint8_t setup[8], uint8_t *data, int len)
{
    struct pt_ep *e = &p->ep[ep_index(PT_EP0)];
    int n;

    if (e->done) {
        e->done = 0;
        if (e->urb->status != 0)
            return -1;
        n = e->urb->actual_length < len ? e->urb->actual_length : len;
        if (setup[0] & 0x80)
            memcpy(data, e->buf + 8, (size_t)n);
        return n;
    }
    if (e->busy)
        return -EAGAIN;
    if (e->urb == NULL && (e->urb = calloc(1, sizeof(*e->urb))) == NULL)
        return -1;
    if (8 + len > e->cap) {
        uint8_t *b = realloc(e->buf, (size_t)(8 + len));

        if (b == NULL)
            return -1;
        e->buf = b;
        e->cap = 8 + len;
    }
    memcpy(e->buf, setup, 6);
    e->buf[6] = (uint8_t)len;
    e->buf[7] = (uint8_t)(len >> 8);
    if (!(setup[0] & 0x80) && len > 0)
        memcpy(e->buf + 8, data, (size_t)len);
    memset(e->urb, 0, sizeof(*e->urb));
    e->urb->type = USBDEVFS_URB_TYPE_CONTROL;
    e->urb->endpoint = PT_EP0;
    e->urb->buffer = e->buf;
    e->urb->buffer_length = 8 + len;
    e->urb->usercontext = e;
    if (pt_ioctl(p, USBDEVFS_SUBMITURB, e->urb) < 0)
        return -1;
    e->busy = 1;
    return -EAGAIN;
}

static int pt_request(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len)
{
    struct usb_pt *p = (struct usb_pt *)u;
    unsigned val = setup[2] | (unsigned)setup[3] << 8, idx = setup[4] | (unsigned)setup[5] << 8;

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

        if (!pt_sync_ok(&p->deferred))
            return -EAGAIN;
        return pt_ioctl(p, USBDEVFS_SETINTERFACE, &si) == 0 ? 0 : -1;
    }
    if (setup[0] == 0x02 && setup[1] == 1 && val == 0 && (idx & 0xf) != 0) {   /* CLEAR_FEATURE(ENDPOINT_HALT) */
        unsigned ep = idx & 0xff;

        if (!pt_sync_ok(&p->deferred))
            return -EAGAIN;
        return pt_ioctl(p, USBDEVFS_CLEAR_HALT, &ep) == 0 ? 0 : -1;
    }
    return pt_control(p, setup, data, len);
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
    if (e == &p->ep[ep_index(PT_EP0)])
        p->deferred = 0;        /* a call waiting for the next pass: never made */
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

/* Every URB of p dropped (pt_cancel) and reaped, ending no TD: usbfs
 * completes a discarded one once its endpoint stops. One still out after
 * PT_CTRL_MS is killed by the release or the reset after this, and
 * reaped for nothing later. */
static void pt_drain(struct usb_pt *p)
{
    struct pollfd pf = { .fd = p->fd, .events = POLLOUT };
    struct usbdevfs_urb *urb;

    pt_cancel(&p->u, -1);
    for (int k = 0; k < 2 * PT_EPS && !p->gone; k++) {
        int busy = 0;

        for (int i = 0; i < PT_EPS; i++)
            busy |= p->ep[i].busy;
        if (!busy)
            return;
        if (pt_ioctl(p, USBDEVFS_REAPURBNDELAY, &urb) == 0) {
            struct pt_ep *e = urb->usercontext;

            e->busy = e->drop = 0;
        } else if (errno != EAGAIN || poll(&pf, 1, PT_CTRL_MS) != 1) {
            return;
        }
    }
}

/* The guest reset p's port, so the device is reset (USBDEVFS_RESET), one
 * of usbfs's own calls. usbfs has no pre_reset/post_reset: usbcore would
 * unbind an interface still claimed and probe its Service VM driver. So,
 * its URBs drained, each interface is released first and taken back
 * after (DISCONNECT_CLAIM, over a driver bound meanwhile), as libusb's
 * reset does; its configuration stays, each interface at alternate
 * setting 0. An interface usbfs will not hand back: every interface
 * goes back to its Service VM driver (CONNECT leaves one another holds:
 * EBUSY) and the device leaves the port (gone, as when pt_back fails). A DM that dies between the release and the claim
 * leaves the keeper the same interfaces to connect. Given back (the DM's
 * exit): nothing. */
static int pt_reset(struct usb_dev *u)
{
    struct usb_pt *p = (struct usb_pt *)u;
    int i;

    if (p->released)
        return 0;
    if (!pt_sync_ok(&p->reset_deferred))
        return -EAGAIN;
    pt_drain(p);
    for (i = 0; i < p->nifs && !p->gone; i++) {
        unsigned ifno = p->ifs[i];

        (void)pt_ioctl(p, USBDEVFS_RELEASEINTERFACE, &ifno);
    }
    if (!p->gone && pt_ioctl(p, USBDEVFS_RESET, NULL) < 0 && !p->gone)
        fprintf(stderr, "dm: usb-pt %s reset: %s\n", p->port, strerror(errno));
    for (i = 0; i < p->nifs && !p->gone; i++) {
        struct usbdevfs_disconnect_claim dc = { .interface = p->ifs[i] };

        if (pt_ioctl(p, USBDEVFS_DISCONNECT_CLAIM, &dc) < 0 && !p->gone) {
            int n = p->nifs;

            fprintf(stderr, "dm: usb-pt %s reset: interface %u not taken back: %s\n", p->port, p->ifs[i],
                    strerror(errno));
            p->nifs = i;        /* those taken back: released, then connected */
            pt_give_back(p);
            connect_all(p->fd, p->ifs + i, n - i, 0);   /* released at the reset */
            pt_lost(p);
        }
    }
    return 0;
}

static const struct usb_dev_ops pt_ops = {
    .request = pt_request,
    .data = pt_data,
    .cancel = pt_cancel,
    .reset = pt_reset,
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

/* Whether a device lent and not given back, or gone (a failed return
 * gives back what it took, but it still waits on its port), has port
 * path `port` (not ""): lent twice, a second claim would take the
 * first's interfaces. */
static int pt_port_lent(const char *port)
{
    for (struct usb_pt *p = pt_lent; p != NULL && port[0] != '\0'; p = p->next)
        if ((p->gone || !p->released) && strcmp(p->port, port) == 0)
            return 1;
    return 0;
}

/* Interfaces `ifs`, released, on usbfs file fd, each back to its Service
 * VM driver (USBDEVFS_CONNECT). Raw ioctl, not pt_ioctl: an ENODEV now
 * must not detach from a controller that may be torn down. dprintf and
 * strerrordesc_np: the keeper, forked from a DM with threads, takes no
 * stdio or locale lock; the DM's own line goes through dm_log.c, as a
 * guest's port reset leads here. */
static void connect_all(int fd, const uint8_t *ifs, int nifs, int keeper)
{
    for (int i = 0; i < nifs; i++) {
        struct usbdevfs_ioctl io = { .ifno = ifs[i], .ioctl_code = USBDEVFS_CONNECT };

        /* 0, or 1: a driver bound; EBUSY: a sibling's driver took it */
        if (ioctl(fd, USBDEVFS_IOCTL, &io) >= 0 || errno == EBUSY)
            continue;
        if (keeper)
            dprintf(2, "dm: usb-pt interface %u connect: %s\n", ifs[i], strerrordesc_np(errno));
        else
            fprintf(stderr, "dm: usb-pt interface %u connect: %s\n", ifs[i], strerror(errno));
    }
}

/* A message to the keeper, as it keeps it: key the DM's usb_pt (NULL: a
 * free entry), node the device's usbfs node and ifs the interfaces taken.
 * Under PIPE_BUF, so each write is whole. */
struct pt_kept {
    int op;
    const struct usb_pt *key;
    int nifs;
    uint8_t ifs[PT_IFS];
    char node[PT_NODE];
};

static int pt_keep = -1;        /* the write end of the keeper's pipe */

/* The keeper's loop on pipe read end r, until EOF: the DM dying, or
 * holding nothing. Each device it holds then, once the dead DM's claims
 * are gone, has each interface connected again. */
static void pt_keeper(int r)
{
    struct pt_kept k[PT_KEPT] = { 0 }, m;
    int fd, t = 0;
    ssize_t n;

    /* only its pipe (and stdio): the DM's other files (the HSM's) would
     * outlive it here */
    if (dup2(r, 3) != 3 || close_range(4, ~0U, 0) != 0)
        _exit(1);
    while ((n = read(3, &m, sizeof(m))) > 0 || (n < 0 && errno == EINTR)) {
        if (n != (ssize_t)sizeof(m))
            continue;
        for (int i = 0; i < PT_KEPT && m.op == PT_DROP; i++)
            if (k[i].key == m.key)
                k[i].key = NULL;
        /* shortcut: a device past PT_KEPT is not kept; when main.c lends more */
        for (int i = 0; i < PT_KEPT && m.op == PT_HOLD; i++)
            if (k[i].key == NULL) {
                k[i] = m;
                break;
            }
    }
    close(3);
    for (int i = 0; i < PT_KEPT; i++) {
        if (k[i].key == NULL)
            continue;
        if ((fd = open(k[i].node, O_RDWR | O_CLOEXEC)) < 0) {
            dprintf(2, "dm: usb-pt keeper %s: %s\n", k[i].node, strerrordesc_np(errno));
            continue;
        }
        /* the DM's claims go when its usbfs file is released, which may
         * follow our EOF (and its reparenting us: the file's last holder
         * may be an exiting thread); until then CONNECT is EBUSY. Up to
         * 5 s in all. */
        for (int j = 0; j < k[i].nifs; j++) {
            struct usbdevfs_getdriver gd = { .interface = k[i].ifs[j] };
            int claimed;

            while ((claimed = ioctl(fd, USBDEVFS_GETDRIVER, &gd) == 0 && strcmp(gd.driver, "usbfs") == 0) &&
                   t < 500) {
                usleep(10000);
                t++;
            }
            if (claimed)
                dprintf(2, "dm: usb-pt keeper %s interface %u: still claimed\n", k[i].node, k[i].ifs[j]);
        }
        connect_all(fd, k[i].ifs, k[i].nifs, 1);
        close(fd);
    }
    _exit(0);                   /* _exit: the DM's stdio buffers are not this process's */
}

/* Tells the keeper, if one runs, `op` of p (on usbfs node `node`, for
 * PT_HOLD). A keeper gone (killed) fails the write: nothing for the DM
 * to do (SIGPIPE ignored since the keeper started). */
static void pt_tell(int op, const struct usb_pt *p, const char *node)
{
    struct pt_kept m = { .op = op, .key = p };
    ssize_t n;

    if (pt_keep < 0)
        return;
    if (op == PT_HOLD) {
        m.nifs = p->nifs;
        memcpy(m.ifs, p->ifs, sizeof(m.ifs));
        if (snprintf(m.node, sizeof(m.node), "%s", node) >= (int)sizeof(m.node)) {
            fprintf(stderr, "dm: usb-pt %s: a path too long to keep\n", node);
            return;
        }
    }
    n = write(pt_keep, &m, sizeof(m));
    (void)n;
}

/* Lent device p, its interfaces taken on usbfs node `node`, held by the
 * keeper, which is forked first if none runs: at startup, or later (a
 * device lent by its port path absent until then, a fork that failed
 * before); guest RAM is MADV_DONTFORK (vm_setup_memory), so the keeper
 * neither copies nor holds it. Failing to fork, one line on stderr: lent
 * all the same, given back only on a normal exit. */
static void pt_hold(const struct usb_pt *p, const char *node)
{
    int fds[2], e = 0;
    pid_t pid;

    if (pt_keep < 0) {
        if (pipe2(fds, O_CLOEXEC) != 0) {
            e = errno;
        } else if ((pid = fork()) == 0) {
            close(fds[1]);      /* with fds 0-2 closed it may be <= 2, past close_range */
            pt_keeper(fds[0]);
        } else {
            e = errno;
            close(fds[0]);
            if (pid > 0)
                pt_keep = fds[1];
            else
                close(fds[1]);
        }
        if (pt_keep < 0) {
            fprintf(stderr, "dm: usb-pt keeper: %s; given back only on a normal exit\n", strerror(e));
            return;
        }
        /* DM-wide, once a keeper exists: a write to a closed stdout too
         * returns EPIPE instead of killing the DM */
        (void)signal(SIGPIPE, SIG_IGN);
    }
    pt_tell(PT_HOLD, p, node);
}

/* The interfaces taken go back to their Service VM drivers: all released
 * first, as a driver's probe may claim its siblings (cdc-acm, uvc,
 * snd-usb-audio). */
static void pt_give_back(struct usb_pt *p)
{
    struct pt_ep *e0 = &p->ep[ep_index(PT_EP0)];

    /* a control request still out (to the device: no released interface
     * kills it) stops before the drivers have the device back; raw ioctl,
     * as connect_all */
    if (e0->busy && !e0->drop && !p->gone) {
        e0->drop = 1;
        (void)ioctl(p->fd, USBDEVFS_DISCARDURB, e0->urb);
    }
    p->deferred = 0;
    for (int i = 0; i < p->nifs; i++) {
        unsigned ifno = p->ifs[i];

        if (ioctl(p->fd, USBDEVFS_RELEASEINTERFACE, &ifno) < 0)
            fprintf(stderr, "dm: usb-pt interface %u release: %s\n", ifno, strerror(errno));
    }
    connect_all(p->fd, p->ifs, p->nifs, 0);
    p->released = 1;
    pt_tell(PT_DROP, p, NULL);
}

void usb_pt_release_all(void)
{
    for (struct usb_pt *p = pt_lent; p != NULL; p = p->next)
        if (!p->gone && !p->released)
            pt_give_back(p);
    /* every device dropped: the keeper sees EOF holding nothing, and a
     * later lend forks a keeper anew */
    if (pt_keep >= 0) {
        close(pt_keep);
        pt_keep = -1;
    }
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

/* The device on p->fd: its speed, the configuration the Service VM's
 * usbcore gave it (configuration 0 has no interfaces to take) and that
 * configuration's interfaces, taken. 0, or -errno. */
static int pt_take(struct usb_pt *p)
{
    uint8_t d[PT_DESC_MAX], cfg = 0;
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = 0x80, .bRequest = 8, .wLength = 1, .timeout = PT_CTRL_MS, .data = &cfg,
    };  /* GET_CONFIGURATION */
    int n = (int)read(p->fd, d, sizeof(d)), speed = pt_speed(ioctl(p->fd, USBDEVFS_GET_SPEED));

    if (n < 18 || d[0] != 18 || d[1] != 1 || speed < 0 || ioctl(p->fd, USBDEVFS_CONTROL, &c) != 1)
        return -EINVAL;
    p->u.speed = speed;
    p->cfg = cfg;
    return take_config(p, d, n);
}

/* The name of the port the device on p->fd is on, as sysfs has it (the
 * last part of its /sys/dev/char link, as 2-3.4); left "" if unknown. */
static void pt_find_port(struct usb_pt *p)
{
    struct stat st;
    char link[40], l[256];
    const char *b;
    ssize_t n;

    if (fstat(p->fd, &st) != 0)
        return;
    (void)snprintf(link, sizeof(link), "/sys/dev/char/%u:%u", major(st.st_rdev), minor(st.st_rdev));
    n = readlink(link, l, sizeof(l) - 1);
    if (n <= 0 || n == (ssize_t)sizeof(l) - 1)
        return;
    l[n] = '\0';
    b = strrchr(l, '/');
    b = b != NULL ? b + 1 : l;
    if (strlen(b) < sizeof(p->port))
        strcpy(p->port, b);
}

/* The identity of the device on usbfs file fd, on port `port`, into
 * id[PT_ID_LEN]: its device descriptor's idVendor, idProduct and
 * bcdDevice (pread: a read() would move the file on from where pt_take
 * reads), then its port's sysfs serial as read, "" if it has none (a
 * longer one cut to PT_ID_LEN - 7 bytes, the same each time). 0, or
 * -EINVAL. */
static int pt_id(int fd, const char *port, char *id)
{
    char f[80];
    int s;
    ssize_t n = 0;

    memset(id, 0, PT_ID_LEN);
    if (pread(fd, id, 6, 8) != 6)
        return -EINVAL;
    (void)snprintf(f, sizeof(f), "/sys/bus/usb/devices/%s/serial", port);
    if ((s = open(f, O_RDONLY | O_CLOEXEC)) >= 0) {
        n = read(s, id + 6, PT_ID_LEN - 7);
        close(s);
    }
    return n < 0 ? -EINVAL : 0;
}

/* Gone device p plugged in again, on usbfs node /dev/<name> on port
 * `port` (another than its own: that device itself, of its speed class,
 * its port from now on; else closed again, silently): its interfaces
 * taken again, then that file moved onto the old one's fd
 * (its DM source; dup3 keeps it close-on-exec) -- or, absent until now,
 * that file its first DM source -- and the controller told. On failure
 * what it took goes back and it stays gone, for the next uevent. */
static void pt_back(struct usb_pt *p, const char *name, const char *port)
{
    char path[64];
    int old = p->fd, fd, rc, moved = strcmp(port, p->port) != 0;

    if (snprintf(path, sizeof(path), "/dev/%s", name) >= (int)sizeof(path))
        return;
    if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
        if (!moved)
            fprintf(stderr, "dm: usb-pt %s back on %s: %s\n", p->port, path, strerror(errno));
        return;
    }
    if (p->ided) {
        char id[sizeof(p->id)];

        if (pt_id(fd, port, id) != 0 || memcmp(id, p->id, sizeof(id)) != 0) {
            close(fd);
            if (!moved)
                printf("dm: usb-pt %s back as another device, not lent\n", p->port);
            return;
        }
    }
    if (moved) {                /* its controller port takes only its speed class */
        char f[80];
        long mbps;

        (void)snprintf(f, sizeof(f), "/sys/bus/usb/devices/%s/speed", port);
        if (sys_num(f, &mbps) != 0 || (mbps >= 5000) != (p->u.speed == USB_SPEED_SUPER)) {
            close(fd);
            printf("dm: usb-pt %s back on %s at another speed, not lent\n", p->port, port);
            return;
        }
    }
    p->fd = fd;
    p->nifs = 0;
    p->released = 0;
    memset(p->type, 0, sizeof(p->type));
    for (int i = 0; i < PT_EPS; i++)        /* their URBs went with the old file */
        p->ep[i].busy = p->ep[i].done = p->ep[i].drop = 0;
    p->deferred = 0;
    rc = pt_take(p);
    if (rc == 0 && old < 0)
        rc = dm_add_fd_ev(fd, POLLOUT, pt_reap, p);
    else if (rc == 0 && dup3(fd, old, O_CLOEXEC) < 0)
        rc = -errno;
    if (rc != 0) {
        if (p->nifs > 0)
            pt_give_back(p);
        fprintf(stderr, "dm: usb-pt %s back on %s: not lent: %s\n", p->port, path, strerror(-rc));
    }
    if (old < 0 && rc == 0)
        old = fd;
    else
        close(fd);
    p->fd = old;
    if (rc != 0)
        return;
    p->gone = 0;
    p->u.absent = 0;
    if (moved) {
        printf("dm: usb-pt %s now on %s\n", p->port, port);
        strcpy(p->port, port);
    }
    printf("dm: usb-pt %s back on %s\n", p->port, path);
    dm_enable_fd(p->fd, 1);
    pt_hold(p, path);
    /* its speed class is the one its controller port had (its own sysfs
     * port: the same root hub; another: checked above), which xhci takes */
    if (p->u.attach != NULL)
        p->u.attach(&p->u);
}

static int pt_nl = -1;          /* the kernel's uevents, once a lent device is gone */

/* The value of `key` (with its '=') in uevent m of n bytes, from a
 * string that ends inside it; or NULL. */
static const char *uevent_val(const char *m, size_t n, const char *key)
{
    size_t k = strlen(key);
    const char *e;

    for (const char *s = m; s < m + n && (e = memchr(s, '\0', (size_t)(m + n - s))) != NULL; s = e + 1)
        if ((size_t)(e - s) >= k && memcmp(s, key, k) == 0)
            return s + k;
    return NULL;
}

static int is(const char *v, const char *want)
{
    return v != NULL && strcmp(v, want) == 0;
}

/* Whether uevent value `product` (PRODUCT=: idVendor/idProduct/bcdDevice,
 * as usbcore writes them, %x) is that of identity `id`. */
static int is_product(const char *product, const char *id)
{
    const uint8_t *d = (const uint8_t *)id;
    char want[16];

    (void)snprintf(want, sizeof(want), "%x/%x/%x", d[0] | d[1] << 8, d[2] | d[3] << 8, d[4] | d[5] << 8);
    return is(product, want);
}

/* The kernel's uevents ("action@devpath", then KEY=VALUE, each ending in
 * NUL): a USB device added or bound, whichever finds it configured, on
 * the port a gone device left brings that device back; one lent by its
 * node is also looked for on any port path no lent device has, opened
 * only if the uevent's PRODUCT is its own. usbfs waits on the device's
 * lock, which usbcore holds while its generic driver configures it, so
 * this may hold the DM's loop for that probe (on another port, only for
 * a device with a gone one's PRODUCT). */
static void pt_uevents(void *arg)
{
    char m[PT_UEVENT_MAX];
    ssize_t n;

    (void)arg;
    while ((n = recv(pt_nl, m, sizeof(m), MSG_DONTWAIT)) >= 0 || errno == EINTR || errno == ENOBUFS) {
        const char *act, *path, *name, *port, *product;

        if (n < 0)
            continue;           /* ENOBUFS: some were lost; the rest still come */
        act = uevent_val(m, (size_t)n, "ACTION=");
        path = uevent_val(m, (size_t)n, "DEVPATH=");
        name = uevent_val(m, (size_t)n, "DEVNAME=");
        if (!(is(act, "add") || is(act, "bind")) || path == NULL || name == NULL ||
            !is(uevent_val(m, (size_t)n, "SUBSYSTEM="), "usb") ||
            !is(uevent_val(m, (size_t)n, "DEVTYPE="), "usb_device"))
            continue;
        port = strrchr(path, '/');
        port = port != NULL ? port + 1 : path;
        product = uevent_val(m, (size_t)n, "PRODUCT=");
        for (struct usb_pt *p = pt_lent; p != NULL; p = p->next)
            if (p->gone && p->port[0] != '\0' && (strcmp(p->port, port) == 0 ||
                (p->ided && strlen(port) < sizeof(p->port) && is_port_path(port) &&
                 is_product(product, p->id) && !pt_port_lent(port))))
                pt_back(p, name, port);
    }
}

/* The kernel's uevents (multicast group 1), on the DM's loop: opened
 * once, when the first lent device is gone or one is lent by its port
 * path; tried again on the next call if that failed. 0, or -errno. */
static int pt_listen(void)
{
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    int fd, rc;

    if (pt_nl >= 0)
        return 0;
    fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0 || bind(fd, (const struct sockaddr *)&a, sizeof(a)) != 0)
        rc = -errno;
    else
        rc = dm_add_fd(fd, pt_uevents, NULL);
    if (rc != 0) {
        fprintf(stderr, "dm: usb-pt uevents: %s; a device gone is not lent again\n", strerror(-rc));
        if (fd >= 0)
            close(fd);
        return rc;
    }
    pt_nl = fd;
    dm_enable_fd(fd, 1);
    return 0;
}

/* Past the number s starts with (1 and up, no leading zero, as sysfs
 * writes bus and port numbers), or NULL if it starts with none. */
static const char *number(const char *s)
{
    size_t n = strspn(s, "0123456789");

    return n > 0 && s[0] != '0' ? s + n : NULL;
}

/* A port path as sysfs names a USB device: B-P[.P...]. */
static int is_port_path(const char *s)
{
    const char *c = number(s);

    if (c == NULL || *c != '-')
        return 0;
    c = number(c + 1);
    while (c != NULL && *c == '.')
        c = number(c + 1);
    return c != NULL && *c == '\0';
}

/* The number in sysfs file `path` into *v: 0, or -errno. */
static int sys_num(const char *path, long *v)
{
    char b[24];
    int fd = open(path, O_RDONLY | O_CLOEXEC), rc;
    ssize_t n;

    if (fd < 0)
        return -errno;
    n = read(fd, b, sizeof(b) - 1);
    rc = n < 0 ? -errno : n == 0 ? -EINVAL : 0;
    close(fd);
    if (rc != 0)
        return rc;
    b[n] = '\0';
    *v = strtol(b, NULL, 10);
    return 0;
}

/* Port path `port` as p's port: 0 with its device's usbfs node in
 * node[64]; 1 if no device is there (p's speed then its root hub's:
 * 5000 Mbit/s and up SuperSpeed, else high speed); or -errno. */
static int pt_port_node(struct usb_pt *p, const char *port, char *node)
{
    char f[80];
    long hub, bus, dev;
    int rc, heard;

    if (strlen(port) >= sizeof(p->port) || !is_port_path(port))
        return -EINVAL;
    if (pt_port_lent(port))
        return -EBUSY;
    (void)snprintf(f, sizeof(f), "/sys/bus/usb/devices/usb%.*s/speed", (int)strcspn(port, "-"), port);
    if ((rc = sys_num(f, &hub)) != 0)
        return rc;
    strcpy(p->port, port);
    /* before busnum: a device plugged in after that read is heard */
    heard = pt_listen();
    (void)snprintf(f, sizeof(f), "/sys/bus/usb/devices/%s/busnum", port);
    if ((rc = sys_num(f, &bus)) == -ENOENT) {
        if (heard != 0)
            return heard;       /* absent, and its arrival never heard: not lent */
        p->u.speed = hub >= 5000 ? USB_SPEED_SUPER : USB_SPEED_HIGH;
        return 1;
    }
    (void)snprintf(f, sizeof(f), "/sys/bus/usb/devices/%s/devnum", port);
    if (rc != 0 || (rc = sys_num(f, &dev)) != 0)
        return rc;
    (void)snprintf(node, 64, "/dev/bus/usb/%03ld/%03ld", bus, dev);
    return 0;
}

struct usb_dev *usb_pt_new(const char *path)
{
    struct usb_pt *p = calloc(1, sizeof(*p));
    char node[64];
    const char *at = path;
    int rc = 0;

    if (p == NULL)
        return NULL;
    p->fd = -1;
    /* the next-pass source, before the device's own (main.c's comes first) */
    if ((rc = dm_later_init()) != 0)
        goto fail;
    if (strchr(path, '/') == NULL) {        /* a port path, not a usbfs node */
        if ((rc = pt_port_node(p, path, node)) < 0)
            goto fail;
        at = node;
    }
    if (rc == 1) {              /* absent: gone from the start, until it comes */
        p->gone = 1;
        p->u.absent = 1;
    } else {
        if ((p->fd = open(at, O_RDWR | O_CLOEXEC)) < 0) {
            rc = -errno;
            goto fail;
        }
        if (p->port[0] == '\0')
            pt_find_port(p);
        if (pt_port_lent(p->port)) {        /* a node of a port already lent */
            rc = -EBUSY;
            goto fail;
        }
        if (at == path && p->port[0] != '\0') {   /* by node: this device alone */
            if ((rc = pt_id(p->fd, p->port, p->id)) != 0)
                goto fail;
            p->ided = 1;
        }
        if ((rc = pt_take(p)) != 0 ||
            (rc = dm_add_fd_ev(p->fd, POLLOUT, pt_reap, p)) != 0)
            goto fail;
        dm_enable_fd(p->fd, 1);
        pt_hold(p, at);
    }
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

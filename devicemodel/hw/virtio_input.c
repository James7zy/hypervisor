/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-input backend (virtio 1.x 5.8) forwarding one Service VM
 * evdev device. The config answers and the EV_MSC concern follow ACRN's
 * devicemodel/hw/pci/virtio/virtio_input.c; not vendored: ACRN reads the
 * evdev on its mevent thread under a mutex, buffers a packet in a buffer
 * that grows without bound, drops it when the ring is short, and trusts
 * the guest's descriptors. Here everything runs on the DM's loop. */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_input.h>
#include "dm.h"
#include "virtio.h"
#include "virtio_input.h"

#define VTINPUT_EVQ    0
#define VTINPUT_STSQ   1
#define VTINPUT_RINGSZ 64
#define VTINPUT_MAXSEG 4         /* Linux gives one 8-byte buffer per event */

static struct vtinput {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[2];
    int fd;
    const char *serial;
    struct virtio_input_config cfg;  /* the answer to select / subsel */
    struct virtio_input_event ev;    /* read from the evdev, no buffer yet */
    int held;
    unsigned long long events, status, refused;
} in = { .fd = -1 };

/* Codes per event type the driver asks about: ACRN's list and EV_SND,
 * which Linux asks for too (SW_CNT is 17: round up, ACRN lost a bit).
 * Not EV_REP: the Service VM's input core already repeats keys, a guest
 * that also did would double them. */
static unsigned int ev_bits(unsigned int type)
{
    switch (type) {
    case EV_KEY: return KEY_CNT;
    case EV_REL: return REL_CNT;
    case EV_ABS: return ABS_CNT;
    case EV_MSC: return MSC_CNT;
    case EV_SW:  return SW_CNT;
    case EV_LED: return LED_CNT;
    case EV_SND: return SND_CNT;
    default:     return 0;
    }
}

/* Bytes up to the last non-zero one: the size of a bitmap answer. */
static int bitmap_len(const uint8_t *b, int n)
{
    while (n > 0 && b[n - 1] == 0)
        n--;
    return n;
}

/* Answer the driver's select / subsel from the evdev, once per write of
 * either (ACRN asked again on every config read). Size 0: no such thing. */
static void select_config(void)
{
    struct virtio_input_config *c = &in.cfg;
    unsigned int sel = c->select, sub = c->subsel, bytes = (ev_bits(sub) + 7) / 8;
    struct input_absinfo abs;
    struct input_id id;
    int n = 0;

    memset(&c->size, 0, sizeof(*c) - offsetof(struct virtio_input_config, size));
    switch (sel) {
    case VIRTIO_INPUT_CFG_ID_NAME:
        if (ioctl(in.fd, EVIOCGNAME(sizeof(c->u.string)), c->u.string) >= 0)
            n = (int)strnlen(c->u.string, sizeof(c->u.string));
        break;
    case VIRTIO_INPUT_CFG_ID_SERIAL:
        if (in.serial != NULL) {
            n = (int)strnlen(in.serial, sizeof(c->u.string));
            memcpy(c->u.string, in.serial, (size_t)n);
        }
        break;
    case VIRTIO_INPUT_CFG_ID_DEVIDS:
        if (ioctl(in.fd, EVIOCGID, &id) == 0) {
            c->u.ids = (struct virtio_input_devids){ htole16(id.bustype), htole16(id.vendor),
                                                     htole16(id.product), htole16(id.version) };
            n = sizeof(c->u.ids);
        }
        break;
    case VIRTIO_INPUT_CFG_PROP_BITS:
        if (ioctl(in.fd, EVIOCGPROP(INPUT_PROP_CNT / 8), c->u.bitmap) >= 0)
            n = bitmap_len(c->u.bitmap, INPUT_PROP_CNT / 8);
        break;
    case VIRTIO_INPUT_CFG_EV_BITS:
        if (bytes != 0 && ioctl(in.fd, EVIOCGBIT(sub, bytes), c->u.bitmap) >= 0)
            n = bitmap_len(c->u.bitmap, (int)bytes);
        break;
    case VIRTIO_INPUT_CFG_ABS_INFO:
        /* subsel is the guest's: an axis the device has, nothing else
         * reaches the ioctl (EVIOCGABS past ABS_MAX is another request). */
        if (sub < ABS_CNT && ioctl(in.fd, EVIOCGBIT(EV_ABS, ABS_CNT / 8), c->u.bitmap) >= 0 &&
            (c->u.bitmap[sub / 8] >> (sub % 8) & 1) && ioctl(in.fd, EVIOCGABS(sub), &abs) == 0) {
            memset(&c->u, 0, sizeof(c->u));
            c->u.abs = (struct virtio_input_absinfo){
                htole32((uint32_t)abs.minimum), htole32((uint32_t)abs.maximum),
                htole32((uint32_t)abs.fuzz), htole32((uint32_t)abs.flat),
                htole32((uint32_t)abs.resolution) };
            n = sizeof(c->u.abs);
        }
        break;
    default:
        break;
    }
    if (n == 0)
        memset(&c->u, 0, sizeof(c->u));    /* a failed ioctl may have written some */
    c->size = (uint8_t)n;
}

/* The guest is untrusted: every buffer of the chain must go the way the
 * queue does, and the first must hold a whole event. */
static int chain_ok(const struct iovec *iov, const uint16_t *flags, int n, uint16_t write)
{
    if (iov[0].iov_len < sizeof(struct virtio_input_event))
        return 0;
    for (int i = 0; i < n; i++)
        if ((flags[i] & VRING_DESC_F_WRITE) != write)
            return 0;
    return 1;
}

/* in.ev into the next event buffer, refusing malformed ones on the way
 * (used length 0, nothing written). 0: no buffer for it. */
static int put_event(struct virtio_vq_info *vq, int *any)
{
    struct iovec iov[VTINPUT_MAXSEG];
    uint16_t flags[VTINPUT_MAXSEG], idx;
    int n;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTINPUT_MAXSEG, flags);
        if (n < 1) {
            in.refused += n < 0;        /* a broken ring: stop here */
            return 0;
        }
        *any = 1;
        if (!chain_ok(iov, flags, n, VRING_DESC_F_WRITE)) {
            in.refused++;
            vq_relchain(vq, idx, 0);
            continue;
        }
        memcpy(iov[0].iov_base, &in.ev, sizeof(in.ev));
        vq_relchain(vq, idx, sizeof(in.ev));
        return 1;
    }
    return 0;
}

/* Evdev to guest, one event per buffer, while the driver has buffers. With
 * none, the event read last is held and the evdev is not watched: the rest
 * wait in its kernel buffer (it reports SYN_DROPPED if that overflows)
 * until the driver refills and notifies. Nothing is dropped here. The
 * refill does notify: the device never sets VRING_USED_F_NO_NOTIFY, and
 * under EVENT_IDX put_event only gives up once vq_has_descs() has found
 * the ring empty and pointed avail_event at the next buffer. */
static void input_rx(void *arg)
{
    struct virtio_vq_info *vq = &in.vq[VTINPUT_EVQ];
    struct input_event h;
    int any = 0;

    (void)arg;
    for (;;) {
        if (!in.held) {
            ssize_t r = read(in.fd, &h, sizeof(h));

            if (r != (ssize_t)sizeof(h)) {
                /* EAGAIN: nothing more for now. Anything else (the device
                 * went away): stop watching it, or ppoll reports it for ever. */
                if (r >= 0 || errno != EAGAIN)
                    dm_enable_fd(in.fd, 0);
                break;
            }
            in.ev = (struct virtio_input_event){ htole16(h.type), htole16(h.code),
                                                 htole32((uint32_t)h.value) };
            in.held = 1;
        }
        if (!put_event(vq, &any)) {
            dm_enable_fd(in.fd, 0);
            break;
        }
        in.held = 0;
        in.events++;
    }
    if (any)
        vq_endchains(vq, 1);
}

/* Guest to evdev: LED and sound events, as the input core would pass them
 * to the device. Not EV_MSC (ACRN: the evdev echoes it back, and every
 * frame grows), nor anything else a guest could inject as input. */
static void input_status(struct virtio_vq_info *vq)
{
    struct iovec iov[VTINPUT_MAXSEG];
    uint16_t flags[VTINPUT_MAXSEG], idx;
    struct virtio_input_event e;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTINPUT_MAXSEG, flags);
        if (n < 1) {
            in.refused += n < 0;
            break;
        }
        if (chain_ok(iov, flags, n, 0)) {
            memcpy(&e, iov[0].iov_base, sizeof(e));
            struct input_event h = { .type = le16toh(e.type), .code = le16toh(e.code),
                                     .value = (int32_t)le32toh(e.value) };

            if (h.type != EV_LED && h.type != EV_SND)
                in.refused++;
            else if (write(in.fd, &h, sizeof(h)) == (ssize_t)sizeof(h))
                in.status++;
        } else {
            in.refused++;
        }
        vq_relchain(vq, idx, 0);        /* the device wrote nothing */
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

static void input_qnotify(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    if (vq->num == VTINPUT_STSQ) {
        input_status(vq);
    } else {
        dm_enable_fd(in.fd, 1);         /* buffers arrived: the held event, then more */
        input_rx(NULL);
    }
}

static void input_reset(void *dev)
{
    dm_enable_fd(in.fd, 0);             /* no ring until the driver sets one up */
    in.held = 0;                        /* the old driver's event goes with its ring */
    virtio_reset_dev(dev);
}

static int input_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    (void)dev;
    *val = 0;
    memcpy(val, (uint8_t *)&in.cfg + offset, (size_t)size);   /* bounded by the transport */
    return 0;
}

/* Only select and subsel are the driver's; a wider write may set both. */
static int input_cfgwrite(void *dev, int offset, int size, uint32_t val)
{
    int hit = 0;

    (void)dev;
    for (int i = 0; i < size; i++, val >>= 8) {
        if (offset + i == offsetof(struct virtio_input_config, select))
            in.cfg.select = (uint8_t)val;
        else if (offset + i == offsetof(struct virtio_input_config, subsel))
            in.cfg.subsel = (uint8_t)val;
        else
            continue;
        hit = 1;
    }
    if (hit)
        select_config();
    return 0;
}

static struct virtio_ops input_ops = {
    .name = "virtio-input", .nvq = 2, .cfgsize = sizeof(struct virtio_input_config),
    .reset = input_reset, .qnotify = input_qnotify,
    .cfgread = input_cfgread, .cfgwrite = input_cfgwrite,
};

int virtio_input_open(const char *path)
{
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC), ver, rc;

    if (fd < 0)
        return -errno;
    /* An evdev (ACRN asks its version), and ours alone until we exit. */
    if (ioctl(fd, EVIOCGVERSION, &ver) != 0 || ioctl(fd, EVIOCGRAB, 1) != 0) {
        rc = -errno;
        close(fd);
        return rc;
    }
    return fd;
}

int virtio_input_init(struct vmctx *ctx, const struct virtio_where *w, int fd,
                      const char *serial)
{
    int rc;

    if (in.fd >= 0)
        return -EBUSY;          /* one device */
    in.fd = fd;
    in.serial = serial;
    virtio_linkup(&in.base, &input_ops, NULL, ctx, in.vq);
    in.base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | VQ_RING_FEATURES;
    in.vq[VTINPUT_EVQ].qsize = VTINPUT_RINGSZ;
    in.vq[VTINPUT_STSQ].qsize = VTINPUT_RINGSZ;
    rc = dm_add_fd(fd, input_rx, NULL);
    if (rc == 0)
        rc = virtio_attach(&in.base, VIRTIO_ID_INPUT, w);
    if (rc != 0)
        in.fd = -1;
    return rc;
}

void virtio_input_counts(unsigned long long *events, unsigned long long *status,
                         unsigned long long *refused)
{
    *events = in.events;
    *status = in.status;
    *refused = in.refused;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-009: virtio-net backend (virtio 1.x 5.1) on a tap: VERSION_1, MAC,
 * STATUS; no offloads, no mergeable buffers, no control queue. The 12-byte
 * virtio_net_hdr_v1 is stripped on TX and a zero one prepended on RX here,
 * so the tap carries plain Ethernet frames (no IFF_VNET_HDR). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_net.h>
#include "dm.h"
#include "virtio.h"
#include "virtio_mmio.h"
#include "virtio_net.h"

#define VTNET_RXQ    0
#define VTNET_TXQ    1
#define VTNET_RINGSZ 64
#define VTNET_MAXSEG 16
#define VTNET_HDR    12U                    /* sizeof(struct virtio_net_hdr_v1) */
#define VTNET_MIN    14U                    /* an Ethernet header */
#define VTNET_MAX    1518U                  /* Linux's GOOD_PACKET_LEN: no GSO */

static struct vtnet {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[2];
    struct virtio_mmio_dev mmio;
    int tap;
    uint8_t config[8];           /* mac[6], status (le16) */
    uint8_t frame[VTNET_MAX];
    unsigned long long tx, rx, dropped;
} net = { .tap = -1 };

static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x02 };

/* Guest to tap: strip the header -- often in the same segment as the frame
 * (Linux's any_header_sg) -- and write the rest as one frame. */
static void transmit(struct virtio_vq_info *vq)
{
    struct iovec iov[VTNET_MAXSEG];
    uint16_t flags[VTNET_MAXSEG], idx;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTNET_MAXSEG, flags);
        if (n <= 0)
            break;
        struct iovec *f = iov;
        int nf = n, ok = iov[0].iov_len >= VTNET_HDR;
        size_t len = 0;

        for (int i = 0; i < n; i++)
            ok = ok && !(flags[i] & VRING_DESC_F_WRITE);   /* the device only reads */
        if (ok) {
            iov[0].iov_base = (uint8_t *)iov[0].iov_base + VTNET_HDR;
            iov[0].iov_len -= VTNET_HDR;
            if (iov[0].iov_len == 0) {
                f++;
                nf--;
            }
            for (int i = 0; i < nf; i++)
                len += f[i].iov_len;
            ok = len >= VTNET_MIN && len <= VTNET_MAX &&
                 writev(net.tap, f, nf) == (ssize_t)len;   /* EIO while tap is down */
        }
        if (ok)
            net.tx++;
        else
            net.dropped++;
        vq_relchain(vq, idx, 0);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

/* Tap to guest, while the guest has receive buffers. With none, stop
 * watching the tap: frames wait in the kernel until an RX notify.
 * ponytail: race-free because the device never sets VRING_USED_F_NO_NOTIFY
 * and offers no EVENT_IDX, so a refill always notifies; adopting either
 * means looking at the ring again before re-arming. */
static void receive(void *arg)
{
    struct virtio_vq_info *vq = &net.vq[VTNET_RXQ];
    struct iovec iov[VTNET_MAXSEG];
    uint16_t flags[VTNET_MAXSEG], idx;
    int n, any = 0;

    (void)arg;
    for (int budget = VTNET_RINGSZ; budget > 0; budget--) {    /* one ring's worth */
        if (!vq_has_descs(vq)) {
            dm_enable_fd(net.tap, 0);
            break;
        }
        ssize_t len = read(net.tap, net.frame, sizeof(net.frame));
        if (len < 0) {
            /* EAGAIN: nothing more for now. Anything else (the tap went
             * away): stop watching it, or ppoll reports it for ever. */
            if (errno != EAGAIN)
                dm_enable_fd(net.tap, 0);
            break;
        }
        n = vq_getchain(vq, &idx, iov, VTNET_MAXSEG, flags);
        if (n <= 0) {
            net.dropped++;
            break;
        }
        size_t room = 0;
        int ok = 1;

        for (int i = 0; i < n; i++) {
            ok = ok && (flags[i] & VRING_DESC_F_WRITE);
            room += iov[i].iov_len;
        }
        if (!ok || room < VTNET_HDR) {
            net.dropped++;
            vq_relchain(vq, idx, 0);    /* malformed: hand it back, keep going */
            any = 1;
            continue;
        }
        if ((size_t)len < VTNET_MIN || room < VTNET_HDR + (size_t)len) {
            net.dropped++;
            vq_retchain(vq);            /* the chain stays for the next frame */
            continue;
        }
        /* A zero header (no offloads) with num_buffers = 1, then the frame. */
        struct virtio_net_hdr_v1 h = { .num_buffers = 1 };
        const uint8_t *src[2] = { (const uint8_t *)&h, net.frame };
        size_t left[2] = { VTNET_HDR, (size_t)len };
        int s = 0;

        for (int i = 0; i < n && s < 2; i++) {
            size_t off = 0;

            while (off < iov[i].iov_len && s < 2) {
                size_t k = iov[i].iov_len - off < left[s] ? iov[i].iov_len - off : left[s];

                memcpy((uint8_t *)iov[i].iov_base + off, src[s], k);
                src[s] += k;
                left[s] -= k;
                off += k;
                if (left[s] == 0)
                    s++;
            }
        }
        net.rx++;
        vq_relchain(vq, idx, (uint32_t)(VTNET_HDR + (size_t)len));
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

static void net_qnotify(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    if (vq->num == VTNET_TXQ)
        transmit(vq);
    else
        dm_enable_fd(net.tap, 1);       /* buffers arrived: watch the tap again */
}

static void net_reset(void *dev)
{
    dm_enable_fd(net.tap, 0);           /* no ring until the driver sets one up */
    virtio_reset_dev(dev);
}

static int net_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    (void)dev;
    *val = 0;
    memcpy(val, net.config + offset, (size_t)size);     /* bounded by the transport */
    return 0;
}

static struct virtio_ops net_ops = {
    .name = "virtio-net", .nvq = 2, .cfgsize = sizeof(net.config),
    .reset = net_reset, .qnotify = net_qnotify, .cfgread = net_cfgread,
};

int virtio_net_tap_open(const char *name)
{
    struct ifreq ifr = { .ifr_flags = IFF_TAP | IFF_NO_PI };
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0)
        return -errno;
    if (strlen(name) >= sizeof(ifr.ifr_name)) {
        close(fd);
        return -EINVAL;
    }
    strcpy(ifr.ifr_name, name);
    if (ioctl(fd, TUNSETIFF, &ifr) != 0) {
        int rc = -errno;

        close(fd);
        return rc;
    }
    return fd;
}

int virtio_net_init(struct vmctx *ctx, uint64_t ipa, uint32_t irq, int tapfd)
{
    uint16_t status = VIRTIO_NET_S_LINK_UP;
    int rc;

    if (net.tap >= 0)
        return -EBUSY;          /* one NIC */
    net.tap = tapfd;
    memcpy(net.config, mac, sizeof(mac));
    memcpy(net.config + 6, &status, sizeof(status));
    virtio_linkup(&net.base, &net_ops, NULL, ctx, net.vq);
    net.base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_NET_F_MAC) |
                           (1ULL << VIRTIO_NET_F_STATUS);
    net.vq[VTNET_RXQ].qsize = VTNET_RINGSZ;
    net.vq[VTNET_TXQ].qsize = VTNET_RINGSZ;
    rc = dm_add_fd(tapfd, receive, NULL);
    if (rc == 0)
        rc = virtio_mmio_init(&net.mmio, &net.base, VIRTIO_ID_NET, ipa, irq);
    if (rc != 0)
        net.tap = -1;
    return rc;
}

void virtio_net_counts(unsigned long long *tx, unsigned long long *rx,
                       unsigned long long *dropped)
{
    *tx = net.tx;
    *rx = net.rx;
    *dropped = net.dropped;
}

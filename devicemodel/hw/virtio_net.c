/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-net backend (virtio 1.x 5.1) on a tap: VERSION_1, MAC,
 * STATUS, and the transmit offloads CSUM and HOST_TSO4/6; no receive
 * offloads, no mergeable buffers, no control queue. The tap carries the
 * 12-byte virtio_net_hdr_v1 ahead of each frame (IFF_VNET_HDR): on TX the
 * guest's goes through, so the Service VM's kernel checksums and segments;
 * on RX the tap's is dropped for a zero one -- the tap has no offloads
 * (TUNSETOFFLOAD 0), so it hands over finished frames only. */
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
#include "virtio_net.h"

#define VTNET_RXQ    0
#define VTNET_TXQ    1
#define VTNET_RINGSZ 64
#define VTNET_MAXSEG 32                     /* a TSO chain: MAX_SKB_FRAGS + 2, 19 by default */
#define VTNET_HDR    12U                    /* sizeof(struct virtio_net_hdr_v1) */
_Static_assert(sizeof(struct virtio_net_hdr_v1) == VTNET_HDR, "the v1 header, num_buffers included");
#define VTNET_MIN    14U                    /* an Ethernet header */
#define VTNET_MAX    1518U                  /* Linux's GOOD_PACKET_LEN: no GSO */
#define VTNET_GSO    (65536U + 14U)         /* a TSO frame: GSO_LEGACY_MAX_SIZE, MAC header */
#define VTNET_TSO    ((1ULL << VIRTIO_NET_F_HOST_TSO4) | (1ULL << VIRTIO_NET_F_HOST_TSO6))
#define VTNET_MSS    8U                     /* Linux's TCP_MIN_GSO_SIZE, unchecked in 6.12 */

static struct vtnet {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[2];
    int tap;
    uint8_t config[8];           /* mac[6], status (le16) */
    uint8_t frame[VTNET_MAX];
    unsigned long long tx, rx, dropped;
} net = { .tap = -1 };

static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x02 };

/* Whether the guest's header asks only for what it negotiated: a partial
 * checksum needs CSUM, a TSO frame the HOST_TSO bit of its type, a partial
 * checksum (virtio 5.1.6.2.1) and a segment size the Service VM's kernel
 * will not split a frame into thousands with. That kernel checks the
 * offsets against the frame itself (virtio_net_hdr_to_skb). */
static int tx_hdr_ok(const struct virtio_net_hdr_v1 *h, size_t frame)
{
    uint64_t caps = net.base.negotiated_caps;

    if ((h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) && !(caps & (1ULL << VIRTIO_NET_F_CSUM)))
        return 0;
    switch (h->gso_type & ~VIRTIO_NET_HDR_GSO_ECN) {
    case VIRTIO_NET_HDR_GSO_NONE:
        return h->gso_type == VIRTIO_NET_HDR_GSO_NONE && frame <= VTNET_MAX;
    case VIRTIO_NET_HDR_GSO_TCPV4:
    case VIRTIO_NET_HDR_GSO_TCPV6:
        return (h->gso_type & VIRTIO_NET_HDR_GSO_ECN) == 0 &&     /* no HOST_ECN */
               (caps & (1ULL << (h->gso_type == VIRTIO_NET_HDR_GSO_TCPV4 ?
                                 VIRTIO_NET_F_HOST_TSO4 : VIRTIO_NET_F_HOST_TSO6))) != 0 &&
               (h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) && h->gso_size >= VTNET_MSS &&
               frame <= VTNET_GSO;
    default:
        return 0;
    }
}

/* Guest to tap: the header -- often in the same segment as the frame
 * (Linux's any_header_sg) -- and the frame as one write. */
static void transmit(struct virtio_vq_info *vq)
{
    struct iovec iov[VTNET_MAXSEG];
    uint16_t flags[VTNET_MAXSEG], idx;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTNET_MAXSEG, flags);
        if (n <= 0)
            break;
        int ok = iov[0].iov_len >= VTNET_HDR;
        size_t len = 0;

        for (int i = 0; i < n; i++) {
            ok = ok && !(flags[i] & VRING_DESC_F_WRITE);   /* the device only reads */
            len += iov[i].iov_len;
        }
        if (ok) {
            /* the header checked is the one written: our copy, not the
             * guest's memory, which it may rewrite meanwhile. */
            struct virtio_net_hdr_v1 h;
            struct iovec out[VTNET_MAXSEG + 1];

            memcpy(&h, iov[0].iov_base, sizeof(h));
            out[0] = (struct iovec){ &h, sizeof(h) };
            out[1] = (struct iovec){ (uint8_t *)iov[0].iov_base + VTNET_HDR, iov[0].iov_len - VTNET_HDR };
            memcpy(out + 2, iov + 1, (size_t)(n - 1) * sizeof(*iov));
            ok = len >= VTNET_HDR + VTNET_MIN && tx_hdr_ok(&h, len - VTNET_HDR) &&
                 writev(net.tap, out, n + 1) == (ssize_t)len;  /* EIO while tap is down */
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
        uint8_t tap_hdr[VTNET_HDR];
        struct iovec in[2] = { { tap_hdr, sizeof(tap_hdr) }, { net.frame, sizeof(net.frame) } };
        ssize_t len = readv(net.tap, in, 2);

        if (len >= 0)
            len = len >= (ssize_t)VTNET_HDR ? len - (ssize_t)VTNET_HDR : 0;   /* the frame alone */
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
        /* tun reports a frame's whole length even where it cut the copy */
        if ((size_t)len < VTNET_MIN || (size_t)len > VTNET_MAX || room < VTNET_HDR + (size_t)len) {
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
    struct ifreq ifr = { .ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR };
    int hdr = VTNET_HDR;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0)
        return -errno;
    if (strlen(name) >= sizeof(ifr.ifr_name)) {
        close(fd);
        return -EINVAL;
    }
    strcpy(ifr.ifr_name, name);
    if (ioctl(fd, TUNSETIFF, &ifr) != 0 || ioctl(fd, TUNSETVNETHDRSZ, &hdr) != 0 ||
        ioctl(fd, TUNSETOFFLOAD, 0UL) != 0) {
        int rc = -errno;

        close(fd);
        return rc;
    }
    return fd;
}

int virtio_net_init(struct vmctx *ctx, const struct virtio_where *w, int tapfd)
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
                           (1ULL << VIRTIO_NET_F_STATUS) | (1ULL << VIRTIO_NET_F_CSUM) | VTNET_TSO;
    net.vq[VTNET_RXQ].qsize = VTNET_RINGSZ;
    net.vq[VTNET_TXQ].qsize = VTNET_RINGSZ;
    rc = dm_add_fd(tapfd, receive, NULL);
    if (rc == 0)
        rc = virtio_attach(&net.base, VIRTIO_ID_NET, w);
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

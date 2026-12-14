/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-net backend (virtio 1.x 5.1) on a tap: VERSION_1, MAC,
 * STATUS, the transmit offloads CSUM and HOST_TSO4/6 and the receive
 * offloads GUEST_CSUM and GUEST_TSO4/6; no mergeable buffers (but with
 * vhost-net, below), no control
 * queue. The tap carries the 12-byte virtio_net_hdr_v1 ahead of each frame
 * (IFF_VNET_HDR): on TX the guest's goes through, so the Service VM's
 * kernel checksums and segments; on RX the tap offloads what the guest
 * negotiated (TUNSETOFFLOAD), its header goes to the guest, and a guest
 * that negotiated none gets finished frames and a zero header.
 * With vhost-net (ACRN's vhost_net) the Service VM's kernel moves the
 * frames between the rings and the tap itself: the DM sets it up at
 * DRIVER_OK and only turns its completion signal into the interrupt,
 * since the interrupt status register is the DM's. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <linux/vhost.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_net.h>
#include "dm.h"
#include "virtio.h"
#include "virtio_net.h"

#define VTNET_RXQ    0
#define VTNET_TXQ    1
#define VTNET_RINGSZ 256                    /* a big-packets RX buffer is 19 descriptors */
#define VTNET_MAXSEG 48                     /* a TSO chain: MAX_SKB_FRAGS (<= 45) + 2 */
#define VTNET_HDR    12U                    /* sizeof(struct virtio_net_hdr_v1) */
_Static_assert(sizeof(struct virtio_net_hdr_v1) == VTNET_HDR, "the v1 header, num_buffers included");
#define VTNET_MIN    14U                    /* an Ethernet header */
#define VTNET_MAX    1518U                  /* Linux's GOOD_PACKET_LEN: no GSO */
#define VTNET_GUEST  ((1ULL << VIRTIO_NET_F_GUEST_CSUM) | (1ULL << VIRTIO_NET_F_GUEST_TSO4) | \
                      (1ULL << VIRTIO_NET_F_GUEST_TSO6))
#define VTNET_GSO    (65536U + 14U)         /* a TSO frame: GSO_LEGACY_MAX_SIZE, MAC header */
#define VTNET_TSO    ((1ULL << VIRTIO_NET_F_HOST_TSO4) | (1ULL << VIRTIO_NET_F_HOST_TSO6))
#define VTNET_MSS    8U                     /* Linux's TCP_MIN_GSO_SIZE, unchecked in 6.12 */

static struct vtnet {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[2];
    int tap;
    uint8_t config[8];           /* mac[6], status (le16) */
    unsigned long long tx, rx, dropped;
    /* vhost-net: its fd (-1: the DM moves the frames), the ring features
     * it takes, each queue's kick eventfd (the transport's) and the one
     * completion eventfd of both, and whether it has the rings now. */
    int vhost;
    uint64_t vhost_caps;
    int kick[2], call;
    int running;
} net = { .tap = -1, .vhost = -1, .call = -1 };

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

/* What the guest is told of a frame from the tap, in place: the tap's
 * header where the guest negotiated GUEST_CSUM, else a zero one; never an
 * offload it did not negotiate -- the tap may still hold frames from
 * before a reset. 0: drop the frame. */
static int rx_hdr(struct virtio_net_hdr_v1 *h)
{
    uint64_t caps = net.base.negotiated_caps;

    if (!(caps & (1ULL << VIRTIO_NET_F_GUEST_CSUM))) {
        if ((h->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) || h->gso_type != VIRTIO_NET_HDR_GSO_NONE)
            return 0;
        memset(h, 0, sizeof(*h));
    } else if (h->gso_type == VIRTIO_NET_HDR_GSO_TCPV4) {
        if (!(caps & (1ULL << VIRTIO_NET_F_GUEST_TSO4)))
            return 0;
    } else if (h->gso_type == VIRTIO_NET_HDR_GSO_TCPV6) {
        if (!(caps & (1ULL << VIRTIO_NET_F_GUEST_TSO6)))
            return 0;
    } else if (h->gso_type != VIRTIO_NET_HDR_GSO_NONE) {
        return 0;                       /* ECN, UDP: never negotiated */
    }
    h->num_buffers = 1;                 /* no MRG_RXBUF */
    return 1;
}

/* Tap to guest, while the guest has receive buffers. With none, stop
 * watching the tap: frames wait in the kernel until an RX notify.
 * ponytail: race-free because the device never sets VRING_USED_F_NO_NOTIFY
 * and offers no EVENT_IDX, so a refill always notifies; adopting either
 * means looking at the ring again before re-arming. */
static void receive(void *arg)
{
    struct virtio_vq_info *vq = &net.vq[VTNET_RXQ];
    struct iovec iov[VTNET_MAXSEG], in[VTNET_MAXSEG + 1];
    uint16_t flags[VTNET_MAXSEG], idx;
    int n, any = 0;

    (void)arg;
    for (int budget = VTNET_RINGSZ; budget > 0; budget--) {    /* one ring's worth */
        if (!vq_has_descs(vq)) {
            dm_enable_fd(net.tap, 0);
            break;
        }
        n = vq_getchain(vq, &idx, iov, VTNET_MAXSEG, flags);
        if (n <= 0) {
            net.dropped++;
            break;
        }
        size_t room = 0, skip = VTNET_HDR;
        int ok = 1, m = 1;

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
        /* The tap's header into our own copy, the frame straight into the
         * guest's buffer, past the header's room. */
        struct virtio_net_hdr_v1 h;

        in[0] = (struct iovec){ &h, VTNET_HDR };
        for (int i = 0; i < n; i++) {
            if (iov[i].iov_len <= skip) {
                skip -= iov[i].iov_len;
                continue;
            }
            in[m++] = (struct iovec){ (uint8_t *)iov[i].iov_base + skip, iov[i].iov_len - skip };
            skip = 0;
        }
        ssize_t len = readv(net.tap, in, m);

        if (len < 0) {
            vq_retchain(vq);
            /* EAGAIN: nothing more for now. Anything else (the tap went
             * away): stop watching it, or ppoll reports it for ever. */
            if (errno != EAGAIN)
                dm_enable_fd(net.tap, 0);
            break;
        }
        /* tun reports a frame's whole length even where it cut the copy */
        if ((size_t)len < VTNET_HDR + VTNET_MIN || (size_t)len > room || !rx_hdr(&h)) {
            net.dropped++;
            vq_retchain(vq);            /* the chain stays for the next frame */
            continue;
        }
        const uint8_t *src = (const uint8_t *)&h;
        size_t left = VTNET_HDR;

        for (int i = 0; i < n && left > 0; i++) {
            size_t k = iov[i].iov_len < left ? iov[i].iov_len : left;

            memcpy(iov[i].iov_base, src, k);
            src += k;
            left -= k;
        }
        net.rx++;
        vq_relchain(vq, idx, (uint32_t)len);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

static void net_qnotify(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    if (net.vhost >= 0) {
        const uint64_t one = 1;

        /* one that came as an io_req: vhost has the ring, not the DM */
        if (net.running)
            (void)!write(net.kick[vq->num], &one, sizeof(one));
    } else if (vq->num == VTNET_TXQ)
        transmit(vq);
    else
        dm_enable_fd(net.tap, 1);       /* buffers arrived: watch the tap again */
}

/* The tap offloads to the guest what it negotiated. Should the ioctl
 * fail, rx_hdr() still refuses any frame the guest did not ask for. */
static void net_features(void *dev, uint64_t caps)
{
    unsigned long off = 0;

    (void)dev;
    if (caps & (1ULL << VIRTIO_NET_F_GUEST_CSUM))
        off = TUN_F_CSUM | ((caps & (1ULL << VIRTIO_NET_F_GUEST_TSO4)) ? TUN_F_TSO4 : 0) |
              ((caps & (1ULL << VIRTIO_NET_F_GUEST_TSO6)) ? TUN_F_TSO6 : 0);
    (void)ioctl(net.tap, TUNSETOFFLOAD, off);
}

/* Give vhost-net both rings, from where the DM's own processing would
 * start. tx_hdr_ok() is then not on the path: the guest's header goes to
 * the tap as it is, checked only by the Service VM's kernel
 * (virtio_net_hdr_to_skb), which bounds offsets but not the GSO type
 * against the offer nor the segment size.
 * ponytail: accepted for the opt-in vhost mode, as with KVM's vhost;
 * revisit for guests the Service VM must not trust, or once the kernel
 * enforces a minimum segment size. Its memory table is the VM's RAM as the DM maps it: every
 * address the guest puts in a ring is checked against it. 0, or a
 * negative errno with vhost in an undefined state (vhost_stop() it). */
static int vhost_start(void)
{
    struct vmctx *ctx = net.base.ctx;
    union {
        struct vhost_memory m;
        uint8_t room[sizeof(struct vhost_memory) + sizeof(struct vhost_memory_region)];
    } mem = { .m.nregions = 1 };
    uint64_t caps = net.base.negotiated_caps & net.vhost_caps;

    if (!net.vq[VTNET_RXQ].enabled || !net.vq[VTNET_TXQ].enabled)
        return -EINVAL;         /* before vhost has either */
    mem.m.regions[0] = (struct vhost_memory_region){ .guest_phys_addr = ctx->ram_gpa,
        .memory_size = ctx->ram_size, .userspace_addr = (uintptr_t)ctx->ram };
    if (ioctl(net.vhost, VHOST_SET_FEATURES, &caps) != 0 ||
        ioctl(net.vhost, VHOST_SET_MEM_TABLE, &mem.m) != 0)
        return -errno;
    for (unsigned q = 0; q < 2; q++) {
        struct virtio_vq_info *vq = &net.vq[q];
        struct vhost_vring_state num = { q, vq->qsize }, base = { q, vq->last_avail };
        struct vhost_vring_addr a = { .index = q, .desc_user_addr = (uintptr_t)vq->desc,
            .avail_user_addr = (uintptr_t)vq->avail, .used_user_addr = (uintptr_t)vq->used };
        struct vhost_vring_file kick = { q, net.kick[q] }, call = { q, net.call },
                                be = { q, net.tap };

        if (ioctl(net.vhost, VHOST_SET_VRING_NUM, &num) != 0 ||
            ioctl(net.vhost, VHOST_SET_VRING_BASE, &base) != 0 ||
            ioctl(net.vhost, VHOST_SET_VRING_ADDR, &a) != 0 ||
            ioctl(net.vhost, VHOST_SET_VRING_KICK, &kick) != 0 ||
            ioctl(net.vhost, VHOST_SET_VRING_CALL, &call) != 0 ||
            ioctl(net.vhost, VHOST_NET_SET_BACKEND, &be) != 0)
            return -errno;
    }
    return 0;
}

/* Take the rings back: without a backend vhost touches neither. */
static void vhost_stop(void)
{
    for (unsigned q = 0; q < 2; q++) {
        struct vhost_vring_file be = { q, -1 };
        struct vhost_vring_state base = { q, 0 };

        (void)ioctl(net.vhost, VHOST_NET_SET_BACKEND, &be);
        (void)ioctl(net.vhost, VHOST_GET_VRING_BASE, &base);
    }
    net.running = 0;
}

static void net_status(void *dev, uint64_t status)
{
    int rc;

    (void)dev;
    /* FEATURES_OK too: only then were the driver's bits checked */
    if (net.vhost < 0 || net.running || !(status & VIRTIO_CONFIG_S_DRIVER_OK) ||
        !(status & VIRTIO_CONFIG_S_FEATURES_OK))
        return;
    rc = vhost_start();
    if (rc == 0)
        net.running = 1;
    else {
        fprintf(stderr, "virtio-net: vhost-net: %s\n", strerror(-rc));
        vhost_stop();
    }
}

/* vhost-net used a ring: interrupt the guest as the DM would have. */
static void vhost_call(void *arg)
{
    uint64_t n;

    (void)arg;
    /* drained either way; one signalled just before a reset is stale */
    if (read(net.call, &n, sizeof(n)) == (ssize_t)sizeof(n) && net.running)
        vq_interrupt(&net.base, &net.vq[VTNET_RXQ]);    /* the guest looks at both */
}

static void net_reset(void *dev)
{
    if (net.running)
        vhost_stop();
    dm_enable_fd(net.tap, 0);           /* no ring until the driver sets one up */
    (void)ioctl(net.tap, TUNSETOFFLOAD, 0UL);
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
    .apply_features = net_features, .set_status = net_status,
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

/* Own vhost-net and register its completion eventfd: 0, or a negative
 * errno. Its ring features must include VERSION_1, the one the device
 * offers. */
static int vhost_open(int vhostfd)
{
    if (ioctl(vhostfd, VHOST_SET_OWNER, NULL) != 0 ||
        ioctl(vhostfd, VHOST_GET_FEATURES, &net.vhost_caps) != 0)
        return -errno;
    if (!(net.vhost_caps & (1ULL << VIRTIO_F_VERSION_1)))
        return -ENOTSUP;
    net.call = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (net.call < 0)
        return -errno;
    net.vhost = vhostfd;
    if (dm_add_fd(net.call, vhost_call, NULL) != 0)
        return -ENOSPC;
    dm_enable_fd(net.call, 1);          /* sources start unwatched */
    return 0;
}

/* The transport's kick eventfds go to vhost: the DM stops reading them. */
static int vhost_kicks(void)
{
    const struct virtio_transport *t = net.base.transport;

    for (int q = 0; q < 2; q++) {
        net.kick[q] = t->kick_fd != NULL ? t->kick_fd(&net.base, q) : -1;
        if (net.kick[q] < 0)
            return -ENOTSUP;    /* vhost needs ioeventfds */
        dm_enable_fd(net.kick[q], 0);
    }
    return 0;
}

int virtio_net_init(struct vmctx *ctx, const struct virtio_where *w, int tapfd, int vhostfd)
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
                           (1ULL << VIRTIO_NET_F_STATUS) | (1ULL << VIRTIO_NET_F_CSUM) | VTNET_TSO | VTNET_GUEST;
    net.vq[VTNET_RXQ].qsize = VTNET_RINGSZ;
    net.vq[VTNET_TXQ].qsize = VTNET_RINGSZ;
    rc = vhostfd >= 0 ? vhost_open(vhostfd) : dm_add_fd(tapfd, receive, NULL);
    /* with vhost: mergeable buffers, as it has them -- it writes
     * num_buffers only for those (virtio 5.1.6.4 wants it set) */
    if (rc == 0 && vhostfd >= 0)
        net.base.device_caps |= net.vhost_caps & (1ULL << VIRTIO_NET_F_MRG_RXBUF);
    if (rc == 0)
        rc = virtio_attach(&net.base, VIRTIO_ID_NET, w);
    if (rc == 0 && vhostfd >= 0)
        rc = vhost_kicks();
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

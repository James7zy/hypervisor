/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-console backend (virtio 1.x 5.3), one port, echo. Not the
 * ACRN backend: that one needs ACRN's mevent loop, multiport control queue
 * and tty backends, none of which this DM has yet. */
#include <string.h>
#include <linux/virtio_ids.h>
#include "virtio.h"
#include "virtio_console.h"

#define VTCON_RXQ    0
#define VTCON_TXQ    1
#define VTCON_RINGSZ 64
#define VTCON_MAXSEG 16          /* iovecs per chain */

static struct vtcon {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[2];
    uint8_t pending[VTCON_PENDING];
    size_t pending_len;
    unsigned long long tx, rx, dropped;
} con;

/* struct virtio_console_config: cols, rows, max_nr_ports, emerg_wr. None of
 * SIZE, MULTIPORT, EMERG_WRITE is offered, so the guest reads nothing. */
static const uint8_t con_config[12];

/* Fill the guest's receive buffers from `pending`, in order. With nothing
 * pending the ring is not looked at, so under EVENT_IDX a receive refill
 * may not notify: none is needed, `pending` only grows in transmit(), and
 * every notify ends here. */
static void deliver(void)
{
    struct virtio_vq_info *vq = &con.vq[VTCON_RXQ];
    struct iovec iov[VTCON_MAXSEG];
    uint16_t flags[VTCON_MAXSEG], idx;
    int n, any = 0;

    while (con.pending_len > 0 && vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTCON_MAXSEG, flags);
        if (n <= 0)
            break;
        size_t done = 0;
        for (int i = 0; i < n && done < con.pending_len; i++) {
            if (!(flags[i] & VRING_DESC_F_WRITE))
                continue;               /* driver error: not ours to fill */
            size_t k = con.pending_len - done;
            if (k > iov[i].iov_len)
                k = iov[i].iov_len;
            memcpy(iov[i].iov_base, con.pending + done, k);
            done += k;
        }
        memmove(con.pending, con.pending + done, con.pending_len - done);
        con.pending_len -= done;
        con.rx += done;
        vq_relchain(vq, idx, (uint32_t)done);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

/* Take what the guest transmitted; queue it for its receive side. */
static void transmit(struct virtio_vq_info *vq)
{
    struct iovec iov[VTCON_MAXSEG];
    uint16_t flags[VTCON_MAXSEG], idx;
    int n, any = 0;

    while (vq_has_descs(vq)) {
        n = vq_getchain(vq, &idx, iov, VTCON_MAXSEG, flags);
        if (n <= 0)
            break;
        for (int i = 0; i < n; i++) {
            if (flags[i] & VRING_DESC_F_WRITE)
                continue;               /* driver error: nothing to read */
            size_t room = VTCON_PENDING - con.pending_len;
            size_t k = iov[i].iov_len < room ? iov[i].iov_len : room;
            memcpy(con.pending + con.pending_len, iov[i].iov_base, k);
            con.pending_len += k;
            con.tx += iov[i].iov_len;
            con.dropped += iov[i].iov_len - k;
        }
        vq_relchain(vq, idx, 0);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 1);
}

static void con_qnotify(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    if (vq->num == VTCON_TXQ)
        transmit(vq);
    deliver();
}

static int con_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    (void)dev;
    *val = 0;
    memcpy(val, con_config + offset, (size_t)size);   /* bounded by the transport */
    return 0;
}

static int con_cfgwrite(void *dev, int offset, int size, uint32_t val)
{
    (void)dev; (void)offset; (void)size; (void)val;
    return 0;                   /* nothing writable without EMERG_WRITE */
}

static void con_reset(void *dev)
{
    virtio_reset_dev(dev);
    con.pending_len = 0;
}

static struct virtio_ops con_ops = {
    .name = "virtio-console", .nvq = 2, .cfgsize = sizeof(con_config),
    .reset = con_reset, .qnotify = con_qnotify,
    .cfgread = con_cfgread, .cfgwrite = con_cfgwrite,
};

int virtio_console_init(struct vmctx *ctx, const struct virtio_where *w)
{
    virtio_linkup(&con.base, &con_ops, NULL, ctx, con.vq);
    con.base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | VQ_RING_FEATURES;
    con.vq[VTCON_RXQ].qsize = VTCON_RINGSZ;
    con.vq[VTCON_TXQ].qsize = VTCON_RINGSZ;
    return virtio_attach(&con.base, VIRTIO_ID_CONSOLE, w);
}

void virtio_console_counts(unsigned long long *tx, unsigned long long *rx,
                           unsigned long long *dropped)
{
    *tx = con.tx;
    *rx = con.rx;
    *dropped = con.dropped;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-vsock (virtio 1.x 5.10) on the Service VM's vhost-vsock, as
 * ACRN's vhost_vsock: the rx and tx rings are the kernel's, which
 * connects the VM's sockets to the Service VM's (CID 2) by the guest CID
 * it was given. The event queue stays with the DM, which never posts an
 * event (they report a transport reset, after a migration). No DM data
 * path: without vhost-vsock there is no device. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/vhost.h>
#include <linux/virtio_ids.h>
#include "virtio.h"
#include "virtio_vsock.h"
#include "vhost.h"

#define VSOCK_RINGSZ 256

static struct vsock {
    struct virtio_base base;     /* first: the backend's handle */
    struct virtio_vq_info vq[3]; /* rx, tx (vhost's), event */
    uint64_t cid;                /* the config space: guest_cid, le64 */
    struct vhost_dev vh;
} vs = { .vh.fd = -1 };

static void vsock_stop(void)
{
    int off = 0;

    (void)ioctl(vs.vh.fd, VHOST_VSOCK_SET_RUNNING, &off);
    vhost_dev_stop(&vs.vh);
}

static void vsock_status(void *dev, uint64_t status)
{
    int on = 1, rc;

    (void)dev;
    if (vs.vh.running && !(status & VIRTIO_CONFIG_S_DRIVER_OK)) {
        vsock_stop();                   /* cleared without a reset */
        return;
    }
    rc = vhost_dev_start(&vs.vh, status);
    if (rc == 0 && ioctl(vs.vh.fd, VHOST_VSOCK_SET_RUNNING, &on) != 0)
        rc = -errno;
    if (rc < 0) {
        fprintf(stderr, "virtio-vsock: vhost-vsock: %s\n", strerror(-rc));
        vsock_stop();
        virtio_needs_reset(&vs.base);
    }
}

static void vsock_qnotify(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    /* rx, tx: vhost has the ring, not the DM; event buffers (past vhost's
     * queues, so not passed on) just wait: the DM has no event to give */
    vhost_dev_notify(&vs.vh, vq->num);
}

static void vsock_reset(void *dev)
{
    if (vs.vh.running)
        vsock_stop();
    virtio_reset_dev(dev);
}

/* rx or tx stopped: vhost lets go of both, and starts again once the
 * driver has the queue enabled again and writes the status */
static void vsock_qstop(void *dev, struct virtio_vq_info *vq)
{
    (void)dev;
    if (vs.vh.running && vq->num < vs.vh.nvqs)
        vsock_stop();
}

static int vsock_cfgread(void *dev, int offset, int size, uint32_t *val)
{
    (void)dev;
    *val = 0;
    memcpy(val, (uint8_t *)&vs.cid + offset, (size_t)size);   /* bounded by the transport */
    return 0;
}

static struct virtio_ops vsock_ops = {
    .name = "virtio-vsock", .nvq = 3, .cfgsize = sizeof(vs.cid),
    .reset = vsock_reset, .qnotify = vsock_qnotify, .cfgread = vsock_cfgread,
    .set_status = vsock_status, .qstop = vsock_qstop,
};

int virtio_vsock_init(struct vmctx *ctx, const struct virtio_where *w, uint64_t cid, int vhostfd)
{
    int rc;

    if (vs.vh.fd >= 0)
        return -EBUSY;          /* one per VM */
    if (cid <= 2 || cid >= 0xFFFFFFFFULL)
        return -EINVAL;         /* 0-2 are reserved, -1 is "any" */
    vs.cid = cid;               /* little-endian, as the host */
    virtio_linkup(&vs.base, &vsock_ops, NULL, ctx, vs.vq);
    vs.base.device_caps = 1ULL << VIRTIO_F_VERSION_1;
    for (int q = 0; q < 3; q++)
        vs.vq[q].qsize = VSOCK_RINGSZ;
    rc = vhost_dev_init(&vs.vh, &vs.base, vhostfd, 2);
    /* the kernel refuses a CID another VM has (EADDRINUSE) */
    if (rc == 0 && ioctl(vhostfd, VHOST_VSOCK_SET_GUEST_CID, &vs.cid) != 0)
        rc = -errno;
    if (rc == 0)
        rc = virtio_attach(&vs.base, VIRTIO_ID_VSOCK, w);
    if (rc == 0)
        rc = vhost_dev_kicks(&vs.vh);
    if (rc != 0)
        vs.vh.fd = -1;
    return rc;
}

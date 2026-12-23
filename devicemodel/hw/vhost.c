/* SPDX-License-Identifier: BSD-3-Clause */
/* The DM's side of a kernel vhost driver (see vhost.h). */
#include <errno.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/vhost.h>
#include "dm.h"
#include "vhost.h"

/* vhost used ring q: interrupt its queue as the DM would have. Drained
 * either way; one signalled just before a reset is stale. */
static void vhost_call(void *arg)
{
    const struct vhost_ring *r = arg;
    struct vhost_dev *v = r->v;
    uint64_t n;

    if (read(v->call[r->q], &n, sizeof(n)) == (ssize_t)sizeof(n) && v->running)
        vq_interrupt(v->base, &v->base->queues[r->q]);
}

int vhost_dev_init(struct vhost_dev *v, struct virtio_base *base, int fd, int nvqs)
{
    *v = (struct vhost_dev){ .base = base, .fd = -1, .nvqs = nvqs };
    for (int q = 0; q < VHOST_MAX_VQS; q++) {
        v->call[q] = -1;
    }
    if (nvqs < 1 || nvqs > VHOST_MAX_VQS)
        return -EINVAL;
    if (ioctl(fd, VHOST_SET_OWNER, NULL) != 0 || ioctl(fd, VHOST_GET_FEATURES, &v->caps) != 0)
        return -errno;
    if (!(v->caps & (1ULL << VIRTIO_F_VERSION_1)))
        return -ENOTSUP;
    v->fd = fd;
    /* On a failure the rings already added stay: the caller ends the DM. */
    for (int q = 0; q < nvqs; q++) {
        v->call[q] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (v->call[q] < 0)
            return -errno;
        v->ring[q] = (struct vhost_ring){ .v = v, .q = q };
        if (dm_add_fd(v->call[q], vhost_call, &v->ring[q]) != 0) {
            (void)close(v->call[q]);    /* not the loop's: nothing waits on it */
            v->call[q] = -1;
            return -ENOSPC;
        }
        dm_enable_fd(v->call[q], 1);    /* sources start unwatched */
    }
    return 0;
}

int vhost_dev_kicks(struct vhost_dev *v)
{
    const struct virtio_transport *t = v->base->transport;

    for (int q = 0; q < v->nvqs; q++) {
        v->kick[q] = t->kick_fd != NULL ? t->kick_fd(v->base, q) : -1;
        if (v->kick[q] < 0)
            return -ENOTSUP;    /* vhost needs ioeventfds */
        dm_enable_fd(v->kick[q], 0);
    }
    return 0;
}

/* The rings from where the DM's own processing would start. Its memory
 * table is the VM's RAM as the DM maps it: vhost checks every address
 * the guest puts in a ring against it. */
int vhost_dev_start(struct vhost_dev *v, uint64_t status)
{
    union {
        struct vhost_memory m;
        uint8_t room[sizeof(struct vhost_memory) + sizeof(struct vhost_memory_region)];
    } mem = { .m.nregions = 1 };

    /* FEATURES_OK too: only then were the driver's bits checked */
    if (v->fd < 0 || v->running || !(status & VIRTIO_CONFIG_S_DRIVER_OK) ||
        !(status & VIRTIO_CONFIG_S_FEATURES_OK))
        return 1;

    struct vmctx *ctx = v->base->ctx;
    uint64_t caps = v->base->negotiated_caps & v->caps;

    for (int q = 0; q < v->nvqs; q++)
        if (!v->base->queues[q].enabled)
            return -EINVAL;     /* before vhost has any */
    mem.m.regions[0] = (struct vhost_memory_region){ .guest_phys_addr = ctx->ram_gpa,
        .memory_size = ctx->ram_size, .userspace_addr = (uintptr_t)ctx->ram };
    if (ioctl(v->fd, VHOST_SET_FEATURES, &caps) != 0 ||
        ioctl(v->fd, VHOST_SET_MEM_TABLE, &mem.m) != 0)
        return -errno;
    for (unsigned q = 0; q < (unsigned)v->nvqs; q++) {
        struct virtio_vq_info *vq = &v->base->queues[q];
        struct vhost_vring_state num = { q, vq->qsize }, base = { q, vq->last_avail };
        struct vhost_vring_addr a = { .index = q, .desc_user_addr = (uintptr_t)vq->desc,
            .avail_user_addr = (uintptr_t)vq->avail, .used_user_addr = (uintptr_t)vq->used };
        struct vhost_vring_file kick = { q, v->kick[q] }, call = { q, v->call[q] };

        if (ioctl(v->fd, VHOST_SET_VRING_NUM, &num) != 0 ||
            ioctl(v->fd, VHOST_SET_VRING_BASE, &base) != 0 ||
            ioctl(v->fd, VHOST_SET_VRING_ADDR, &a) != 0 ||
            ioctl(v->fd, VHOST_SET_VRING_KICK, &kick) != 0 ||
            ioctl(v->fd, VHOST_SET_VRING_CALL, &call) != 0)
            return -errno;
    }
    v->running = 1;
    return 0;
}

void vhost_dev_stop(struct vhost_dev *v)
{
    for (unsigned q = 0; q < (unsigned)v->nvqs; q++) {
        struct vhost_vring_state base = { q, 0 };

        /* where vhost got to: a restart without a reset goes on from there */
        if (ioctl(v->fd, VHOST_GET_VRING_BASE, &base) == 0 && v->running)
            v->base->queues[q].last_avail = (uint16_t)base.num;
    }
    v->running = 0;
}

void vhost_dev_notify(struct vhost_dev *v, int q)
{
    const uint64_t one = 1;

    if (v->running && q >= 0 && q < v->nvqs)
        (void)!write(v->kick[q], &one, sizeof(one));
}

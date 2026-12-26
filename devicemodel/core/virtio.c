/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio base -- status, features, queue enable (virtio.h).
 * The split ring itself is in devicemodel/core/virtio_vq.c. */
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "dm.h"
#include "virtio.h"

static void vq_unmap(struct virtio_vq_info *vq)
{
    vq->enabled = 0;
    vq->desc = NULL;
    vq->avail = NULL;
    vq->used = NULL;
}

void virtio_linkup(struct virtio_base *base, struct virtio_ops *vops,
                   const struct virtio_transport *transport, struct vmctx *ctx,
                   struct virtio_vq_info *queues)
{
    *base = (struct virtio_base){ .vops = vops, .transport = transport,
                                  .ctx = ctx, .queues = queues };
    for (int i = 0; i < vops->nvq; i++) {
        queues[i].base = base;
        queues[i].num = (uint16_t)i;
    }
}

void virtio_reset_dev(struct virtio_base *base)
{
    for (int i = 0; i < base->vops->nvq; i++) {
        struct virtio_vq_info *vq = &base->queues[i];
        vq_unmap(vq);
        vq->last_avail = vq->save_used = 0;
    }
    base->negotiated_caps = 0;
    base->status = 0;
    base->isr = 0;
}

void virtio_set_driver_features(struct virtio_base *base, uint64_t caps)
{
    /* Accepted or refused, the choice was checked once: no later edits. */
    if (base->status & VIRTIO_CONFIG_S_FEATURES_OK)
        return;
    base->negotiated_caps = caps;
}

void virtio_set_status(struct virtio_base *base, uint8_t status)
{
    if (status == 0) {
        /* ACRN order: the backend's reset calls virtio_reset_dev(). */
        if (base->vops->reset != NULL)
            base->vops->reset(base);
        else
            virtio_reset_dev(base);
        return;
    }
    /* 2.1.2: only the device sets NEEDS_RESET, and only a reset clears it.
     * An accepted FEATURES_OK likewise stays until a reset, so the features
     * it checked cannot be rewritten under a live device. */
    status = (uint8_t)((status & ~VIRTIO_CONFIG_S_NEEDS_RESET) |
                       (base->status & (VIRTIO_CONFIG_S_NEEDS_RESET |
                                        VIRTIO_CONFIG_S_FEATURES_OK)));
    if ((status & VIRTIO_CONFIG_S_FEATURES_OK) &&
        !(base->status & VIRTIO_CONFIG_S_FEATURES_OK)) {
        uint64_t caps = base->negotiated_caps;
        if ((caps & ~base->device_caps) != 0 ||
            !(caps & (1ULL << VIRTIO_F_VERSION_1))) {
            /* The driver reads FEATURES_OK back and gives up (virtio 1.x). */
            status &= (uint8_t)~VIRTIO_CONFIG_S_FEATURES_OK;
        } else {
            if (base->device_caps & VQ_RING_FEATURES)
                printf("%s: ring features indirect_desc %d event_idx %d\n", base->vops->name,
                       !!(caps & (1ULL << VIRTIO_RING_F_INDIRECT_DESC)),
                       !!(caps & (1ULL << VIRTIO_RING_F_EVENT_IDX)));
            if (base->vops->apply_features != NULL)
                base->vops->apply_features(base, caps);
        }
    }
    /* 3.1.1: DRIVER_OK only after FEATURES_OK was taken, so every path
     * gated on DRIVER_OK runs on features the device checked. */
    if (!(status & VIRTIO_CONFIG_S_FEATURES_OK))
        status &= (uint8_t)~VIRTIO_CONFIG_S_DRIVER_OK;
    base->status = status;
    /* a device that needs a reset does not retry its start before it */
    if (base->vops->set_status != NULL && !(status & VIRTIO_CONFIG_S_NEEDS_RESET))
        base->vops->set_status(base, status);
}

int virtio_vq_enable(struct virtio_base *base, struct virtio_vq_info *vq)
{
    size_t n = vq->qsize;

    vq_unmap(vq);               /* a failed re-enable must not leave it on */
    if (n == 0 || (n & (n - 1)) != 0)
        return -1;
    /* Ring sizes and alignments per virtio 1.x 2.7: avail and used carry
     * the event word; the DM uses the rings as aligned C objects. */
    if (((vq->desc_gpa & 15) | (vq->avail_gpa & 1) | (vq->used_gpa & 3)) == 0) {
        vq->desc = paddr_guest2host(base->ctx, vq->desc_gpa, 16 * n);
        vq->avail = paddr_guest2host(base->ctx, vq->avail_gpa, 6 + 2 * n);
        vq->used = paddr_guest2host(base->ctx, vq->used_gpa, 6 + 8 * n);
    }
    if (vq->desc == NULL || vq->avail == NULL || vq->used == NULL) {
        fprintf(stderr, "%s: queue %u not aligned or not in guest memory\n",
                base->vops->name, vq->num);
        vq_unmap(vq);
        return -1;
    }
    vq->last_avail = 0;
    vq->save_used = vq->used->idx;
    vq->taken = 0;
    vq->enabled = 1;
    return 0;
}

void virtio_vq_disable(struct virtio_base *base, struct virtio_vq_info *vq)
{
    if (vq->enabled && base->vops->qstop != NULL)
        base->vops->qstop(base, vq);
    vq_unmap(vq);
}

/* Queues that took a ring's worth with chains left, and the eventfd that
 * brings the DM's loop back to them: other sources, io_reqs and SIGTERM
 * get their turn first. Loop thread only. */
static struct virtio_vq_info *again_head;
static int again_fd = -1;

static void serve_again(void *arg)
{
    struct virtio_vq_info *vq = again_head;
    uint64_t v;

    (void)arg;
    (void)!read(again_fd, &v, sizeof(v));
    again_head = NULL;          /* one pass each; a queue still busy re-queues */
    while (vq != NULL) {
        struct virtio_vq_info *next = vq->next_again;
        struct virtio_base *b = vq->base;

        vq->again = 0;
        vq->taken = 0;
        /* as the transports' queue notify */
        if ((b->status & VIRTIO_CONFIG_S_DRIVER_OK) && vq->enabled && b->vops->qnotify != NULL)
            b->vops->qnotify(b, vq);
        vq = next;
    }
}

int virtio_again_init(void)
{
    int fd, rc;

    if (again_fd >= 0)
        return 0;
    fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0)
        return -errno;
    rc = dm_add_fd(fd, serve_again, NULL);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    dm_enable_fd(fd, 1);
    again_fd = fd;
    return 0;
}

static void serve_later(struct virtio_vq_info *vq)
{
    static const uint64_t one = 1;

    if (vq->again)
        return;
    if (again_fd < 0) {         /* a queue without virtio_attach (tests) */
        fprintf(stderr, "%s: queue %u left until its next notify: no loop source\n",
                vq->base->vops->name, vq->num);
        return;
    }
    vq->again = 1;
    vq->next_again = again_head;
    again_head = vq;
    if (write(again_fd, &one, sizeof(one)) != (ssize_t)sizeof(one))
        fprintf(stderr, "virtio: again eventfd: %s\n", strerror(errno));
}

int vq_has_descs(struct virtio_vq_info *vq)
{
    /* a device that needs a reset serves no ring until it */
    if (!vq_ring_ready(vq) || (vq->base->status & VIRTIO_CONFIG_S_NEEDS_RESET))
        return 0;
    if (vq->avail->idx != vq->last_avail) {
        if (vq->taken < vq->qsize)
            return 1;
        serve_later(vq);        /* a ring's worth since it was last empty */
        return 0;
    }
    vq->taken = 0;              /* caught up with the driver */
    if (!(vq->base->negotiated_caps & (1ULL << VIRTIO_RING_F_EVENT_IDX)))
        return 0;
    /* 2.7.10: a chain the driver published before it reads avail_event
     * gets no kick, so the device looks again after writing it; the
     * fence orders that write before the read (the driver's mirror).
     * Written only when the ring is found empty: a loop that stops on a
     * malformed chain leaves it stale, but that chain put the device in
     * NEEDS_RESET (vq_getchain), so no kick is awaited before the reset;
     * one that stops at a ring's worth is come back to (serve_later). */
    VQ_AVAIL_EVENT_IDX(vq) = vq->last_avail;
    atomic_thread_fence(memory_order_seq_cst);
    return vq->avail->idx != vq->last_avail;
}

void vq_interrupt(struct virtio_base *base, struct virtio_vq_info *vq)
{
    base->isr |= VIRTIO_ISR_QUEUE;
    atomic_thread_fence(memory_order_seq_cst);
    base->transport->notify(base, vq);
}

void virtio_needs_reset(struct virtio_base *base)
{
    base->status |= VIRTIO_CONFIG_S_NEEDS_RESET;
    base->isr |= VIRTIO_ISR_CONFIG;
    atomic_thread_fence(memory_order_seq_cst);
    if (base->status & VIRTIO_CONFIG_S_DRIVER_OK)
        base->transport->notify(base, NULL);
}

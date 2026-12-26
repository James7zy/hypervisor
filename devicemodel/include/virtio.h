/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VIRTIO_H
#define DM_VIRTIO_H

/*
 * the transport-neutral virtio core. Names and roles follow
 * ACRN devicemodel/include/virtio.h without the PCI parts: a backend fills
 * struct virtio_ops and puts struct virtio_base first in its own struct; a
 * transport (virtio-mmio on ARM, later virtio-pci) fills struct
 * virtio_transport and drives the base. Modern (virtio 1.x) only, split
 * rings only (ADR-0011).
 */
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include "vmmapi.h"

#define VIRTIO_ISR_QUEUE   0x1   /* isr bits, as the transports report them */
#define VIRTIO_ISR_CONFIG  0x2

struct virtio_base;
struct virtio_vq_info;

/* Backend operations (ACRN struct virtio_ops). `dev` is the backend's own
 * struct, whose first member is its struct virtio_base. As in ACRN,
 * `reset` is called when the driver writes status 0 and must itself call
 * virtio_reset_dev(); without a `reset` the core resets the base alone. */
struct virtio_ops {
    const char *name;
    int nvq;
    size_t cfgsize;
    void (*reset)(void *dev);
    void (*qnotify)(void *dev, struct virtio_vq_info *vq);
    int (*cfgread)(void *dev, int offset, int size, uint32_t *retval);
    int (*cfgwrite)(void *dev, int offset, int size, uint32_t value);
    void (*apply_features)(void *dev, uint64_t caps);
    void (*set_status)(void *dev, uint64_t status);
    /* the driver stops live queue vq (virtio-mmio QueueReady 0): let go of
     * every chain taken from it, unanswered, before returning; after its
     * read-back the driver may reuse the ring and the buffers. */
    void (*qstop)(void *dev, struct virtio_vq_info *vq);
};

/* Transport operations: how the guest is told a queue has used entries.
 * The transport also owns the rule that queues are used only after
 * DRIVER_OK, and the per-queue maximum size it offers. */
struct virtio_transport {
    /* vq is NULL for a configuration change: do not dereference it. */
    void (*notify)(struct virtio_base *base, struct virtio_vq_info *vq);
    /* the eventfd queue q's notifications arrive on, or -1 (none: they
     * come as io_reqs). NULL where the transport has none. */
    int (*kick_fd)(struct virtio_base *base, int q);
};

struct virtio_vq_info {
    uint16_t qsize;          /* entries, a power of 2; set by the transport */
    uint16_t num;            /* index in base->queues */
    int enabled;
    uint16_t last_avail;     /* next avail entry the device will take */
    uint16_t save_used;      /* used->idx at the last vq_endchains */
    uint16_t taken;          /* chains taken since the ring was last empty */
    uint8_t again;           /* on the list of queues served again */
    uint64_t desc_gpa, avail_gpa, used_gpa;
    /* the rings at qsize entries: set together while enabled, else NULL */
    volatile struct vring_desc *desc;
    volatile struct vring_avail *avail;
    volatile struct vring_used *used;
    struct virtio_base *base;
    struct virtio_vq_info *next_again;
};

struct virtio_base {
    struct virtio_ops *vops;
    const struct virtio_transport *transport;
    void *transport_dev;         /* the transport's instance (ACRN: base->dev) */
    struct vmctx *ctx;
    struct virtio_vq_info *queues;
    uint64_t device_caps;        /* offered */
    uint64_t negotiated_caps;    /* written by the driver; valid once FEATURES_OK */
    uint8_t status;
    uint8_t isr;
};

#define VQ_USED_EVENT_IDX(vq)  ((vq)->avail->ring[(vq)->qsize])
/* the device's side of EVENT_IDX: the used ring's last word (2.7.10) */
#define VQ_AVAIL_EVENT_IDX(vq) \
    (*(volatile uint16_t *)((volatile uint8_t *)(vq)->used + 4 + 8 * (size_t)(vq)->qsize))
#define VQ_RING_FEATURES  ((1ULL << VIRTIO_RING_F_INDIRECT_DESC) | (1ULL << VIRTIO_RING_F_EVENT_IDX))

/* where a backend's device goes. Each arch links one transport,
 * which reads its half: virtio-mmio (arm64) a register window and a line,
 * virtio-pci (x86) a bus-0 slot (the line follows from the slot). */
struct virtio_where {
    uint64_t ipa;
    uint32_t irq;
    int slot;
    /* queue notifications complete in the HSM (ioeventfd) and
     * interrupts go out through an irqfd (virtio-pci: a LEVEL one for its
     * INTx line, the doorbells following the BAR). */
    int eventfds;
};

/* Put base, linked up, on this arch's transport as virtio device
 * `device_id`: 0 or a negative errno (nothing registered). */
int virtio_attach(struct virtio_base *base, uint32_t device_id, const struct virtio_where *w);
/* The DM loop's source for queues served again (vq_has_descs), added
 * once before the devices: 0 or a negative errno. Without it a queue
 * that stops at a ring's worth waits for its next notify. */
int virtio_again_init(void);
/* ADR-0040, ACRN vm_reset_vdevs: every attached device back to
 * status 0, as a guest reset leaves them. */
void virtio_reset_all(void);

void virtio_linkup(struct virtio_base *base, struct virtio_ops *vops,
                   const struct virtio_transport *transport, struct vmctx *ctx,
                   struct virtio_vq_info *queues);
void virtio_reset_dev(struct virtio_base *base);
/* Driver writes its feature bits; checked when it sets FEATURES_OK and
 * ignored after that. */
void virtio_set_driver_features(struct virtio_base *base, uint64_t caps);
/* Driver writes status. 0 resets. FEATURES_OK is kept only if the driver's
 * features are a subset of the offer and include VERSION_1, and once kept
 * it stays until a reset; DRIVER_OK only with FEATURES_OK. NEEDS_RESET is
 * the device's: a driver-written one is dropped, the device's kept, and
 * while it is set the backend's set_status is not called. */
void virtio_set_status(struct virtio_base *base, uint8_t status);
/* Map the three ring areas at their GPAs; -1 (one not aligned as virtio
 * 1.x 2.7 asks, or not in guest memory) leaves the queue disabled. */
int virtio_vq_enable(struct virtio_base *base, struct virtio_vq_info *vq);
/* The driver stops the queue: the backend's qstop, then the rings go. */
void virtio_vq_disable(struct virtio_base *base, struct virtio_vq_info *vq);
/* Set the queue bit in isr and notify through the transport. */
void vq_interrupt(struct virtio_base *base, struct virtio_vq_info *vq);
/* The device cannot go on until reset (virtio 1.x 2.1.2): set NEEDS_RESET
 * and, once DRIVER_OK is set, send a configuration-change interrupt. */
void virtio_needs_reset(struct virtio_base *base);

static inline int vq_ring_ready(const struct virtio_vq_info *vq)
{
    return vq->enabled;
}

/* Whether the driver has chains for the device. Under EVENT_IDX, finding
 * none also asks the driver to kick for the next one, then looks again.
 * A queue serves at most qsize chains (what a driver can have out) between
 * two times it is found empty; past that it says none and is served again,
 * as if notified, on the DM loop's next pass. */
int vq_has_descs(struct virtio_vq_info *vq);

/* Split ring processing, ported from ACRN (devicemodel/core/virtio_vq.c). */
int vq_getchain(struct virtio_vq_info *vq, uint16_t *pidx, struct iovec *iov,
                int n_iov, uint16_t *flags);
void vq_retchain(struct virtio_vq_info *vq);
void vq_relchain(struct virtio_vq_info *vq, uint16_t idx, uint32_t iolen);
void vq_endchains(struct virtio_vq_info *vq, int used_all_avail);

#endif /* DM_VIRTIO_H */

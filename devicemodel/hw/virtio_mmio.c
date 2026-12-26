/* SPDX-License-Identifier: BSD-3-Clause */
/* virtio-mmio v2 transport (see virtio_mmio.h). */
#include <errno.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <linux/virtio_mmio.h>
#include "dm.h"
#include "mem.h"
#include "virtio_mmio.h"

static void mmio_notify(struct virtio_base *base, struct virtio_vq_info *vq)
{
    struct virtio_mmio_dev *t = base->transport_dev;
    const uint64_t one = 1;

    (void)vq;
    if (t->irq_fd < 0)
        (void)vm_set_gsi_irq(base->ctx, t->irq, HV_HSM_IRQLINE_PULSE);
    else if (write(t->irq_fd, &one, sizeof(one)) == (ssize_t)sizeof(one))
        t->irqfds++;            /* the HSM pulses the line in this write */
}

static void queue_notify(struct virtio_base *b, uint32_t v)
{
    if ((b->status & VIRTIO_CONFIG_S_DRIVER_OK) &&
        v < (uint32_t)b->vops->nvq && b->queues[v].enabled &&
        b->vops->qnotify != NULL)
        b->vops->qnotify(b, &b->queues[v]);
}

/* queue `vq`'s ioeventfd fired -- the guest's QueueNotify write
 * was completed in the HSM -- so serve it as that write would have been. */
static void mmio_kick(void *arg)
{
    struct virtio_vq_info *vq = arg;
    struct virtio_mmio_dev *t = vq->base->transport_dev;
    uint64_t n;

    if (read(t->kick_fd[vq->num], &n, sizeof(n)) != (ssize_t)sizeof(n))
        return;                 /* nothing pending */
    t->kicks += n;
    queue_notify(vq->base, vq->num);
}

/* one ioeventfd per queue on QueueNotify, matching the queue
 * index, and one irqfd for the line. No io_req fallback: any failure is
 * the caller's (the DM gives up; closing the HSM drops what was made). */
static int mmio_eventfds(struct virtio_mmio_dev *t)
{
    struct virtio_base *b = t->base;
    struct hv_hsm_irqfd q = { .virq = t->irq };
    int rc;

    if (b->ctx->abi_minor < 6U)
        return -ENOSYS;         /* ADR-0035: the ioctls came with 1.6 */
    for (int i = 0; i < b->vops->nvq; i++) {
        struct hv_hsm_ioeventfd a = { .flags = HV_HSM_IOEVENTFD_FLAG_DATAMATCH,
                                      .len = 4, .data = (uint64_t)i,
                                      .addr = t->ipa + VIRTIO_MMIO_QUEUE_NOTIFY };

        a.fd = t->kick_fd[i] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (a.fd < 0)
            return -errno;
        if ((rc = vm_ioeventfd(b->ctx, &a)) != 0 ||
            (rc = dm_add_fd(a.fd, mmio_kick, &b->queues[i])) != 0)
            return rc;
        dm_enable_fd(a.fd, 1);
    }
    q.fd = eventfd(0, EFD_CLOEXEC);
    if (q.fd < 0)
        return -errno;
    rc = vm_irqfd(b->ctx, &q);
    if (rc == 0)
        t->irq_fd = q.fd;
    return rc;
}

static int mmio_kick_fd(struct virtio_base *base, int q)
{
    struct virtio_mmio_dev *t = base->transport_dev;

    return t->irq_fd < 0 || q < 0 || q >= base->vops->nvq ? -1 : t->kick_fd[q];
}

static const struct virtio_transport mmio_transport = { mmio_notify, mmio_kick_fd };

static struct virtio_vq_info *sel_vq(struct virtio_mmio_dev *t)
{
    struct virtio_base *b = t->base;

    return t->queue_sel < (uint32_t)b->vops->nvq ? &b->queues[t->queue_sel] : NULL;
}

static uint32_t reg_read(struct virtio_mmio_dev *t, uint64_t off)
{
    struct virtio_base *b = t->base;
    struct virtio_vq_info *vq = sel_vq(t);

    switch (off) {
    case VIRTIO_MMIO_MAGIC_VALUE:       return 0x74726976;      /* "virt" */
    case VIRTIO_MMIO_VERSION:           return 2;
    case VIRTIO_MMIO_DEVICE_ID:         return t->device_id;
    case VIRTIO_MMIO_VENDOR_ID:         return DM_VIRTIO_VENDOR;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        return t->dev_feat_sel < 2 ?
               (uint32_t)(b->device_caps >> (32 * t->dev_feat_sel)) : 0;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:     return vq != NULL ? t->qmax[t->queue_sel] : 0;
    case VIRTIO_MMIO_QUEUE_READY:       return vq != NULL ? (uint32_t)vq->enabled : 0;
    case VIRTIO_MMIO_INTERRUPT_STATUS:  return b->isr;
    case VIRTIO_MMIO_STATUS:            return b->status;
    case VIRTIO_MMIO_SHM_LEN_LOW:
    case VIRTIO_MMIO_SHM_LEN_HIGH:      return 0xffffffff;  /* no region (-1) */
    default:                            return 0;   /* incl. CONFIG_GENERATION */
    }
}

/* Lower or upper half of a ring address; ignored while the queue is live. */
static void set_addr(struct virtio_vq_info *vq, uint64_t *gpa, int high, uint32_t v)
{
    if (vq == NULL || vq->enabled)
        return;
    *gpa = high ? (*gpa & 0xFFFFFFFFULL) | ((uint64_t)v << 32)
                : (*gpa & ~0xFFFFFFFFULL) | v;
}

static void transport_reset(struct virtio_mmio_dev *t)
{
    struct virtio_base *b = t->base;

    t->dev_feat_sel = t->drv_feat_sel = t->queue_sel = 0;
    t->drv_features = 0;
    for (int i = 0; i < b->vops->nvq; i++)
        b->queues[i].qsize = t->qmax[i];
}

static void reg_write(struct virtio_mmio_dev *t, uint64_t off, uint32_t v)
{
    struct virtio_base *b = t->base;
    struct virtio_vq_info *vq = sel_vq(t);

    switch (off) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:  t->dev_feat_sel = v; break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:  t->drv_feat_sel = v; break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (t->drv_feat_sel < 2) {
            unsigned int sh = 32 * t->drv_feat_sel;
            t->drv_features = (t->drv_features & ~(0xFFFFFFFFULL << sh)) |
                              ((uint64_t)v << sh);
            virtio_set_driver_features(b, t->drv_features);
        }
        break;
    case VIRTIO_MMIO_QUEUE_SEL:            t->queue_sel = v; break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (vq != NULL && !vq->enabled && v != 0 && (v & (v - 1)) == 0 &&
            v <= t->qmax[t->queue_sel])
            vq->qsize = (uint16_t)v;
        break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (vq == NULL)
            break;
        if (v == 1 && !vq->enabled)
            (void)virtio_vq_enable(b, vq);
        else if (v == 0)
            virtio_vq_disable(b, vq);
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        t->io_notifies += t->irq_fd >= 0;   /* not the ioeventfd's write */
        queue_notify(b, v);
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK:        b->isr &= (uint8_t)~v; break;
    case VIRTIO_MMIO_STATUS: {
        uint8_t s = (uint8_t)v;     /* one value for core and transport */
        virtio_set_status(b, s);
        if (s == 0)
            transport_reset(t);
        break;
    }
    case VIRTIO_MMIO_QUEUE_DESC_LOW:   set_addr(vq, vq ? &vq->desc_gpa : NULL, 0, v); break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:  set_addr(vq, vq ? &vq->desc_gpa : NULL, 1, v); break;
    case VIRTIO_MMIO_QUEUE_AVAIL_LOW:  set_addr(vq, vq ? &vq->avail_gpa : NULL, 0, v); break;
    case VIRTIO_MMIO_QUEUE_AVAIL_HIGH: set_addr(vq, vq ? &vq->avail_gpa : NULL, 1, v); break;
    case VIRTIO_MMIO_QUEUE_USED_LOW:   set_addr(vq, vq ? &vq->used_gpa : NULL, 0, v); break;
    case VIRTIO_MMIO_QUEUE_USED_HIGH:  set_addr(vq, vq ? &vq->used_gpa : NULL, 1, v); break;
    default:                           break;   /* read-only or reserved */
    }
}

static int mmio_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                       int size, uint64_t *val, void *arg1, long arg2)
{
    struct virtio_mmio_dev *t = arg1;
    struct virtio_base *b = t->base;
    uint64_t off = addr - t->ipa;
    uint32_t v = (uint32_t)*val;

    (void)ctx; (void)vcpu; (void)arg2;
    if (off >= VIRTIO_MMIO_CONFIG) {
        /* Device configuration space. As in ACRN, the transport bounds the
         * access before the backend sees it: backends copy `size` bytes at
         * `offset` of their config without checking. */
        int o = (int)(off - VIRTIO_MMIO_CONFIG);
        if ((size != 1 && size != 2 && size != 4) ||
            (size_t)o + (size_t)size > b->vops->cfgsize) {
            if (dir == MEM_F_READ)
                *val = 0;
            return 0;
        }
        if (dir == MEM_F_READ) {
            v = 0;
            if (b->vops->cfgread != NULL)
                (void)b->vops->cfgread(b, o, size, &v);
            *val = v;
        } else if (b->vops->cfgwrite != NULL) {
            (void)b->vops->cfgwrite(b, o, size, v);
        }
        return 0;
    }
    /* Registers are 32-bit and aligned: anything else reads 0, writes nothing. */
    if (size != 4 || (off & 3) != 0) {
        if (dir == MEM_F_READ)
            *val = 0;
        return 0;
    }
    if (dir == MEM_F_READ)
        *val = reg_read(t, off);
    else
        reg_write(t, off, v);
    return 0;
}

/* every registered device, for a reset the guest did not ask for. */
static struct virtio_mmio_dev *devs[32];
static unsigned int ndevs;

void virtio_reset_all(void)
{
    for (unsigned int i = 0; i < ndevs; i++) {
        virtio_set_status(devs[i]->base, 0);    /* the guest's status-0 write */
        transport_reset(devs[i]);
    }
}

int virtio_mmio_init(struct virtio_mmio_dev *t, struct virtio_base *base,
                     uint32_t device_id, uint64_t ipa, uint32_t irq)
{
    const struct mem_range r = { .name = base->vops->name, .flags = MEM_F_RW,
                                 .handler = mmio_access, .arg1 = t,
                                 .base = ipa, .size = VIRTIO_MMIO_WINDOW };
    int rc;

    if (base->vops->nvq > VIRTIO_MMIO_MAX_QUEUES ||
        base->vops->cfgsize > VIRTIO_MMIO_WINDOW - VIRTIO_MMIO_CONFIG ||
        ndevs == sizeof(devs) / sizeof(devs[0]))
        return -EINVAL;
    *t = (struct virtio_mmio_dev){ .base = base, .device_id = device_id,
                                   .ipa = ipa, .irq = irq, .irq_fd = -1 };
    rc = register_mem(&r);
    if (rc != 0)
        return rc;
    for (int i = 0; i < base->vops->nvq; i++)
        t->qmax[i] = base->queues[i].qsize;
    base->transport = &mmio_transport;
    base->transport_dev = t;
    devs[ndevs++] = t;
    return 0;
}

/* the arm64 DM's transport behind virtio_attach (virtio.h). */
int virtio_attach(struct virtio_base *base, uint32_t device_id, const struct virtio_where *w)
{
    static struct virtio_mmio_dev pool[32];
    static unsigned int npool;
    int rc;

    if (npool == sizeof(pool) / sizeof(pool[0]))
        return -EINVAL;
    rc = virtio_mmio_init(&pool[npool], base, device_id, w->ipa, w->irq);
    if (rc != 0)
        return rc;
    npool++;                /* registered: taken even if its eventfds fail */
    return w->eventfds ? mmio_eventfds(&pool[npool - 1]) : 0;
}

void virtio_mmio_eventfd_counts(uint32_t device_id, unsigned long long *io_notifies,
                                unsigned long long *kicks, unsigned long long *irqfds)
{
    *io_notifies = *kicks = *irqfds = 0;
    for (unsigned int i = 0; i < ndevs; i++) {
        if (devs[i]->device_id != device_id)
            continue;
        *io_notifies += devs[i]->io_notifies;
        *kicks += devs[i]->kicks;
        *irqfds += devs[i]->irqfds;
    }
}

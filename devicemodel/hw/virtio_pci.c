/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * the virtio-pci modern transport (see virtio_pci.h), after
 * ACRN devicemodel hw/pci/virtio/virtio.c (virtio_set_modern_bar,
 * virtio_common_cfg_read/write, virtio_isr_cfg_read, virtio_notify_cfg_write)
 * on our transport-neutral core. The interrupt is INTA as a level: a used
 * buffer sets ISR bit 0 and raises the line; the driver's ISR read clears
 * both (virtio 1.x 4.1.4.5).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_pci.h>
#include "dm.h"
#include "virtio_pci.h"

/* MSI-X on: the event's vector, nothing if unmapped (virtio 1.x
 * 4.1.4.5); else INTx. vq NULL: the configuration change. */
static void pci_notify(struct virtio_base *base, struct virtio_vq_info *vq)
{
    struct virtio_pci_dev *t = base->transport_dev;

    if (t->pi->msix.enabled) {
        uint16_t v = vq != NULL ? t->q_vec[vq->num] : t->cfg_vec;

        if (v != VIRTIO_MSI_NO_VECTOR)
            pci_generate_msix(t->pi, v);
        return;
    }
    pci_lintr_assert(t->pi);
}

/* vhost's kick for queue q: its ioeventfd, once the device is on eventfds
 * (virtio_mmio's mmio_kick_fd). vhost's call stays the DM's (vhost_call):
 * the ISR bit and the LEVEL line are the DM's to set, the ISR read lowers it. */
static int pci_kick_fd(struct virtio_base *base, int q)
{
    struct virtio_pci_dev *t = base->transport_dev;

    return !t->eventfds || q < 0 || q >= base->vops->nvq ? -1 : t->kick_fd[q];
}

static const struct virtio_transport pci_transport = { pci_notify, pci_kick_fd };

/* Queue q's doorbell: served once DRIVER_OK is set, on an enabled queue. */
static void queue_notify(struct virtio_base *b, uint64_t q)
{
    if ((b->status & VIRTIO_CONFIG_S_DRIVER_OK) && q < (uint64_t)b->vops->nvq &&
        b->queues[q].enabled && b->vops->qnotify != NULL)
        b->vops->qnotify(b, &b->queues[q]);
}

/* queue `vq`'s ioeventfd fired -- the guest's doorbell write
 * was completed in the HSM -- so serve it as that write (virtio_mmio's
 * mmio_kick). */
static void pci_kick(void *arg)
{
    struct virtio_vq_info *vq = arg;
    struct virtio_pci_dev *t = vq->base->transport_dev;
    uint64_t n;

    if (read(t->kick_fd[vq->num], &n, sizeof(n)) != (ssize_t)sizeof(n))
        return;                 /* nothing pending */
    t->kicks += n;
    queue_notify(vq->base, vq->num);
}

/* assign (or drop) each queue's ioeventfd on its doorbell in
 * the BAR at `bar`: NOTIFY + 4q, the 2 bytes of the queue index Linux's
 * vp_notify writes (iowrite16). 0 or the first error. */
static int doorbell_fds(struct virtio_pci_dev *t, int assign, uint64_t bar)
{
    int rc = 0;

    for (int i = 0; i < t->base->vops->nvq; i++) {
        struct hv_hsm_ioeventfd a = {
            .fd = t->kick_fd[i], .len = 2, .data = (uint64_t)i,
            .addr = bar + VIRTIO_PCI_CAP_NOTIFY + (uint64_t)i * VIRTIO_PCI_NOTIFY_MULT,
            .flags = HV_HSM_IOEVENTFD_FLAG_DATAMATCH |
                     (assign ? 0U : HV_HSM_IOEVENTFD_FLAG_DEASSIGN) };
        int r = vm_ioeventfd(t->base->ctx, &a);

        if (r != 0 && rc == 0)
            rc = r;
    }
    return rc;
}

/* The BAR left the MMIO table at `address` or entered it there (decoding
 * switched, or the guest moved it): the doorbells follow. Should the HSM
 * refuse, the doorbells still work as io_reqs (counted in io_notifies). */
static void bar_moved(struct vmctx *ctx, struct pci_vdev *pi, int baridx, int enabled,
                      uint64_t address)
{
    struct virtio_pci_dev *t = pi->arg;
    int rc;

    (void)ctx;
    if (baridx != VIRTIO_PCI_BAR || !t->eventfds)
        return;
    rc = doorbell_fds(t, enabled, address);
    if (rc != 0)
        fprintf(stderr, "dm: %s doorbell ioeventfds %s at 0x%llx: %s\n", pi->name,
                enabled ? "on" : "off", (unsigned long long)address, strerror(-rc));
}

/* one ioeventfd per queue (the DM loop waits on it), then a
 * LEVEL irqfd for the INTx line -- a pulse is refused on a level line --
 * and the doorbells where the BAR is now. No io_req fallback, as on
 * virtio-mmio: any failure is the caller's. */
static int pci_eventfds(struct virtio_pci_dev *t)
{
    struct virtio_base *b = t->base;
    struct pcibar *bar = &t->pi->bar[VIRTIO_PCI_BAR];
    struct hv_hsm_irqfd q = { .virq = t->pi->lintr.ioapic_irq,
                              .flags = HV_HSM_IRQFD_FLAG_LEVEL };
    int rc;

    if (b->ctx->abi_minor < 6U)
        return -ENOSYS;         /* ADR-0035: the ioctls came with 1.6 */
    for (int i = 0; i < b->vops->nvq; i++) {
        t->kick_fd[i] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (t->kick_fd[i] < 0)
            return -errno;
        if ((rc = dm_add_fd(t->kick_fd[i], pci_kick, &b->queues[i])) != 0)
            return rc;
        dm_enable_fd(t->kick_fd[i], 1);
    }
    q.fd = eventfd(0, EFD_CLOEXEC);
    if (q.fd < 0)
        return -errno;
    if ((rc = vm_irqfd(b->ctx, &q)) != 0)
        return rc;
    t->pi->lintr.irqfd = q.fd;
    t->eventfds = 1;
    return bar->decoded ? doorbell_fds(t, 1, bar->addr) : 0;
}

static struct virtio_vq_info *sel_vq(struct virtio_pci_dev *t)
{
    struct virtio_base *b = t->base;

    return t->queue_sel < b->vops->nvq ? &b->queues[t->queue_sel] : NULL;
}

static void transport_reset(struct virtio_pci_dev *t)
{
    struct virtio_base *b = t->base;

    t->dev_feat_sel = t->drv_feat_sel = t->queue_sel = 0;
    t->drv_features = 0;
    t->cfg_vec = VIRTIO_MSI_NO_VECTOR;
    for (int i = 0; i < b->vops->nvq; i++) {
        b->queues[i].qsize = t->qmax[i];
        t->q_vec[i] = VIRTIO_MSI_NO_VECTOR;
    }
    pci_lintr_deassert(t->pi);      /* isr is 0 again */
}

/* a vector of the table, or NO_VECTOR: a mapping it cannot take reads
 * back so (virtio 1.x 4.1.5.1.2); without MSI-X the table is empty */
static uint16_t vector(const struct virtio_pci_dev *t, uint32_t v)
{
    return v < (uint32_t)t->pi->msix.table_count ? (uint16_t)v : VIRTIO_MSI_NO_VECTOR;
}

static uint64_t *ring_gpa(struct virtio_vq_info *vq, uint64_t o)
{
    return o < VIRTIO_PCI_COMMON_Q_AVAILLO ? &vq->desc_gpa :
           o < VIRTIO_PCI_COMMON_Q_USEDLO ? &vq->avail_gpa : &vq->used_gpa;
}

/* Common configuration (virtio 1.x 4.1.4.3): each field at its own width,
 * the 64-bit ring addresses as two dwords; anything else reads 0. */
static uint32_t common_read(struct virtio_pci_dev *t, uint64_t o, int size)
{
    struct virtio_base *b = t->base;
    struct virtio_vq_info *vq = sel_vq(t);

    if (o > VIRTIO_PCI_COMMON_Q_USEDHI)     /* past the structure: the key below aliases */
        return 0;
    switch (size << 8 | o) {
    case 4 << 8 | VIRTIO_PCI_COMMON_DFSELECT:  return t->dev_feat_sel;
    case 4 << 8 | VIRTIO_PCI_COMMON_DF:
        return t->dev_feat_sel < 2 ? (uint32_t)(b->device_caps >> (32 * t->dev_feat_sel)) : 0;
    case 4 << 8 | VIRTIO_PCI_COMMON_GFSELECT:  return t->drv_feat_sel;
    case 4 << 8 | VIRTIO_PCI_COMMON_GF:
        return t->drv_feat_sel < 2 ? (uint32_t)(t->drv_features >> (32 * t->drv_feat_sel)) : 0;
    case 2 << 8 | VIRTIO_PCI_COMMON_MSIX:      return t->cfg_vec;
    case 2 << 8 | VIRTIO_PCI_COMMON_NUMQ:      return (uint32_t)b->vops->nvq;
    case 1 << 8 | VIRTIO_PCI_COMMON_STATUS:    return b->status;
    case 1 << 8 | VIRTIO_PCI_COMMON_CFGGENERATION: return 0;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SELECT:  return t->queue_sel;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SIZE:    return vq != NULL ? vq->qsize : 0;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_MSIX:
        return vq != NULL ? t->q_vec[t->queue_sel] : VIRTIO_MSI_NO_VECTOR;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_ENABLE:  return vq != NULL ? (uint32_t)vq->enabled : 0;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_NOFF:    return t->queue_sel;  /* notify at 4n */
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_DESCLO:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_DESCHI:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_AVAILLO:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_AVAILHI:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_USEDLO:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_USEDHI:
        return vq != NULL ? (uint32_t)(*ring_gpa(vq, o) >> (o & 4 ? 32 : 0)) : 0;
    default:                                   return 0;
    }
}

static void common_write(struct virtio_pci_dev *t, uint64_t o, int size, uint32_t v)
{
    struct virtio_base *b = t->base;
    struct virtio_vq_info *vq = sel_vq(t);

    if (o > VIRTIO_PCI_COMMON_Q_USEDHI)
        return;
    switch (size << 8 | o) {
    case 4 << 8 | VIRTIO_PCI_COMMON_DFSELECT:  t->dev_feat_sel = v; break;
    case 4 << 8 | VIRTIO_PCI_COMMON_GFSELECT:  t->drv_feat_sel = v; break;
    case 4 << 8 | VIRTIO_PCI_COMMON_GF:
        if (t->drv_feat_sel < 2) {
            unsigned int sh = 32 * t->drv_feat_sel;
            t->drv_features = (t->drv_features & ~(0xFFFFFFFFULL << sh)) | ((uint64_t)v << sh);
            virtio_set_driver_features(b, t->drv_features);
        }
        break;
    case 1 << 8 | VIRTIO_PCI_COMMON_STATUS:
        virtio_set_status(b, (uint8_t)v);
        if ((uint8_t)v == 0)
            transport_reset(t);
        break;
    case 2 << 8 | VIRTIO_PCI_COMMON_MSIX:      t->cfg_vec = vector(t, v); break;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SELECT:  t->queue_sel = (uint16_t)v; break;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_MSIX:
        if (vq != NULL)
            t->q_vec[t->queue_sel] = vector(t, v);
        break;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SIZE:
        if (vq != NULL && !vq->enabled && v != 0 && (v & (v - 1)) == 0 &&
            v <= t->qmax[t->queue_sel])
            vq->qsize = (uint16_t)v;
        break;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_ENABLE:
        /* Only 1: a driver turns a queue off by resetting the device. */
        if (vq != NULL && v == 1 && !vq->enabled)
            (void)virtio_vq_enable(b, vq);
        break;
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_DESCLO:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_DESCHI:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_AVAILLO:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_AVAILHI:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_USEDLO:
    case 4 << 8 | VIRTIO_PCI_COMMON_Q_USEDHI:
        if (vq != NULL && !vq->enabled) {
            uint64_t *gpa = ring_gpa(vq, o);
            *gpa = o & 4 ? (*gpa & 0xFFFFFFFFULL) | ((uint64_t)v << 32)
                         : (*gpa & ~0xFFFFFFFFULL) | v;
        }
        break;
    default:                                   break;  /* read-only or reserved */
    }
}

static uint64_t bar_read(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int baridx,
                         uint64_t off, int size)
{
    struct virtio_pci_dev *t = pi->arg;
    struct virtio_base *b = t->base;
    uint64_t o = off % VIRTIO_PCI_CAP_SIZE;
    uint32_t v = 0;

    (void)ctx; (void)vcpu;
    if (baridx == VIRTIO_PCI_MSIX_BAR)
        return pci_emul_msix_tread(pi, off, size);
    switch (off - o) {
    case VIRTIO_PCI_CAP_COMMON:
        return common_read(t, o, size);
    case VIRTIO_PCI_CAP_ISR:
        if (o != 0)
            return 0;
        v = b->isr;         /* reading acknowledges */
        b->isr = 0;
        pci_lintr_deassert(pi);
        return v;
    case VIRTIO_PCI_CAP_DEVICE:
        /* As virtio-mmio: bounded here, backends copy without checking. */
        if ((size == 1 || size == 2 || size == 4) && o + (uint64_t)size <= b->vops->cfgsize &&
            b->vops->cfgread != NULL)
            (void)b->vops->cfgread(b, (int)o, size, &v);
        return v;
    default:
        return 0;           /* notify reads 0 */
    }
}

static void bar_write(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int baridx,
                      uint64_t off, int size, uint64_t value)
{
    struct virtio_pci_dev *t = pi->arg;
    struct virtio_base *b = t->base;
    uint64_t o = off % VIRTIO_PCI_CAP_SIZE, q = o / VIRTIO_PCI_NOTIFY_MULT;

    (void)ctx; (void)vcpu;
    if (baridx == VIRTIO_PCI_MSIX_BAR) {
        pci_emul_msix_twrite(pi, off, size, value);
        return;
    }
    switch (off - o) {
    case VIRTIO_PCI_CAP_COMMON:
        common_write(t, o, size, (uint32_t)value);
        break;
    case VIRTIO_PCI_CAP_DEVICE:
        if ((size == 1 || size == 2 || size == 4) && o + (uint64_t)size <= b->vops->cfgsize &&
            b->vops->cfgwrite != NULL)
            (void)b->vops->cfgwrite(b, (int)o, size, (uint32_t)value);
        break;
    case VIRTIO_PCI_CAP_NOTIFY:
        /* Queue q's doorbell is at 4q, whatever the value written. */
        t->io_notifies += t->eventfds;      /* not the ioeventfd's write */
        queue_notify(b, q);
        break;
    default:
        break;              /* ISR is read-only */
    }
}

/* virtio 1.x 5: the PCI class of each device we have. */
static uint32_t class_of(uint32_t id)
{
    switch (id) {
    case VIRTIO_ID_NET:     return 0x020000;    /* Ethernet */
    case VIRTIO_ID_BLOCK:   return 0x018000;    /* mass storage, other */
    case VIRTIO_ID_CONSOLE: return 0x078000;    /* communication, other */
    case VIRTIO_ID_INPUT:   return 0x098000;    /* input, other (ACRN, QEMU) */
    default:                return 0xFF0000;
    }
}

static struct virtio_pci_dev devs[VIRTIO_PCI_MAX_DEVS];
static unsigned int ndevs;
static int use_msix;
static struct virtio_pci_dev *attaching;    /* vdev_init's argument */

void virtio_pci_use_msix(int on)
{
    use_msix = on;
}

static int add_cap(struct pci_vdev *pi, uint8_t type, uint32_t off, uint32_t len)
{
    struct virtio_pci_notify_cap c = {
        .cap = { .cap_vndr = PCIY_VENDOR, .cap_len = sizeof(struct virtio_pci_cap),
                 .cfg_type = type, .bar = VIRTIO_PCI_BAR, .offset = off, .length = len },
    };

    if (type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
        c.cap.cap_len = sizeof(c);
        c.notify_off_multiplier = VIRTIO_PCI_NOTIFY_MULT;
    }
    return pci_emul_add_capability(pi, (uint8_t *)&c, c.cap.cap_len);
}

/* ponytail: no VIRTIO_PCI_CAP_PCI_CFG (virtio 1.x 4.1.4.9, ACRN has it):
 * its window fields must be guest-writable and the chain is read-only
 * (pci_core). Linux does not use it; add it with the first driver that
 * does (a firmware loader). */

static int vdev_init(struct vmctx *ctx, struct pci_vdev *pi, char *opts)
{
    struct virtio_pci_dev *t = attaching;
    struct virtio_base *b = t->base;
    int rc;

    (void)ctx; (void)opts;
    t->pi = pi;
    pi->arg = t;
    pci_set_cfgdata16(pi, PCIR_VENDOR, VIRTIO_PCI_VENDOR);
    pci_set_cfgdata16(pi, PCIR_DEVICE, (uint16_t)(VIRTIO_PCI_DEVICE_BASE + t->device_id));
    /* Revision 1: modern only (virtio 1.x 4.1.2.1); then the class code. */
    pci_set_cfgdata32(pi, PCIR_REVID, 1U | class_of(t->device_id) << 8);
    pci_set_cfgdata16(pi, PCIR_SUBVEND_0, VIRTIO_PCI_VENDOR);
    pci_set_cfgdata16(pi, PCIR_SUBDEV_0, (uint16_t)(VIRTIO_PCI_DEVICE_BASE + t->device_id));
    if ((rc = pci_emul_alloc_bar(pi, VIRTIO_PCI_BAR, PCIBAR_MEM64, VIRTIO_PCI_BAR_SIZE)) != 0 ||
        (rc = add_cap(pi, VIRTIO_PCI_CAP_COMMON_CFG, VIRTIO_PCI_CAP_COMMON, VIRTIO_PCI_CAP_SIZE)) != 0 ||
        (rc = add_cap(pi, VIRTIO_PCI_CAP_ISR_CFG, VIRTIO_PCI_CAP_ISR, VIRTIO_PCI_CAP_SIZE)) != 0 ||
        (b->vops->cfgsize != 0 &&
         (rc = add_cap(pi, VIRTIO_PCI_CAP_DEVICE_CFG, VIRTIO_PCI_CAP_DEVICE, VIRTIO_PCI_CAP_SIZE)) != 0) ||
        (rc = add_cap(pi, VIRTIO_PCI_CAP_NOTIFY_CFG, VIRTIO_PCI_CAP_NOTIFY, VIRTIO_PCI_CAP_SIZE)) != 0 ||
        (t->msix && (rc = pci_emul_add_msixcap(pi, b->vops->nvq + 1, VIRTIO_PCI_MSIX_BAR)) != 0))
        return rc;
    return pci_lintr_request(pi);       /* INTx too, as ACRN's */
}

static struct pci_vdev_ops virtio_pci_ops = {
    .class_name = "virtio",
    .vdev_init = vdev_init,
    .vdev_barread = bar_read,
    .vdev_barwrite = bar_write,
    .vdev_baraddr = bar_moved,
};

int virtio_attach(struct virtio_base *base, uint32_t device_id, const struct virtio_where *w)
{
    struct virtio_pci_dev *t = &devs[ndevs];
    int rc;

    if (ndevs == VIRTIO_PCI_MAX_DEVS || base->vops->nvq > VIRTIO_PCI_MAX_QUEUES ||
        base->vops->cfgsize > VIRTIO_PCI_CAP_SIZE)
        return -EINVAL;
    /* ponytail: a device on eventfds (vhost-net, vhost-vsock) stays on
     * INTx, its interrupt the line's irqfd: one call fd per device, not
     * per vring. Offer it MSI-X with a call fd for each vring. */
    *t = (struct virtio_pci_dev){ .base = base, .device_id = device_id,
                                  .msix = use_msix && !w->eventfds &&
                                          base->vops->nvq + 1 <= PCI_MSIX_MAX,
                                  .cfg_vec = VIRTIO_MSI_NO_VECTOR };
    for (int i = 0; i < base->vops->nvq; i++) {
        t->qmax[i] = base->queues[i].qsize;
        t->q_vec[i] = VIRTIO_MSI_NO_VECTOR;
    }
    attaching = t;
    rc = pci_emul_add(base->ctx, w->slot, &virtio_pci_ops, NULL, NULL);
    attaching = NULL;
    if (rc != 0)
        return rc;
    base->transport = &pci_transport;
    base->transport_dev = t;
    ndevs++;                /* on the bus: taken even if its eventfds fail */
    return w->eventfds ? pci_eventfds(t) : 0;
}

void virtio_pci_eventfd_counts(uint32_t device_id, unsigned long long *io_notifies,
                               unsigned long long *kicks, unsigned long long *irqfds)
{
    *io_notifies = *kicks = *irqfds = 0;
    for (unsigned int i = 0; i < ndevs; i++) {
        if (devs[i].device_id != device_id)
            continue;
        *io_notifies += devs[i].io_notifies;
        *kicks += devs[i].kicks;
        *irqfds += devs[i].pi->lintr.irqfds;
    }
}

void virtio_reset_all(void)
{
    for (unsigned int i = 0; i < ndevs; i++) {
        virtio_set_status(devs[i].base, 0);     /* the guest's status-0 write */
        transport_reset(&devs[i]);
    }
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * DM-006/AMD: the virtio-pci modern transport (see virtio_pci.h), after
 * ACRN devicemodel hw/pci/virtio/virtio.c (virtio_set_modern_bar,
 * virtio_common_cfg_read/write, virtio_isr_cfg_read, virtio_notify_cfg_write)
 * on our transport-neutral core. The interrupt is INTA as a level: a used
 * buffer sets ISR bit 0 and raises the line; the driver's ISR read clears
 * both (virtio 1.x 4.1.4.5).
 */
#include <errno.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_pci.h>
#include "virtio_pci.h"

static void pci_notify(struct virtio_base *base, struct virtio_vq_info *vq)
{
    struct virtio_pci_dev *t = base->transport_dev;

    (void)vq;
    pci_lintr_assert(t->pi);
}

static const struct virtio_transport pci_transport = { pci_notify };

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
    for (int i = 0; i < b->vops->nvq; i++)
        b->queues[i].qsize = t->qmax[i];
    pci_lintr_deassert(t->pi);      /* isr is 0 again */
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
    case 2 << 8 | VIRTIO_PCI_COMMON_MSIX:      return VIRTIO_MSI_NO_VECTOR;
    case 2 << 8 | VIRTIO_PCI_COMMON_NUMQ:      return (uint32_t)b->vops->nvq;
    case 1 << 8 | VIRTIO_PCI_COMMON_STATUS:    return b->status;
    case 1 << 8 | VIRTIO_PCI_COMMON_CFGGENERATION: return 0;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SELECT:  return t->queue_sel;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SIZE:    return vq != NULL ? vq->qsize : 0;
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_MSIX:    return VIRTIO_MSI_NO_VECTOR;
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
    case 2 << 8 | VIRTIO_PCI_COMMON_Q_SELECT:  t->queue_sel = (uint16_t)v; break;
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
    default:                                   break;  /* read-only, MSI-X or reserved */
    }
}

static uint64_t bar_read(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int baridx,
                         uint64_t off, int size)
{
    struct virtio_pci_dev *t = pi->arg;
    struct virtio_base *b = t->base;
    uint64_t o = off % VIRTIO_PCI_CAP_SIZE;
    uint32_t v = 0;

    (void)ctx; (void)vcpu; (void)baridx;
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

    (void)ctx; (void)vcpu; (void)baridx;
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
        if ((b->status & VIRTIO_CONFIG_S_DRIVER_OK) && q < (uint64_t)b->vops->nvq &&
            b->queues[q].enabled && b->vops->qnotify != NULL)
            b->vops->qnotify(b, &b->queues[q]);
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
static struct virtio_pci_dev *attaching;    /* vdev_init's argument */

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
        (rc = add_cap(pi, VIRTIO_PCI_CAP_NOTIFY_CFG, VIRTIO_PCI_CAP_NOTIFY, VIRTIO_PCI_CAP_SIZE)) != 0)
        return rc;
    return pci_lintr_request(pi);
}

static struct pci_vdev_ops virtio_pci_ops = {
    .class_name = "virtio",
    .vdev_init = vdev_init,
    .vdev_barread = bar_read,
    .vdev_barwrite = bar_write,
};

int virtio_attach(struct virtio_base *base, uint32_t device_id, const struct virtio_where *w)
{
    struct virtio_pci_dev *t = &devs[ndevs];
    int rc;

    if (ndevs == VIRTIO_PCI_MAX_DEVS || base->vops->nvq > VIRTIO_PCI_MAX_QUEUES ||
        base->vops->cfgsize > VIRTIO_PCI_CAP_SIZE)
        return -EINVAL;
    *t = (struct virtio_pci_dev){ .base = base, .device_id = device_id };
    for (int i = 0; i < base->vops->nvq; i++)
        t->qmax[i] = base->queues[i].qsize;
    attaching = t;
    rc = pci_emul_add(base->ctx, w->slot, &virtio_pci_ops, NULL, NULL);
    attaching = NULL;
    if (rc != 0)
        return rc;
    base->transport = &pci_transport;
    base->transport_dev = t;
    ndevs++;
    return 0;
}

void virtio_reset_all(void)
{
    for (unsigned int i = 0; i < ndevs; i++) {
        virtio_set_status(devs[i].base, 0);     /* the guest's status-0 write */
        transport_reset(&devs[i]);
    }
}

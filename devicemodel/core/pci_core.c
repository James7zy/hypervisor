/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * PCI configuration space and BARs, after ACRN devicemodel
 * hw/pci/core.c (pci_cfgrw, pci_emul_cmdsts_write, update_bar_address,
 * pci_emul_alloc_bar), reduced to what bus 0 with memory BARs needs. One
 * difference: status bits 8 and 11-15 are write-1-to-clear here, where
 * ACRN keeps them read-only.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "pci_core.h"

static struct pci_vdev *pci_slots[PCI_SLOTMAX + 1];
static uint64_t pci_membase, pci_memlimit;     /* the next free address, the end */
static uint64_t pci_window;                     /* where the window starts; 0: no bus */

static int memen(const struct pci_vdev *d)
{
    return (pci_get_cfgdata16(d, PCIR_COMMAND) & PCIM_CMD_MEMEN) != 0;
}

static int is_mem(enum pcibar_type t)
{
    return t == PCIBAR_MEM32 || t == PCIBAR_MEM64;
}

/* `val` cut to an access of `size` bytes (ACRN bar_value). */
static uint64_t bar_value(int size, uint64_t val)
{
    return size < 8 ? val & ((1ULL << (size * 8)) - 1) : val;
}

static uint64_t bar_read(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int idx,
                         uint64_t off, int size)
{
    return d->dev_ops->vdev_barread != NULL ?
           bar_value(size, d->dev_ops->vdev_barread(ctx, vcpu, d, idx, off, size)) :
           bar_value(size, ~0ULL);
}

static void bar_write1(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int idx,
                       uint64_t off, int size, uint64_t val)
{
    if (d->dev_ops->vdev_barwrite != NULL)
        d->dev_ops->vdev_barwrite(ctx, vcpu, d, idx, off, size, bar_value(size, val));
}

/* A guest access inside a decoded BAR, handed to the device as ACRN's
 * pci_emul_mem_handler does: cut to its width, an 8-byte one as two
 * 4-byte ones (low half first), which ported ACRN devices expect. */
static int bar_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr, int size,
                      uint64_t *val, void *arg1, long arg2)
{
    struct pci_vdev *d = arg1;
    int idx = (int)arg2;
    uint64_t off = addr - d->bar[idx].addr;

    if (dir == MEM_F_READ) {
        *val = size == 8 ? bar_read(ctx, vcpu, d, idx, off, 4) |
                           bar_read(ctx, vcpu, d, idx, off + 4, 4) << 32 :
                           bar_read(ctx, vcpu, d, idx, off, size);
    } else if (size == 8) {
        bar_write1(ctx, vcpu, d, idx, off, 4, *val);
        bar_write1(ctx, vcpu, d, idx, off + 4, 4, *val >> 32);
    } else {
        bar_write1(ctx, vcpu, d, idx, off, size, *val);
    }
    return 0;
}

/* Put memory BAR idx in or out of the MMIO table at its address and tell
 * the device (vdev_baraddr): 0 or register_mem's error. A BAR the guest
 * moved over another range stays out (and says so); `decoded` keeps the
 * unregister from removing that other range when it has the same base and
 * size. */
static int bar_decode(struct pci_vdev *d, int idx, int on)
{
    struct pcibar *b = &d->bar[idx];
    struct mem_range r = { d->name, MEM_F_RW, bar_access, d, idx, b->addr, b->size };
    int rc;

    if (!on == !b->decoded)
        return 0;
    if (!on) {
        (void)unregister_mem(&r);
        b->decoded = false;
    } else if ((rc = register_mem(&r)) == 0) {
        b->decoded = true;
    } else {
        fprintf(stderr, "dm: %s BAR%d at 0x%llx not decoded: %s\n",
                d->name, idx, (unsigned long long)b->addr, strerror(-rc));
        return rc;
    }
    if (d->dev_ops->vdev_baraddr != NULL)
        d->dev_ops->vdev_baraddr(d->vmctx, d, idx, on, b->addr);
    return 0;
}

static void bars_decode(struct pci_vdev *d, int on)
{
    for (int i = 0; i <= PCI_BARMAX; i++)
        if (is_mem(d->bar[i].type))
            (void)bar_decode(d, i, on);
}

/* a range just left the table. A BAR that lost a clash -- Linux
 * moves BARs one register at a time, so two may overlap for a moment --
 * decodes now if it no longer overlaps anything. */
static void bars_retry(void)
{
    for (int s = 0; s <= PCI_SLOTMAX; s++)
        if (pci_slots[s] != NULL && memen(pci_slots[s]))
            bars_decode(pci_slots[s], 1);
}

/* The read-only low bits of a memory BAR's first dword. */
static uint32_t bar_props(const struct pcibar *b)
{
    return b->type == PCIBAR_MEM64 ? PCIM_BAR_MEM_64 : 0U;
}

/* A dword written to BAR register idx. All ones starts sizing: the
 * register reads back the size mask and the BAR stays where it is (Linux
 * sizes with decoding on). Anything else is an address: the BAR moves. */
static void bar_write(struct pci_vdev *d, int idx, uint32_t val)
{
    struct pcibar *b = &d->bar[idx];
    int lo = b->type == PCIBAR_MEMHI64 ? idx - 1 : idx;
    struct pcibar *m = &d->bar[lo];
    uint64_t mask = ~(m->size - 1), addr;

    if (b->type == PCIBAR_NONE)
        return;
    if (val == 0xFFFFFFFFU) {
        b->sizing = true;
        pci_set_cfgdata32(d, PCIR_BAR(idx), b->type == PCIBAR_MEMHI64 ?
                          (uint32_t)(mask >> 32) : ((uint32_t)mask | bar_props(m)));
        return;
    }
    b->sizing = false;
    if (b->type == PCIBAR_MEMHI64)
        addr = ((uint64_t)val << 32 | (uint32_t)m->addr) & mask;
    else
        addr = ((m->addr & ~0xFFFFFFFFULL) | val) & mask;
    if (addr != m->addr) {
        bool was = m->decoded;

        (void)bar_decode(d, lo, 0);
        m->addr = addr;
        (void)bar_decode(d, lo, memen(d));
        if (was)
            bars_retry();
    }
    pci_set_cfgdata32(d, PCIR_BAR(idx), b->type == PCIBAR_MEMHI64 ?
                      (uint32_t)(addr >> 32) : ((uint32_t)addr | bar_props(m)));
}

static bool on_line(const struct pci_vdev *d, uint32_t gsi)
{
    return d != NULL && d->lintr.pin != 0 && d->lintr.ioapic_irq == gsi;
}

/* A shared line's level is the OR of its devices' (ACRN pirq's assert
 * count): the hypervisor keeps one bit per line, so HIGH, HIGH, LOW would
 * leave it low. A device counts while it asserts without Interrupt Disable. */
static bool line_level(uint32_t gsi)
{
    bool on = false;

    for (int s = 0; s <= PCI_SLOTMAX && !on; s++) {
        const struct pci_vdev *e = pci_slots[s];

        on = on_line(e, gsi) && e->lintr.asserted &&
             (pci_get_cfgdata16(e, PCIR_COMMAND) & PCIM_CMD_INTxDIS) == 0;
    }
    return on;
}

/* What the guest's line is, kept alike in every device on it. */
static void line_driven(uint32_t gsi, bool on)
{
    for (int s = 0; s <= PCI_SLOTMAX; s++) {
        if (on_line(pci_slots[s], gsi)) {
            pci_slots[s]->lintr.driven = on;
        }
    }
}

/* After d changed: drive its line to the new OR, if that moved. */
static void lintr_drive(struct pci_vdev *d)
{
    const uint64_t one = 1;
    bool on = d->lintr.pin != 0 && line_level(d->lintr.ioapic_irq);

    if (d->lintr.pin == 0 || on == d->lintr.driven) {
        /* no line, or it already is so */
    } else if (on && d->lintr.irqfd >= 0) {
        /* d raised it: its irqfd. The HSM raises the line in the write; a
         * refusal there is not seen here, and the driver's status-0 write
         * (a LOW) resyncs. */
        if (write(d->lintr.irqfd, &one, sizeof(one)) == (ssize_t)sizeof(one)) {
            d->lintr.irqfds++;
            line_driven(d->lintr.ioapic_irq, on);
        }
    } else if (vm_set_gsi_irq(d->vmctx, d->lintr.ioapic_irq,
                              on ? HV_HSM_IRQLINE_HIGH : HV_HSM_IRQLINE_LOW) == 0) {
        line_driven(d->lintr.ioapic_irq, on);
    } else {
        /* Refused (the guest's vCPUs are all off across a reset): try again
         * at the next change rather than believe the line moved. */
    }
}

static void lintr_set(struct pci_vdev *d, bool asserted)
{
    uint16_t sts = pci_get_cfgdata16(d, PCIR_STATUS);

    if (d->lintr.pin == 0)
        return;
    d->lintr.asserted = asserted;
    pci_set_cfgdata16(d, PCIR_STATUS, asserted ? sts | PCIM_STATUS_INTxSTATE
                                               : sts & ~PCIM_STATUS_INTxSTATE);
    lintr_drive(d);
}

void pci_lintr_assert(struct pci_vdev *dev)   { lintr_set(dev, true); }
void pci_lintr_deassert(struct pci_vdev *dev) { lintr_set(dev, false); }

/* The line is the slot's (firmware routes it); the DM's irq table is not
 * used -- on x86 launch requires it empty (guest_check). Slots four apart
 * share a line; a device joining one takes what the line is. Each device's
 * LEVEL irqfd on a shared line only raises it, and the HSM takes one per
 * eventfd, so they do not clash.
 * shortcut: every device is single-function on INTA; give INTB-D their
 * pins with the first multi-function device. */
int pci_lintr_request(struct pci_vdev *dev)
{
    uint32_t gsi = pci_intx_gsi(dev->slot, 0);

    dev->lintr.driven = false;
    for (int s = 0; s <= PCI_SLOTMAX; s++) {
        if (pci_slots[s] != dev && on_line(pci_slots[s], gsi)) {
            dev->lintr.driven = pci_slots[s]->lintr.driven;
        }
    }
    dev->lintr.pin = 1;
    dev->lintr.ioapic_irq = gsi;
    dev->lintr.irqfd = -1;
    pci_set_cfgdata8(dev, PCIR_INTPIN, 1);
    pci_set_cfgdata8(dev, PCIR_INTLINE, (uint8_t)gsi);
    return 0;
}

int pci_emul_add_capability(struct pci_vdev *dev, uint8_t *capdata, int caplen)
{
    int off = dev->capend == 0 ? PCI_CAP_START : (dev->capend + 3) & ~3;

    if (caplen < 2 || off + caplen > PCI_REGMAX + 1)
        return -ENOSPC;
    memcpy(&dev->cfgdata[off], capdata, (size_t)caplen);
    dev->cfgdata[off + 1] = 0;                  /* the end of the chain */
    if (dev->prevcap == 0)
        pci_set_cfgdata8(dev, PCIR_CAP_PTR, (uint8_t)off);
    else
        dev->cfgdata[dev->prevcap + 1] = (uint8_t)off;
    pci_set_cfgdata16(dev, PCIR_STATUS,
                      pci_get_cfgdata16(dev, PCIR_STATUS) | PCIM_STATUS_CAPPRESENT);
    dev->prevcap = off;
    dev->capend = off + caplen;
    return 0;
}

/* send what waits in the PBA once nothing masks it. */
static void msix_replay(struct pci_vdev *d)
{
    for (int i = 0; i < d->msix.table_count; i++)
        if (d->msix.pba & (1U << i))
            pci_generate_msix(d, i);
}

void pci_generate_msix(struct pci_vdev *d, int index)
{
    int rc;

    if (d->msix.capoff == 0 || !d->msix.enabled || index < 0 || index >= d->msix.table_count)
        return;
    if (d->msix.function_mask ||
        (d->msix.table[index].vector_control & PCIM_MSIX_VCTRL_MASK)) {
        d->msix.pba |= 1U << index;
        return;
    }
    d->msix.pba &= ~(1U << index);
    rc = vm_inject_msi(d->vmctx, d->msix.table[index].addr, d->msix.table[index].msg_data,
                       (uint32_t)d->bus << 8 | (uint32_t)d->slot << 3 | d->func);
    if (rc == 0)
        d->msix.sent++;
    else
        d->msix.refused++;
}

/* Table entries are 16 bytes -- address low, high, data, vector control --
 * taken a dword at a time (bar_access splits 8-byte ones); the PBA is read
 * only. Anything else reads 0 and writes nothing. */
uint64_t pci_emul_msix_tread(struct pci_vdev *d, uint64_t off, int size)
{
    int i = (int)(off / 16);

    if (size != 4 || (off & 3) != 0)
        return 0;
    if (off == PCI_MSIX_PBA_OFFSET)
        return d->msix.pba;
    if (i >= d->msix.table_count)
        return 0;
    switch (off & 15) {
    case 0:  return (uint32_t)d->msix.table[i].addr;
    case 4:  return d->msix.table[i].addr >> 32;
    case 8:  return d->msix.table[i].msg_data;
    default: return d->msix.table[i].vector_control;
    }
}

void pci_emul_msix_twrite(struct pci_vdev *d, uint64_t off, int size, uint64_t value)
{
    int i = (int)(off / 16);
    uint32_t v = (uint32_t)value;

    if (size != 4 || (off & 3) != 0 || i >= d->msix.table_count)
        return;
    switch (off & 15) {
    case 0:  d->msix.table[i].addr = (d->msix.table[i].addr & ~0xFFFFFFFFULL) | v; break;
    case 4:  d->msix.table[i].addr = (uint32_t)d->msix.table[i].addr | (uint64_t)v << 32; break;
    case 8:  d->msix.table[i].msg_data = v; break;
    default:
        d->msix.table[i].vector_control = v & PCIM_MSIX_VCTRL_MASK;
        if (!(v & PCIM_MSIX_VCTRL_MASK) && (d->msix.pba & (1U << i)))
            pci_generate_msix(d, i);
        break;
    }
}

int pci_emul_add_msixcap(struct pci_vdev *d, int msgnum, int barnum)
{
    uint8_t cap[12] = { PCIY_MSIX, 0, (uint8_t)(msgnum - 1), 0,
                        (uint8_t)barnum, 0, 0, 0,
                        (uint8_t)(PCI_MSIX_PBA_OFFSET | barnum), PCI_MSIX_PBA_OFFSET >> 8, 0, 0 };
    int rc;

    if (msgnum < 1 || msgnum > PCI_MSIX_MAX || barnum < 0 || barnum > PCI_BARMAX)
        return -EINVAL;
    if ((rc = pci_emul_alloc_bar(d, barnum, PCIBAR_MEM32, 0x1000)) != 0 ||
        (rc = pci_emul_add_capability(d, cap, sizeof(cap))) != 0)
        return rc;
    d->msix.capoff = d->prevcap;
    d->msix.table_bar = barnum;
    d->msix.table_count = msgnum;
    for (int i = 0; i < msgnum; i++)
        d->msix.table[i].vector_control = PCIM_MSIX_VCTRL_MASK;
    return 0;
}

/* The core's own write: BARs as above; in the header only the command
 * register's writable bits, status's write-1-to-clear bits, cache line
 * size, latency timer and interrupt line change; the device-specific
 * area (0x40 up) takes any write past the capability chain, and of the
 * chain only MSI-X's Enable and Function Mask. */
static void cfg_write(struct pci_vdev *d, int coff, int bytes, uint32_t val)
{
    uint16_t cmd = pci_get_cfgdata16(d, PCIR_COMMAND);

    if (coff >= PCIR_BAR(0) && coff < PCIR_BAR(PCI_BARMAX + 1)) {
        if (bytes == 4)
            bar_write(d, (coff - PCIR_BAR(0)) / 4, val);
        return;
    }
    for (int i = 0; i < bytes; i++) {
        int off = coff + i;
        uint8_t v = (uint8_t)(val >> (8 * i));

        switch (off) {
        case PCIR_COMMAND:
            d->cfgdata[off] = v & 0x7FU;
            break;
        case PCIR_COMMAND + 1:
            d->cfgdata[off] = v & 0x07U;
            break;
        case PCIR_STATUS + 1:                       /* bits 8, 11-15 */
            d->cfgdata[off] &= (uint8_t)~(v & 0xF9U);
            break;
        case 0x0c: case 0x0d: case PCIR_INTLINE:
            d->cfgdata[off] = v;
            break;
        default:
            if (d->msix.capoff != 0 && off == d->msix.capoff + 3) {
                d->cfgdata[off] = (d->cfgdata[off] & 0x3FU) | (v & 0xC0U);
                d->msix.enabled = (v & 0x80U) != 0;
                d->msix.function_mask = (v & 0x40U) != 0;
                break;
            }
            if (off >= PCI_CAP_START && off >= d->capend)
                d->cfgdata[off] = v;
            break;
        }
    }
    if ((cmd ^ pci_get_cfgdata16(d, PCIR_COMMAND)) & PCIM_CMD_MEMEN) {
        bars_decode(d, memen(d));
        if (!memen(d))
            bars_retry();
    }
    if ((cmd ^ pci_get_cfgdata16(d, PCIR_COMMAND)) & PCIM_CMD_INTxDIS)
        lintr_drive(d);
    if (d->msix.capoff != 0 && coff <= d->msix.capoff + 3 && coff + bytes > d->msix.capoff + 3)
        msix_replay(d);
}

int emulate_pci_cfgrw(struct vmctx *ctx, int vcpu, int in, int bus, int slot, int func,
                      int coff, int bytes, uint32_t *value)
{
    struct pci_vdev *d = bus == 0 && func == 0 && slot >= 0 && slot <= PCI_SLOTMAX ?
                         pci_slots[slot] : NULL;
    struct pci_vdev_ops *ops;

    if (d == NULL || (bytes != 1 && bytes != 2 && bytes != 4) || coff < 0 ||
        (coff & (bytes - 1)) != 0 || coff > PCI_REGMAX) {
        if (in)
            *value = d != NULL && (bytes == 1 || bytes == 2 || bytes == 4) &&
                     coff > PCI_REGMAX && coff <= PCI_REGMAX + 4 &&
                     (coff & (bytes - 1)) == 0 ? 0U : 0xFFFFFFFFU;
        return 0;
    }
    ops = d->dev_ops;
    if (in) {
        if (ops->vdev_cfgread == NULL || ops->vdev_cfgread(ctx, vcpu, d, coff, bytes, value) != 0) {
            *value = 0;
            for (int i = 0; i < bytes; i++)
                *value |= (uint32_t)d->cfgdata[coff + i] << (8 * i);
        }
    } else if (ops->vdev_cfgwrite == NULL || ops->vdev_cfgwrite(ctx, vcpu, d, coff, bytes, *value) != 0) {
        cfg_write(d, coff, bytes, *value);
    }
    return 0;
}

/* ponytail: the window only grows -- nothing frees a BAR (no device is
 * removed, a failed vdev_init's BARs stay spent) and init_pci resets it
 * all; reclaim with the first hot-unplug or vdev_deinit. The minimum is 16
 * bytes, not ACRN's page: the whole PCI hole is trapped, nothing maps a
 * BAR -- a page minimum comes with the first mapped BAR (passthrough). */
int pci_emul_alloc_bar(struct pci_vdev *pdi, int idx, enum pcibar_type type, uint64_t size)
{
    uint64_t base;

    if (idx < 0 || idx > PCI_BARMAX || !is_mem(type) || pdi->bar[idx].type != PCIBAR_NONE ||
        (type == PCIBAR_MEM64 && (idx == PCI_BARMAX || pdi->bar[idx + 1].type != PCIBAR_NONE)) ||
        size == 0 || size > 0x80000000ULL)
        return -EINVAL;
    if (size < 16)
        size = 16;
    if ((size & (size - 1)) != 0)
        size = 1ULL << (64 - __builtin_clzll(size));
    base = (pci_membase + size - 1) & ~(size - 1);
    if (base < pci_membase || base > pci_memlimit || pci_memlimit - base < size ||
        (type == PCIBAR_MEM32 && base + size > 1ULL << 32))
        return -ENOSPC;
    pci_membase = base + size;

    pdi->bar[idx] = (struct pcibar){ .type = type, .size = size, .addr = base };
    pci_set_cfgdata32(pdi, PCIR_BAR(idx), (uint32_t)base | bar_props(&pdi->bar[idx]));
    if (type == PCIBAR_MEM64) {
        pdi->bar[idx + 1] = (struct pcibar){ .type = PCIBAR_MEMHI64 };
        pci_set_cfgdata32(pdi, PCIR_BAR(idx + 1), (uint32_t)(base >> 32));
    }
    pci_set_cfgdata16(pdi, PCIR_COMMAND, pci_get_cfgdata16(pdi, PCIR_COMMAND) | PCIM_CMD_MEMEN);
    bars_decode(pdi, 1);
    return pdi->bar[idx].decoded ? 0 : -EEXIST;
}

void init_pci(struct vmctx *ctx, uint64_t membase, uint64_t memlimit)
{
    (void)ctx;
    for (int s = 0; s <= PCI_SLOTMAX; s++) {
        if (pci_slots[s] != NULL) {
            bars_decode(pci_slots[s], 0);
            free(pci_slots[s]);
            pci_slots[s] = NULL;
        }
    }
    pci_membase = membase;
    pci_memlimit = memlimit;
    pci_window = membase;
}

/* What pci_vm_created found, every device in place (main.c adds them
 * all before launch_create): the state the DM's firmware leaves, which
 * pci_reset_all puts back. */
static uint8_t cfg_home[PCI_SLOTMAX + 1][PCI_REGMAX + 1];
static uint64_t bar_home[PCI_SLOTMAX + 1][PCI_BARMAX + 1];

void pci_vm_created(struct vmctx *ctx)
{
    int rc;

    if (pci_window == 0)
        return;
    for (int s = 0; s <= PCI_SLOTMAX; s++) {
        if (pci_slots[s] == NULL)
            continue;
        memcpy(cfg_home[s], pci_slots[s]->cfgdata, sizeof(cfg_home[s]));
        for (int i = 0; i <= PCI_BARMAX; i++)
            bar_home[s][i] = pci_slots[s]->bar[i].addr;
    }
    rc = vm_set_mmio_window(ctx, pci_window, pci_memlimit - pci_window);
    if (rc != 0)        /* the devices' mappings then fail, and say so */
        fprintf(stderr, "dm: PCI window 0x%llx-0x%llx: %s\n", (unsigned long long)pci_window,
                (unsigned long long)pci_memlimit, strerror(-rc));
    for (int s = 0; s <= PCI_SLOTMAX; s++)
        if (pci_slots[s] != NULL && pci_slots[s]->dev_ops->vdev_vm_created != NULL)
            pci_slots[s]->dev_ops->vdev_vm_created(ctx, pci_slots[s]);
}

void pci_reset_all(void)
{
    struct pci_vdev *d;
    int s;

    /* every BAR out first: one the old guest moved onto another's home
     * would keep that one out */
    for (s = 0; s <= PCI_SLOTMAX; s++) {
        if ((d = pci_slots[s]) == NULL)
            continue;
        if (d->dev_ops->vdev_reset != NULL)
            d->dev_ops->vdev_reset(d->vmctx, d);
        bars_decode(d, 0);
    }
    for (s = 0; s <= PCI_SLOTMAX; s++) {
        if ((d = pci_slots[s]) == NULL)
            continue;
        memcpy(d->cfgdata, cfg_home[s], sizeof(d->cfgdata));
        for (int i = 0; i <= PCI_BARMAX; i++)
            d->bar[i].addr = bar_home[s][i];
        d->msix.enabled = d->msix.function_mask = false;
        d->msix.pba = 0;
        for (int i = 0; i < d->msix.table_count; i++) {
            memset(&d->msix.table[i], 0, sizeof(d->msix.table[i]));
            d->msix.table[i].vector_control = PCIM_MSIX_VCTRL_MASK;
        }
        /* vm_reset released the DM's lines, low: a LOW refused then (no
         * vCPU on) must not leave the next HIGH unsent */
        d->lintr.asserted = d->lintr.driven = false;
        if (memen(d))
            bars_decode(d, 1);
        if (d->dev_ops->vdev_vm_created != NULL)
            d->dev_ops->vdev_vm_created(d->vmctx, d);
    }
}

int pci_emul_add(struct vmctx *ctx, int slot, struct pci_vdev_ops *ops, char *opts,
                 struct pci_vdev **out)
{
    struct pci_vdev *d;
    int rc;

    if (slot < 0 || slot > PCI_SLOTMAX)
        return -EINVAL;
    if (pci_slots[slot] != NULL)
        return -EEXIST;
    d = calloc(1, sizeof(*d));
    if (d == NULL)
        return -ENOMEM;
    d->dev_ops = ops;
    d->vmctx = ctx;
    d->slot = (uint8_t)slot;
    snprintf(d->name, sizeof(d->name), "%s-pci-%d", ops->class_name, slot);
    rc = ops->vdev_init != NULL ? ops->vdev_init(ctx, d, opts) : 0;
    if (rc != 0) {
        bars_decode(d, 0);
        free(d);
        return rc;
    }
    pci_slots[slot] = d;
    if (out != NULL)
        *out = d;
    return 0;
}

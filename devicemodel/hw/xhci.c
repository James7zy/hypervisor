/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * an xHCI host controller (to xHCI 1.2, reporting HCIVERSION 1.0) on the DM's PCI bus, after ACRN's
 * devicemodel/hw/pci/xhci.c -- its register and TRB names -- but single
 * threaded as this DM is: a doorbell runs its ring inside the MMIO write.
 * 1b36:000d (QEMU's qemu-xhci, which Linux binds without quirks), class
 * 0c0330. BAR0 the registers; one MSI-X vector in BAR2 where the arch takes
 * MSIs, else INTx (x86: a slot past the four lines' worth of INTx devices
 * is refused, as pci_lintr_request says). Four root ports, 1-2 USB 2.0 and 3-4 USB 3.0, two
 * Supported Protocol capabilities saying so; one interrupter whose event
 * ring is one segment (ERST Max 0).
 * ponytail: no device on any port; every command but No Op answers TRB
 * Error and a slot's doorbell is ignored -- slots, endpoints and transfers
 * come with the first USB device.
 */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xhci.h"

#define XHCI_VENDOR_ID   0x1b36
#define XHCI_DEVICE_ID   0x000d
#define XHCI_REG_BAR     0
#define XHCI_MSIX_BAR    2
#define XHCI_REG_SIZE    0x10000

#define XHCI_SLOTS       8
#define XHCI_PORTS       4      /* 1-2 USB 2.0, 3-4 USB 3.0 */
#define XHCI_RING_MAX    4096   /* TRBs one doorbell may walk: bounds a ring of links */

/* BAR0: capability, operational, port, runtime, doorbell, extended. */
#define XHCI_CAPLEN      0x20
#define XHCI_PORTREGS    (XHCI_CAPLEN + 0x400)
#define XHCI_RTSOFF      0x1000
#define XHCI_DBOFF       0x2000
#define XHCI_XECP        0x8000

#define XHCI_USBCMD      (XHCI_CAPLEN + 0x00)
#define XHCI_USBSTS      (XHCI_CAPLEN + 0x04)
#define XHCI_PAGESIZE    (XHCI_CAPLEN + 0x08)
#define XHCI_DNCTRL      (XHCI_CAPLEN + 0x14)
#define XHCI_CRCR_LO     (XHCI_CAPLEN + 0x18)
#define XHCI_CRCR_HI     (XHCI_CAPLEN + 0x1c)
#define XHCI_DCBAAP_LO   (XHCI_CAPLEN + 0x30)
#define XHCI_DCBAAP_HI   (XHCI_CAPLEN + 0x34)
#define XHCI_CONFIG      (XHCI_CAPLEN + 0x38)
#define XHCI_MFINDEX     XHCI_RTSOFF
#define XHCI_IMAN        (XHCI_RTSOFF + 0x20)
#define XHCI_IMOD        (XHCI_RTSOFF + 0x24)
#define XHCI_ERSTSZ      (XHCI_RTSOFF + 0x28)
#define XHCI_ERSTBA_LO   (XHCI_RTSOFF + 0x30)
#define XHCI_ERSTBA_HI   (XHCI_RTSOFF + 0x34)
#define XHCI_ERDP_LO     (XHCI_RTSOFF + 0x38)
#define XHCI_ERDP_HI     (XHCI_RTSOFF + 0x3c)

#define XHCI_CMD_RS      (1U << 0)
#define XHCI_CMD_HCRST   (1U << 1)
#define XHCI_CMD_INTE    (1U << 2)
#define XHCI_CMD_HSEE    (1U << 3)
#define XHCI_CMD_EWE     (1U << 10)
#define XHCI_STS_HCH     (1U << 0)
#define XHCI_STS_HSE     (1U << 2)
#define XHCI_STS_EINT    (1U << 3)
#define XHCI_STS_PCD     (1U << 4)
#define XHCI_STS_SRE     (1U << 10)
#define XHCI_CRCR_RCS    (1U << 0)
#define XHCI_CRCR_CS     (1U << 1)
#define XHCI_CRCR_CA     (1U << 2)
#define XHCI_CRCR_CRR    (1U << 3)
#define XHCI_IMAN_IP     (1U << 0)
#define XHCI_IMAN_IE     (1U << 1)
#define XHCI_ERDP_EHB    (1U << 3)
#define XHCI_PS_PP       (1U << 9)
#define XHCI_PS_PLS_RXDETECT (5U << 5)
#define XHCI_PS_WAKE     (7U << 25)     /* WCE, WDE, WOE */

#define XHCI_TRB_3_CYCLE_BIT  (1U << 0)
#define XHCI_TRB_3_TC_BIT     (1U << 1)
#define XHCI_TRB_3_TYPE_GET(n) (((n) >> 10) & 0x3f)
#define XHCI_TRB_3_TYPE_SET(n) ((uint32_t)(n) << 10)
#define XHCI_TRB_TYPE_LINK          6
#define XHCI_TRB_TYPE_NOOP_CMD      23
#define XHCI_TRB_EVENT_CMD_COMPLETE 33
#define XHCI_TRB_ERROR_SUCCESS      1
#define XHCI_TRB_ERROR_TRB          5

struct xhci_trb {
    uint64_t qwTrb0;
    uint32_t dwTrb2;
    uint32_t dwTrb3;
};

struct xhci {
    struct pci_vdev *dev;
    unsigned long long commands, events, interrupts;   /* since init, across resets */
    /* from here on, what a reset clears */
    uint32_t usbcmd, usbsts, dnctrl, config;
    uint64_t dcbaap;
    uint64_t crcr;              /* the command ring's dequeue pointer */
    uint32_t ccs;               /* its consumer cycle state */
    int      crcr_held;         /* the low half asked to stop or abort: keep the high one */
    uint32_t portsc[XHCI_PORTS];
    uint32_t iman, imod, erstsz;
    uint64_t erstba, erdp;
    int      er_valid;          /* the segment below was read from ERSTBA */
    uint64_t er_base, er_enq;   /* the event segment, the next TRB we write */
    uint32_t er_trbs, er_pcs;   /* its size, our producer cycle state */
    struct timespec t0;         /* when R/S was set: MFINDEX 0 */
};

/* The Supported Protocol capabilities: USB 2.0 on ports 1-2, then USB 3.0
 * (the last) on ports 3-4; "USB " names both, PSIC 0 the default speeds. */
static const uint32_t xecp[8] = {
    0x02000402, 0x20425355, 0x00000201, 0,
    0x03000002, 0x20425355, 0x00000203, 0,
};

/* gpa is 16-byte aligned: CRCR, Link pointers and the segment base are
 * masked so, and the rings step by a TRB. */
static struct xhci_trb *trb_at(struct xhci *x, uint64_t gpa)
{
    return paddr_guest2host(x->dev->vmctx, gpa, sizeof(struct xhci_trb));
}

/* A guest memory access failed (or its event ring is full): a host
 * system error, which halts the controller as xHCI 4.10.2.6 says. */
static void host_error(struct xhci *x, const char *what)
{
    fprintf(stderr, "dm: xhci: %s\n", what);
    x->usbsts |= XHCI_STS_HSE | XHCI_STS_HCH;
    x->usbcmd &= ~XHCI_CMD_RS;
}

/* The interrupter's state to the guest: an MSI-X message (which clears
 * IP, xHCI 5.5.2.1) when the guest enabled MSI-X, else the INTx level. */
static void irq_sync(struct xhci *x)
{
    struct pci_vdev *d = x->dev;
    int on = (x->iman & XHCI_IMAN_IP) && (x->iman & XHCI_IMAN_IE) && (x->usbcmd & XHCI_CMD_INTE);

    if (d->msix.capoff != 0 && d->msix.enabled) {
        if (on) {
            pci_generate_msix(d, 0);    /* counted by the core once sent */
            x->iman &= ~XHCI_IMAN_IP;
        }
        return;
    }
    if (on && !d->lintr.asserted && d->lintr.pin != 0)
        x->interrupts++;
    if (on)
        pci_lintr_assert(d);
    else
        pci_lintr_deassert(d);
}

/* An event was written: interrupt, unless the guest is still handling
 * the last one (EHB), in which case its ERDP write raises it again. */
static void raise_event(struct xhci *x)
{
    if (x->erdp & XHCI_ERDP_EHB)
        return;
    x->erdp |= XHCI_ERDP_EHB;
    x->iman |= XHCI_IMAN_IP;
    x->usbsts |= XHCI_STS_EINT;
    irq_sync(x);
}

/* Enqueue an event TRB on interrupter 0's ring, its cycle bit last.
 * ponytail: a full ring drops the event as a host system error; hold
 * events back instead once a device can produce more than the guest
 * asked for (transfer events). */
static void event(struct xhci *x, uint64_t p0, uint32_t status, uint32_t ctl)
{
    struct xhci_trb *t;
    uint64_t next;

    if (!x->er_valid) {
        const uint64_t *e = paddr_guest2host(x->dev->vmctx, x->erstba, 16);

        if (e == NULL || (x->erstba & 0x3f) != 0 || x->erstsz != 1 ||
            (e[1] & 0xffff) < 16 || (e[1] & 0xffff) > 4096 || (e[0] & 0x3f) != 0) {
            host_error(x, "bad event ring segment table");
            return;
        }
        x->er_base = e[0];
        x->er_trbs = (uint32_t)(e[1] & 0xffff);
        x->er_enq = x->er_base;
        x->er_pcs = 1;
        x->er_valid = 1;
    }
    next = x->er_enq + sizeof(*t);
    if (next == x->er_base + (uint64_t)x->er_trbs * sizeof(*t))
        next = x->er_base;
    t = trb_at(x, x->er_enq);
    if (t == NULL || next == (x->erdp & ~0xfULL)) {
        host_error(x, t == NULL ? "event ring outside guest memory" : "event ring full");
        return;
    }
    t->qwTrb0 = p0;
    t->dwTrb2 = status;
    __atomic_store_n(&t->dwTrb3, ctl | x->er_pcs, __ATOMIC_RELEASE);
    if (next == x->er_base)
        x->er_pcs ^= 1;
    x->er_enq = next;
    x->events++;
    raise_event(x);
}

/* DB0: run the command ring from CRCR until a TRB the guest has not
 * handed over (its cycle bit is not ours). */
static void run_commands(struct xhci *x)
{
    for (int n = 0; n < XHCI_RING_MAX && (x->usbcmd & XHCI_CMD_RS); n++) {
        struct xhci_trb *t = trb_at(x, x->crcr);
        uint32_t ctl, code;

        if (t == NULL) {
            host_error(x, "command ring outside guest memory");
            return;
        }
        ctl = __atomic_load_n(&t->dwTrb3, __ATOMIC_ACQUIRE);
        if ((ctl & XHCI_TRB_3_CYCLE_BIT) != x->ccs)
            return;
        if (XHCI_TRB_3_TYPE_GET(ctl) == XHCI_TRB_TYPE_LINK) {
            x->crcr = t->qwTrb0 & ~0xfULL;
            x->ccs ^= (ctl & XHCI_TRB_3_TC_BIT) != 0;
            continue;
        }
        code = XHCI_TRB_3_TYPE_GET(ctl) == XHCI_TRB_TYPE_NOOP_CMD ? XHCI_TRB_ERROR_SUCCESS
                                                                   : XHCI_TRB_ERROR_TRB;
        x->commands++;
        event(x, x->crcr, code << 24, XHCI_TRB_3_TYPE_SET(XHCI_TRB_EVENT_CMD_COMPLETE));
        x->crcr += sizeof(*t);
    }
}

static void xhci_reset(struct xhci *x)
{
    struct pci_vdev *d = x->dev;

    memset(&x->usbcmd, 0, sizeof(*x) - offsetof(struct xhci, usbcmd));
    x->usbsts = XHCI_STS_HCH;
    x->imod = 4000;             /* xHCI 5.5.2.2: 1 ms */
    for (int p = 0; p < XHCI_PORTS; p++)
        x->portsc[p] = XHCI_PS_PP | XHCI_PS_PLS_RXDETECT;
    if (d->lintr.pin != 0)
        pci_lintr_deassert(d);
}

static uint32_t reg_read(struct xhci *x, uint64_t off)
{
    struct timespec now;

    if (off >= XHCI_PORTREGS && off < XHCI_PORTREGS + 16 * XHCI_PORTS)
        return (off & 0xf) == 0 ? x->portsc[(off - XHCI_PORTREGS) / 16] : 0;
    if (off >= XHCI_XECP && off < XHCI_XECP + sizeof(xecp))
        return xecp[(off - XHCI_XECP) / 4];
    switch (off) {
    case 0x00: return XHCI_CAPLEN | 0x0100U << 16;             /* HCIVERSION 1.0 */
    case 0x04: return XHCI_PORTS << 24 | 1U << 8 | XHCI_SLOTS; /* one interrupter */
    case 0x10: return (XHCI_XECP / 4) << 16 | 1U;              /* AC64, 32 B contexts */
    case 0x14: return XHCI_DBOFF;
    case 0x18: return XHCI_RTSOFF;
    case XHCI_USBCMD:    return x->usbcmd;
    case XHCI_USBSTS:    return x->usbsts;
    case XHCI_PAGESIZE:  return 1;                             /* 4 KB */
    case XHCI_DNCTRL:    return x->dnctrl;
    case XHCI_CRCR_LO:   return 0;      /* CRR: commands end within the doorbell */
    case XHCI_DCBAAP_LO: return (uint32_t)x->dcbaap;
    case XHCI_DCBAAP_HI: return (uint32_t)(x->dcbaap >> 32);
    case XHCI_CONFIG:    return x->config;
    case XHCI_MFINDEX:
        if (!(x->usbcmd & XHCI_CMD_RS))
            return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        return (uint32_t)(((now.tv_sec - x->t0.tv_sec) * 8000LL +
                           (now.tv_nsec - x->t0.tv_nsec) / 125000) & 0x3fff);
    case XHCI_IMAN:      return x->iman;
    case XHCI_IMOD:      return x->imod;
    case XHCI_ERSTSZ:    return x->erstsz;
    case XHCI_ERSTBA_LO: return (uint32_t)x->erstba;
    case XHCI_ERSTBA_HI: return (uint32_t)(x->erstba >> 32);
    case XHCI_ERDP_LO:   return (uint32_t)x->erdp;
    case XHCI_ERDP_HI:   return (uint32_t)(x->erdp >> 32);
    default:             return 0;      /* reserved, HCSPARAMS2/3, doorbells */
    }
}

static void lo(uint64_t *r, uint32_t v) { *r = (*r & ~0xffffffffULL) | v; }
static void hi(uint64_t *r, uint32_t v) { *r = (*r & 0xffffffffULL) | (uint64_t)v << 32; }

/* The guest moved ERDP or cleared EHB: events it has not reached yet
 * interrupt again. */
static void erdp_written(struct xhci *x)
{
    if (!(x->erdp & XHCI_ERDP_EHB) && x->er_valid && x->er_enq != (x->erdp & ~0xfULL))
        raise_event(x);
}

static void reg_write(struct xhci *x, uint64_t off, uint32_t v)
{
    if (off >= XHCI_PORTREGS && off < XHCI_PORTREGS + 16 * XHCI_PORTS) {
        if ((off & 0xf) == 0)   /* no device: the wake enables are all that change */
            x->portsc[(off - XHCI_PORTREGS) / 16] = XHCI_PS_PP | XHCI_PS_PLS_RXDETECT |
                                                    (v & XHCI_PS_WAKE);
        return;
    }
    if (off == XHCI_DBOFF) {    /* DB0, target 0: the command ring */
        if ((v & 0xff) == 0)
            run_commands(x);
        return;
    }
    switch (off) {
    case XHCI_USBCMD:
        if (v & XHCI_CMD_HCRST) {
            xhci_reset(x);
            return;
        }
        if ((v & XHCI_CMD_RS) && !(x->usbcmd & XHCI_CMD_RS) && !(x->usbsts & XHCI_STS_HSE))
            clock_gettime(CLOCK_MONOTONIC, &x->t0);
        else if (x->usbsts & XHCI_STS_HSE)
            v &= ~XHCI_CMD_RS;  /* halted by an error until reset */
        x->usbcmd = v & (XHCI_CMD_RS | XHCI_CMD_INTE | XHCI_CMD_HSEE | XHCI_CMD_EWE);
        x->usbsts = (v & XHCI_CMD_RS) ? x->usbsts & ~XHCI_STS_HCH : x->usbsts | XHCI_STS_HCH;
        irq_sync(x);
        break;
    case XHCI_USBSTS:
        x->usbsts &= ~(v & (XHCI_STS_HSE | XHCI_STS_EINT | XHCI_STS_PCD | XHCI_STS_SRE));
        break;
    case XHCI_DNCTRL:    x->dnctrl = v & 0xffff; break;
    case XHCI_CRCR_LO:
        /* stop and abort act on a running ring: ours never is.
         * ponytail: no Command Ring Stopped event, as no command outlives
         * its doorbell; a command that waits (one on a device) needs it. */
        x->crcr_held = (v & (XHCI_CRCR_CS | XHCI_CRCR_CA)) != 0;
        if (!x->crcr_held) {
            lo(&x->crcr, v & ~0x3fU);
            x->ccs = v & XHCI_CRCR_RCS;
        }
        break;
    case XHCI_CRCR_HI:
        if (!x->crcr_held)
            hi(&x->crcr, v);
        x->crcr_held = 0;
        break;
    case XHCI_DCBAAP_LO: lo(&x->dcbaap, v & ~0x3fU); break;
    case XHCI_DCBAAP_HI: hi(&x->dcbaap, v); break;
    case XHCI_CONFIG:    x->config = (v & 0xff) > XHCI_SLOTS ? XHCI_SLOTS : v & 0xff; break;
    case XHCI_IMAN:
        x->iman = (x->iman & ~(v & XHCI_IMAN_IP) & ~XHCI_IMAN_IE) | (v & XHCI_IMAN_IE);
        irq_sync(x);
        break;
    case XHCI_IMOD:      x->imod = v; break;
    case XHCI_ERSTSZ:    x->erstsz = v & 0xffff; x->er_valid = 0; break;
    case XHCI_ERSTBA_LO: lo(&x->erstba, v & ~0x3fU); x->er_valid = 0; break;
    case XHCI_ERSTBA_HI: hi(&x->erstba, v); x->er_valid = 0; break;
    case XHCI_ERDP_LO:
        /* EHB is write-1-to-clear; DESI and the pointer are the guest's */
        lo(&x->erdp, (v & ~0xfU) | (v & 7U) | (x->erdp & ~(uint64_t)v & XHCI_ERDP_EHB));
        erdp_written(x);
        break;
    case XHCI_ERDP_HI:
        hi(&x->erdp, v);
        erdp_written(x);
        break;
    default:
        break;                  /* read-only, reserved, a slot's doorbell */
    }
}

static uint64_t xhci_barread(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int baridx,
                             uint64_t off, int size)
{
    struct xhci *x = d->arg;
    uint64_t v;

    (void)ctx; (void)vcpu;
    if (baridx == XHCI_MSIX_BAR)
        return pci_emul_msix_tread(d, off, size);
    if (baridx != XHCI_REG_BAR || x == NULL)
        return ~0ULL;
    v = reg_read(x, off & ~3ULL);
    if (size == 8)
        return v | (uint64_t)reg_read(x, (off & ~3ULL) + 4) << 32;
    return (v >> (8 * (off & 3))) & (size == 4 ? 0xffffffffULL : (1ULL << (8 * size)) - 1);
}

static void xhci_barwrite(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int baridx,
                          uint64_t off, int size, uint64_t value)
{
    struct xhci *x = d->arg;

    (void)ctx; (void)vcpu;
    if (baridx == XHCI_MSIX_BAR) {
        pci_emul_msix_twrite(d, off, size, value);  /* replays a vector unmasked */
        return;
    }
    if (baridx != XHCI_REG_BAR || x == NULL || (off & 3) != 0 || (size != 4 && size != 8))
        return;                 /* xHCI registers are dwords and qwords */
    reg_write(x, off, (uint32_t)value);
    if (size == 8)
        reg_write(x, off + 4, (uint32_t)(value >> 32));
}

static int xhci_init(struct vmctx *ctx, struct pci_vdev *d, char *opts)
{
    struct xhci *x;
    int rc;

    (void)ctx; (void)opts;
    x = calloc(1, sizeof(*x));
    if (x == NULL)
        return -ENOMEM;
    x->dev = d;
    pci_set_cfgdata16(d, PCIR_VENDOR, XHCI_VENDOR_ID);
    pci_set_cfgdata16(d, PCIR_DEVICE, XHCI_DEVICE_ID);
    pci_set_cfgdata8(d, PCIR_CLASS, 0x0c);      /* serial bus */
    pci_set_cfgdata8(d, PCIR_SUBCLASS, 0x03);   /* USB */
    pci_set_cfgdata8(d, PCIR_PROGIF, 0x30);     /* xHCI */
    pci_set_cfgdata8(d, 0x60, 0x30);            /* SBRN: USB 3.0 */
    pci_set_cfgdata8(d, 0x61, 0x20);            /* FLADJ: 60 000 clocks */
    if ((rc = pci_emul_alloc_bar(d, XHCI_REG_BAR, PCIBAR_MEM32, XHCI_REG_SIZE)) != 0 ||
        (pci_msix_supported() ? (rc = pci_emul_add_msixcap(d, 1, XHCI_MSIX_BAR)) != 0
                              : (rc = pci_lintr_request(d)) != 0)) {
        free(x);
        return rc;
    }
    d->arg = x;
    xhci_reset(x);
    return 0;
}

void xhci_counts(const struct pci_vdev *d, unsigned long long *commands,
                 unsigned long long *events, unsigned long long *interrupts)
{
    const struct xhci *x = d->arg;

    *commands = x->commands;
    *events = x->events;
    *interrupts = x->interrupts + d->msix.sent;
}

struct pci_vdev_ops pci_ops_xhci = {
    .class_name    = "xhci",
    .vdev_init     = xhci_init,
    .vdev_barwrite = xhci_barwrite,
    .vdev_barread  = xhci_barread,
};

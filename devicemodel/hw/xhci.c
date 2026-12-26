/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * an xHCI host controller (to xHCI 1.2, reporting HCIVERSION 1.0) on the DM's PCI bus, after ACRN's
 * devicemodel/hw/pci/xhci.c -- its register and TRB names -- but single
 * threaded, on the DM's main loop only: a doorbell runs its ring inside
 * the MMIO write, and a device's wake (its data arrived) from the loop.
 * 1b36:000d (QEMU's qemu-xhci, which Linux binds without quirks), class
 * 0c0330. BAR0 the registers; one MSI-X vector in BAR2 where the arch takes
 * MSIs, else INTx (on its slot's line, shared with the other INTx
 * devices there, pci_lintr_request). Four root ports, 1-2 USB 2.0 and 3-4 USB 3.0, two
 * Supported Protocol capabilities saying so; one interrupter whose event
 * ring is one segment (ERST Max 0). A USB device (usb_dev.h) attached to
 * a port is enumerated through slots, contexts and transfer rings: a
 * control endpoint's Setup/Data/Status TDs, other endpoints' TDs of
 * chained Normal TRBs.
 * ponytail: a control Data Stage is one TRB (Linux sends one); no Event
 * Data TRBs, streams or isochronous transfers. They come with a device
 * that needs them (UAS, audio).
 * shortcut: a Normal TD of at most XHCI_TD_TRBS TRBs and XHCI_TD_MAX bytes,
 * raise them when a guest's TD exceeds them (e.g. a raised max_sectors).
 */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "usb_dev.h"
#include "xhci.h"

#define XHCI_VENDOR_ID   0x1b36
#define XHCI_DEVICE_ID   0x000d
#define XHCI_REG_BAR     0
#define XHCI_MSIX_BAR    2
#define XHCI_REG_SIZE    0x10000

#define XHCI_SLOTS       8
#define XHCI_PORTS       4      /* 1-2 USB 2.0, 3-4 USB 3.0 */
#define XHCI_RING_MAX    4096   /* TRBs one doorbell may walk: bounds a ring of links */
#define XHCI_TD_MAX      (1U << 20)     /* bytes in a TD of Normal TRBs */
#define XHCI_TD_TRBS     2064U  /* and its TRBs: 2048 segments, 16 64 KiB splits */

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
#define XHCI_PS_CCS      (1U << 0)
#define XHCI_PS_PED      (1U << 1)
#define XHCI_PS_PR       (1U << 4)
#define XHCI_PS_PLS      (0xfU << 5)
#define XHCI_PS_PLS_U0   (0U << 5)
#define XHCI_PS_PLS_RXDETECT (5U << 5)
#define XHCI_PS_PLS_POLLING  (7U << 5)
#define XHCI_PS_PP       (1U << 9)
#define XHCI_PS_SPEED_SHIFT 10
#define XHCI_PS_SPEED    (0xfU << XHCI_PS_SPEED_SHIFT)
#define XHCI_PS_LWS      (1U << 16)
#define XHCI_PS_CSC      (1U << 17)
#define XHCI_PS_PRC      (1U << 21)
#define XHCI_PS_CHANGE   (0x7fU << 17)  /* CSC PEC WRC OCC PRC PLC CEC: write 1 to clear */
#define XHCI_PS_WAKE     (7U << 25)     /* WCE, WDE, WOE */

#define XHCI_TRB_3_CYCLE_BIT  (1U << 0)
#define XHCI_TRB_3_TC_BIT     (1U << 1)
#define XHCI_TRB_3_ISP_BIT    (1U << 2)
#define XHCI_TRB_3_CHAIN_BIT  (1U << 4)
#define XHCI_TRB_3_IOC_BIT    (1U << 5)
#define XHCI_TRB_3_IDT_BIT    (1U << 6)
#define XHCI_TRB_3_BSR_BIT    (1U << 9)  /* Address Device: no SET_ADDRESS */
#define XHCI_TRB_3_DCEP_BIT   (1U << 9)  /* Configure Endpoint: deconfigure */
#define XHCI_TRB_3_TYPE_GET(n) (((n) >> 10) & 0x3f)
#define XHCI_TRB_3_TYPE_SET(n) ((uint32_t)(n) << 10)
#define XHCI_TRB_3_EP_GET(n)   (((n) >> 16) & 0x1f)
#define XHCI_TRB_3_SLOT_GET(n) ((n) >> 24)
#define XHCI_TRB_TYPE_NORMAL        1
#define XHCI_TRB_TYPE_SETUP_STAGE   2
#define XHCI_TRB_TYPE_DATA_STAGE    3
#define XHCI_TRB_TYPE_STATUS_STAGE  4
#define XHCI_TRB_TYPE_LINK          6
#define XHCI_TRB_TYPE_NOOP          8
#define XHCI_TRB_TYPE_ENABLE_SLOT   9
#define XHCI_TRB_TYPE_DISABLE_SLOT  10
#define XHCI_TRB_TYPE_ADDRESS_DEVICE 11
#define XHCI_TRB_TYPE_CONFIGURE_EP  12
#define XHCI_TRB_TYPE_EVALUATE_CTX  13
#define XHCI_TRB_TYPE_RESET_EP      14
#define XHCI_TRB_TYPE_STOP_EP       15
#define XHCI_TRB_TYPE_SET_TR_DEQUEUE 16
#define XHCI_TRB_TYPE_RESET_DEVICE  17
#define XHCI_TRB_TYPE_NOOP_CMD      23
#define XHCI_TRB_EVENT_TRANSFER     32
#define XHCI_TRB_EVENT_CMD_COMPLETE 33
#define XHCI_TRB_EVENT_PORT_STS_CHANGE 34
#define XHCI_TRB_ERROR_SUCCESS      1
#define XHCI_TRB_ERROR_XACT         4
#define XHCI_TRB_ERROR_TRB          5
#define XHCI_TRB_ERROR_STALL        6
#define XHCI_TRB_ERROR_NO_SLOTS     9
#define XHCI_TRB_ERROR_SLOT_NOT_ON  11
#define XHCI_TRB_ERROR_SHORT_PKT    13
#define XHCI_TRB_ERROR_PARAMETER    17
#define XHCI_TRB_ERROR_CONTEXT_STATE 19

/* slot and endpoint context states */
#define XHCI_ST_DEFAULT     1
#define XHCI_ST_ADDRESSED   2
#define XHCI_ST_CONFIGURED  3
#define XHCI_ST_EP_DISABLED 0
#define XHCI_ST_EP_RUNNING  1
#define XHCI_ST_EP_HALTED   2
#define XHCI_ST_EP_STOPPED  3
#define XHCI_ST_EP_ERROR    4
#define XHCI_MAX_DCI        31
#define XHCI_CTX_SIZE       32  /* HCCPARAMS1.CSZ 0 */

struct xhci_trb {
    uint64_t qwTrb0;
    uint32_t dwTrb2;
    uint32_t dwTrb3;
};

struct xhci_ep {
    uint32_t state;             /* XHCI_ST_EP_*, as its context says */
    uint32_t dcs;               /* the transfer ring's consumer cycle state */
    uint64_t deq;               /* and its dequeue pointer */
};

/* A TRB of the TD being moved: its address, buffer, control and length. */
struct xhci_seg {
    uint64_t at;
    uint8_t *buf;
    uint32_t ctl, len;
};

struct xhci_slot {
    int      enabled;
    uint32_t state;             /* the slot context's: 0 enabled, then XHCI_ST_* */
    int      port;              /* its root port, 1-based, once addressed */
    int      port_reset;        /* its port reset since: no TD runs till Reset or Address Device */
    uint64_t octx;              /* its output device context, once addressed */
    struct xhci_ep ep[XHCI_MAX_DCI + 1];       /* by DCI: 1 is EP0 */
};

struct xhci {
    struct pci_vdev *dev;
    unsigned long long commands, events, interrupts;   /* since init, across resets */
    struct usb_dev *dev_at[XHCI_PORTS];        /* attached devices, across resets */
    /* a TD of several TRBs, joined for its device's data() (one at a time:
     * xhci runs only on the main loop and data() returns before the next) */
    uint8_t bounce[XHCI_TD_MAX];
    struct xhci_seg seg[XHCI_TD_TRBS];
    struct usb_dev *left[XHCI_PORTS];          /* who left each port, until back; across resets */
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
    struct xhci_slot slot[XHCI_SLOTS + 1];     /* by slot ID */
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
        const volatile uint64_t *e = paddr_guest2host(x->dev->vmctx, x->erstba, 16);
        uint64_t base = 0, size = 0;

        /* read once: the guest may rewrite the entry between check and use */
        if (e != NULL) {
            base = e[0];
            size = e[1] & 0xffff;
        }
        if (e == NULL || x->erstsz != 1 ||
            size < 16 || size > 4096 || (base & 0x3f) != 0) {
            host_error(x, "bad event ring segment table");
            return;
        }
        x->er_base = base;
        x->er_trbs = (uint32_t)size;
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

/* The next TRB a ring hands over at *at, past Link TRBs (whose TC toggles
 * *cyc), or NULL: the guest has not written it yet, the walk spent its
 * budget *left (one doorbell's), or the ring left guest memory, a host
 * system error (R/S clear). */
static struct xhci_trb *ring_next(struct xhci *x, uint64_t *at, uint32_t *cyc, int *left,
                                  uint32_t *ctl)
{
    while (*left > 0) {
        struct xhci_trb *t = trb_at(x, *at);

        --*left;
        if (t == NULL) {
            host_error(x, "ring outside guest memory");
            return NULL;
        }
        *ctl = __atomic_load_n(&t->dwTrb3, __ATOMIC_ACQUIRE);
        if ((*ctl & XHCI_TRB_3_CYCLE_BIT) != *cyc)
            return NULL;
        if (XHCI_TRB_3_TYPE_GET(*ctl) != XHCI_TRB_TYPE_LINK)
            return t;
        *at = t->qwTrb0 & ~0xfULL;
        *cyc ^= (*ctl & XHCI_TRB_3_TC_BIT) != 0;
    }
    return NULL;
}

/* Context `i` (0 the slot or input control context) at gpa. */
static uint32_t *ctx_at(struct xhci *x, uint64_t gpa, int i)
{
    return paddr_guest2host(x->dev->vmctx, gpa + (uint64_t)XHCI_CTX_SIZE * (unsigned)i,
                            XHCI_CTX_SIZE);
}

/* Write slot `id`'s state, and endpoint dci's (0: none), to its output
 * context: the guest reads them there -- Linux its device address, and a
 * halted or stopped endpoint's state and dequeue pointer. */
static void slot_put(struct xhci *x, int id, int dci)
{
    struct xhci_slot *s = &x->slot[id];
    uint32_t *c, *e;

    if (s->port == 0 || (c = ctx_at(x, s->octx, 0)) == NULL)
        return;                 /* never addressed: no context */
    c[3] = s->state << 27 | (s->state >= XHCI_ST_ADDRESSED ? (uint32_t)id : 0);
    if (dci == 0 || (e = ctx_at(x, s->octx, dci)) == NULL)
        return;
    e[0] = (e[0] & ~7U) | s->ep[dci].state;
    e[2] = (uint32_t)s->ep[dci].deq | s->ep[dci].dcs;
    e[3] = (uint32_t)(s->ep[dci].deq >> 32);
}

/* Endpoint context `c` given by the guest: running from its dequeue pointer. */
static void ep_load(struct xhci_ep *e, const uint32_t *c)
{
    e->state = XHCI_ST_EP_RUNNING;
    e->deq = ((uint64_t)c[3] << 32 | c[2]) & ~0xfULL;
    e->dcs = c[2] & 1;
}

/* The device behind slot `id`'s port lets go of the transfer it NAKed on
 * the endpoint of `dci` (0: on all of them). */
static void dev_cancel(struct xhci *x, int id, int dci)
{
    int port = x->slot[id].port;
    struct usb_dev *u = port >= 1 && port <= XHCI_PORTS ? x->dev_at[port - 1] : NULL;

    if (u != NULL && u->ops->cancel != NULL)
        u->ops->cancel(u, dci == 0 ? -1 : (dci / 2) | (dci & 1 ? 0x80 : 0));
}

static void eps_disable(struct xhci *x, int id)
{
    dev_cancel(x, id, 0);
    for (int dci = 2; dci <= XHCI_MAX_DCI; dci++) {
        x->slot[id].ep[dci].state = XHCI_ST_EP_DISABLED;
        slot_put(x, id, dci);
    }
}

/* Address Device: the slot takes its input slot and EP0 contexts, and
 * the port its route names, then (unless BSR) a USB address -- which the
 * emulated device does not need, so none is sent to it. */
static uint32_t cmd_address(struct xhci *x, int id, uint64_t ictx, uint32_t ctl)
{
    struct xhci_slot *s = &x->slot[id];
    const uint64_t *dcbaa = paddr_guest2host(x->dev->vmctx, x->dcbaap + 8ULL * (unsigned)id, 8);
    uint32_t *ic = ctx_at(x, ictx, 0), *sc = ctx_at(x, ictx, 1), *ec = ctx_at(x, ictx, 2), *oc;
    int bsr = (ctl & XHCI_TRB_3_BSR_BIT) != 0, port;
    uint64_t octx = dcbaa != NULL ? *dcbaa & ~0x3fULL : 0;

    if (s->state > XHCI_ST_DEFAULT || (bsr && s->state == XHCI_ST_DEFAULT))
        return XHCI_TRB_ERROR_CONTEXT_STATE;
    if (ic == NULL || sc == NULL || ec == NULL || dcbaa == NULL ||
        (oc = paddr_guest2host(x->dev->vmctx, octx, XHCI_CTX_SIZE * (XHCI_MAX_DCI + 1))) == NULL) {
        host_error(x, "device context outside guest memory");
        return 0;
    }
    if ((ic[1] & 3) != 3)       /* it adds the slot and EP0 contexts */
        return XHCI_TRB_ERROR_PARAMETER;
    port = (int)((sc[1] >> 16) & 0xff);
    if (port < 1 || port > XHCI_PORTS || !(x->portsc[port - 1] & XHCI_PS_PED))
        return XHCI_TRB_ERROR_XACT;     /* no device answers (a port is enabled with one only) */
    s->port = port;
    s->octx = octx;
    memcpy(oc, sc, XHCI_CTX_SIZE);
    memcpy(oc + XHCI_CTX_SIZE / 4, ec, XHCI_CTX_SIZE);
    s->state = bsr ? XHCI_ST_DEFAULT : XHCI_ST_ADDRESSED;
    s->port_reset = 0;
    ep_load(&s->ep[1], ec);
    slot_put(x, id, 1);
    return XHCI_TRB_ERROR_SUCCESS;
}

/* Configure Endpoint: drop and add endpoints 2-31 (or all, deconfigure). */
static uint32_t cmd_configure(struct xhci *x, int id, uint64_t ictx, uint32_t ctl)
{
    struct xhci_slot *s = &x->slot[id];
    uint32_t *ic = ctx_at(x, ictx, 0), *sc = ctx_at(x, ictx, 1), *oc = ctx_at(x, s->octx, 0);
    uint32_t drop, add;
    int on = 0;

    if (s->state < XHCI_ST_ADDRESSED)
        return XHCI_TRB_ERROR_CONTEXT_STATE;
    if (ctl & XHCI_TRB_3_DCEP_BIT) {
        eps_disable(x, id);
        s->state = XHCI_ST_ADDRESSED;
        slot_put(x, id, 0);
        return XHCI_TRB_ERROR_SUCCESS;
    }
    if (ic == NULL || sc == NULL || oc == NULL) {
        host_error(x, "input context outside guest memory");
        return 0;
    }
    drop = ic[0];
    add = ic[1];
    for (int dci = 2; dci <= XHCI_MAX_DCI; dci++)
        if ((add >> dci & 1) && ctx_at(x, ictx, dci + 1) == NULL) {
            host_error(x, "input context outside guest memory");
            return 0;
        }
    for (int dci = 2; dci <= XHCI_MAX_DCI; dci++) {
        if ((drop | add) >> dci & 1)
            dev_cancel(x, id, dci);     /* re-added too: its new ring owes nothing */
        if (drop >> dci & 1)
            s->ep[dci].state = XHCI_ST_EP_DISABLED;
        if (add >> dci & 1) {
            memcpy(ctx_at(x, s->octx, dci), ctx_at(x, ictx, dci + 1), XHCI_CTX_SIZE);
            ep_load(&s->ep[dci], ctx_at(x, ictx, dci + 1));
        }
        if ((drop | add) >> dci & 1)
            slot_put(x, id, dci);
        on |= s->ep[dci].state != XHCI_ST_EP_DISABLED;
    }
    if (add & 1)                /* the slot context: its Context Entries */
        oc[0] = (oc[0] & ~(0x1fU << 27)) | (sc[0] & (0x1fU << 27));
    s->state = on ? XHCI_ST_CONFIGURED : XHCI_ST_ADDRESSED;
    slot_put(x, id, 0);
    return XHCI_TRB_ERROR_SUCCESS;
}

/* Evaluate Context: the slot's Max Exit Latency and Interrupter Target,
 * EP0's Max Packet Size. */
static uint32_t cmd_evaluate(struct xhci *x, int id, uint64_t ictx)
{
    struct xhci_slot *s = &x->slot[id];
    uint32_t *ic = ctx_at(x, ictx, 0), *sc = ctx_at(x, ictx, 1), *ec = ctx_at(x, ictx, 2);
    uint32_t *os = ctx_at(x, s->octx, 0), *oe = ctx_at(x, s->octx, 1);

    if (s->state < XHCI_ST_DEFAULT)
        return XHCI_TRB_ERROR_CONTEXT_STATE;
    if (ic == NULL || sc == NULL || ec == NULL || os == NULL || oe == NULL) {
        host_error(x, "input context outside guest memory");
        return 0;
    }
    if (ic[1] & 1) {
        os[1] = (os[1] & ~0xffffU) | (sc[1] & 0xffffU);
        os[2] = (os[2] & ~(0x3ffU << 22)) | (sc[2] & (0x3ffU << 22));
    }
    if (ic[1] & 2)
        oe[1] = (oe[1] & 0xffffU) | (ec[1] & ~0xffffU);
    return XHCI_TRB_ERROR_SUCCESS;
}

/* Reset Endpoint, Stop Endpoint, Set TR Dequeue Pointer. */
static uint32_t cmd_endpoint(struct xhci *x, int id, unsigned type, uint64_t p, uint32_t ctl)
{
    int dci = (int)XHCI_TRB_3_EP_GET(ctl);
    struct xhci_ep *e = &x->slot[id].ep[dci];

    if (dci == 0)
        return XHCI_TRB_ERROR_TRB;
    switch (type) {
    case XHCI_TRB_TYPE_RESET_EP:
        if (e->state != XHCI_ST_EP_HALTED)
            return XHCI_TRB_ERROR_CONTEXT_STATE;
        /* the TD it halted on is dropped: what the device still has out
         * for it (a TD the guest rewrote under a request) never answers
         * the next one */
        dev_cancel(x, id, dci);
        e->state = XHCI_ST_EP_STOPPED;
        break;
    case XHCI_TRB_TYPE_STOP_EP:
        if (e->state != XHCI_ST_EP_RUNNING)
            return XHCI_TRB_ERROR_CONTEXT_STATE;
        dev_cancel(x, id, dci);
        e->state = XHCI_ST_EP_STOPPED;  /* its dequeue pointer: the TD waiting */
        break;
    default:                            /* Set TR Dequeue Pointer */
        if (e->state != XHCI_ST_EP_STOPPED && e->state != XHCI_ST_EP_ERROR)
            return XHCI_TRB_ERROR_CONTEXT_STATE;
        e->deq = p & ~0xfULL;
        e->dcs = (uint32_t)p & 1;
        break;
    }
    slot_put(x, id, dci);
    return XHCI_TRB_ERROR_SUCCESS;
}

/* One command: its completion code (0: a host system error, no event);
 * *id is the slot the event names. */
static uint32_t command(struct xhci *x, uint64_t p, uint32_t ctl, uint32_t *id)
{
    unsigned type = XHCI_TRB_3_TYPE_GET(ctl);
    struct xhci_slot *s;
    uint32_t *oc;

    if (type == XHCI_TRB_TYPE_NOOP_CMD)
        return XHCI_TRB_ERROR_SUCCESS;
    if (type == XHCI_TRB_TYPE_ENABLE_SLOT) {
        for (uint32_t n = 1; n <= x->config; n++)
            if (!x->slot[n].enabled) {
                memset(&x->slot[n], 0, sizeof(x->slot[n]));
                x->slot[n].enabled = 1;
                *id = n;
                return XHCI_TRB_ERROR_SUCCESS;
            }
        *id = 0;
        return XHCI_TRB_ERROR_NO_SLOTS;
    }
    if (type < XHCI_TRB_TYPE_DISABLE_SLOT || type > XHCI_TRB_TYPE_RESET_DEVICE)
        return XHCI_TRB_ERROR_TRB;
    if (*id < 1 || *id > XHCI_SLOTS || !x->slot[*id].enabled)
        return XHCI_TRB_ERROR_SLOT_NOT_ON;
    s = &x->slot[*id];
    switch (type) {
    case XHCI_TRB_TYPE_DISABLE_SLOT:
        dev_cancel(x, (int)*id, 0);
        s->state = 0;
        slot_put(x, (int)*id, 0);
        memset(s, 0, sizeof(*s));
        return XHCI_TRB_ERROR_SUCCESS;
    case XHCI_TRB_TYPE_ADDRESS_DEVICE:
        return cmd_address(x, (int)*id, p & ~0xfULL, ctl);
    case XHCI_TRB_TYPE_CONFIGURE_EP:
        return cmd_configure(x, (int)*id, p & ~0xfULL, ctl);
    case XHCI_TRB_TYPE_EVALUATE_CTX:
        return cmd_evaluate(x, (int)*id, p & ~0xfULL);
    case XHCI_TRB_TYPE_RESET_DEVICE:
        if (s->state < XHCI_ST_ADDRESSED)
            return XHCI_TRB_ERROR_CONTEXT_STATE;
        eps_disable(x, (int)*id);
        s->state = XHCI_ST_DEFAULT;
        s->port_reset = 0;
        if ((oc = ctx_at(x, s->octx, 0)) != NULL)  /* Context Entries: EP0 alone */
            oc[0] = (oc[0] & ~(0x1fU << 27)) | 1U << 27;
        slot_put(x, (int)*id, 0);
        return XHCI_TRB_ERROR_SUCCESS;
    default:
        return cmd_endpoint(x, (int)*id, type, p, ctl);
    }
}

/* DB0: run the command ring from CRCR until a TRB the guest has not
 * handed over (its cycle bit is not ours). */
static void run_commands(struct xhci *x)
{
    int left = XHCI_RING_MAX;
    struct xhci_trb *t;
    uint32_t ctl;

    while ((x->usbcmd & XHCI_CMD_RS) && (t = ring_next(x, &x->crcr, &x->ccs, &left, &ctl)) != NULL) {
        uint32_t id = XHCI_TRB_3_SLOT_GET(ctl), code = command(x, t->qwTrb0, ctl, &id);

        if (code == 0)
            return;
        x->commands++;
        event(x, x->crcr, code << 24, id << 24 | XHCI_TRB_3_TYPE_SET(XHCI_TRB_EVENT_CMD_COMPLETE));
        x->crcr += sizeof(*t);
    }
}

static void transfer_event(struct xhci *x, uint64_t trb, uint32_t code, uint32_t residual,
                           int id, int dci)
{
    event(x, trb, code << 24 | residual,
          (uint32_t)id << 24 | (uint32_t)dci << 16 | XHCI_TRB_3_TYPE_SET(XHCI_TRB_EVENT_TRANSFER));
}

/* The TD at trb stalled or was malformed: the endpoint halts -- in its
 * context first, which the guest reads on the event. */
static void ep_halt(struct xhci *x, int id, int dci, uint64_t trb, uint32_t code)
{
    x->slot[id].ep[dci].state = XHCI_ST_EP_HALTED;
    slot_put(x, id, dci);
    transfer_event(x, trb, code, 0, id, dci);
}

/* The buffer of a Data or Normal TRB: its own parameter field when IDT
 * (OUT, at most 8 bytes, as Linux sends small OUT transfers), else guest
 * memory; NULL (a host system error) when that is outside it. */
static uint8_t *trb_buf(struct xhci *x, struct xhci_trb *t, uint32_t ctl, uint32_t len)
{
    static uint8_t none[1];
    uint8_t *b;

    if (ctl & XHCI_TRB_3_IDT_BIT)
        return (uint8_t *)&t->qwTrb0;
    if (len == 0)
        return none;
    b = paddr_guest2host(x->dev->vmctx, t->qwTrb0, len);
    if (b == NULL)
        host_error(x, "transfer buffer outside guest memory");
    return b;
}

/* IDT: immediate data, legal on an OUT TRB of at most 8 bytes. */
static int idt_ok(uint32_t ctl, int in, uint32_t len)
{
    return !(ctl & XHCI_TRB_3_IDT_BIT) || (!in && len <= 8);
}

/* EP0's TD at e->deq: a Setup TRB, an optional Data TRB, a Status TRB,
 * which the guest hands over together. 0 while its last TRBs are not
 * there yet, else 1 (done, or the endpoint halted or the host erred). */
static int control_td(struct xhci *x, int id, struct xhci_ep *e, struct usb_dev *u,
                      struct xhci_trb *st, uint32_t sctl, int *left)
{
    uint64_t at = e->deq + sizeof(*st), dat = 0;
    uint32_t cyc = e->dcs, ctl, dctl = 0, tlen = 0, len, res;
    struct xhci_trb *t, *dt = NULL;
    uint8_t setup[8], *buf;
    int rc;

    memcpy(setup, &st->qwTrb0, sizeof(setup));
    if (XHCI_TRB_3_TYPE_GET(sctl) != XHCI_TRB_TYPE_SETUP_STAGE || !(sctl & XHCI_TRB_3_IDT_BIT) ||
        (st->dwTrb2 & 0x1ffff) != 8) {
        ep_halt(x, id, 1, e->deq, XHCI_TRB_ERROR_TRB);
        return 1;
    }
    if ((t = ring_next(x, &at, &cyc, left, &ctl)) == NULL)
        return !(x->usbcmd & XHCI_CMD_RS);
    if (XHCI_TRB_3_TYPE_GET(ctl) == XHCI_TRB_TYPE_DATA_STAGE) {
        dt = t;
        dat = at;
        dctl = ctl;
        tlen = dt->dwTrb2 & 0x1ffff;
        at += sizeof(*t);
        if ((t = ring_next(x, &at, &cyc, left, &ctl)) == NULL)
            return !(x->usbcmd & XHCI_CMD_RS);
    }
    if (XHCI_TRB_3_TYPE_GET(ctl) != XHCI_TRB_TYPE_STATUS_STAGE ||
        (dt != NULL && ((dctl & XHCI_TRB_3_CHAIN_BIT) || !idt_ok(dctl, setup[0] & 0x80, tlen)))) {
        ep_halt(x, id, 1, e->deq, XHCI_TRB_ERROR_TRB);
        return 1;
    }
    if ((buf = trb_buf(x, dt, dctl, tlen)) == NULL)
        return 1;
    len = (uint32_t)(setup[6] | setup[7] << 8);     /* wLength */
    if (len > tlen)
        len = tlen;
    rc = u->ops->request(u, setup, buf, (int)len);
    if (rc == -EAGAIN)
        return 0;               /* out: the TD waits for the device's wake */
    if (rc < 0) {
        ep_halt(x, id, 1, e->deq, XHCI_TRB_ERROR_STALL);
        return 1;
    }
    if (dt != NULL) {
        /* an IN stage may end short; an OUT one moves it all */
        res = (setup[0] & 0x80) ? tlen - ((uint32_t)rc < len ? (uint32_t)rc : len) : 0;
        if ((dctl & XHCI_TRB_3_IOC_BIT) || (res != 0 && (dctl & XHCI_TRB_3_ISP_BIT)))
            transfer_event(x, dat, res != 0 ? XHCI_TRB_ERROR_SHORT_PKT : XHCI_TRB_ERROR_SUCCESS,
                           res, id, 1);
    }
    if (ctl & XHCI_TRB_3_IOC_BIT)
        transfer_event(x, at, XHCI_TRB_ERROR_SUCCESS, 0, id, 1);
    e->deq = at + sizeof(*t);
    e->dcs = cyc;
    return 1;
}

/* Another endpoint's TD at e->deq: Normal TRBs chained by CH (Links
 * between them followed), which the device moves in one data() -- a single
 * TRB from its own buffer, several through x->bounce. 0 while its last TRBs
 * are not there yet or the device NAKs it, else 1 (done, or the endpoint
 * halted or the host erred). Events as Linux reads them: Success on each
 * IOC TRB filled; on a short TD, the first TRB not filled (k) reports its
 * own residual if ISP or IOC, else the last TRB, if IOC, the whole TD's. */
static int normal_td(struct xhci *x, int id, int dci, struct xhci_ep *e, struct usb_dev *u,
                     struct xhci_trb *t, uint32_t ctl, int *left)
{
    struct xhci_trb *tr = t;
    uint64_t at = e->deq;
    uint32_t c = ctl, cyc = e->dcs, total = 0U, n, off, i = 0U, j;
    int in = dci & 1, rc;
    uint8_t *buf;

    do {
        uint32_t len;

        if (i > 0U) {
            at += sizeof(*tr);
            if ((tr = ring_next(x, &at, &cyc, left, &c)) == NULL)
                return 0;   /* a host error too: ep_run stops on R/S clear */
        }
        len = tr->dwTrb2 & 0x1ffff;
        total += len;
        if (i == XHCI_TD_TRBS || total > XHCI_TD_MAX) {
            fprintf(stderr, "dm: xhci slot %d ep %d: a TD over %u TRBs or %u bytes\n", id, dci,
                    XHCI_TD_TRBS, XHCI_TD_MAX);
            ep_halt(x, id, dci, e->deq, XHCI_TRB_ERROR_TRB);
            return 1;
        }
        if (XHCI_TRB_3_TYPE_GET(c) != XHCI_TRB_TYPE_NORMAL || !idt_ok(c, in, len) ||
            ((c & XHCI_TRB_3_IDT_BIT) && ((c & XHCI_TRB_3_CHAIN_BIT) || i > 0U))) {
            ep_halt(x, id, dci, e->deq, XHCI_TRB_ERROR_TRB);
            return 1;
        }
        if ((x->seg[i].buf = trb_buf(x, tr, c, len)) == NULL)
            return 1;
        x->seg[i].at = at;
        x->seg[i].ctl = c;
        x->seg[i].len = len;
        i++;
    } while ((c & XHCI_TRB_3_CHAIN_BIT) != 0U);
    buf = i > 1U ? x->bounce : x->seg[0].buf;
    if (i > 1U && !in) {
        off = 0U;
        for (j = 0U; j < i; j++) {
            memcpy(x->bounce + off, x->seg[j].buf, x->seg[j].len);
            off += x->seg[j].len;
        }
    }
    rc = u->ops->data(u, dci / 2 | (in ? 0x80 : 0), buf, (int)total);
    if (rc == -EAGAIN)
        return 0;
    if (rc < 0) {
        ep_halt(x, id, dci, e->deq, XHCI_TRB_ERROR_STALL);
        return 1;
    }
    n = (uint32_t)rc;   /* more than total: no TRB short, each copy capped */
    off = 0U;
    for (j = 0U; j < i; j++) {          /* off <= n: the short TRB ends it */
        const struct xhci_seg *g = &x->seg[j];

        if (i > 1U && in)
            memcpy(g->buf, x->bounce + off, n - off < g->len ? n - off : g->len);
        if (off + g->len > n) {
            if (g->ctl & (XHCI_TRB_3_ISP_BIT | XHCI_TRB_3_IOC_BIT))
                transfer_event(x, g->at, XHCI_TRB_ERROR_SHORT_PKT, off + g->len - n, id, dci);
            else if (x->seg[i - 1U].ctl & XHCI_TRB_3_IOC_BIT)
                transfer_event(x, x->seg[i - 1U].at, XHCI_TRB_ERROR_SHORT_PKT, total - n, id, dci);
            break;
        }
        if (g->ctl & XHCI_TRB_3_IOC_BIT)
            transfer_event(x, g->at, XHCI_TRB_ERROR_SUCCESS, 0, id, dci);
        off += g->len;
    }
    e->deq = at + sizeof(*tr);
    e->dcs = cyc;
    return 1;
}

/* Slot id's doorbell for endpoint dci: run its transfer ring until a TD
 * is not there yet or the device NAKs one. A disabled slot or endpoint,
 * or a halted one, ignores it; a TD whose device left the port halts it. */
static void ep_run(struct xhci *x, int id, int dci)
{
    struct xhci_slot *s = &x->slot[id];
    struct usb_dev *u;
    struct xhci_ep *e;
    struct xhci_trb *t;
    uint32_t ctl;
    int left = XHCI_RING_MAX, done = 1;

    if (dci < 1 || dci > XHCI_MAX_DCI || s->state < XHCI_ST_DEFAULT || s->port_reset)
        return;
    e = &s->ep[dci];
    if (e->state != XHCI_ST_EP_RUNNING && e->state != XHCI_ST_EP_STOPPED)
        return;
    e->state = XHCI_ST_EP_RUNNING;
    while (done && e->state == XHCI_ST_EP_RUNNING && (x->usbcmd & XHCI_CMD_RS) &&
           (t = ring_next(x, &e->deq, &e->dcs, &left, &ctl)) != NULL) {
        if (XHCI_TRB_3_TYPE_GET(ctl) == XHCI_TRB_TYPE_NOOP) {     /* a TD the guest cancelled */
            if (ctl & XHCI_TRB_3_IOC_BIT)
                transfer_event(x, e->deq, XHCI_TRB_ERROR_SUCCESS, 0, id, dci);
            e->deq += sizeof(*t);
        } else if ((u = x->dev_at[s->port - 1]) == NULL) {
            ep_halt(x, id, dci, e->deq, XHCI_TRB_ERROR_XACT);  /* no device answers */
        } else if (dci == 1) {
            done = control_td(x, id, e, u, t, ctl, &left);
        } else {
            done = normal_td(x, id, dci, e, u, t, ctl, &left);
        }
    }
    slot_put(x, id, dci);
}

/* A port's status bits with device u attached and not yet reset. */
static uint32_t port_connected(const struct usb_dev *u)
{
    return XHCI_PS_PP | XHCI_PS_CCS | XHCI_PS_CSC | XHCI_PS_PLS_POLLING |
           (uint32_t)u->speed << XHCI_PS_SPEED_SHIFT;
}

/* Change bit `bit` of port p set: a Port Status Change Event when it is
 * new and the controller runs. */
static void port_change(struct xhci *x, int p, uint32_t bit)
{
    if (x->portsc[p] & bit)
        return;
    x->portsc[p] |= bit;
    x->usbsts |= XHCI_STS_PCD;
    if (x->usbcmd & XHCI_CMD_RS)
        event(x, (uint64_t)(p + 1) << 24, XHCI_TRB_ERROR_SUCCESS << 24,
              XHCI_TRB_3_TYPE_SET(XHCI_TRB_EVENT_PORT_STS_CHANGE));
}

/* Port p's reset (PR set) reaches its device: once made, the port is
 * enabled in U0 with a PRC; while the device waits, PR stays set. The
 * device may detach meanwhile, which ends the reset with the port. */
static void port_reset(struct xhci *x, int p)
{
    struct usb_dev *u = x->dev_at[p];

    if (u->ops->reset != NULL && u->ops->reset(u) == -EAGAIN)
        return;
    if (x->dev_at[p] != u)
        return;
    x->portsc[p] = (x->portsc[p] & ~(XHCI_PS_PR | XHCI_PS_PLS)) | XHCI_PS_PED | XHCI_PS_PLS_U0;
    port_change(x, p, XHCI_PS_PRC);
}

/* PORTSC: change bits write 1 to clear, the wake enables are the
 * guest's; with a device, PR resets the port (disabled until its device
 * is reset, port_reset; its slots stopped till Reset or Address Device),
 * PED disables it, and LWS moves its link to the state written.
 * ponytail: no warm reset (WPR), which Linux sends only to a link in
 * SS.Inactive or Compliance, never ours; when a guest sends one. */
static void port_write(struct xhci *x, int p, uint32_t v)
{
    uint32_t *ps = &x->portsc[p];

    *ps = (*ps & ~(v & XHCI_PS_CHANGE) & ~XHCI_PS_WAKE) | (v & XHCI_PS_WAKE);
    if (x->dev_at[p] == NULL)
        return;
    if (v & XHCI_PS_PR) {
        *ps = (*ps & ~(XHCI_PS_PED | XHCI_PS_PLS)) | XHCI_PS_PR;
        for (int id = 1; id <= XHCI_SLOTS; id++)
            if (x->slot[id].enabled && x->slot[id].port == p + 1)
                x->slot[id].port_reset = 1;
        port_reset(x, p);
        return;
    }
    if (v & XHCI_PS_PED)
        *ps &= ~XHCI_PS_PED;
    if ((v & XHCI_PS_LWS) && (*ps & XHCI_PS_PED))
        *ps = (*ps & ~XHCI_PS_PLS) | (v & XHCI_PS_PLS);
}

static void xhci_reset(struct xhci *x)
{
    struct pci_vdev *d = x->dev;

    /* halted first: what a device's cancel reaps ends no TD (xhci_wake) */
    x->usbcmd &= ~XHCI_CMD_RS;
    for (int p = 0; p < XHCI_PORTS; p++)
        if (x->dev_at[p] != NULL && x->dev_at[p]->ops->cancel != NULL)
            x->dev_at[p]->ops->cancel(x->dev_at[p], -1);
    memset(&x->usbcmd, 0, sizeof(*x) - offsetof(struct xhci, usbcmd));
    x->usbsts = XHCI_STS_HCH;
    x->imod = 4000;             /* xHCI 5.5.2.2: 1 ms */
    for (int p = 0; p < XHCI_PORTS; p++)
        x->portsc[p] = x->dev_at[p] != NULL ? port_connected(x->dev_at[p])
                                            : XHCI_PS_PP | XHCI_PS_PLS_RXDETECT;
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
        if ((off & 0xf) == 0)
            port_write(x, (int)(off - XHCI_PORTREGS) / 16, v);
        return;
    }
    if (off == XHCI_DBOFF) {    /* DB0, target 0: the command ring */
        if ((v & 0xff) == 0)
            run_commands(x);
        return;
    }
    if (off > XHCI_DBOFF && off <= XHCI_DBOFF + 4 * XHCI_SLOTS) {
        ep_run(x, (int)(off - XHCI_DBOFF) / 4, (int)(v & 0xff));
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
        break;                  /* read-only, reserved */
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

/* Device u has data for endpoint ep: run that endpoint's ring for each
 * slot that is u, if it is running -- a stopped one waits for its doorbell.
 * USB_WAKE_RESET: the reset u's port waits on may be made. */
static void xhci_wake(struct usb_dev *u, int ep)
{
    struct xhci *x = u->hc;
    int dci = (ep & 0xf) * 2 + ((ep & 0x80) != 0);

    if (ep == USB_WAKE_RESET) {             /* halted too: a PRC, no event */
        for (int p = 0; p < XHCI_PORTS; p++)
            if (x->dev_at[p] == u && (x->portsc[p] & XHCI_PS_PR))
                port_reset(x, p);
        return;
    }
    if (!(x->usbcmd & XHCI_CMD_RS))
        return;                 /* halted: its doorbells come when it runs */
    for (int id = 1; id <= XHCI_SLOTS; id++) {
        struct xhci_slot *s = &x->slot[id];

        if (s->state >= XHCI_ST_DEFAULT && x->dev_at[s->port - 1] == u &&
            s->ep[dci].state == XHCI_ST_EP_RUNNING)
            ep_run(x, id, dci);
    }
}

/* Device u is gone: it lets go of its transfers and leaves its port (no
 * connection, disabled, no reset waiting, RxDetect), a Connect Status
 * Change to the guest. Its slots stay the guest's until Disable Slot;
 * their TDs find no device. */
static void xhci_detach(struct usb_dev *u)
{
    struct xhci *x = u->hc;

    for (int p = 0; p < XHCI_PORTS; p++) {
        if (x->dev_at[p] != u)
            continue;
        if (u->ops->cancel != NULL)
            u->ops->cancel(u, -1);
        x->dev_at[p] = NULL;
        x->left[p] = u;
        x->portsc[p] = (x->portsc[p] & ~(XHCI_PS_CCS | XHCI_PS_PED | XHCI_PS_PR | XHCI_PS_PLS |
                                         XHCI_PS_SPEED)) | XHCI_PS_PLS_RXDETECT;
        port_change(x, p, XHCI_PS_CSC);
    }
}

/* Device u is back: on the port it left, connected (the guest's wake
 * enables kept), a Connect Status Change to the guest, which enumerates
 * it anew -- if that port takes its speed now.
 * shortcut: assumes the guest disables the port's old slot before it
 * enumerates the returned device (Linux's hub_port_connect calls
 * usb_disconnect first); check for an enabled slot on the port if a
 * guest re-enumerates without Disable Slot. */
static void xhci_back(struct usb_dev *u)
{
    struct xhci *x = u->hc;

    for (int p = 0; p < XHCI_PORTS; p++) {
        if (x->left[p] != u || x->dev_at[p] != NULL)
            continue;
        if ((u->speed == USB_SPEED_SUPER) != (p >= 2)) {
            fprintf(stderr, "dm: xhci port %d: a device back at speed %d it cannot take\n", p + 1, u->speed);
            return;
        }
        x->left[p] = NULL;
        x->dev_at[p] = u;
        x->portsc[p] = (x->portsc[p] & XHCI_PS_WAKE) | (port_connected(u) & ~XHCI_PS_CSC);
        port_change(x, p, XHCI_PS_CSC);
        return;
    }
}

int xhci_attach(struct pci_vdev *d, int port, struct usb_dev *u)
{
    struct xhci *x = d->arg;

    if (port < 1 || port > XHCI_PORTS || (u->speed == USB_SPEED_SUPER) != (port > 2))
        return -EINVAL;         /* SuperSpeed on ports 3-4, the rest on 1-2 */
    if (x->dev_at[port - 1] != NULL || (x->left[port - 1] != NULL && x->left[port - 1] != u))
        return -EBUSY;          /* another there, or left it to come back */
    if (u->absent) {
        x->left[port - 1] = u;  /* empty until it comes: xhci_back */
    } else {
        x->dev_at[port - 1] = u;
        x->portsc[port - 1] = port_connected(u);
    }
    u->wake = xhci_wake;
    u->detach = xhci_detach;
    u->attach = xhci_back;
    u->hc = x;
    return 0;
}

int xhci_attach_free(struct pci_vdev *d, struct usb_dev *u)
{
    int first = u->speed == USB_SPEED_SUPER ? 3 : 1;
    int rc = -EBUSY;

    for (int port = first; port < first + 2 && rc == -EBUSY; port++) {
        rc = xhci_attach(d, port, u);
        if (rc == 0)
            return port;
    }
    return rc;
}

void xhci_counts(const struct pci_vdev *d, unsigned long long *commands,
                 unsigned long long *events, unsigned long long *interrupts)
{
    const struct xhci *x = d->arg;

    *commands = x->commands;
    *events = x->events;
    *interrupts = x->interrupts + d->msix.sent;
}

/* The guest's reset: as its HCRST; its devices stay on their ports, with
 * their USB-level state, as at the guest's own controller reset, until
 * the new guest resets their ports -- as it does to enumerate each. The
 * tablet keeps a report it holds: the pointer as it is now, with the
 * wheel steps the old guest had not read (usb_tablet.c). */
static void xhci_vdev_reset(struct vmctx *ctx, struct pci_vdev *d)
{
    (void)ctx;
    xhci_reset(d->arg);
}

struct pci_vdev_ops pci_ops_xhci = {
    .class_name    = "xhci",
    .vdev_init     = xhci_init,
    .vdev_barwrite = xhci_barwrite,
    .vdev_barread  = xhci_barread,
    .vdev_reset    = xhci_vdev_reset,
};

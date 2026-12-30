/* SPDX-License-Identifier: BSD-3-Clause */
/* the DM's xHCI controller on the PCI core, arm64 bus window: identity,
 * capability registers and the Supported Protocol capabilities, reset and
 * run, the command ring (No Op, others TRB Error, Link TRBs, the cycle
 * bit), the event ring (wrap, EHB, full), its interrupt as MSI-X or INTx,
 * guest memory faults, and the root ports without a device; then the
 * emulated tablet on port 1, enumerated as Linux does: port reset, slot
 * and endpoint commands, control transfers, its interrupt endpoint; and
 * a tablet whose evdev events become the reports its transfers take; a
 * Service VM device lent through usbfs, its going away, and its return
 * to the Service VM when the DM lets go, and its return to the guest
 * when it is plugged in again (the kernel's uevents), and one lent by
 * its port path, there or not yet; one lent by its node is that device
 * alone; ports given by speed, and two lent at once; the keeper that
 * gives a device back when the DM dies; TDs of chained Normal TRBs; a
 * device that leaves its port and comes back; and a lent device's
 * control requests as usbfs URBs, out while the guest runs on, with
 * usbfs's own synchronous calls one per pass of the DM's loop; and the
 * guest's port resets, which reach a lent device as usbfs's reset and
 * put the tablet back in its default state. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "host_test.h"
#include "guest_layout.h"
#include "mem.h"
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <linux/usbdevice_fs.h>
#include "usb_dev.h"
#include "xhci.h"

int tests_run;
int tests_failed;

/* guest RAM: the command ring, the ERST, one event segment of 16 TRBs */
#define GPA   0x40000000ULL
#define CMD   (GPA + 0x0000)
#define ERST  (GPA + 0x1000)
#define EVT   (GPA + 0x2000)
#define NEVT  16
static uint8_t gmem[0x60000] __attribute__((aligned(64)));
static struct vmctx ctx;

void *paddr_guest2host(struct vmctx *c, uint64_t gpa, size_t len)
{
    (void)c;
    return gpa < GPA || gpa - GPA >= sizeof(gmem) || len > sizeof(gmem) - (gpa - GPA) ?
           NULL : gmem + (gpa - GPA);
}

uint32_t pci_intx_gsi(int slot, int pin) { return (uint32_t)(32 + slot + pin); }

static bool msix_on;
static int msis, gsi_ops;
static uint32_t gsi_last, ep0_at_msi;

bool pci_msix_supported(void) { return msix_on; }
int vm_inject_msi(struct vmctx *c, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)c; (void)addr; (void)data; (void)devid;
    msis++;
    ep0_at_msi = *(uint32_t *)(gmem + 0x3020) & 7;  /* EP0's state in OCTX, below */
    return 0;
}
int vm_set_gsi_irq(struct vmctx *c, uint32_t gsi, uint32_t op)
{
    (void)c; (void)gsi;
    gsi_ops++;
    gsi_last = op;
    return 0;
}
int vm_set_mmio_window(struct vmctx *c, uint64_t base, uint64_t size)
{
    (void)c; (void)base; (void)size;
    return 0;
}

static uint64_t bar0, bar2;

static uint64_t rd(uint64_t off, int size)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = bar0 + off, .size = (unsigned)size };

    return emulate_mem(&ctx, &r) == 0 ? r.value : ~0ULL;
}
static uint32_t rd32(uint64_t off) { return (uint32_t)rd(off, 4); }

static void wr(uint64_t off, int size, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = bar0 + off, .size = (unsigned)size,
                               .value = v };

    emulate_mem(&ctx, &r);
}
static void wr32(uint64_t off, uint32_t v) { wr(off, 4, v); }

static void cfgwr(int slot, int coff, int bytes, uint32_t v)
{
    emulate_pci_cfgrw(&ctx, 0, 0, 0, slot, 0, coff, bytes, &v);
}
static uint32_t cfgrd(int slot, int coff, int bytes)
{
    uint32_t v = 0;

    emulate_pci_cfgrw(&ctx, 0, 1, 0, slot, 0, coff, bytes, &v);
    return v;
}

struct trb { uint64_t p; uint32_t s, c; };
static struct trb *trb(uint64_t gpa) { return (struct trb *)(gmem + (gpa - GPA)); }

/* Put a command TRB of `type` at `gpa` with cycle bit `cyc`. */
static void cmd(uint64_t gpa, unsigned type, unsigned cyc, uint64_t p)
{
    *trb(gpa) = (struct trb){ .p = p, .c = type << 10 | cyc };
}
static unsigned type_of(const struct trb *t) { return (t->c >> 10) & 0x3f; }

/* Reset, program the rings as Linux does, and run with interrupts on. */
static void start(void)
{
    memset(gmem, 0, sizeof(gmem));
    wr32(0x20, 2);                              /* HCRST */
    wr32(0x58, 8);                              /* CONFIG: MaxSlotsEn */
    wr(0x38, 8, CMD | 1);                       /* CRCR, RCS 1 */
    *(uint64_t *)(gmem + 0x1000) = EVT;
    *(uint64_t *)(gmem + 0x1008) = NEVT;
    wr32(0x1028, 1);                            /* ERSTSZ */
    wr(0x1030, 8, ERST);
    wr(0x1038, 8, EVT);
    wr32(0x1020, 2);                            /* IMAN.IE */
    wr32(0x20, 1 | 4);                          /* R/S, INTE */
}

static void identity(int slot)
{
    TEST_ASSERT(cfgrd(slot, PCIR_VENDOR, 4) == 0x000d1b36);
    TEST_ASSERT(cfgrd(slot, PCIR_REVID, 4) >> 8 == 0x0c0330);
    TEST_ASSERT(cfgrd(slot, 0x60, 1) == 0x30 && cfgrd(slot, 0x61, 1) == 0x20);
    TEST_ASSERT(bar0 == GUEST_PCI_MMIO && (cfgrd(slot, PCIR_BAR(0), 4) & ~0xfU) == bar0);
    TEST_ASSERT(cfgrd(slot, PCIR_INTPIN, 1) == 0);    /* MSI-X: no INTx */
    /* capability registers */
    TEST_ASSERT(rd32(0x00) == 0x01000020 && rd(0x00, 1) == 0x20 && rd(0x02, 2) == 0x0100);
    TEST_ASSERT(rd32(0x04) == 0x04000108);      /* 4 ports, 1 interrupter, 8 slots */
    TEST_ASSERT(rd32(0x08) == 0 && rd32(0x0c) == 0);    /* ERST Max 0, no scratchpad */
    TEST_ASSERT(rd32(0x10) == 0x20000001);      /* xECP 0x8000, AC64, 32-byte contexts */
    TEST_ASSERT(rd32(0x14) == 0x2000 && rd32(0x18) == 0x1000);
    TEST_ASSERT(rd(0x10, 8) == (0x2000ULL << 32 | 0x20000001));    /* a qword read */
    TEST_ASSERT(rd(0x14, 8) == (0x1000ULL << 32 | 0x2000));
    /* Supported Protocols: USB 2.0 ports 1-2, then the last, USB 3.0 3-4 */
    uint64_t c = 0x8000;
    TEST_ASSERT((rd32(c) & 0xff) == 2 && rd32(c) >> 24 == 2 && rd32(c + 4) == 0x20425355 &&
                (rd32(c + 8) & 0xffff) == 0x0201);
    c += ((rd32(c) >> 8) & 0xff) * 4;
    TEST_ASSERT(c == 0x8010 && (rd32(c) & 0xff) == 2 && rd32(c) >> 24 == 3 &&
                ((rd32(c) >> 8) & 0xff) == 0 && (rd32(c + 8) & 0xffff) == 0x0203);
}

static void reset_state(void)
{
    wr32(0x20, 2);
    TEST_ASSERT(rd32(0x20) == 0 && rd32(0x24) == 1);    /* halted, CNR 0 */
    TEST_ASSERT(rd32(0x28) == 1);               /* 4 KB pages */
    TEST_ASSERT(rd32(0x1000) == 0 && rd32(0x1024) == 4000);
    for (int p = 0; p < 4; p++)
        TEST_ASSERT(rd32(0x420 + 16 * p) == 0x2a0);     /* PP, RxDetect, nothing there */
    /* run and stop: HCH follows R/S; MFINDEX counts 125 us only running */
    wr32(0x20, 1);
    TEST_ASSERT(rd32(0x24) == 0);
    usleep(2000);
    TEST_ASSERT(rd32(0x1000) >= 16 && rd32(0x1000) < 0x4000);
    wr32(0x20, 0);
    TEST_ASSERT(rd32(0x24) == 1 && rd32(0x1000) == 0);
}

static void registers(void)
{
    wr32(0x20, 2);
    wr32(0x58, 9);
    TEST_ASSERT(rd32(0x58) == 8);               /* MaxSlotsEn: at most MaxSlots */
    wr32(0x34, 0x12345);
    TEST_ASSERT(rd32(0x34) == 0x2345);          /* DNCTRL: 16 bits */
    wr(0x50, 8, 0x123456789abcdefULL);
    TEST_ASSERT(rd(0x50, 8) == 0x123456789abcdc0ULL);   /* DCBAAP: 64-byte aligned */
    wr(0x50, 2, 0);                             /* a word write is dropped */
    wr(0x51, 4, 0);                             /* so is a misaligned one */
    TEST_ASSERT(rd(0x50, 8) == 0x123456789abcdc0ULL);
    TEST_ASSERT(rd(0x38, 8) == 0);              /* CRCR reads CRR only: 0 */
    wr32(0x1024, 0xa0);
    TEST_ASSERT(rd32(0x1024) == 0xa0);
    wr32(0x1028, 0x30001);
    TEST_ASSERT(rd32(0x1028) == 1);
    wr(0x1030, 8, 0x8000000001234567ULL);
    TEST_ASSERT(rd(0x1030, 8) == 0x8000000001234540ULL);
    /* ERDP: EHB write-1-to-clear, DESI and pointer as written */
    wr(0x1038, 8, 0x40002025ULL);
    TEST_ASSERT(rd(0x1038, 8) == 0x40002025ULL);
    wr32(0x24, 0xffffffff);                     /* USBSTS: RW1C, HCH read-only */
    TEST_ASSERT(rd32(0x24) == 1);
    /* root ports: no device, so only the wake enables take */
    for (int p = 0; p < 4; p++) {
        wr32(0x420 + 16 * p, 0xffffffff);
        TEST_ASSERT(rd32(0x420 + 16 * p) == (0x2a0 | 7U << 25));
        TEST_ASSERT(rd32(0x424 + 16 * p) == 0);
    }
    wr32(0x20, 2);
    TEST_ASSERT(rd32(0x420) == 0x2a0);          /* a reset clears them */
}

/* Commands and events, interrupts by MSI-X. */
static void rings(struct pci_vdev *d)
{
    unsigned long long c0, e0, i0, c, e, i;
    struct trb *ev;

    xhci_counts(d, &c0, &e0, &i0);
    start();
    msis = 0;
    /* No Op: a Command Completion Event, success, for that TRB; MSI-X
     * clears IP; EINT and EHB stay until the guest clears them. */
    cmd(CMD, 23, 1, 0);
    wr32(0x2000, 0);
    ev = trb(EVT);
    TEST_ASSERT(ev->p == CMD && ev->s >> 24 == 1 && type_of(ev) == 33 && (ev->c & 1) == 1 &&
                ev->c >> 24 == 0);
    TEST_ASSERT(msis == 1 && (rd32(0x1020) & 1) == 0 && (rd32(0x24) & 8) == 8 &&
                (rd32(0x1038) & 8) == 8);
    /* a second while EHB is set: written, no interrupt */
    cmd(CMD + 16, 23, 1, 0);
    wr32(0x2000, 0);
    TEST_ASSERT((trb(EVT + 16)->c & 1) == 1 && trb(EVT + 16)->p == CMD + 16 && msis == 1);
    /* the guest handled the first: one left past its ERDP interrupts again */
    wr(0x1038, 8, (EVT + 16) | 8);
    TEST_ASSERT(msis == 2);
    wr(0x1038, 8, (EVT + 32) | 8);
    TEST_ASSERT(msis == 2 && (rd32(0x1038) & 8) == 0);   /* caught up: none */
    /* a command it does not take: TRB Error */
    cmd(CMD + 32, 21, 1, 0);                    /* Get Port Bandwidth */
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 32)->s >> 24 == 5 && trb(EVT + 32)->p == CMD + 32 && msis == 3);
    wr(0x1038, 8, (EVT + 48) | 8);
    /* a doorbell for anything but the command ring runs nothing */
    cmd(CMD + 48, 23, 1, 0);
    wr32(0x2000, 1);                            /* DB0 target 1: reserved */
    wr32(0x2004, 1);                            /* slot 1: not enabled */
    TEST_ASSERT(trb(EVT + 48)->c == 0);
    /* a TRB whose cycle bit is not ours yet stops the ring */
    cmd(CMD + 48, 23, 0, 0);
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 48)->c == 0);
    /* a Link TRB with TC: back to the start, the cycle bit now 0 */
    cmd(CMD + 48, 6, 1, CMD | 0xf);             /* low bits of the pointer: ignored */
    trb(CMD + 48)->c |= 2;
    cmd(CMD, 23, 0, 0);
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 48)->p == CMD && trb(EVT + 48)->s >> 24 == 1 && msis == 4);
    wr(0x1038, 8, (EVT + 64) | 8);
    /* a Link without TC keeps the cycle */
    cmd(CMD + 16, 6, 0, CMD + 0x200);
    cmd(CMD + 0x200, 23, 0, 0);
    cmd(CMD + 0x210, 0, 1, 0);                  /* with cycle 0, zeroed memory is a TRB: stop */
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 64)->p == CMD + 0x200 && (trb(EVT + 64)->c & 1) == 1);
    wr(0x1038, 8, (EVT + 80) | 8);
    /* the event ring wraps: events 6..15, then slot 0 with cycle 0 */
    for (int n = 5; n < NEVT + 1; n++) {
        cmd(CMD + 0x210 + 16 * (n - 5), 23, 0, 0);
        cmd(CMD + 0x220 + 16 * (n - 5), 0, 1, 0);
        wr32(0x2000, 0);
        wr(0x1038, 8, (EVT + 16 * ((n + 1) % NEVT)) | 8);
    }
    TEST_ASSERT((trb(EVT + 16 * (NEVT - 1))->c & 1) == 1 && (trb(EVT)->c & 1) == 0 &&
                trb(EVT)->p == CMD + 0x210 + 16 * (NEVT - 5));
    TEST_ASSERT((rd32(0x24) & 4) == 0);
    xhci_counts(d, &c, &e, &i);
    TEST_ASSERT(c - c0 == NEVT + 1 && e - e0 == NEVT + 1 && i - i0 == NEVT + 1);
    /* full: the guest stops reading; the event that would meet ERDP is a
     * host system error, which halts it until a reset */
    for (int n = 0; n < NEVT; n++) {
        cmd(CMD + 0x2d0 + 16 * n, 23, 0, 0);
        cmd(CMD + 0x2e0 + 16 * n, 0, 1, 0);
        wr32(0x2000, 0);
    }
    TEST_ASSERT((rd32(0x24) & 5) == 5 && (rd32(0x20) & 1) == 0);
    xhci_counts(d, &c, &e, &i);
    TEST_ASSERT(e - e0 == 2 * NEVT);
    wr32(0x20, 5);                              /* R/S again: refused */
    TEST_ASSERT((rd32(0x24) & 1) == 1);
    wr32(0x24, 4);                              /* HSE is write-1-to-clear */
    TEST_ASSERT((rd32(0x24) & 5) == 1);
    wr32(0x20, 2);
    TEST_ASSERT(rd32(0x24) == 1);               /* reset: no error */
    xhci_counts(d, &c, &e, &i);
    TEST_ASSERT(e - e0 == 2 * NEVT);         /* counts kept */
}

/* Guest addresses outside its memory, or a bad segment table. */
static void faults(void)
{
    start();
    wr(0x38, 8, 0x80000000ULL | 1);             /* command ring nowhere */
    wr32(0x2000, 0);
    TEST_ASSERT((rd32(0x24) & 5) == 5);
    start();
    wr(0x38, 8, (CMD + 8) | 1);                 /* low pointer bits: dropped */
    TEST_ASSERT(rd(0x38, 8) == 0);
    wr32(0x2000, 0);
    TEST_ASSERT((rd32(0x24) & 4) == 0);         /* CRCR keeps 64-byte alignment */
    static const struct { uint64_t base, size; uint32_t erstsz; uint64_t erstba; } bad[] = {
        { EVT, NEVT, 2, ERST }, { EVT, 15, 1, ERST }, { EVT, 4097, 1, ERST },
        { EVT + 0x20, NEVT, 1, ERST }, { 0x80000000ULL, NEVT, 1, ERST }, { EVT, NEVT, 1, 0x80000000ULL },
    };
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        start();
        *(uint64_t *)(gmem + 0x1000) = bad[k].base;
        *(uint64_t *)(gmem + 0x1008) = bad[k].size;
        wr32(0x1028, bad[k].erstsz);
        wr(0x1030, 8, bad[k].erstba);
        cmd(CMD, 23, 1, 0);
        wr32(0x2000, 0);
        TEST_ASSERT((rd32(0x24) & 4) == 4);
    }
    /* the guest may move the segment table: the next event takes it */
    start();
    cmd(CMD, 23, 1, 0);
    wr32(0x2000, 0);
    *(uint64_t *)(gmem + 0x1040) = EVT + 0x400;
    *(uint64_t *)(gmem + 0x1048) = NEVT;
    wr32(0x1030, ERST + 0x40);                  /* the low half alone */
    wr(0x1038, 8, (EVT + 0x400) | 8);
    cmd(CMD + 16, 23, 1, 0);
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 0x400)->p == CMD + 16 && (trb(EVT + 0x400)->c & 1) == 1);
    /* abort and stop do nothing to a ring that is never running, not
     * even to the pointer's high half written with them */
    wr(0x38, 8, (0x5ULL << 32) | (CMD + 0x40) | 1 | 4);
    cmd(CMD + 32, 23, 1, 0);
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 0x410)->p == CMD + 32);
}

/* Two commands for one doorbell; a ring that links to itself ends at
 * the walk's bound. */
static void walk(void)
{
    start();
    cmd(CMD, 23, 1, 0);
    cmd(CMD + 16, 23, 1, 0);
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT)->p == CMD && trb(EVT + 16)->p == CMD + 16);
    cmd(CMD + 32, 6, 1, CMD + 32);
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 32)->c == 0 && (rd32(0x24) & 4) == 0);
}

/* Without MSI-X: INTx follows IP, IE and INTE. */
static void intx(struct pci_vdev *d)
{
    start();
    gsi_ops = 0;
    cmd(CMD, 23, 1, 0);
    wr32(0x2000, 0);
    TEST_ASSERT(d->lintr.asserted && gsi_ops == 1 && (rd32(0x1020) & 1) == 1 && msis == 0);
    wr32(0x1020, 2);                            /* IE, IP not cleared: still high */
    TEST_ASSERT(d->lintr.asserted && gsi_ops == 1);
    wr32(0x1020, 3);                            /* IP cleared */
    TEST_ASSERT(!d->lintr.asserted && gsi_ops == 2);
    wr(0x1038, 8, (EVT + 16) | 8);
    cmd(CMD + 16, 23, 1, 0);
    wr32(0x20, 1);                              /* INTE off: IP set, line low */
    wr32(0x2000, 0);
    TEST_ASSERT(!d->lintr.asserted && (rd32(0x1020) & 1) == 1);
    wr32(0x20, 5);                              /* on again: high */
    TEST_ASSERT(d->lintr.asserted);
    wr32(0x1020, 0);                            /* IE off: low, IP kept */
    TEST_ASSERT(!d->lintr.asserted && (rd32(0x1020) & 1) == 1);
    wr32(0x1020, 2);
    TEST_ASSERT(d->lintr.asserted);
    wr32(0x20, 2);                              /* a reset lowers it */
    TEST_ASSERT(!d->lintr.asserted);
    unsigned long long c, e, i;
    xhci_counts(d, &c, &e, &i);
    TEST_ASSERT(c == 2 && e == 2 && i == 3);
}

/* The tablet on port 1: guest memory past the event ring holds the
 * device context base array, an input and an output context, EP0's and
 * EP1 IN's transfer rings and a data buffer. */
#define DCBAA (GPA + 0x2400)
#define ICTX  (GPA + 0x2800)
#define OCTX  (GPA + 0x3000)
#define EP0R  (GPA + 0x3400)
#define EP1R  (GPA + 0x3800)
#define BUF   (GPA + 0x3a00)

static uint32_t *g32(uint64_t gpa) { return (uint32_t *)(gmem + (gpa - GPA)); }
static uint8_t *g8(uint64_t gpa) { return gmem + (gpa - GPA); }

static unsigned evi, evc, ci, e0i;              /* event, command, EP0 ring positions */

/* Reset and run (start), with the positions back at each ring's start. */
static void restart(void)
{
    start();
    evi = 0;
    evc = 1;
    ci = 0;
    e0i = 0;
}

/* The next event, consumed as Linux does (ERDP past it); 0 when none. */
static int next_event(struct trb *out)
{
    struct trb *e = trb(EVT + 16 * evi);

    if ((e->c & 1) != evc)
        return 0;
    *out = *e;
    if (++evi == NEVT) {
        evi = 0;
        evc ^= 1;
    }
    wr(0x1038, 8, (EVT + 16 * evi) | 8);
    return 1;
}

/* Run a command (`ctl` its type and flags): its completion code, and
 * the slot its event names in *slot. */
static unsigned run_cmd(unsigned type, uint32_t ctl, uint64_t p, unsigned *slot)
{
    struct trb e;

    *trb(CMD + 16 * ci) = (struct trb){ .p = p, .c = type << 10 | ctl | 1 };
    wr32(0x2000, 0);
    if (!next_event(&e)) {
        TEST_ASSERT(0);
        return 0;
    }
    TEST_ASSERT(type_of(&e) == 33 && e.p == CMD + 16 * ci);
    ci++;
    if (slot != NULL)
        *slot = e.c >> 24;
    return e.s >> 24;
}

/* Queue a control transfer on EP0 (a data stage at BUF when len) and
 * ring slot 1's doorbell for it. The Setup TRB's address. */
static uint64_t control(uint8_t type, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    uint64_t at = EP0R + 16 * e0i;
    unsigned in = type & 0x80;

    *trb(EP0R + 16 * e0i++) = (struct trb){
        .p = type | req << 8 | (uint64_t)value << 16 | (uint64_t)index << 32 | (uint64_t)len << 48,
        .s = 8, .c = 2 << 10 | 1 << 6 | (len ? (in ? 3U : 2U) << 16 : 0) | 1 };
    if (len)
        *trb(EP0R + 16 * e0i++) = (struct trb){ .p = BUF, .s = len,
                                                .c = 3 << 10 | (in ? 1U << 16 : 0) | 1 << 2 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .c = 4 << 10 | (in && len ? 0 : 1U << 16) | 1 << 5 | 1 };
    wr32(0x2004, 1);
    return at;
}

/* A transfer event: its code, residual length, TRB, slot and DCI. */
static int xfer(struct trb *e, unsigned code, unsigned res, uint64_t at, unsigned dci)
{
    return next_event(e) && type_of(e) == 32 && e->s >> 24 == code && (e->s & 0xffffff) == res &&
           e->p == at && e->c >> 24 == 1 && ((e->c >> 16) & 0x1f) == dci;
}

static int pt_answer(void);

/* GET_DESCRIPTOR into BUF: an IN control transfer of wLength len that
 * returns n bytes (short when fewer), a lent device's answered by usbfs:
 * its events checked. */
static void get_desc(uint8_t type, uint16_t value, uint16_t len, unsigned n)
{
    struct trb e;
    uint64_t at;

    memset(g8(BUF), 0xee, 0x200);
    at = control(type, 6, value, 0, len);
    (void)pt_answer();
    if (n < len)
        TEST_ASSERT(xfer(&e, 13, len - n, at + 16, 1));     /* the Data TRB, short */
    TEST_ASSERT(xfer(&e, 1, 0, at + (len ? 32 : 16), 1));  /* the Status TRB */
    TEST_ASSERT(!next_event(&e));
}

/* The input context for Address Device: slot (root port `port`, high
 * speed) and EP0 (64 bytes, its ring at EP0R) added. */
static void address_ctx(unsigned add, unsigned port)
{
    memset(g8(ICTX), 0, 33 * 32);
    g32(ICTX)[1] = add;
    g32(ICTX + 32)[0] = 1U << 27 | 3U << 20;
    g32(ICTX + 32)[1] = port << 16;
    g32(ICTX + 64)[1] = 64U << 16 | 4U << 3 | 3U << 1;
    g32(ICTX + 64)[2] = (uint32_t)EP0R | 1;
    g32(ICTX + 64)[3] = (uint32_t)(EP0R >> 32);
}

/* The input context for Configure Endpoint: `add` and `drop` flags, the
 * slot's Context Entries, EP1 IN (DCI 3: interrupt, 8 bytes, ring EP1R). */
static void ep1_ctx(unsigned add, unsigned drop, unsigned entries)
{
    memset(g8(ICTX), 0, 33 * 32);
    g32(ICTX)[0] = drop;
    g32(ICTX)[1] = add;
    g32(ICTX + 32)[0] = entries << 27 | 3U << 20;
    g32(ICTX + 32 * 4)[1] = 8U << 16 | 7U << 3 | 3U << 1;
    g32(ICTX + 32 * 4)[2] = (uint32_t)EP1R | 1;
}

/* Reset Endpoint and Set TR Dequeue past what EP0's ring holds, as
 * Linux does for a halted EP0. */
static void unhalt(void)
{
    TEST_ASSERT(run_cmd(14, 1U << 24 | 1U << 16, 0, NULL) == 1);
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, (EP0R + 16 * e0i) | 1, NULL) == 1);
}

static uint32_t slot_ctx3(void) { return g32(OCTX)[3]; }
static uint32_t ep_state(unsigned dci) { return g32(OCTX + 32 * dci)[0] & 7; }
static uint64_t ep_deq(unsigned dci)
{
    return (uint64_t)g32(OCTX + 32 * dci)[3] << 32 | g32(OCTX + 32 * dci)[2];
}

static struct usb_dev *tab;

static void attach(struct pci_vdev *d)
{
    struct usb_dev ss = { .speed = USB_SPEED_SUPER };

    tab = usb_tablet_new(-1);
    TEST_ASSERT(tab != NULL && tab->speed == USB_SPEED_HIGH);
    TEST_ASSERT(xhci_attach(d, 0, tab) == -EINVAL && xhci_attach(d, 5, tab) == -EINVAL);
    TEST_ASSERT(xhci_attach(d, 3, tab) == -EINVAL);     /* high speed on a USB 3 port */
    TEST_ASSERT(xhci_attach(d, 2, &ss) == -EINVAL);     /* SuperSpeed on a USB 2 one */
    TEST_ASSERT(xhci_attach(d, 1, tab) == 0 && xhci_attach(d, 1, tab) == -EBUSY);
    /* connected, high speed, not enabled: CCS, CSC, Polling, PP */
    TEST_ASSERT(rd32(0x420) == (0x20000U | 3U << 10 | 0x200 | 7U << 5 | 1));
}

/* Enumeration in Linux's order (hub_port_init, new scheme). */
static void enumerate(void)
{
    struct trb e;
    unsigned slot, ps = 3U << 10 | 0x200 | 1;   /* HS, PP, CCS */
    uint64_t at;

    restart();
    TEST_ASSERT(rd32(0x420) == (ps | 0x20000 | 7U << 5) && rd32(0x430) == 0x2a0);
    wr32(0x420, 0x200 | 0x20000);               /* CSC cleared */
    TEST_ASSERT(rd32(0x420) == (ps | 7U << 5) && !next_event(&e));
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    TEST_ASSERT(run_cmd(9, 0, 0, &slot) == 1 && slot == 1);             /* Enable Slot */
    address_ctx(3, 1);
    TEST_ASSERT(run_cmd(11, 1U << 24 | 1U << 9, ICTX, &slot) == 4 && slot == 1);   /* port off */
    /* port reset: enabled at once, U0, PRC, and a Port Status Change Event */
    wr32(0x24, 0x10);
    wr32(0x420, 0x200 | 0x10);
    TEST_ASSERT(rd32(0x420) == (ps | 2 | 0x200000));
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 1 && e.s >> 24 == 1);
    TEST_ASSERT(rd32(0x24) & 0x10);             /* PCD */
    wr32(0x420, 0x200 | 0x10);                  /* again with PRC still set: no second event */
    TEST_ASSERT(!next_event(&e));
    wr32(0x420, 0x200 | 0x200000);              /* PRC cleared */
    TEST_ASSERT(rd32(0x420) == (ps | 2));
    /* Address Device with BSR: Default, no address, EP0 running */
    TEST_ASSERT(run_cmd(11, 1U << 24 | 1U << 9, ICTX, NULL) == 1);
    TEST_ASSERT(slot_ctx3() == 1U << 27 && ep_state(1) == 1 && (g32(OCTX + 32)[1] >> 16) == 64);
    TEST_ASSERT(g32(OCTX)[1] == 1U << 16);      /* the slot context, copied */
    TEST_ASSERT(run_cmd(11, 1U << 24 | 1U << 9, ICTX, NULL) == 19);    /* BSR again */
    /* the 64-byte device descriptor read: 18 bytes, short */
    get_desc(0x80, 0x0100, 64, 18);
    TEST_ASSERT(g8(BUF)[0] == 18 && g8(BUF)[1] == 1 && g8(BUF)[7] == 64 &&
                g8(BUF)[8] == 0x5d && g8(BUF)[9] == 0xfb && g8(BUF)[18] == 0xee);
    /* second port reset; Reset Device in Default: Context State Error */
    wr32(0x420, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34);
    TEST_ASSERT(run_cmd(17, 1U << 24, 0, NULL) == 19);
    /* SET_ADDRESS: Addressed, address = slot ID; EP0 goes on from where
     * its ring is now, which Linux puts in the input context */
    g32(ICTX + 64)[2] = (uint32_t)(EP0R + 16 * e0i) | 1;
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    TEST_ASSERT(slot_ctx3() == (2U << 27 | 1));
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 19);   /* addressed once */
    get_desc(0x80, 0x0100, 18, 18);             /* exact: the Status TRB's event alone */
    get_desc(0x80, 0x0200, 9, 9);
    TEST_ASSERT(g8(BUF)[2] == 34 && g8(BUF)[4] == 1);
    get_desc(0x80, 0x0200, 255, 34);
    TEST_ASSERT(g8(BUF)[9 + 5] == 3 && g8(BUF)[18 + 1] == 0x21 && g8(BUF)[18 + 7] == 74 &&
                g8(BUF)[27 + 2] == 0x81 && g8(BUF)[27 + 3] == 3 && g8(BUF)[27 + 4] == 8);
    get_desc(0x80, 0x0300, 255, 4);
    TEST_ASSERT(g32(BUF)[0] == 0x04090304);
    get_desc(0x80, 0x0302, 255, 22);            /* "HID Tablet" */
    TEST_ASSERT(g8(BUF)[0] == 22 && g8(BUF)[1] == 3 && g8(BUF)[2] == 'H' && g8(BUF)[3] == 0 &&
                g8(BUF)[20] == 't');
    get_desc(0x80, 0x0301, 2, 2);               /* a string's length first, as Linux reads */
    TEST_ASSERT(g8(BUF)[0] == 18 && g8(BUF)[2] == 0xee);
    /* no device qualifier: a stall on the Setup TRB halts EP0, in its
     * context before the event; its doorbell then runs nothing */
    at = control(0x80, 6, 0x0600, 0, 10);
    TEST_ASSERT(xfer(&e, 6, 0, at, 1) && ep_state(1) == 2 && ep_deq(1) == (at | 1) &&
                ep0_at_msi == 2);               /* halted before the event's interrupt */
    control(0x80, 6, 0x0100, 0, 18);
    TEST_ASSERT(!next_event(&e));
    /* Reset Endpoint then Set TR Dequeue past both TDs, as Linux does */
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, (EP0R + 16 * e0i) | 1, NULL) == 19);  /* halted */
    TEST_ASSERT(run_cmd(14, 1U << 24 | 1U << 16, 0, NULL) == 1 && ep_state(1) == 3);
    TEST_ASSERT(run_cmd(14, 1U << 24 | 1U << 16, 0, NULL) == 19);
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, EP0R + 16 * e0i, NULL) == 1 &&
                ep_deq(1) == EP0R + 16 * e0i);  /* its cycle state as given: 0 */
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, (EP0R + 16 * e0i) | 1, NULL) == 1 &&
                ep_deq(1) == ((EP0R + 16 * e0i) | 1) && ep_state(1) == 3);
    TEST_ASSERT(run_cmd(16, 1U << 24, EP0R | 1, NULL) == 5);   /* DCI 0 */
    /* SET_CONFIGURATION 1, GET_CONFIGURATION */
    at = control(0x00, 9, 1, 0, 0);
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && ep_state(1) == 1);
    at = control(0x80, 8, 0, 0, 1);
    TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && g8(BUF)[0] == 1);
    /* Configure Endpoint: EP1 IN (DCI 3), interrupt, 8 bytes */
    ep1_ctx(1 | 1U << 3, 0, 3);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1);
    TEST_ASSERT(slot_ctx3() == (3U << 27 | 1) && ep_state(3) == 1 && g32(OCTX)[0] >> 27 == 3 &&
                g32(OCTX + 96)[1] == (8U << 16 | 7U << 3 | 3U << 1) && ep_deq(3) == (EP1R | 1));
    /* the report descriptor, SET_IDLE, GET_REPORT */
    get_desc(0x81, 0x2200, 256, 74);
    TEST_ASSERT(g8(BUF)[0] == 0x05 && g8(BUF)[1] == 0x01 && g8(BUF)[3] == 0x02 &&
                g8(BUF)[72] == 0xc0 && g8(BUF)[73] == 0xc0);
    at = control(0x21, 0x0a, 0, 0, 0);
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1));
    memset(g8(BUF), 0xee, 8);
    at = control(0xa1, 1, 0x0100, 0, 6);
    TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && g8(BUF)[0] == 0 && g8(BUF)[5] == 0);
    /* EP1 IN: nothing to report, the TRB waits (no event); Stop Endpoint
     * leaves the dequeue pointer on it, which Linux reads */
    *trb(EP1R) = (struct trb){ .p = BUF + 0x100, .s = 8, .c = 1 << 10 | 1 << 5 | 1 << 2 | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(!next_event(&e) && ep_state(3) == 1);
    TEST_ASSERT(run_cmd(15, 1U << 24 | 3U << 16, 0, NULL) == 1 && ep_state(3) == 3 &&
                ep_deq(3) == (EP1R | 1));
    TEST_ASSERT(run_cmd(15, 1U << 24 | 3U << 16, 0, NULL) == 19);
    /* the guest cancels it to a No-op with IOC: its event on the next doorbell */
    trb(EP1R)->c = 8 << 10 | 1 << 5 | 1;
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 1, 0, EP1R, 3) && ep_state(3) == 1 && ep_deq(3) == ((EP1R + 16) | 1));
    /* doorbells for a disabled endpoint, a slot not enabled, DCI 0, 32 and 255: nothing */
    wr32(0x2004, 5);
    wr32(0x2008, 1);
    wr32(0x2004, 0);
    wr32(0x2004, 32);
    wr32(0x2004, 255);
    TEST_ASSERT(!next_event(&e));
    /* a TD that does not start with a Setup TRB: TRB Error, halted */
    at = EP0R + 16 * e0i;
    *trb(EP0R + 16 * e0i++) = (struct trb){ .c = 4 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 5, 0, at, 1) && ep_state(1) == 2);
    unhalt();
    /* a Setup TRB without IDT; a Data TRB another Setup follows: TRB Error */
    const uint64_t devdesc18 = 0x0012000001000680ULL;   /* GET_DESCRIPTOR device, 18 */
    at = EP0R + 16 * e0i;
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = devdesc18, .s = 8, .c = 2 << 10 | 3U << 16 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 5, 0, at, 1) && ep_state(1) == 2);
    unhalt();
    at = EP0R + 16 * e0i;
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = devdesc18, .s = 8, .c = 2 << 10 | 1 << 6 | 3U << 16 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = BUF, .s = 18, .c = 3 << 10 | 1U << 16 | 1 << 2 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = devdesc18, .s = 8, .c = 2 << 10 | 1 << 6 | 3U << 16 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 5, 0, at, 1) && ep_state(1) == 2);
    unhalt();
    /* a Data TRB longer than wLength: the device sees wLength (2), the
     * rest is short */
    memset(g8(BUF), 0xee, 64);
    at = EP0R + 16 * e0i;
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = 0x0002000001000680ULL, .s = 8,
                                            .c = 2 << 10 | 1 << 6 | 3U << 16 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = BUF, .s = 64, .c = 3 << 10 | 1U << 16 | 1 << 2 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .c = 4 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 13, 62, at + 16, 1) && xfer(&e, 1, 0, at + 32, 1) &&
                g8(BUF)[0] == 18 && g8(BUF)[2] == 0xee);
    /* an OUT Data TRB moves all it holds, whatever the device takes: no
     * short packet (SET_IDLE with two bytes it ignores) */
    at = control(0x21, 0x0a, 0, 0, 2);
    TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && !next_event(&e));
    /* a Status TRB without IOC: done, no event */
    *trb(EP0R + 16 * e0i++) = (struct trb){ .p = 0x0a21, .s = 8, .c = 2 << 10 | 1 << 6 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .c = 4 << 10 | 1U << 16 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(!next_event(&e) && ep_deq(1) == ((EP0R + 16 * e0i) | 1));
    /* Evaluate Context: EP0's max packet size */
    g32(ICTX)[1] = 2;
    g32(ICTX + 64)[1] = 8U << 16;
    TEST_ASSERT(run_cmd(13, 1U << 24, ICTX, NULL) == 1 && g32(OCTX + 32)[1] >> 16 == 8);
    /* deconfigure: EP1 IN off, Addressed */
    TEST_ASSERT(run_cmd(12, 1U << 24 | 1U << 9, 0, NULL) == 1 &&
                slot_ctx3() == (2U << 27 | 1) && ep_state(3) == 0);
    /* EP1 IN added again, then dropped: Configured, then Addressed */
    ep1_ctx(1 | 1U << 3, 0, 3);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1 && slot_ctx3() == (3U << 27 | 1));
    ep1_ctx(1, 1U << 3, 1);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1 && slot_ctx3() == (2U << 27 | 1) &&
                ep_state(3) == 0 && g32(OCTX)[0] >> 27 == 1);
    /* Reset Device: Default, no address */
    TEST_ASSERT(run_cmd(17, 1U << 24, 0, NULL) == 1 && slot_ctx3() == 1U << 27);
    /* Disable Slot: its context says so; the slot takes no more commands */
    TEST_ASSERT(run_cmd(10, 1U << 24, 0, NULL) == 1 && slot_ctx3() == 0);
    TEST_ASSERT(run_cmd(17, 1U << 24, 0, NULL) == 11 && run_cmd(15, 1U << 24 | 1U << 16, 0, NULL) == 11);
    TEST_ASSERT(run_cmd(10, 9U << 24, 0, NULL) == 11);  /* past MaxSlots */
    TEST_ASSERT(e0i <= (EP1R - EP0R) / 16);     /* EP0's TRBs stayed in its ring */
}

/* The commands' other refusals; a context outside guest memory. */
static void slot_errors(void)
{
    struct trb e;
    unsigned slot;

    restart();
    wr32(0x420, 0x200 | 0x10);                  /* port 1 reset */
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34);
    wr32(0x420, 0x200 | 0x200000);
    wr32(0x58, 1);                              /* MaxSlotsEn 1 */
    TEST_ASSERT(run_cmd(9, 0, 0, &slot) == 1 && slot == 1);
    TEST_ASSERT(run_cmd(9, 0, 0, &slot) == 9 && slot == 0);
    TEST_ASSERT(run_cmd(13, 1U << 24, ICTX, NULL) == 19);   /* not addressed */
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 19);
    TEST_ASSERT(run_cmd(17, 1U << 24, 0, NULL) == 19);
    TEST_ASSERT(run_cmd(14, 1U << 24 | 1U << 16, 0, NULL) == 19);  /* EP0 disabled */
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    address_ctx(1, 1);                          /* no EP0 context */
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 17);
    address_ctx(3, 2);                          /* port 2: no device */
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 4);
    address_ctx(3, 1);
    wr32(0x420, 0x200 | 2);                     /* PED written: the port is disabled */
    TEST_ASSERT((rd32(0x420) & 2) == 0 && run_cmd(11, 1U << 24, ICTX, NULL) == 4);
    wr32(0x420, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && (rd32(0x420) & 2) == 2);
    /* LWS: the link goes to the state written (U3), not without it */
    wr32(0x420, 0x200 | 5U << 5);
    TEST_ASSERT((rd32(0x420) & 0x1e0) == 0);
    wr32(0x420, 0x200 | 0x10000 | 3U << 5);
    TEST_ASSERT((rd32(0x420) & 0x1e0) == 3U << 5);
    wr32(0x420, 0x200 | 0x10000);
    /* an output context past guest memory: a host system error, no event */
    *(uint64_t *)g8(DCBAA + 8) = GPA + sizeof(gmem) - 0x200;  /* 1 KB from it runs out */
    *trb(CMD + 16 * ci) = (struct trb){ .p = ICTX, .c = 11 << 10 | 1U << 24 | 1 };
    wr32(0x2000, 0);
    TEST_ASSERT(!next_event(&e) && (rd32(0x24) & 5) == 5);
}

/* The tablet's requests Linux does not make in enumerate(). */
static void tablet(void)
{
    static const uint8_t refused[][8] = {
        { 0x00, 9, 2, 0 },                      /* SET_CONFIGURATION 2: no such */
        { 0x01, 11, 1, 0 },                     /* SET_INTERFACE, alternate 1 */
        { 0x80, 6, 4, 3 },                      /* string 4 */
        { 0x81, 6, 0, 0x23 },                   /* a HID physical descriptor */
        { 0x40, 1 },                            /* a vendor request */
    };
    static const uint8_t set_proto[8] = { 0x21, 0x0b, 0 }, get_proto[8] = { 0xa1, 3 },
        set_idle[8] = { 0x21, 0x0a, 0, 4 }, get_idle[8] = { 0xa1, 2 },
        get_status[8] = { 0x80, 0 }, get_if[8] = { 0x81, 10 }, set_report[8] = { 0x21, 9 },
        clear_feat[8] = { 0x02, 1 }, hid_desc[8] = { 0x81, 6, 0, 0x21 };
    uint8_t b[16];

    for (unsigned k = 0; k < sizeof(refused) / sizeof(refused[0]); k++)
        TEST_ASSERT(tab->ops->request(tab, refused[k], b, 8) == -1);
    TEST_ASSERT(tab->ops->data(tab, 0x02, b, 8) == -EPIPE && tab->ops->data(tab, 0x81, b, 8) == -EAGAIN);
    memset(b, 0xee, sizeof(b));
    TEST_ASSERT(tab->ops->request(tab, get_proto, b, 1) == 1 && b[0] == 1);    /* report protocol */
    TEST_ASSERT(tab->ops->request(tab, set_proto, b, 0) == 0 &&
                tab->ops->request(tab, get_proto, b, 1) == 1 && b[0] == 0);
    TEST_ASSERT(tab->ops->request(tab, set_idle, b, 0) == 0 &&
                tab->ops->request(tab, get_idle, b, 1) == 1 && b[0] == 4);
    TEST_ASSERT(tab->ops->request(tab, get_status, b, 8) == 2 && b[0] == 0 && b[1] == 0);
    b[0] = 0xee;
    TEST_ASSERT(tab->ops->request(tab, get_if, b, 8) == 1 && b[0] == 0);
    TEST_ASSERT(tab->ops->request(tab, set_report, b, 3) == 3);
    TEST_ASSERT(tab->ops->request(tab, clear_feat, b, 0) == 0);
    TEST_ASSERT(tab->ops->request(tab, hid_desc, b, 16) == 9 && b[0] == 9 && b[1] == 0x21 && b[7] == 74);
}

/* A device whose answers the test sets, on SuperSpeed port 3: the
 * Normal TRB paths, OUT endpoints, immediate data, malformed TDs. */
#define EP2R  (GPA + 0x3900)
#define OCTX2 (GPA + 0x4000)                    /* a second slot's */
#define EP1R2 (GPA + 0x4400)

struct stub {
    struct usb_dev u;
    int ret;                    /* what request and data return */
    int ep, len;                /* the last call's */
    uint8_t got[8];             /* the first bytes it was given */
};
static struct stub stub;

static int stub_request(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len)
{
    (void)u; (void)setup;
    stub.ep = 0;
    stub.len = len;
    memcpy(stub.got, data, len < 8 ? (size_t)len : 8);
    return stub.ret;
}

static int stub_data(struct usb_dev *u, int ep, uint8_t *buf, int len)
{
    (void)u;
    stub.ep = ep;
    stub.len = len;
    if (ep & 0x80)
        memset(buf, 0xab, stub.ret > 0 ? (size_t)stub.ret : 0);
    else
        memcpy(stub.got, buf, len < 8 ? (size_t)len : 8);
    return stub.ret;
}

static const struct usb_dev_ops stub_ops = { .request = stub_request, .data = stub_data };

/* Reset Endpoint dci of slot 1, then Set TR Dequeue to `to`. */
static void unhalt_ep(unsigned dci, uint64_t to)
{
    TEST_ASSERT(run_cmd(14, 1U << 24 | dci << 16, 0, NULL) == 1);
    TEST_ASSERT(run_cmd(16, 1U << 24 | dci << 16, to | 1, NULL) == 1);
}

static void stub_device(struct pci_vdev *d)
{
    struct trb e;
    uint64_t at;

    stub.u = (struct usb_dev){ .ops = &stub_ops, .speed = USB_SPEED_SUPER };
    TEST_ASSERT(xhci_attach(d, 3, &stub.u) == 0);
    restart();
    wr32(0x440, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 3);
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    TEST_ASSERT(run_cmd(9, 0, 0, NULL) == 1);
    address_ctx(3, 3);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    /* EP1 IN (DCI 3) and EP2 OUT (DCI 4), four Context Entries */
    ep1_ctx(1 | 1U << 3 | 1U << 4, 0, 4);
    g32(ICTX + 32 * 5)[1] = 8U << 16 | 3U << 3 | 3U << 1;
    g32(ICTX + 32 * 5)[2] = (uint32_t)EP2R | 1;
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1 && ep_state(4) == 1);
    /* IN: all 8 bytes (IOC: Success), 3 of 8 (ISP: Short Packet, 5
     * left), 3 of 8 without ISP or IOC (no event); each moves on */
    stub.ret = 8;
    memset(g8(BUF), 0, 16);
    *trb(EP1R) = (struct trb){ .p = BUF, .s = 8, .c = 1 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 1, 0, EP1R, 3) && stub.ep == 0x81 && stub.len == 8 &&
                g8(BUF)[7] == 0xab && g8(BUF)[8] == 0 && ep_deq(3) == ((EP1R + 16) | 1));
    stub.ret = 3;
    *trb(EP1R + 16) = (struct trb){ .p = BUF, .s = 8, .c = 1 << 10 | 1 << 2 | 1 };
    *trb(EP1R + 32) = (struct trb){ .p = BUF, .s = 8, .c = 1 << 10 | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 5, EP1R + 16, 3) && !next_event(&e) && ep_deq(3) == ((EP1R + 48) | 1));
    /* OUT with immediate data: the device gets the TRB's own bytes */
    stub.ret = 2;
    *trb(EP2R) = (struct trb){ .p = 0x1234, .s = 2, .c = 1 << 10 | 1 << 6 | 1 << 5 | 1 };
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 1, 0, EP2R, 4) && stub.ep == 0x02 && stub.len == 2 &&
                stub.got[0] == 0x34 && stub.got[1] == 0x12);
    /* immediate data past 8 bytes, or IN; a TD with a TRB not Normal: TRB Error */
    *trb(EP2R + 16) = (struct trb){ .p = 0, .s = 9, .c = 1 << 10 | 1 << 6 | 1 << 5 | 1 };
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 5, 0, EP2R + 16, 4) && ep_state(4) == 2);
    unhalt_ep(4, EP2R + 32);
    *trb(EP1R + 48) = (struct trb){ .p = 0, .s = 8, .c = 1 << 10 | 1 << 6 | 1 << 5 | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 5, 0, EP1R + 48, 3) && ep_state(3) == 2);
    unhalt_ep(3, EP1R + 64);
    *trb(EP1R + 64) = (struct trb){ .p = BUF, .s = 8, .c = 1 << 10 | 1 << 4 | 1 << 5 | 1 };
    *trb(EP1R + 80) = (struct trb){ .s = 8, .c = 2 << 10 | 1 << 6 | 1 };    /* chained to a Setup TRB */
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 5, 0, EP1R + 64, 3) && ep_state(3) == 2);
    unhalt_ep(3, EP1R + 96);
    /* the device stalls: Stall Error, halted */
    stub.ret = -EPIPE;
    *trb(EP1R + 96) = (struct trb){ .p = BUF, .s = 8, .c = 1 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 6, 0, EP1R + 96, 3) && ep_state(3) == 2);
    /* EP0: an OUT data stage with immediate data (as Linux sends a short
     * SET_REPORT); a Setup TRB of another length; a chained Data TRB */
    stub.ret = 2;
    at = EP0R;
    *trb(EP0R) = (struct trb){ .p = 0x0002000002000921ULL, .s = 8, .c = 2 << 10 | 1 << 6 | 2U << 16 | 1 };
    *trb(EP0R + 16) = (struct trb){ .p = 0x5678, .s = 2, .c = 3 << 10 | 1 << 6 | 1 };
    *trb(EP0R + 32) = (struct trb){ .c = 4 << 10 | 1U << 16 | 1 << 5 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && stub.len == 2 && stub.got[0] == 0x78 &&
                stub.got[1] == 0x56);
    *trb(EP0R + 48) = (struct trb){ .p = 0x0a21, .s = 7, .c = 2 << 10 | 1 << 6 | 1 };
    *trb(EP0R + 64) = (struct trb){ .c = 4 << 10 | 1U << 16 | 1 << 5 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 5, 0, EP0R + 48, 1) && ep_state(1) == 2);
    unhalt_ep(1, EP0R + 80);
    *trb(EP0R + 80) = (struct trb){ .p = 0x0012000001000680ULL, .s = 8,
                                    .c = 2 << 10 | 1 << 6 | 3U << 16 | 1 };
    *trb(EP0R + 96) = (struct trb){ .p = BUF, .s = 18, .c = 3 << 10 | 1 << 4 | 1U << 16 | 1 };
    *trb(EP0R + 112) = (struct trb){ .c = 4 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 5, 0, EP0R + 80, 1) && ep_state(1) == 2);
    /* Reset Device: EP0 alone, so one Context Entry */
    TEST_ASSERT(g32(OCTX)[0] >> 27 == 4);
    TEST_ASSERT(run_cmd(17, 1U << 24, 0, NULL) == 1 && g32(OCTX)[0] >> 27 == 1 && ep_state(4) == 0);
}

/* The kernel's uevents, as the lent devices hear them: one netlink
 * socket (here one end of a socketpair; the test writes to the other),
 * on the DM's loop; and the usbfs node a uevent's DEVNAME names (here a
 * temporary file: open() of /dev/<nl_node> opens nl_file). */
static int nl_nsock, nl_fd = -1, nl_w = -1, nl_bound, nl_nadd, nl_on = -1, nl_nopen;
static int nl_fail;                             /* set: no socket to be had */
static void (*nl_cb)(void *);
static void *nl_arg;
static char nl_node[32], nl_file[32];

int socket(int domain, int type, int protocol)
{
    int sv[2];

    if (nl_fail || domain != AF_NETLINK || protocol != NETLINK_KOBJECT_UEVENT ||
        socketpair(AF_UNIX, SOCK_DGRAM | (type & (SOCK_NONBLOCK | SOCK_CLOEXEC)), 0, sv) != 0) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    nl_nsock++;
    nl_fd = sv[0];
    nl_w = sv[1];
    return sv[0];
}

/* the kernel's uevents are multicast group 1 */
int bind(int fd, const struct sockaddr *a, socklen_t len)
{
    const struct sockaddr_nl *n = (const struct sockaddr_nl *)a;

    if (fd != nl_fd || len < sizeof(*n) || n->nl_family != AF_NETLINK || !(n->nl_groups & 1)) {
        errno = EINVAL;
        return -1;
    }
    nl_bound = 1;
    return 0;
}

/* sysfs files, as a lent port path reads them: the root hubs' speeds
 * (bus 1 high speed, 2 and 3 SuperSpeed), and port 2-3.4's device, on
 * node 002/004, its serial pt_serial (NULL: none); port 2-2 is empty.
 * Ports 2-4 (SuperSpeed) and 1-3 (high speed) as a device lent by node
 * that comes back there reads them: its speed and serial. An open of one
 * is a pipe holding its value; of any other, ENOENT. */
static const char *const sysfs[][2] = {
    { "/sys/bus/usb/devices/usb1/speed", "480\n" },
    { "/sys/bus/usb/devices/usb2/speed", "5000\n" },
    { "/sys/bus/usb/devices/usb3/speed", "10000\n" },
    { "/sys/bus/usb/devices/2-3.4/busnum", "2\n" },
    { "/sys/bus/usb/devices/2-3.4/devnum", "4\n" },
    { "/sys/bus/usb/devices/2-3.4/serial", NULL },
    { "/sys/bus/usb/devices/2-4/speed", "5000\n" },
    { "/sys/bus/usb/devices/2-4/serial", NULL },
    { "/sys/bus/usb/devices/1-3/speed", "480\n" },
    { "/sys/bus/usb/devices/1-3/serial", NULL },
};
static const char *pt_serial;
static int pt_serial34_gone;                    /* set: 2-3.4's device unplugged, its serial file gone */
static int sys_nopen, sys_heard = -1;           /* nl_nsock when a busnum was last opened */

static int sys_open(const char *path)
{
    int p[2];

    sys_nopen++;
    if (strstr(path, "/busnum") != NULL)
        sys_heard = nl_nsock;
    for (unsigned k = 0; k < sizeof(sysfs) / sizeof(sysfs[0]); k++) {
        const char *v = sysfs[k][1] != NULL ? sysfs[k][1] :
                        pt_serial34_gone && strstr(path, "/2-3.4/") != NULL ? NULL : pt_serial;
        size_t n;

        if (strcmp(path, sysfs[k][0]) != 0 || v == NULL)
            continue;
        n = strlen(v);
        if (pipe(p) != 0)
            return -1;
        if (write(p[1], v, n) != (ssize_t)n) {
            close(p[0]);
            p[0] = -1;
        }
        close(p[1]);
        return p[0];
    }
    errno = ENOENT;
    return -1;
}

int open(const char *path, int flags, ...)
{
    mode_t mode = 0;

    if (flags & O_CREAT) {
        va_list ap;

        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (strncmp(path, "/sys/", 5) == 0)
        return sys_open(path);
    if (strncmp(path, "/dev/", 5) == 0) {
        nl_nopen++;
        if (strcmp(path + 5, nl_node) != 0) {
            errno = ENOENT;
            return -1;
        }
        path = nl_file;
    }
    return openat(AT_FDCWD, path, flags, mode);
}

/* sysfs: the lent device's /sys/dev/char/MAJ:MIN link (a temporary file
 * is 0:0), to its port's directory: pt_port the path under the root hub,
 * "" by default -- no port name, so the same file lends again and again */
static char pt_port[32] = "";

ssize_t readlink(const char *restrict path, char *restrict buf, size_t len)
{
    char l[128];
    int n = snprintf(l, sizeof(l), "../../devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/%s",
                     pt_port);

    if (strcmp(path, "/sys/dev/char/0:0") != 0) {
        errno = ENOENT;
        return -1;
    }
    n = (size_t)n < len ? n : (int)len;
    memcpy(buf, l, (size_t)n);                  /* no NUL, as readlink */
    return n;
}

/* The DM's loop as dm.c's serve() runs it, for loop_pass(): every
 * source added but the uevent socket (which the cases drive). One added
 * on an fd retires the one closed there (fd -1; kept, as the DM keeps
 * what its sources point to). */
static struct {
    int fd, on;
    short events;
    void (*cb)(void *);
    void *arg;
} src[256];
static int nsrc;

static void src_add(int fd, short events, void (*cb)(void *), void *arg)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            src[i].fd = -1;
    if (nsrc == 256) {
        TEST_ASSERT(0);
        return;
    }
    src[nsrc].fd = fd;
    src[nsrc].on = 0;
    src[nsrc].events = events;
    src[nsrc].cb = cb;
    src[nsrc++].arg = arg;
}

/* The DM's loop, as the tablet sees it: the fd it watches. */
static void (*fd_cb)(void *);
static void *fd_arg;
static int fd_watched = -1, fd_on = -1;

int dm_add_fd(int fd, void (*cb)(void *arg), void *arg)
{
    if (fd == nl_fd) {
        nl_nadd++;
        nl_cb = cb;
        nl_arg = arg;
        return 0;
    }
    src_add(fd, POLLIN, cb, arg);
    fd_watched = fd;
    fd_cb = cb;
    fd_arg = arg;
    return 0;
}

/* and as the lent USB device sees it: its usbfs file, for POLLOUT */
static void (*pt_cb)(void *);
static void *pt_arg;
static int pt_watched = -1, pt_on = -1;
static short pt_events;
static int pt_nadd;

int dm_add_fd_ev(int fd, short events, void (*cb)(void *arg), void *arg)
{
    pt_nadd++;
    src_add(fd, events, cb, arg);
    pt_watched = fd;
    pt_events = events;
    pt_cb = cb;
    pt_arg = arg;
    return 0;
}

static unsigned long long pt_fd_off;           /* a bit per fd the loop was told to stop watching */

void dm_enable_fd(int fd, int on)
{
    if (fd >= 0 && fd < 64)
        pt_fd_off = on ? pt_fd_off & ~(1ULL << fd) : pt_fd_off | 1ULL << fd;
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            src[i].on = on;
    if (fd == nl_fd)
        nl_on = on;
    if (fd == fd_watched)
        fd_on = on;
    if (fd == pt_watched)
        pt_on = on;
}

static int evw;                                 /* the evdev's write end, here a pipe's */

static void ev(int type, int code, int value)
{
    struct input_event e = { .type = (uint16_t)type, .code = (uint16_t)code, .value = value };

    TEST_ASSERT(write(evw, &e, sizeof(e)) == (ssize_t)sizeof(e));
}

/* Queue a Normal TRB for 8 bytes at BUF on EP1 IN (DCI 3), ring its doorbell. */
static void intr_in(uint64_t at)
{
    memset(g8(BUF), 0xee, 8);
    *trb(at) = (struct trb){ .p = BUF, .s = 8, .c = 1 << 10 | 1 << 5 | 1 << 2 | 1 };
    wr32(0x2004, 3);
}

static int report_is(unsigned b, unsigned x, unsigned y, int w)
{
    const uint8_t *r = g8(BUF);

    return r[0] == b && (unsigned)(r[1] | r[2] << 8) == x && (unsigned)(r[3] | r[4] << 8) == y &&
           (int8_t)r[5] == w &&
           r[6] == 0xee;
}

/* The tablet of an evdev (a pipe: no absinfo, so X and Y are taken as
 * 0..0x7fff) on port 2: its events become reports, which complete the
 * interrupt transfers the guest queued, or wait for the next one. */
static void evdev_tablet(struct pci_vdev *d)
{
    struct trb e;
    struct usb_dev *t;
    int p[2];
    uint8_t b[8];
    static const uint8_t get_report[8] = { 0xa1, 1, 0, 1, 0, 0, 6, 0 };

    TEST_ASSERT(pipe(p) == 0 && fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
    evw = p[1];
    t = usb_tablet_new(p[0]);
    TEST_ASSERT(t != NULL && fd_watched == p[0] && fd_on == 1 && fd_arg != NULL);
    TEST_ASSERT(xhci_attach(d, 2, t) == 0 && t->wake != NULL);
    restart();
    wr32(0x430, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 2);
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    TEST_ASSERT(run_cmd(9, 0, 0, NULL) == 1);
    address_ctx(3, 2);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    ep1_ctx(1 | 1U << 3, 0, 3);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1);
    /* slot 2: the stub on port 3, its EP1 IN transfer NAKed, then with
     * data -- which only its own doorbell or wake may take */
    wr32(0x440, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 3);
    *(uint64_t *)g8(DCBAA + 16) = OCTX2;
    TEST_ASSERT(run_cmd(9, 0, 0, NULL) == 1);
    address_ctx(3, 3);
    TEST_ASSERT(run_cmd(11, 2U << 24, ICTX, NULL) == 1);
    ep1_ctx(1 | 1U << 3, 0, 3);
    g32(ICTX + 32 * 4)[2] = (uint32_t)EP1R2 | 1;
    TEST_ASSERT(run_cmd(12, 2U << 24, ICTX, NULL) == 1);
    *trb(EP1R2) = (struct trb){ .p = BUF + 0x100, .s = 8, .c = 1 << 10 | 1 << 5 | 1 };
    stub.ret = -EAGAIN;
    wr32(0x2008, 3);
    TEST_ASSERT(!next_event(&e));
    stub.ret = 8;
    /* a transfer waits; X, Y (past the range: the maximum), the right
     * button, SYN_REPORT: it completes, 6 of 8 bytes */
    intr_in(EP1R);
    TEST_ASSERT(!next_event(&e));
    ev(EV_ABS, ABS_X, 0x1234);
    ev(EV_ABS, ABS_Y, 0x9000);
    ev(EV_KEY, BTN_RIGHT, 1);
    TEST_ASSERT((fd_cb(fd_arg), !next_event(&e)));      /* no SYN_REPORT yet */
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R, 3) && report_is(2, 0x1234, 0x7fff, 0));
    TEST_ASSERT(!next_event(&e));               /* slot 2's still waits: not the tablet */
    /* with no transfer queued the report waits for one; the wheel goes
     * out 127 at a time; nothing more, the next transfer waits */
    ev(EV_KEY, BTN_RIGHT, 0);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_KEY, BTN_MIDDLE, 1);
    ev(EV_REL, REL_WHEEL, 200);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(!next_event(&e));
    intr_in(EP1R + 16);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 16, 3) && report_is(5, 0x1234, 0x7fff, 127));
    intr_in(EP1R + 32);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 32, 3) && report_is(5, 0x1234, 0x7fff, 73));
    intr_in(EP1R + 48);
    TEST_ASSERT(!next_event(&e));
    /* GET_REPORT: the state last sent, its wheel 0 */
    TEST_ASSERT(t->ops->request(t, get_report, b, 6) == 6 && b[0] == 5 && b[5] == 0);
    /* frames that change nothing it reports (the same state, events it
     * does not use, a value below the range: 0 as before) make none */
    ev(EV_SYN, SYN_REPORT, 0);
    ev(EV_KEY, KEY_A, 1);
    ev(EV_REL, REL_X, 3);
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(!next_event(&e));
    ev(EV_ABS, ABS_X, -5);
    ev(EV_REL, REL_WHEEL, -1);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 48, 3) && report_is(5, 0, 0x7fff, -1));
    /* the wheel alone, down 200: -127, then -73 */
    ev(EV_REL, REL_WHEEL, -200);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(!next_event(&e));               /* no transfer queued: held */
    intr_in(EP1R + 64);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 64, 3) && report_is(5, 0, 0x7fff, -127));
    intr_in(EP1R + 80);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 80, 3) && report_is(5, 0, 0x7fff, -73));
    /* a stopped endpoint is not woken: its doorbell restarts it */
    intr_in(EP1R + 96);
    TEST_ASSERT(run_cmd(15, 1U << 24 | 3U << 16, 0, NULL) == 1);
    ev(EV_KEY, BTN_MIDDLE, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(!next_event(&e) && ep_state(3) == 3);
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 96, 3) && report_is(1, 0, 0x7fff, 0));
    /* nor is any while the controller is halted: its context untouched
     * (the scribbled dequeue pointer stays), run again its doorbell works */
    intr_in(EP1R + 112);
    TEST_ASSERT(!next_event(&e));
    wr32(0x20, 4);
    g32(OCTX + 32 * 3)[2] = 0;
    ev(EV_KEY, BTN_LEFT, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(!next_event(&e) && g32(OCTX + 32 * 3)[2] == 0);
    wr32(0x20, 1 | 4);
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 2, EP1R + 112, 3) && report_is(0, 0, 0x7fff, 0));
    /* the evdev goes away: no longer watched */
    close(evw);
    fd_cb(fd_arg);
    TEST_ASSERT(fd_on == 0);
    close(p[0]);
}

/* The evdev's ioctls, for the tablet of ev_fd: its ABS_X and ABS_Y
 * info, and its keys' state. Any other fd has none (a pipe). */
static int ev_fd = -1;
static struct input_absinfo ev_abs[2];
static uint8_t ev_keys[KEY_MAX / 8 + 1];

/* A usbfs file, for the lent device: its descriptors in a temporary file
 * (what usbfs read() gives), the rest here, keyed on that file's inode;
 * a second device's file (pt_ino2) shares all but its unplug (pt_gone2). */
static ino_t pt_ino, pt_ino2;
static ino_t pt_at;                             /* the file of the last usbfs call */
static int pt_speed = 5, pt_cfg = 1, pt_submit_err, pt_gone, pt_gone2;
static unsigned pt_claim_err;                   /* a bit per interface whose claim usbfs refuses */
static int pt_ctrl_ret, pt_nctrl, pt_nsubmit, pt_nioctl;
static unsigned pt_claimed, pt_nclaim, pt_halt;
static struct usbdevfs_ctrltransfer pt_ctrl;
static struct usbdevfs_setinterface pt_si;
static struct usbdevfs_urb *pt_flying[4], *pt_done[4];
static int pt_nfly, pt_ndone;
/* the file (fd) each URB was submitted on, which alone reaps it */
static int pt_fly_fd[4], pt_done_fd[4], pt_fd_at = -1;
/* pt_nctrl counts control requests the device saw, as USBDEVFS_CONTROL
 * or as a control URB; pt_nsync the former (but the lend's
 * GET_CONFIGURATION). pt_bad_urb: control URBs usbfs refuses
 * (proc_do_submiturb) or must not get (usbcore keeps state for them).
 * pt_sync_log: SETINTERFACE (interface << 8 | altsetting) and CLEAR_HALT
 * (0x10000 | endpoint), in order. pt_discard_n: bytes a URB discarded
 * had moved, which usbfs hands over with its -ENOENT. pt_discard_late:
 * a discarded URB stays in flight (pt_unlinked) through the next reap of
 * its file and lands at the one after -- usbfs completes it once its
 * endpoint stops, a while after the call. */
static int pt_nsync, pt_bad_urb, pt_nsync_log, pt_discard_n, pt_discard_late, pt_nunlinked, pt_unlink_ripe;
static struct usbdevfs_urb *pt_unlinked[4];
static unsigned pt_sync_log[16];
/* the calls on an interface, in order: USBDEVFS_IOCTL as the call it carries */
struct pt_call {
    unsigned long req;
    int ifno;
};
#define PT_LOG 64
static struct pt_call pt_log[PT_LOG];
static ino_t pt_log_ino[PT_LOG];                    /* the file of each */
static int pt_nlog, pt_connect_err, pt_connect_busy = -1;  /* the interface whose CONNECT is EBUSY */
/* USBDEVFS_RESET as Linux 6.12's usb_reset_device does it to usbfs, which
 * has no pre_reset/post_reset: an interface still claimed is force-unbound
 * -- its claim gone, its URBs killed -- and once the port is reset rebound,
 * which probes the Service VM's own driver where it has one (pt_host_drv,
 * a bit per interface; pt_host_probe counts those probes); EP0's URBs are
 * flushed (usb_ep0_reinit). An interface released before the reset
 * (USBDEVFS_RELEASEINTERFACE: its claim gone, interface 0's URBs killed,
 * as destroy_async_on_interface) is not rebound. pt_reset_gone: the
 * descriptors changed, usbcore re-enumerates the device: ENODEV, gone.
 * pt_late_bind: a driver modprobed meanwhile binds each unclaimed
 * interface it has as the reset ends (pt_host_bound; libusb's
 * op_reset_device), which DISCONNECT_CLAIM takes from it and
 * CLAIMINTERFACE does not (EBUSY). pt_fly_at_reset, pt_submit_at_reset:
 * URBs in flight, and submitted so far, at the last reset. Logged in
 * pt_sync_log as 0x20000: one of usbfs's synchronous calls.
 * pt_reset_die: the DM is killed (SIGKILL) as it asks for the reset;
 * pt_reset_err: the reset fails with that errno, the device as it was. */
static int pt_nreset, pt_reset_gone, pt_late_bind, pt_host_probe, pt_fly_at_reset, pt_submit_at_reset;
static int pt_reset_die, pt_reset_err;
static unsigned pt_host_drv, pt_host_bound;

static int is_pt(int fd)
{
    struct stat st;

    if (pt_ino == 0 || fstat(fd, &st) != 0 || (st.st_ino != pt_ino && st.st_ino != pt_ino2))
        return 0;
    pt_at = st.st_ino;
    return 1;
}

/* What the processes of a keeper case (pt_keeper: the DM in a child of
 * the test, the keeper it forks) did, as records appended to file
 * kp_path -- the keeper closes every fd it was not given. */
enum { KP_CALL = 1, KP_FORK };

struct kp_rec {
    int what;
    pid_t pid;                  /* the process that did it */
    pid_t child;                /* KP_FORK: the child */
    struct pt_call call;        /* KP_CALL: a usbfs call */
    ino_t ino;                  /* KP_CALL: on that file */
    int stray;                  /* KP_CALL: an fd then open beyond 0-2, sockets and usbfs files */
};

static char kp_path[32];
static pid_t kp_main;                           /* the test itself, which notes nothing */

/* An fd beyond 0-2 neither a socket nor a usbfs file (pt_ino, pt_ino2); 0 if none. */
static int kp_stray(void)
{
    struct stat st;

    for (int fd = 3; fd < 1024; fd++)
        if (fstat(fd, &st) == 0 && !S_ISSOCK(st.st_mode) && st.st_ino != pt_ino && st.st_ino != pt_ino2)
            return fd;
    return 0;
}

static void kp_note(struct kp_rec r)
{
    ssize_t n;
    int fd;

    if (kp_path[0] == '\0' || getpid() == kp_main)
        return;
    r.pid = getpid();
    if (r.what == KP_CALL)
        r.stray = kp_stray();
    fd = openat(AT_FDCWD, kp_path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0)
        return;
    n = write(fd, &r, sizeof(r));
    (void)n;
    close(fd);
}

/* fork, which the DM's keeper starts with: fork_err set, it fails
 * (EAGAIN); fork_tries counts the calls, fork_last the last child. */
pid_t _Fork(void);
static int fork_err, fork_tries;
static pid_t fork_last;

pid_t fork(void)
{
    pid_t pid;

    fork_tries++;
    if (fork_err) {
        errno = EAGAIN;
        return -1;
    }
    pid = _Fork();
    if (pid > 0) {
        fork_last = pid;
        kp_note((struct kp_rec){ .what = KP_FORK, .child = pid });
    }
    return pid;
}

/* URB i in flight completes: its file's to reap. */
static void pt_land(int i)
{
    pt_done_fd[pt_ndone] = pt_fly_fd[i];
    pt_done[pt_ndone++] = pt_flying[i];
    pt_nfly--;
    pt_flying[i] = pt_flying[pt_nfly];
    pt_fly_fd[i] = pt_fly_fd[pt_nfly];
}

/* A control URB as usbfs takes it (Linux 6.12 proc_do_submiturb): on
 * endpoint 0, its setup packet the buffer's first 8 bytes and its data
 * stage after them, the buffer holding wLength; only usbfs's flags.
 * Counted as the device's request; 0, or -1 for EINVAL -- and for the
 * requests usbcore keeps state for (SET_ADDRESS, SET_CONFIGURATION,
 * SET_INTERFACE, CLEAR_FEATURE(ENDPOINT_HALT) of an endpoint), which
 * usbfs sends as they are and the DM must make its own calls. */
static int pt_ctrl_urb(const struct usbdevfs_urb *u)
{
    const uint8_t *s = u->buffer;
    unsigned w;

    if ((u->endpoint & 0x7f) != 0 || u->buffer_length < 8 || s == NULL ||
        (u->flags & ~(unsigned)(USBDEVFS_URB_SHORT_NOT_OK | USBDEVFS_URB_BULK_CONTINUATION |
                                USBDEVFS_URB_NO_FSBR | USBDEVFS_URB_ZERO_PACKET | USBDEVFS_URB_NO_INTERRUPT)))
        return -1;
    w = s[6] | (unsigned)s[7] << 8;
    if ((unsigned)u->buffer_length < 8 + w)
        return -1;
    if ((s[0] == 0x00 && (s[1] == 5 || s[1] == 9)) || (s[0] == 0x01 && s[1] == 11) ||
        (s[0] == 0x02 && s[1] == 1 && s[2] == 0 && s[3] == 0 && (s[4] & 0xf) != 0))
        return -1;
    pt_ctrl = (struct usbdevfs_ctrltransfer){
        .bRequestType = s[0], .bRequest = s[1], .wValue = (uint16_t)(s[2] | s[3] << 8),
        .wIndex = (uint16_t)(s[4] | s[5] << 8), .wLength = (uint16_t)w,
    };
    pt_nctrl++;
    return 0;
}

static int pt_ioctl(unsigned long req, void *p)
{
    int gone = pt_at == pt_ino2 ? pt_gone2 : pt_gone;
    struct usbdevfs_ioctl *io = p;
    struct pt_call c = req == USBDEVFS_IOCTL ? (struct pt_call){ (unsigned long)io->ioctl_code, io->ifno } :
                       req == USBDEVFS_RELEASEINTERFACE || req == USBDEVFS_CLAIMINTERFACE ?
                       (struct pt_call){ req, (int)*(unsigned *)p } :
                       req == USBDEVFS_DISCONNECT_CLAIM ?
                       (struct pt_call){ req, (int)((struct usbdevfs_disconnect_claim *)p)->interface } :
                       (struct pt_call){ req, -1 };

    pt_nioctl++;
    kp_note((struct kp_rec){ .what = KP_CALL, .call = c, .ino = pt_at });
    if (pt_nlog < PT_LOG) {
        pt_log_ino[pt_nlog] = pt_at;
        pt_log[pt_nlog] = c;
    }
    pt_nlog++;
    /* unplugged: usbfs answers ENODEV, but still hands over what completed */
    if (gone && req != USBDEVFS_REAPURBNDELAY) {
        errno = ENODEV;
        return -1;
    }
    if (req == USBDEVFS_GET_SPEED)
        return pt_speed;
    if (req == USBDEVFS_CONTROL) {
        struct usbdevfs_ctrltransfer *c = p;

        if (c->bRequestType == 0x80 && c->bRequest == 8) {     /* GET_CONFIGURATION */
            *(uint8_t *)c->data = (uint8_t)pt_cfg;
            return 1;
        }
        pt_ctrl = *c;
        pt_nctrl++;
        pt_nsync++;
        if (pt_ctrl_ret < 0) {
            errno = EPIPE;
            return -1;
        }
        if (c->bRequestType & 0x80)
            memset(c->data, 0x5a, (size_t)c->wLength);
        return pt_ctrl_ret < c->wLength ? pt_ctrl_ret : c->wLength;
    }
    if (req == USBDEVFS_DISCONNECT_CLAIM) {
        if (pt_claim_err >> ((struct usbdevfs_disconnect_claim *)p)->interface & 1) {
            errno = EBUSY;
            return -1;
        }
        pt_claimed |= 1U << ((struct usbdevfs_disconnect_claim *)p)->interface;
        pt_host_bound &= ~(1U << ((struct usbdevfs_disconnect_claim *)p)->interface);
        pt_nclaim++;
        return 0;
    }
    if (req == USBDEVFS_CLAIMINTERFACE) {
        if ((pt_host_bound | pt_claim_err) >> *(unsigned *)p & 1) {
            errno = EBUSY;
            return -1;
        }
        pt_claimed |= 1U << *(unsigned *)p;
        pt_nclaim++;
        return 0;
    }
    if (req == USBDEVFS_RELEASEINTERFACE) {
        pt_claimed &= ~(1U << *(unsigned *)p);
        for (int i = pt_nfly - 1; i >= 0 && *(unsigned *)p == 0; i--)
            if (pt_flying[i]->type != USBDEVFS_URB_TYPE_CONTROL) {
                pt_flying[i]->actual_length = 0;
                pt_flying[i]->status = -ENOENT;
                pt_land(i);
            }
        return 0;
    }
    if (req == USBDEVFS_RESET) {
        if (pt_reset_die)
            raise(SIGKILL);
        pt_nreset++;
        pt_fly_at_reset = pt_nfly;
        pt_submit_at_reset = pt_nsubmit;
        if (pt_nsync_log < 16)
            pt_sync_log[pt_nsync_log] = 0x20000;
        pt_nsync_log++;
        if (pt_reset_err) {
            errno = pt_reset_err;
            return -1;
        }
        for (int i = pt_nfly - 1; i >= 0; i--) {
            pt_flying[i]->actual_length = 0;
            pt_flying[i]->status = pt_flying[i]->type == USBDEVFS_URB_TYPE_CONTROL ? -ESHUTDOWN : -ENOENT;
            pt_land(i);
        }
        if (pt_reset_gone) {
            *(pt_at == pt_ino2 ? &pt_gone2 : &pt_gone) = 1;
            errno = ENODEV;
            return -1;
        }
        pt_host_probe += __builtin_popcount(pt_claimed & pt_host_drv);
        pt_host_bound |= pt_claimed & pt_host_drv;
        pt_claimed = 0;
        if (pt_late_bind)
            pt_host_bound |= pt_host_drv;
        return 0;
    }
    if (req == USBDEVFS_IOCTL && ((struct usbdevfs_ioctl *)p)->ioctl_code == USBDEVFS_CONNECT) {
        if (pt_connect_err || ((struct usbdevfs_ioctl *)p)->ifno == pt_connect_busy) {
            errno = pt_connect_err ? pt_connect_err : EBUSY;
            return -1;
        }
        return 1;                               /* device_attach(): a driver bound */
    }
    if (req == USBDEVFS_SETINTERFACE) {
        pt_si = *(struct usbdevfs_setinterface *)p;
        if (pt_nsync_log < 16)
            pt_sync_log[pt_nsync_log] = pt_si.interface << 8 | pt_si.altsetting;
        pt_nsync_log++;
        return 0;
    }
    if (req == USBDEVFS_CLEAR_HALT) {
        pt_halt = *(unsigned *)p;
        if (pt_nsync_log < 16)
            pt_sync_log[pt_nsync_log] = 0x10000 | pt_halt;
        pt_nsync_log++;
        return 0;
    }
    if (req == USBDEVFS_SUBMITURB) {
        if (pt_submit_err || pt_nfly == 4) {
            errno = ENOMEM;
            return -1;
        }
        if (((struct usbdevfs_urb *)p)->type == USBDEVFS_URB_TYPE_CONTROL && pt_ctrl_urb(p) != 0) {
            pt_bad_urb++;
            errno = EINVAL;
            return -1;
        }
        pt_fly_fd[pt_nfly] = pt_fd_at;
        pt_flying[pt_nfly++] = p;
        pt_nsubmit++;
        return 0;
    }
    if (req == USBDEVFS_DISCARDURB) {
        for (int i = 0; i < pt_nfly; i++)
            if (pt_flying[i] == p) {
                struct usbdevfs_urb *u = p;
                int at = u->type == USBDEVFS_URB_TYPE_CONTROL ? 8 : 0;

                if (pt_discard_late) {
                    if (pt_nunlinked < 4)
                        pt_unlinked[pt_nunlinked++] = u;
                    return 0;
                }
                /* what the device moved before the kill: still handed over */
                memset((uint8_t *)u->buffer + at, 0xd5, (size_t)pt_discard_n);
                u->actual_length = pt_discard_n;
                u->status = -ENOENT;
                pt_land(i);
                return 0;
            }
        errno = EINVAL;
        return -1;
    }
    if (req == USBDEVFS_REAPURBNDELAY) {
        /* the URBs discarded late land at the second reap, those a
         * release or reset did not kill first */
        pt_unlink_ripe = pt_nunlinked > 0 && !pt_unlink_ripe;
        for (; pt_nunlinked > 0 && !pt_unlink_ripe; pt_nunlinked--)
            for (int i = 0; i < pt_nfly; i++)
                if (pt_flying[i] == pt_unlinked[pt_nunlinked - 1] && pt_fly_fd[i] == pt_fd_at) {
                    pt_flying[i]->actual_length = 0;
                    pt_flying[i]->status = -ENOENT;
                    pt_land(i);
                    break;
                }
        for (int i = 0; i < pt_ndone; i++)
            if (pt_done_fd[i] == pt_fd_at) {
                *(void **)p = pt_done[i];
                pt_ndone--;
                memmove(pt_done + i, pt_done + i + 1, sizeof(pt_done[0]) * (size_t)(pt_ndone - i));
                memmove(pt_done_fd + i, pt_done_fd + i + 1, sizeof(pt_done_fd[0]) * (size_t)(pt_ndone - i));
                return 0;
            }
        errno = gone ? ENODEV : EAGAIN;
        return -1;
    }
    errno = ENOTTY;
    return -1;
}

/* usbfs completes the URB in flight on `ep`: `n` bytes (from `data` for
 * IN), with `status`. */
static void pt_complete(int ep, const void *data, int n, int status)
{
    for (int i = 0; i < pt_nfly; i++)
        if (pt_flying[i]->endpoint == ep) {
            struct usbdevfs_urb *u = pt_flying[i];

            if (data != NULL)
                memcpy(u->buffer, data, (size_t)n);
            u->actual_length = n;
            u->status = status;
            pt_land(i);
            return;
        }
    TEST_ASSERT(0);
}

/* One pass of the loop: each enabled source that is ready has its
 * callback run once. A usbfs file (POLLOUT) is ready when a URB it was
 * given has completed (usbdev_poll); of the others, only anonymous
 * files (an eventfd, a timerfd) are polled -- the evdev pipes and files
 * of earlier cases are their own cases' to drive. */
static void loop_pass(void)
{
    for (int i = 0; i < nsrc; i++) {
        struct pollfd pf = { src[i].fd, POLLIN, 0 };
        struct stat st;
        int ready = 0;

        if (!src[i].on)
            continue;
        if (src[i].events == POLLOUT) {
            for (int k = 0; k < pt_ndone; k++)
                ready |= pt_done_fd[k] == src[i].fd;
        } else {
            ready = fstat(src[i].fd, &st) == 0 && (st.st_mode & S_IFMT) == 0 && poll(&pf, 1, 0) == 1 &&
                    (pf.revents & POLLIN);
        }
        if (ready)
            src[i].cb(src[i].arg);
    }
}

/* The control URB in flight: its index in pt_flying, or -1. */
static int pt_ctrl_at(void)
{
    for (int i = 0; i < pt_nfly; i++)
        if (pt_flying[i]->type == USBDEVFS_URB_TYPE_CONTROL)
            return i;
    return -1;
}

/* usbfs completes the control URB in flight: `n` bytes of its data stage
 * (from `data` for IN, after the setup packet), with `status`. */
static void pt_ctrl_done(const void *data, int n, int status)
{
    int i = pt_ctrl_at();
    struct usbdevfs_urb *u;

    TEST_ASSERT(i >= 0);
    if (i < 0)
        return;
    u = pt_flying[i];
    if (data != NULL)
        memcpy((uint8_t *)u->buffer + 8, data, (size_t)n);
    u->actual_length = n;
    u->status = status;
    pt_land(i);
}

/* The device answers the control URB in flight, if one is, as it did
 * USBDEVFS_CONTROL (pt_ctrl_ret: a stall when negative, else that many
 * bytes, 0x5a for IN, at most wLength), and the loop reaps it: 1; 0 when
 * none flies (the request went to usbfs synchronously). */
static int pt_answer(void)
{
    int i = pt_ctrl_at(), n;
    const uint8_t *s;

    if (i < 0)
        return 0;
    s = pt_flying[i]->buffer;
    n = pt_ctrl_ret < 0 ? 0 : pt_ctrl_ret < (s[6] | s[7] << 8) ? pt_ctrl_ret : (s[6] | s[7] << 8);
    if (s[0] & 0x80)
        memset((uint8_t *)pt_flying[i]->buffer + 8, 0x5a, (size_t)n);
    pt_ctrl_done(NULL, n, pt_ctrl_ret < 0 ? -EPIPE : 0);
    loop_pass();
    return 1;
}

/* A request of lent device w made as its controller makes it: while not
 * answered (-EAGAIN), answered (pt_answer) and the loop run, then asked
 * again; its result. */
static int pt_req(struct usb_dev *w, const uint8_t setup[8], uint8_t *b, int len)
{
    int rc = w->ops->request(w, setup, b, len);

    for (int k = 0; k < 4 && rc == -EAGAIN; k++) {
        if (!pt_answer())
            loop_pass();
        rc = w->ops->request(w, setup, b, len);
    }
    return rc;
}

/* USBDEVFS_GETDRIVER: "usbfs" while some other open of the file holds a
 * claim, which ioctl() marks as a shared flock of that open: held from a
 * claim to a release, or until the claimer's file is gone (its process
 * dead); else ENODATA, no driver. */
static int pt_driver(int fd, struct usbdevfs_getdriver *gd)
{
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        strcpy(gd->driver, "usbfs");
        return 0;
    }
    (void)flock(fd, LOCK_UN);
    errno = ENODATA;
    return -1;
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *p = NULL;

    va_start(ap, req);
    if (req != USBDEVFS_GET_SPEED && req != USBDEVFS_RESET)    /* the ones without an argument */
        p = va_arg(ap, void *);
    va_end(ap);
    if (is_pt(fd)) {
        int r;

        if (req == USBDEVFS_GETDRIVER)
            return pt_driver(fd, p);
        pt_fd_at = fd;
        r = pt_ioctl(req, p);
        if (r == 0 && (req == USBDEVFS_DISCONNECT_CLAIM || req == USBDEVFS_CLAIMINTERFACE))
            (void)flock(fd, LOCK_SH);
        else if (r == 0 && (req == USBDEVFS_RELEASEINTERFACE || (req == USBDEVFS_RESET && pt_claimed == 0)))
            (void)flock(fd, LOCK_UN);
        return r;
    }
    if (fd != ev_fd || _IOC_TYPE(req) != 'E') {
        errno = ENOTTY;
        return -1;
    }
    if (_IOC_NR(req) == _IOC_NR(EVIOCGABS(ABS_X)) || _IOC_NR(req) == _IOC_NR(EVIOCGABS(ABS_Y))) {
        memcpy(p, &ev_abs[_IOC_NR(req) - _IOC_NR(EVIOCGABS(0))], sizeof(ev_abs[0]));
        return 0;
    }
    if (_IOC_NR(req) == _IOC_NR(EVIOCGKEY(0)) && _IOC_SIZE(req) <= sizeof(ev_keys)) {
        memcpy(p, ev_keys, _IOC_SIZE(req));
        return (int)_IOC_SIZE(req);
    }
    errno = EINVAL;
    return -1;
}

/* One report off the tablet's interrupt endpoint (6 bytes), or none. */
static int take(struct usb_dev *t, uint8_t r[6])
{
    return t->ops->data(t, 0x81, r, 6);
}

static int is(const uint8_t r[6], unsigned b, unsigned x, unsigned y, int w)
{
    return r[0] == b && (unsigned)(r[1] | r[2] << 8) == x && (unsigned)(r[3] | r[4] << 8) == y &&
           (int8_t)r[5] == w;
}

/* A tablet of an evdev whose X spans -100..1023 (the Linux gate's
 * source) and whose Y has no range, read straight off its endpoint. */
static void evdev_ranges(void)
{
    struct usb_dev *t;
    uint8_t r[6];
    int p[2];

    TEST_ASSERT(pipe(p) == 0 && fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
    evw = p[1];
    ev_fd = p[0];
    ev_abs[0] = (struct input_absinfo){ .minimum = -100, .maximum = 1023, .value = 1023 };
    ev_abs[1] = (struct input_absinfo){ .minimum = 0, .maximum = 0 };
    t = usb_tablet_new(p[0]);
    TEST_ASSERT(t != NULL && t->wake == NULL && take(t, r) == -EAGAIN);
    /* 512 of -100..1023: 612 * 32767 / 1123 = 17856; the ends; past them */
    static const int in[] = { 512, -100, 1023, -101, 5000 };
    static const unsigned out[] = { 17856, 0, 0x7fff, 0, 0x7fff };
    for (unsigned k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
        ev(EV_ABS, ABS_X, in[k]);
        ev(EV_ABS, ABS_Y, 77);                  /* no range: 0 */
        ev(EV_KEY, BTN_LEFT, (int)(k & 1));
        ev(EV_SYN, SYN_REPORT, 0);
        fd_cb(fd_arg);
        TEST_ASSERT(take(t, r) == 6 && is(r, k & 1, out[k], 0, 0));
    }
    /* two huge wheel turns: held at ten reports' worth, no overflow */
    ev(EV_REL, REL_WHEEL, 0x7fffffff);
    ev(EV_REL, REL_WHEEL, 0x7fffffff);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    for (int k = 0; k < 10; k++)
        TEST_ASSERT(take(t, r) == 6 && is(r, 0, 0x7fff, 0, 127));
    TEST_ASSERT(take(t, r) == -EAGAIN);
    ev(EV_REL, REL_WHEEL, -0x7fffffff);
    ev(EV_REL, REL_WHEEL, -0x7fffffff);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    for (int k = 0; k < 10; k++)
        TEST_ASSERT(take(t, r) == 6 && is(r, 0, 0x7fff, 0, -127));
    TEST_ASSERT(take(t, r) == -EAGAIN);
    /* SYN_DROPPED: the rest of that frame is ignored; at SYN_REPORT the
     * evdev's own state (middle button down, X 512 -> 17856) is taken */
    ev(EV_KEY, BTN_LEFT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(take(t, r) == 6 && is(r, 1, 0x7fff, 0, 0));
    ev_keys[BTN_MIDDLE / 8] |= 1 << (BTN_MIDDLE % 8);
    ev_abs[0].value = 512;
    ev(EV_SYN, SYN_DROPPED, 0);
    ev(EV_KEY, BTN_RIGHT, 1);
    ev(EV_ABS, ABS_X, -100);
    ev(EV_REL, REL_WHEEL, 3);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(take(t, r) == 6 && is(r, 4, 17856, 0, 0) && take(t, r) == -EAGAIN);
    /* after it, events count again */
    ev(EV_KEY, BTN_RIGHT, 1);
    ev(EV_SYN, SYN_REPORT, 0);
    fd_cb(fd_arg);
    TEST_ASSERT(take(t, r) == 6 && is(r, 6, 17856, 0, 0));
    /* the evdev goes away: buttons released, reported */
    close(evw);
    fd_cb(fd_arg);
    TEST_ASSERT(fd_on == 0 && take(t, r) == 6 && is(r, 0, 17856, 0, 0));
    close(p[0]);
    ev_fd = -1;
}

/* The lent device's descriptors: a device; configuration 1 with
 * interface 0 (EP 0x81 interrupt, 0x02 bulk, 0x83 isochronous) and
 * interface 1 in two alternate settings; configuration 2, whose EP 0x84
 * is no endpoint of configuration 1's. */
static const uint8_t pt_desc[] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x27, 0x06, 0x01, 0x00, 0, 0, 1, 2, 0, 2,
    9, 2, 55, 0, 2, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 3, 3, 0, 0, 0,
    7, 5, 0x81, 3, 8, 0, 10,
    7, 5, 0x02, 2, 0, 2, 0,
    7, 5, 0x83, 1, 8, 0, 1,
    9, 4, 1, 0, 0, 0xff, 0, 0, 0,
    9, 4, 1, 1, 0, 0xff, 0, 0, 0,
    9, 2, 25, 0, 1, 2, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 0xff, 0, 0, 0,
    7, 5, 0x84, 2, 0, 2, 0,
};

/* The lent device's usbfs file, with what it reads; its path in `path`. */
static void pt_file(char *path)
{
    struct stat st;
    int fd;

    strcpy(path, "/tmp/usbpt-XXXXXX");
    fd = mkstemp(path);
    TEST_ASSERT(fd >= 0 && write(fd, pt_desc, sizeof(pt_desc)) == (ssize_t)sizeof(pt_desc) &&
                fstat(fd, &st) == 0);
    pt_ino = st.st_ino;
    close(fd);
}

/* The lent device's usbfs file as another device's: byte `at` of its
 * device descriptor (idVendor 8-9, idProduct 10-11, bcdDevice 12-13)
 * `v`; at -1, the same descriptor. Its path in `path`. */
static void pt_file_as(char *path, int at, uint8_t v)
{
    int fd;

    pt_file(path);
    if (at < 0)
        return;
    fd = open(path, O_WRONLY);
    TEST_ASSERT(fd >= 0 && pwrite(fd, &v, 1, at) == 1 && close(fd) == 0);
}

/* A port reset's Port Status Change Event for `port`, into *e: at once,
 * or -- the device's own reset deferred -- after passes of the DM's loop. */
static int psc_after(unsigned port, struct trb *e)
{
    for (int k = 0; k < 4; k++) {
        if (next_event(e))
            return type_of(e) == 34 && e->p >> 24 == port;
        loop_pass();
    }
    return 0;
}

/* After a controller reset: the device on port 4 in slot 1, addressed,
 * with EP 0x81 (DCI 3) and EP 0x02 (DCI 4) configured. */
static void pt_slot(void)
{
    struct trb e;

    restart();
    wr32(0x450, 0x200 | 0x10);
    TEST_ASSERT(psc_after(4, &e));
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    TEST_ASSERT(run_cmd(9, 0, 0, NULL) == 1);
    address_ctx(3, 4);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    ep1_ctx(1 | 1U << 3 | 1U << 4, 0, 4);
    g32(ICTX + 32 * 5)[1] = 512U << 16 | 2U << 3 | 3U << 1;
    g32(ICTX + 32 * 5)[2] = (uint32_t)EP2R | 1;
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1);
}

/* What a lent device's detach (here the test's, not a controller's) saw. */
static int detached;
static struct usb_dev *detached_dev;

static void on_detach(struct usb_dev *u)
{
    detached++;
    detached_dev = u;
}

/* and its attach: back */
static int attached;
static struct usb_dev *attached_dev;

static void on_attach(struct usb_dev *u)
{
    attached++;
    attached_dev = u;
}

static const uint8_t get_dev_desc[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 },
    set_cfg1[8] = { 0x00, 9, 1 }, set_if1[8] = { 0x01, 11, 1, 0, 1 },
    clear_halt81[8] = { 0x02, 1, 0, 0, 0x81 };

/* A lent device that found itself gone (detach called once): what the
 * DM's loop or the guest asks of it after that reaches usbfs no more,
 * and its requests and transfers fail (none NAKs: nothing would end it). */
static void pt_quiet(struct usb_dev *w)
{
    int n = pt_nioctl, rc;
    uint8_t b[8];

    pt_cb(pt_arg);                              /* the loop's last poll */
    TEST_ASSERT(w->ops->request(w, get_dev_desc, b, 8) == -1 && w->ops->request(w, set_cfg1, b, 0) == -1 &&
                w->ops->request(w, set_if1, b, 0) == -1 && w->ops->request(w, clear_halt81, b, 0) == -1);
    rc = w->ops->data(w, 0x81, b, 8);
    TEST_ASSERT(rc < 0 && rc != -EAGAIN);
    rc = w->ops->data(w, 0x02, b, 8);
    TEST_ASSERT(rc < 0 && rc != -EAGAIN);
    w->ops->cancel(w, 0x81);
    w->ops->cancel(w, -1);
    TEST_ASSERT(pt_nioctl == n && detached == 1);
}

/* The lent device unplugged: usbfs says ENODEV -- from a reap, a control
 * transfer, another of its calls, a URB's submission -- and the device
 * calls its controller's detach once, then leaves usbfs alone. `u` is
 * the one on port 4 of the controller usb_pt() drove. */
static void pt_unplug(const char *path, struct usb_dev *u)
{
    static const uint8_t *const how[] = { get_dev_desc, set_if1, clear_halt81, NULL };
    struct usb_dev *w;
    struct trb e;
    uint8_t b[8];
    int n, rc, pcs = 0;

    /* on the controller: the guest's control transfer finds it gone, and
     * it leaves its port -- one Port Status Change, CCS clear, CSC set */
    pt_gone = 0;
    pt_slot();
    TEST_ASSERT(u->detach != NULL);
    wr32(0x450, 0x200 | 0x20000 | 0x200000);    /* CSC and PRC cleared, as Linux does */
    pt_gone = 1;
    n = pt_nioctl;
    control(0x80, 6, 0x100, 0, 18);
    while (next_event(&e))
        pcs += type_of(&e) == 34 && e.p >> 24 == 4;
    TEST_ASSERT(pcs == 1 && (rd32(0x450) & 0x20003) == 0x20000 && pt_nioctl == n + 1);
    intr_in(EP1R);                              /* the guest's next transfer: not to usbfs */
    TEST_ASSERT(pt_nioctl == n + 1);
    /* the loop saw POLLHUP (usbfs's poll of a device gone): the reap
     * hands over the URB the unplug killed, then ENODEV */
    pt_gone = 0;
    TEST_ASSERT((w = usb_pt_new(path)) != NULL && w->detach == NULL);
    w->detach = on_detach;
    detached = 0;
    TEST_ASSERT(w->ops->data(w, 0x81, b, 8) == -EAGAIN);
    pt_gone = 1;
    pt_complete(0x81, NULL, 0, -ESHUTDOWN);
    pt_cb(pt_arg);
    TEST_ASSERT(detached == 1 && detached_dev == w && pt_on == 0);
    pt_quiet(w);
    /* a call made for the guest finds it gone: that call is the last */
    for (unsigned k = 0; k < sizeof(how) / sizeof(how[0]); k++) {
        pt_gone = 0;
        loop_pass();                            /* each call a guest doorbell: a pass of its own */
        TEST_ASSERT((w = usb_pt_new(path)) != NULL);
        w->detach = on_detach;
        detached = 0;
        pt_gone = 1;
        n = pt_nioctl;
        rc = how[k] != NULL ? pt_req(w, how[k], b, 8) : w->ops->data(w, 0x02, b, 8);
        TEST_ASSERT(rc < 0 && rc != -EAGAIN && detached == 1 && detached_dev == w && pt_on == 0 &&
                    pt_nioctl == n + 1);
        pt_quiet(w);
    }
    pt_gone = 0;
}

/* A Service VM device lent through usbfs, on port 4 (SuperSpeed): its
 * requests and transfers reach usbfs, its completions the guest. */
static void usb_pt(struct pci_vdev *d)
{
    char path[32];
    struct trb e;
    struct usb_dev *u;
    uint8_t b[8];
    uint64_t at;

    pt_file(path);
    /* refused: a missing file, an unknown speed, no configuration, an
     * interface usbfs will not hand over */
    TEST_ASSERT(usb_pt_new("/nonexistent") == NULL && errno == ENOENT);
    pt_speed = 4;
    TEST_ASSERT(usb_pt_new(path) == NULL && errno == EINVAL);
    pt_speed = 5;
    pt_cfg = 0;
    TEST_ASSERT(usb_pt_new(path) == NULL && errno == EINVAL);
    pt_cfg = 1;
    pt_claim_err = 1;
    TEST_ASSERT(usb_pt_new(path) == NULL && errno == EBUSY);
    pt_claim_err = 0;
    /* usbfs's speeds, as the port's */
    static const int speeds[][2] = { { 1, USB_SPEED_LOW }, { 2, USB_SPEED_FULL }, { 3, USB_SPEED_HIGH },
                                     { 6, USB_SPEED_SUPER } };
    for (unsigned k = 0; k < 4; k++) {
        pt_speed = speeds[k][0];
        TEST_ASSERT((u = usb_pt_new(path)) != NULL && u->speed == speeds[k][1]);
    }
    /* the device: configuration 1's two interfaces taken, its file
     * watched for completions */
    pt_speed = 5;
    pt_claimed = pt_nclaim = 0;
    TEST_ASSERT((u = usb_pt_new(path)) != NULL && u->speed == USB_SPEED_SUPER && pt_claimed == 3 && pt_nclaim == 2 &&
                pt_events == POLLOUT && pt_on == 1 && pt_cb != NULL);
    TEST_ASSERT(xhci_attach(d, 4, u) == 0);
    pt_slot();
    /* control: to the device, IN (all, then short), OUT; refused: a stall */
    pt_ctrl_ret = 18;
    get_desc(0x80, 0x100, 18, 18);
    TEST_ASSERT(pt_nctrl == 1 && pt_ctrl.bRequest == 6 && pt_ctrl.wValue == 0x100 && pt_ctrl.wLength == 18 &&
                g8(BUF)[17] == 0x5a && g8(BUF)[18] == 0xee);
    pt_ctrl_ret = 4;
    get_desc(0x80, 0x200, 18, 4);
    pt_ctrl_ret = 0;
    at = control(0x21, 0x0a, 0, 0, 0);                  /* SET_IDLE */
    (void)pt_answer();
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && pt_ctrl.bRequestType == 0x21 && pt_ctrl.bRequest == 0x0a);
    pt_ctrl_ret = -1;
    at = control(0x80, 6, 0x300, 0, 4);
    (void)pt_answer();
    TEST_ASSERT(xfer(&e, 6, 0, at, 1) && ep_state(1) == 2);
    unhalt();
    /* the configuration it has: no request reaches usbfs; another: stall */
    pt_nctrl = 0;
    at = control(0x00, 9, 1, 0, 0);
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && pt_nctrl == 0);
    at = control(0x00, 9, 2, 0, 0);
    TEST_ASSERT(xfer(&e, 6, 0, at, 1) && pt_nctrl == 0);
    unhalt();
    /* SET_ADDRESS: not the guest's to send */
    at = control(0x00, 5, 7, 0, 0);
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && pt_nctrl == 0);
    /* SET_INTERFACE and CLEAR_FEATURE(ENDPOINT_HALT): usbfs's own calls,
     * each guest doorbell a pass of the DM's loop of its own */
    at = control(0x01, 11, 1, 1, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && pt_si.interface == 1 && pt_si.altsetting == 1);
    at = control(0x02, 1, 0, 0x81, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && pt_halt == 0x81 && pt_nctrl == 0);
    pt_ctrl_ret = 0;
    at = control(0x02, 1, 0, 0, 0);                     /* EP0's: to the device */
    (void)pt_answer();
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && pt_nctrl == 1 && pt_ctrl.bRequestType == 0x02);
    /* interrupt IN: a URB, the transfer waits; 3 bytes come: short */
    intr_in(EP1R);
    TEST_ASSERT(!next_event(&e) && pt_nfly == 1 && pt_flying[0]->type == USBDEVFS_URB_TYPE_INTERRUPT &&
                pt_flying[0]->endpoint == 0x81 && pt_flying[0]->buffer_length == 8);
    wr32(0x2004, 3);                                    /* rung again: no second URB */
    pt_cb(pt_arg);                                      /* nothing reaped yet */
    TEST_ASSERT(!next_event(&e) && pt_nfly == 1);
    pt_complete(0x81, "abc", 3, 0);
    pt_cb(pt_arg);
    TEST_ASSERT(xfer(&e, 13, 5, EP1R, 3) && memcmp(g8(BUF), "abc\xee", 4) == 0 && pt_nfly == 0);
    /* bulk OUT: the guest's bytes in the URB; done: Success */
    for (int i = 0; i < 16; i++)
        g8(BUF)[i] = (uint8_t)i;
    *trb(EP2R) = (struct trb){ .p = BUF, .s = 16, .c = 1 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 4);
    TEST_ASSERT(!next_event(&e) && pt_nfly == 1 && pt_flying[0]->type == USBDEVFS_URB_TYPE_BULK &&
                pt_flying[0]->endpoint == 0x02 && pt_flying[0]->buffer_length == 16 &&
                ((uint8_t *)pt_flying[0]->buffer)[15] == 15);
    pt_complete(0x02, NULL, 16, 0);
    pt_cb(pt_arg);
    TEST_ASSERT(xfer(&e, 1, 0, EP2R, 4));
    /* the device stalls: the endpoint halts */
    intr_in(EP1R + 16);
    pt_complete(0x81, NULL, 0, -EPIPE);
    pt_cb(pt_arg);
    TEST_ASSERT(xfer(&e, 6, 0, EP1R + 16, 3) && ep_state(3) == 2);
    unhalt_ep(3, EP1R + 32);
    /* Stop Endpoint with a URB in flight: discarded, reaped for nothing;
     * the next transfer gets a URB of its own */
    intr_in(EP1R + 32);
    TEST_ASSERT(pt_nfly == 1 && run_cmd(15, 1U << 24 | 3U << 16, 0, NULL) == 1);
    TEST_ASSERT(pt_nfly == 0 && pt_ndone == 1);
    pt_cb(pt_arg);
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0 && ep_state(3) == 3);
    TEST_ASSERT(run_cmd(16, 1U << 24 | 3U << 16, (EP1R + 48) | 1, NULL) == 1);
    intr_in(EP1R + 48);
    TEST_ASSERT(pt_nfly == 1);
    pt_complete(0x81, "xy", 2, 0);
    pt_cb(pt_arg);
    TEST_ASSERT(xfer(&e, 13, 6, EP1R + 48, 3) && memcmp(g8(BUF), "xy", 2) == 0);
    /* stopped after usbfs finished it, before the reap: its transfer
     * completes first, then the stop, with no URB left */
    intr_in(EP1R + 64);
    pt_complete(0x81, "zz", 2, 0);
    *trb(CMD + 16 * ci) = (struct trb){ .c = 15U << 10 | 1U << 24 | 3U << 16 | 1 };
    wr32(0x2000, 0);
    TEST_ASSERT(xfer(&e, 13, 6, EP1R + 64, 3) && memcmp(g8(BUF), "zz", 2) == 0);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 33 && e.s >> 24 == 1 && e.p == CMD + 16 * ci++);
    TEST_ASSERT(pt_ndone == 0 && pt_nfly == 0 && ep_state(3) == 3);
    /* restarted by its doorbell: a new URB */
    int sub = pt_nsubmit;
    intr_in(EP1R + 80);
    TEST_ASSERT(pt_nsubmit == sub + 1 && pt_nfly == 1);
    pt_complete(0x81, "q", 1, 0);
    pt_cb(pt_arg);
    TEST_ASSERT(xfer(&e, 13, 7, EP1R + 80, 3) && g8(BUF)[0] == 'q' && g8(BUF)[1] == 0xee);
    /* Configure Endpoint dropping an endpoint, or adding it again,
     * cancels its URB */
    intr_in(EP1R + 96);
    TEST_ASSERT(pt_nfly == 1);
    ep1_ctx(1, 1U << 3, 4);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1 && pt_nfly == 0);
    pt_cb(pt_arg);
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0);
    ep1_ctx(1 | 1U << 3, 0, 4);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1);
    intr_in(EP1R);
    TEST_ASSERT(pt_nfly == 1);
    ep1_ctx(1 | 1U << 3, 0, 4);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1 && pt_nfly == 0);
    pt_cb(pt_arg);
    /* and so do Reset Device and Disable Slot */
    intr_in(EP1R);
    TEST_ASSERT(pt_nfly == 1 && run_cmd(17, 1U << 24, 0, NULL) == 1 && pt_nfly == 0);
    pt_cb(pt_arg);
    pt_slot();
    intr_in(EP1R);
    TEST_ASSERT(pt_nfly == 1 && run_cmd(10, 1U << 24, 0, NULL) == 1 && pt_nfly == 0);
    pt_cb(pt_arg);
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0);
    pt_slot();
    /* endpoints it cannot move: isochronous, none of its configuration's,
     * a URB usbfs refuses: stall */
    TEST_ASSERT(u->ops->data(u, 0x83, b, 8) == -EPIPE && u->ops->data(u, 0x84, b, 8) == -EPIPE);
    pt_submit_err = 1;
    TEST_ASSERT(u->ops->data(u, 0x81, b, 8) == -EPIPE);
    pt_submit_err = 0;
    /* a controller reset cancels what is in flight */
    intr_in(EP1R);
    TEST_ASSERT(pt_nfly == 1);
    restart();
    TEST_ASSERT(pt_nfly == 0 && pt_ndone == 1);
    pt_cb(pt_arg);
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0);
    /* one on no controller (no wake): what usbfs finished waits for the
     * next data() -- no more than it asks for -- unless cancelled; a
     * cancel is the endpoint's alone */
    struct usb_dev *v = usb_pt_new(path);
    uint8_t big[16];

    TEST_ASSERT(v != NULL && v->wake == NULL && v->ops->data(v, 0x81, b, 8) == -EAGAIN);
    pt_complete(0x81, "12345678", 8, 0);
    pt_cb(pt_arg);
    memset(b, 0, sizeof(b));
    TEST_ASSERT(v->ops->data(v, 0x81, b, 4) == 4 && memcmp(b, "1234\0", 5) == 0);
    TEST_ASSERT(v->ops->data(v, 0x81, big, 8) == -EAGAIN);
    pt_complete(0x81, "x", 1, 0);
    pt_cb(pt_arg);
    v->ops->cancel(v, 0x81);
    TEST_ASSERT(v->ops->data(v, 0x81, big, 8) == -EAGAIN && pt_nfly == 1);
    TEST_ASSERT(v->ops->data(v, 0x02, big, 16) == -EAGAIN && pt_nfly == 2);
    v->ops->cancel(v, 0x02);
    TEST_ASSERT(pt_nfly == 1 && pt_flying[0]->endpoint == 0x81);
    v->ops->cancel(v, -1);
    TEST_ASSERT(pt_nfly == 0);
    pt_cb(pt_arg);
    TEST_ASSERT(pt_ndone == 0);
    /* no uevents heard yet: none gone, none lent by port path. An empty
     * port lent by its port path is the first to hear them -- and is
     * refused while no socket can be had, as its arrival would go unheard */
    TEST_ASSERT(nl_nsock == 0);
    nl_fail = 1;
    TEST_ASSERT(usb_pt_new("1-1") == NULL && errno == EAFNOSUPPORT && nl_nsock == 0);
    nl_fail = 0;
    struct usb_dev *a = usb_pt_new("1-1");

    TEST_ASSERT(a != NULL && a->absent && nl_nsock == 1 && nl_bound && nl_nadd == 1 && nl_on == 1 &&
                sys_heard == 1);       /* heard before its busnum was read: no arrival missed */
    /* the device goes away: its file no longer watched; on no
     * controller (no detach) there is no one to tell; the uevents still
     * heard, on that one socket */
    pt_gone = 1;
    pt_cb(pt_arg);
    TEST_ASSERT(pt_on == 0 && nl_nsock == 1 && nl_bound && nl_nadd == 1 && nl_on == 1);
    pt_unplug(path, u);
    unlink(path);
}

/* Whether the log holds `want` from entry `at` on. */
static int log_is(const struct pt_call *want, int n, int at)
{
    for (int i = 0; i < n; i++)
        if (at + i >= PT_LOG || pt_log[at + i].req != want[i].req || pt_log[at + i].ifno != want[i].ifno)
            return 0;
    return 1;
}

/* The DM lets go of what it lent (usb_pt_release_all, which it runs at
 * exit): the interfaces it took go back to the Service VM -- all
 * released, then each USBDEVFS_CONNECT so its driver probes it again --
 * once, and nothing else; a device gone is left alone; a call refused is
 * that call's alone, and an EBUSY connect (a sibling's driver took it)
 * no failure. A lend that fails part way gives back what it took. */
static void pt_release(void)
{
    static const struct pt_call both[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_RELEASEINTERFACE, 1 },
        { USBDEVFS_CONNECT, 0 }, { USBDEVFS_CONNECT, 1 },
    };
    static const struct pt_call first[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_CONNECT, 0 },
    };
    char path[32];
    struct usb_dev *b;
    uint8_t buf[8];
    struct stat st;
    FILE *err;
    int saved;

    pt_gone = 0;
    usb_pt_release_all();                       /* what usb_pt() lent */
    pt_file(path);
    /* one usbfs refused: never lent, never given back */
    pt_claim_err = 1;
    TEST_ASSERT(usb_pt_new(path) == NULL);
    pt_claim_err = 0;
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 0);
    /* the second refused: the first given back, at once, and only then */
    pt_claim_err = 2;
    pt_nlog = 0;
    TEST_ASSERT(usb_pt_new(path) == NULL && errno == EBUSY);
    pt_claim_err = 0;
    TEST_ASSERT(pt_nlog >= 2 && log_is(first, 2, pt_nlog - 2));
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 0);
    /* configuration 1's two interfaces, in the order taken */
    TEST_ASSERT(usb_pt_new(path) != NULL);
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4 && log_is(both, 4, 0));
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 0);
    /* configuration 2's one interface; beside it a device gone, which
     * usbfs would answer now: still not asked */
    pt_cfg = 2;
    TEST_ASSERT(usb_pt_new(path) != NULL && (b = usb_pt_new(path)) != NULL);
    pt_cfg = 1;
    pt_gone = 1;
    TEST_ASSERT(b->ops->request(b, get_dev_desc, buf, 8) == -1);
    pt_gone = 0;
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 2 && log_is(first, 2, 0));
    /* every CONNECT refused: each interface of each device still has its calls */
    TEST_ASSERT(usb_pt_new(path) != NULL && (b = usb_pt_new(path)) != NULL);
    pt_connect_err = EINVAL;
    pt_nlog = 0;
    usb_pt_release_all();
    pt_connect_err = 0;
    TEST_ASSERT(pt_nlog == 8 && log_is(both, 4, 0) && log_is(both, 4, 4));
    /* interface 0's CONNECT EBUSY: interface 1 still connected, nothing printed */
    TEST_ASSERT(usb_pt_new(path) != NULL && (err = tmpfile()) != NULL);
    fflush(stderr);
    saved = dup(2);
    TEST_ASSERT(saved >= 0 && dup2(fileno(err), 2) == 2);
    pt_connect_busy = 0;
    pt_nlog = 0;
    usb_pt_release_all();
    pt_connect_busy = -1;
    TEST_ASSERT(dup2(saved, 2) == 2 && close(saved) == 0 && fstat(fileno(err), &st) == 0);
    TEST_ASSERT(pt_nlog == 4 && log_is(both, 4, 0) && st.st_size == 0);
    fclose(err);
    unlink(path);
}

/* The lent device's port, as sysfs and the kernel's uevents name it. */
#define PT_DEVPATH "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/2-3/2-3.4"
#define PT_DEVPATH21 "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/2-1"
#define PT_DEVPATH24 "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/2-4"
#define PT_DEVPATH13 "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb1/1-3"

static int kv(char *m, int n, const char *k, const char *v)
{
    return n + sprintf(m + n, "%s%s", k, v) + 1;
}

/* A uevent as the kernel multicasts it -- "<action>@<devpath>", then
 * KEY=VALUE each NUL-ended, DEVNAME left out when NULL -- its first
 * `cut` bytes (0: all) on the socket, and the DM's loop calls back. */
static const char *nl_product = "46f4/1/0";   /* its PRODUCT */

static void uevent(const char *action, const char *devpath, const char *subsys, const char *devtype,
                   const char *devname, int cut)
{
    char m[1024];
    int n = sprintf(m, "%s@%s", action, devpath) + 1;

    n = kv(m, n, "ACTION=", action);
    n = kv(m, n, "DEVPATH=", devpath);
    n = kv(m, n, "SUBSYSTEM=", subsys);
    n = kv(m, n, "MAJOR=", "189");
    n = kv(m, n, "MINOR=", "131");
    if (devname != NULL)
        n = kv(m, n, "DEVNAME=", devname);
    n = kv(m, n, "DEVTYPE=", devtype);
    n = kv(m, n, "PRODUCT=", nl_product);
    n = kv(m, n, "TYPE=", "0/0/0");
    n = kv(m, n, "BUSNUM=", "002");
    n = kv(m, n, "DEVNUM=", "004");
    n = kv(m, n, "SEQNUM=", "4242");
    TEST_ASSERT(send(nl_w, m, (size_t)(cut != 0 ? cut : n), 0) == (cut != 0 ? cut : n));
    nl_cb(nl_arg);
}

/* Not back: no node opened beyond `opens`, no attach, still gone (asks
 * usbfs nothing), its file not watched, the uevents still heard. */
static int not_back(struct usb_dev *w, int opens)
{
    int n = pt_nioctl;
    uint8_t b[8];

    return nl_nopen == opens && attached == 0 && w->ops->request(w, get_dev_desc, b, 8) == -1 &&
           pt_nioctl == n && pt_on == 0 && nl_on == 1 && nl_nsock == 1;
}

/* Back on node `node` (pt_ino's): its interfaces taken again, attach
 * called once more (`times` in all), its one DM source -- the same, no
 * new one -- watching that node; the guest's requests and transfers
 * reach it. */
static void back_on(struct usb_dev *w, int times, int nadd)
{
    struct stat st;
    uint8_t b[8];
    int k = pt_nctrl, sub;

    TEST_ASSERT(attached == times && attached_dev == w && pt_claimed == 3 && pt_nclaim == 2);
    TEST_ASSERT(pt_nadd == nadd && pt_on == 1 && fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino);
    pt_ctrl_ret = 18;
    TEST_ASSERT(pt_req(w, get_dev_desc, b, 8) == 8 && pt_nctrl == k + 1 && pt_ctrl.wValue == 0x100);
    sub = pt_nsubmit;                           /* the request's own URB, if one, counted before */
    TEST_ASSERT(w->ops->data(w, 0x81, b, 8) == -EAGAIN && pt_nsubmit == sub + 1 && pt_nfly == 1);
    pt_complete(0x81, "ok", 2, 0);
    pt_cb(pt_arg);
    TEST_ASSERT(w->ops->data(w, 0x81, b, 8) == 2 && memcmp(b, "ok", 2) == 0);
}

/* stdout into a temporary file until out_is(); the saved fd it takes. */
static int out_capture(FILE **f)
{
    int saved = -1;

    fflush(stdout);
    TEST_ASSERT((*f = tmpfile()) != NULL && (saved = dup(1)) >= 0 && dup2(fileno(*f), 1) == 1);
    return saved;
}

/* stdout back: whether exactly `want` was printed meanwhile (else shown,
 * with any FAIL line caught in it). */
static int out_is(FILE *f, int saved, const char *want)
{
    char s[1024];
    size_t n;

    if (f == NULL || saved < 0)
        return 0;
    fflush(stdout);
    TEST_ASSERT(dup2(saved, 1) == 1 && close(saved) == 0);
    rewind(f);
    n = fread(s, 1, sizeof(s) - 1, f);
    s[n] = '\0';
    fclose(f);
    if (strcmp(s, want) == 0)
        return 1;
    printf("stdout: \"%s\", want \"%s\"\n", s, want);
    return 0;
}

/* A lent device unplugged and plugged in again on its port (2-3.4): the
 * kernel's add uevent for that port's usb_device brings it back -- the
 * new usbfs node opened, its interfaces taken, the same struct usb_dev
 * and DM source, attach called once -- and nothing else does; again for
 * a second unplug; a return whose lend fails leaves it gone, still
 * listening. At exit it goes back to the Service VM from the new node.
 * Each loss and each return prints one line on stdout; the rest nothing. */
static void pt_replug(void)
{
    static const char gone[] = "dm: usb-pt 2-3.4 gone\n";
    static const struct pt_call first[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_CONNECT, 0 },
    };
    static const struct pt_call both[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_RELEASEINTERFACE, 1 },
        { USBDEVFS_CONNECT, 0 }, { USBDEVFS_CONNECT, 1 },
    };
    char path[32], path2[32], path3[32], m[1024];
    struct usb_dev *w;
    uint8_t b[8];
    int nadd, opens, n, out;
    FILE *f;

    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path);
    strcpy(pt_port, "2-3/2-3.4");
    w = usb_pt_new(path);
    strcpy(pt_port, "");
    TEST_ASSERT(w != NULL && nl_cb != NULL);
    if (w == NULL || nl_cb == NULL)
        return;
    w->detach = on_detach;
    w->attach = on_attach;
    detached = attached = 0;
    nadd = pt_nadd;
    /* gone with a URB in flight: the guest's request finds ENODEV */
    TEST_ASSERT(w->ops->data(w, 0x81, b, 8) == -EAGAIN && pt_nfly == 1);
    out = out_capture(&f);
    pt_gone = 1;
    TEST_ASSERT(w->ops->request(w, get_dev_desc, b, 8) == -1 && detached == 1 && pt_on == 0);
    pt_cb(pt_arg);                              /* the loop's reap, gone: nothing more */
    TEST_ASSERT(nl_nsock == 1 && nl_nadd == 1 && nl_on == 1);
    /* plugged in again: a new node (bus/usb/002/004), the old one's URB
     * gone with it */
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path2);
    strcpy(nl_node, "bus/usb/002/004");
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    opens = nl_nopen;
    /* what does not bring it back: another port (its hub, a device behind
     * it), one of its interfaces, another subsystem, its removal */
    uevent("add", "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/2-3", "usb", "usb_device",
           "bus/usb/002/002", 0);
    TEST_ASSERT(not_back(w, opens));
    uevent("add", PT_DEVPATH ".1", "usb", "usb_device", "bus/usb/002/005", 0);
    TEST_ASSERT(not_back(w, opens));
    uevent("add", PT_DEVPATH, "usb", "usb_interface", "bus/usb/002/004", 0);
    TEST_ASSERT(not_back(w, opens));
    uevent("add", PT_DEVPATH, "usbmisc", "usb_device", "bus/usb/002/004", 0);
    TEST_ASSERT(not_back(w, opens));
    uevent("remove", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
    TEST_ASSERT(not_back(w, opens));
    uevent("add", PT_DEVPATH, "usb", "usb_device", NULL, 0);         /* no DEVNAME */
    TEST_ASSERT(not_back(w, opens));
    /* malformed: empty, a bare header, cut short inside DEVTYPE's value
     * (after a whole one of the same layout, whose node is not there:
     * opened, ENOENT, and nothing more) */
    TEST_ASSERT(send(nl_w, m, 0, 0) == 0);
    nl_cb(nl_arg);
    TEST_ASSERT(not_back(w, opens));
    n = sprintf(m, "add@%s", PT_DEVPATH);
    TEST_ASSERT(send(nl_w, m, (size_t)n, 0) == n);
    nl_cb(nl_arg);
    TEST_ASSERT(not_back(w, opens));
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/099", 0);
    TEST_ASSERT(not_back(w, opens + 1));
    n = sprintf(m, "add@%s", PT_DEVPATH) + 1;
    n = kv(m, n, "ACTION=", "add");
    n = kv(m, n, "DEVPATH=", PT_DEVPATH);
    n = kv(m, n, "SUBSYSTEM=", "usb");
    n = kv(m, n, "MAJOR=", "189");
    n = kv(m, n, "MINOR=", "131");
    n = kv(m, n, "DEVNAME=", "bus/usb/002/004");
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", n + (int)strlen("DEVTYPE=usb_dev"));
    TEST_ASSERT(not_back(w, opens + 1));
    TEST_ASSERT(pt_nclaim == 0);
    TEST_ASSERT(out_is(f, out, gone));
    /* its add: back, on the new node */
    out = out_capture(&f);
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
    TEST_ASSERT(nl_nopen == opens + 2);
    back_on(w, 1, nadd);
    /* the same add again (it is back): nothing */
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
    TEST_ASSERT(nl_nopen == opens + 2 && attached == 1);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 back on /dev/bus/usb/002/004\n"));
    /* gone again (the loop's reap finds ENODEV), back on a third node
     * (bus/usb/002/005) -- whose second interface usbfs first refuses:
     * the first given back, still gone, still listening */
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    TEST_ASSERT(detached == 2 && pt_on == 0 && nl_on == 1 && nl_nsock == 1);
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path3);
    strcpy(nl_node, "bus/usb/002/005");
    strcpy(nl_file, path3);
    pt_claim_err = 2;
    pt_nlog = 0;
    attached = 0;
    opens = nl_nopen;
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/005", 0);
    pt_claim_err = 0;
    TEST_ASSERT(pt_nlog >= 2 && log_is(first, 2, pt_nlog - 2));
    TEST_ASSERT(not_back(w, opens + 1));
    TEST_ASSERT(out_is(f, out, gone));
    attached = 1;
    pt_claimed = pt_nclaim = 0;
    out = out_capture(&f);
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/005", 0);
    TEST_ASSERT(nl_nopen == opens + 2 && nl_nsock == 1 && nl_nadd == 1);
    back_on(w, 2, nadd);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 back on /dev/bus/usb/002/005\n"));
    /* the DM's exit: its interfaces back to the Service VM, on the new node */
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4 && log_is(both, 4, 0));
    unlink(path);
    unlink(path2);
    unlink(path3);
}

/* A device lent by its node is that device alone: identity its device
 * descriptor's idVendor, idProduct and bcdDevice (what usbfs read()
 * gives first) and its port's sysfs serial ("" if none), from its lend.
 * Another device back on its port (any of the four not the same) is not
 * lent -- its file closed, usbfs asked nothing, no DM source, no attach,
 * one line on stdout -- and the device stays gone, still listening: when
 * it comes back itself it is lent. Lent by its port path, the port takes
 * whatever comes back. */
static void pt_ident(void)
{
    static const struct {
        int at;
        uint8_t v;
        const char *serial;
    } other[] = {
        { 8, 0x28, "hyper-usb-one\n" },        /* idVendor 0x0628 */
        { 10, 0x02, "hyper-usb-one\n" },       /* idProduct 0x0002 */
        { 13, 0x01, "hyper-usb-one\n" },       /* bcdDevice 0x0100 */
        { -1, 0, "hyper-usb-two\n" },
        { -1, 0, NULL },                        /* no serial */
    };
    static const char gone[] = "dm: usb-pt 2-3.4 gone\n";
    char path[32], path2[32];
    struct usb_dev *w;
    int nadd, opens, out, fdn, n;
    FILE *f;

    /* lent by its node, with a serial; unplugged */
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_serial = "hyper-usb-one\n";
    pt_file(path);
    strcpy(pt_port, "2-3/2-3.4");
    w = usb_pt_new(path);
    strcpy(pt_port, "");
    TEST_ASSERT(w != NULL && nl_cb != NULL);
    if (w == NULL || nl_cb == NULL) {
        pt_serial = NULL;
        unlink(path);
        return;
    }
    w->detach = on_detach;
    w->attach = on_attach;
    detached = attached = 0;
    nadd = pt_nadd;
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    pt_gone = 0;
    TEST_ASSERT(detached == 1 && pt_on == 0 && out_is(f, out, gone));
    unlink(path);
    /* back as another device: not lent */
    strcpy(nl_node, "bus/usb/002/004");
    for (unsigned k = 0; k < sizeof(other) / sizeof(other[0]); k++) {
        pt_serial = other[k].serial;
        pt_file_as(path2, other[k].at, other[k].v);
        strcpy(nl_file, path2);
        pt_claimed = pt_nclaim = 0;
        pt_nlog = 0;
        opens = nl_nopen;
        out = out_capture(&f);
        fdn = dup(2);
        close(fdn);
        uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
        TEST_ASSERT((n = dup(2)) == fdn);
        close(n);
        TEST_ASSERT(pt_nclaim == 0 && pt_nlog == 0 && pt_nadd == nadd && not_back(w, opens + 1));
        TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 back as another device, not lent\n"));
        unlink(path2);
    }
    /* the device itself back: lent */
    pt_serial = "hyper-usb-one\n";
    pt_file(path2);
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    out = out_capture(&f);
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
    back_on(w, 1, nadd);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 back on /dev/bus/usb/002/004\n"));
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4);
    unlink(path2);
    /* lent by its port path: another device back is lent */
    pt_file(path);
    strcpy(nl_file, path);
    w = usb_pt_new("2-3.4");
    TEST_ASSERT(w != NULL);
    if (w == NULL) {
        pt_serial = NULL;
        unlink(path);
        return;
    }
    w->detach = on_detach;
    w->attach = on_attach;
    detached = attached = 0;
    nadd = pt_nadd;
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    pt_gone = 0;
    pt_serial = "hyper-usb-two\n";
    pt_file_as(path2, 8, 0x28);
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
    back_on(w, 1, nadd);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 gone\ndm: usb-pt 2-3.4 back on /dev/bus/usb/002/004\n"));
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4);
    pt_serial = NULL;
    unlink(path);
    unlink(path2);
}

/* A device lent by its node comes back on another port. A usb_device
 * add or bind on a port path (a root hub's is none: not opened) whose
 * PRODUCT is its own opens its node and reads its identity there, the
 * serial the new port's (its old port's is gone with it); another
 * PRODUCT is not opened; another device opened (its serial another) is
 * closed again, usbfs asked nothing, nothing printed. The device itself:
 * on a port of the other speed class (the new port's sysfs speed, 5000
 * and up SuperSpeed) not lent, usbfs asked nothing, one line; on a port
 * another lent device holds (here lent by that port path, absent; and
 * once more after that one's return there failed) not lent, and that
 * one is; else lent there as on its own port, its port now the new one
 * -- one line before its back line, once lent (a lend that fails prints
 * nothing and keeps the old port) -- for its next loss and return and
 * for a lend of that port. Lent by its port path, a device on another
 * port is not even opened. */
static void pt_follow(void)
{
    static const struct {
        int at;
        uint8_t v;
        const char *serial, *product;
        int opened;
    } other[] = {
        { 8, 0x28, "hyper-usb-one\n", "628/1/0", 0 },     /* idVendor 0x0628 */
        { -1, 0, "hyper-usb-two\n", "627/1/0", 1 },
    };
    static const struct pt_call both[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_RELEASEINTERFACE, 1 },
        { USBDEVFS_CONNECT, 0 }, { USBDEVFS_CONNECT, 1 },
    };
    char path[32], path2[32], path3[32];
    struct usb_dev *w, *x, *v;
    struct stat st;
    int nadd, opens, out, fdn, n, k;
    FILE *f;

    /* lent by its node on 2-3.4, with a serial; unplugged */
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_serial = "hyper-usb-one\n";
    nl_product = "627/1/0";                     /* pt_desc's */
    pt_file(path);
    strcpy(pt_port, "2-3/2-3.4");
    w = usb_pt_new(path);
    strcpy(pt_port, "");
    TEST_ASSERT(w != NULL && nl_cb != NULL);
    if (w == NULL || nl_cb == NULL) {
        pt_serial = NULL;
        unlink(path);
        return;
    }
    w->detach = on_detach;
    w->attach = on_attach;
    detached = attached = 0;
    nadd = pt_nadd;
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    pt_gone = 0;
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 gone\n"));
    TEST_ASSERT(detached == 1 && pt_on == 0);
    unlink(path);
    pt_serial34_gone = 1;
    /* a root hub's add: not opened */
    out = out_capture(&f);
    pt_file(path2);
    strcpy(nl_node, "bus/usb/002/001");
    strcpy(nl_file, path2);
    opens = nl_nopen;
    uevent("add", "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2", "usb", "usb_device",
           "bus/usb/002/001", 0);
    TEST_ASSERT(not_back(w, opens));
    unlink(path2);
    /* another device on 2-4: another idVendor, not opened; the same one
     * with another serial, opened, closed; usbfs asked nothing */
    strcpy(nl_node, "bus/usb/002/006");
    for (k = 0; k < (int)(sizeof(other) / sizeof(other[0])); k++) {
        pt_serial = other[k].serial;
        nl_product = other[k].product;
        pt_file_as(path2, other[k].at, other[k].v);
        strcpy(nl_file, path2);
        pt_claimed = pt_nclaim = 0;
        pt_nlog = 0;
        opens = nl_nopen;
        fdn = dup(2);
        close(fdn);
        uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/006", 0);
        TEST_ASSERT((n = dup(2)) == fdn);
        close(n);
        TEST_ASSERT(pt_nclaim == 0 && pt_nlog == 0 && pt_nadd == nadd && not_back(w, opens + other[k].opened));
        unlink(path2);
    }
    nl_product = "627/1/0";
    TEST_ASSERT(out_is(f, out, ""));
    /* itself on 1-3, high speed: not lent, closed, usbfs asked nothing */
    pt_serial = "hyper-usb-one\n";
    pt_file(path2);
    strcpy(nl_node, "bus/usb/001/003");
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    pt_nlog = 0;
    opens = nl_nopen;
    out = out_capture(&f);
    fdn = dup(2);
    close(fdn);
    uevent("add", PT_DEVPATH13, "usb", "usb_device", "bus/usb/001/003", 0);
    TEST_ASSERT((n = dup(2)) == fdn);
    close(n);
    TEST_ASSERT(pt_nclaim == 0 && pt_nlog == 0 && pt_nadd == nadd && not_back(w, opens + 1));
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 back on 1-3 at another speed, not lent\n"));
    unlink(path2);
    /* itself on 2-4: its add's lend fails (interface 1's claim refused),
     * nothing printed; its bind lends it on its same DM source */
    pt_file(path2);
    strcpy(nl_node, "bus/usb/002/006");
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    out = out_capture(&f);
    pt_claim_err = 2;
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/006", 0);
    pt_claim_err = 0;
    TEST_ASSERT(out_is(f, out, ""));
    TEST_ASSERT(attached == 0 && pt_nadd == nadd);
    pt_claimed = pt_nclaim = 0;
    out = out_capture(&f);
    uevent("bind", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/006", 0);
    back_on(w, 1, nadd);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 now on 2-4\ndm: usb-pt 2-4 back on /dev/bus/usb/002/006\n"));
    /* 2-4 is its port: lent again by that port path, refused */
    if (attached == 1) {
        errno = 0;
        TEST_ASSERT(usb_pt_new("2-4") == NULL && errno == EBUSY);
    }
    /* unplugged and plugged in again there: as on any port of its own */
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path3);
    strcpy(nl_node, "bus/usb/002/007");
    strcpy(nl_file, path3);
    pt_claimed = pt_nclaim = 0;
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/007", 0);
    back_on(w, 2, nadd);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-4 gone\ndm: usb-pt 2-4 back on /dev/bus/usb/002/007\n"));
    TEST_ASSERT(detached == 2);
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4 && log_is(both, 4, 0));
    unlink(path2);
    unlink(path3);
    /* v lent by port path 2-4 (empty: absent), x by its node on 2-3.4;
     * x unplugged, then itself on 2-4: v's lend there fails on the add,
     * v lent on the bind, x not on either */
    pt_serial34_gone = 0;
    v = usb_pt_new("2-4");
    pt_file(path);
    strcpy(pt_port, "2-3/2-3.4");
    x = usb_pt_new(path);
    strcpy(pt_port, "");
    TEST_ASSERT(x != NULL && v != NULL && v->absent);
    if (x == NULL || v == NULL) {
        pt_serial = NULL;
        unlink(path);
        return;
    }
    x->detach = v->detach = on_detach;
    x->attach = v->attach = on_attach;
    attached = 0;
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    pt_gone = 0;
    unlink(path);
    pt_file(path2);
    TEST_ASSERT(stat(path2, &st) == 0);
    pt_ino2 = st.st_ino;                        /* v's file, for its release */
    strcpy(nl_node, "bus/usb/002/008");
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    pt_claim_err = 2;
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/008", 0);
    pt_claim_err = 0;
    TEST_ASSERT(attached == 0 && pt_nclaim == 1);          /* v: interface 0 */
    pt_claimed = pt_nclaim = 0;
    uevent("bind", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/008", 0);
    TEST_ASSERT(attached == 1 && attached_dev == v && pt_nclaim == 2);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 gone\ndm: usb-pt 2-4 back on /dev/bus/usb/002/008\n"));
    /* x itself back on 2-3.4 */
    pt_file(path3);
    strcpy(nl_node, "bus/usb/002/009");
    strcpy(nl_file, path3);
    pt_claimed = pt_nclaim = 0;
    attached = 0;
    out = out_capture(&f);
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/009", 0);
    TEST_ASSERT(attached == 1 && attached_dev == x && pt_nclaim == 2);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 back on /dev/bus/usb/002/009\n"));
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 8);
    pt_ino2 = 0;
    unlink(path2);
    unlink(path3);
    /* lent by its port path 2-3.4 (node 002/004), unplugged: the device on
     * 2-4 not opened; back on 2-3.4 */
    pt_file(path);
    strcpy(nl_node, "bus/usb/002/004");
    strcpy(nl_file, path);
    v = usb_pt_new("2-3.4");
    TEST_ASSERT(v != NULL);
    if (v == NULL) {
        pt_serial = NULL;
        unlink(path);
        return;
    }
    v->detach = on_detach;
    v->attach = on_attach;
    attached = 0;
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    pt_gone = 0;
    pt_file(path2);
    strcpy(nl_node, "bus/usb/002/010");
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    opens = nl_nopen;
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/010", 0);
    TEST_ASSERT(not_back(v, opens) && pt_nclaim == 0);
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/010", 0);
    TEST_ASSERT(attached == 1 && attached_dev == v && pt_nclaim == 2);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 gone\ndm: usb-pt 2-3.4 back on /dev/bus/usb/002/010\n"));
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4);
    pt_serial = NULL;
    nl_product = "46f4/1/0";
    unlink(path);
    unlink(path2);
}

/* A keeper case: what the DM's child did, the DM dead. */
struct kp_out {
    int dm;                     /* the DM's wait status */
    int forks;                  /* the DM's forks */
    int left;                   /* a child of the DM still there 5 s after it (killed then) */
    int n;                      /* usbfs calls by any child of the DM: the keeper's */
    struct pt_call calls[8];
    ino_t inos[8];
    int stray;                  /* an fd the keeper held that it was not given */
    int back;                   /* the DM's own RELEASEINTERFACE and CONNECT calls */
    int early;                  /* the keeper's usbfs calls before the DM's last one */
};

static char kp_file[32], kp_file2[32];          /* a device's usbfs file; another's (pt_ino2) */

/* Child `pid` reaped within 5 s, else killed: 1 if it had to be. A
 * child already reaped (by the DM) is gone. */
static int kp_reap(pid_t pid, int *status)
{
    for (int i = 0; i < 500; i++) {
        pid_t r = waitpid(pid, status, WNOHANG);

        if (r == pid || (r < 0 && errno == ECHILD))
            return 0;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    (void)waitpid(pid, status, 0);
    return 1;
}

static int kp_read(struct kp_rec *r, int max)
{
    int fd = openat(AT_FDCWD, kp_path, O_RDONLY), n;

    if (fd < 0)
        return 0;
    n = (int)(read(fd, r, sizeof(*r) * (size_t)max) / (ssize_t)sizeof(*r));
    close(fd);
    return n < 0 ? 0 : n;
}

/* The DM, in a child of its own (its stdout /dev/null), runs `dm`, which
 * dies its way; then it and every child it forked are reaped. */
static void kp_run(void (*dm)(void), struct kp_out *o)
{
    struct kp_rec r[96];
    int fd, n, st, last = -1;                   /* last: the DM's last usbfs call */
    pid_t d;

    memset(o, 0, sizeof(*o));
    fd = openat(AT_FDCWD, kp_path, O_WRONLY | O_TRUNC);
    TEST_ASSERT(fd >= 0);
    if (fd >= 0)
        close(fd);
    fflush(stdout);
    fflush(stderr);
    d = fork();
    if (d == 0) {
        int nul = openat(AT_FDCWD, "/dev/null", O_WRONLY);

        if (nul >= 0 && dup2(nul, 1) == 1)
            close(nul);
        fork_tries = 0;
        fork_last = 0;
        dm();
        _exit(0);
    }
    TEST_ASSERT(d > 0);
    if (d <= 0)
        return;
    TEST_ASSERT(!kp_reap(d, &o->dm));
    n = kp_read(r, 96);
    for (int i = 0; i < n; i++)
        if (r[i].what == KP_FORK && r[i].pid == d) {
            o->forks++;
            o->left |= kp_reap(r[i].child, &st);
        }
    n = kp_read(r, 96);
    for (int i = 0; i < n; i++)
        if (r[i].what == KP_CALL && r[i].pid == d)
            last = i;
    for (int i = 0; i < n; i++) {
        if (r[i].what != KP_CALL)
            continue;
        if (r[i].pid == d) {
            o->back += r[i].call.req == USBDEVFS_RELEASEINTERFACE || r[i].call.req == USBDEVFS_CONNECT;
            continue;
        }
        if (o->n < 8) {
            o->calls[o->n] = r[i].call;
            o->inos[o->n] = r[i].ino;
        }
        o->n++;
        o->early += i < last;
        o->stray |= r[i].stray;
    }
}

/* Whether the keeper's calls were `want`'s `n`, each on file `ino`. */
static int kp_calls(const struct kp_out *o, const struct pt_call *want, int n, ino_t ino)
{
    if (o->n != n)
        return 0;
    for (int i = 0; i < n; i++)
        if (o->calls[i].req != want[i].req || o->calls[i].ifno != want[i].ifno || o->inos[i] != ino)
            return 0;
    return 1;
}

static int is_fifo(int fd)
{
    struct stat st;

    return fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode);
}

static int killed(int status)
{
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
}

static int exited(int status, int code)
{
    return WIFEXITED(status) && WEXITSTATUS(status) == code;
}

/* The DMs of the cases. An exit code 3 and up: a step before its death failed. */
static void kp_die(void)
{
    int marker[2];

    /* an fd of the DM's, neither a socket nor a usbfs file */
    if (pipe(marker) != 0 || usb_pt_new(kp_file) == NULL)
        _exit(3);
    /* another device, whose second interface usbfs refuses: given back by the DM */
    pt_claim_err = 2;
    if (usb_pt_new(kp_file2) != NULL)
        _exit(4);
    raise(SIGKILL);
}

static void kp_exit(void)
{
    if (usb_pt_new(kp_file) == NULL)
        _exit(3);
    exit(0);                                    /* atexit: usb_pt_release_all */
}

/* lent by node on port 2-3.4, unplugged */
static struct usb_dev *kp_unplugged(void)
{
    struct usb_dev *w;
    uint8_t b[8];

    strcpy(pt_port, "2-3/2-3.4");
    if ((w = usb_pt_new(kp_file)) == NULL)
        _exit(3);
    pt_gone = 1;
    if (w->ops->request(w, get_dev_desc, b, 8) != -1)
        _exit(4);
    return w;
}

static void kp_lost(void)
{
    (void)kp_unplugged();
    raise(SIGKILL);
}

/* unplugged, then back on a new node: kp_file2 */
static void kp_back(void)
{
    struct usb_dev *w;
    uint8_t b[8];

    /* before the lend: the keeper, forked then, opens that node too */
    strcpy(nl_node, "bus/usb/002/004");
    strcpy(nl_file, kp_file2);
    w = kp_unplugged();
    pt_gone = 0;
    uevent("add", PT_DEVPATH, "usb", "usb_device", "bus/usb/002/004", 0);
    if (pt_req(w, get_dev_desc, b, 8) < 0 || pt_at != pt_ino2)
        _exit(5);
    raise(SIGKILL);
}

/* the keeper's pipe closed while the DM lives on a while: the keeper
 * waits for the DM's claims to go (its file released, when it dies)
 * before its calls */
static void kp_late(void)
{
    struct usb_dev *w = usb_pt_new(kp_file);
    uint8_t b[8];

    if (w == NULL)
        _exit(3);
    for (int fd = 3; fd < 1024; fd++)          /* the pipe's write end: the one FIFO opened write-only */
        if (fcntl(fd, F_GETFL) >= 0 && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY && is_fifo(fd))
            close(fd);
    usleep(300000);
    if (pt_req(w, get_dev_desc, b, 8) < 0)             /* the DM's last usbfs call */
        _exit(4);
    raise(SIGKILL);
}

/* the keeper killed first: what the DM later tells it costs the DM nothing */
static void kp_orphan(void)
{
    signal(SIGPIPE, SIG_DFL);
    if (usb_pt_new(kp_file) == NULL)
        _exit(3);
    if (fork_last > 0) {
        kill(fork_last, SIGKILL);
        (void)waitpid(fork_last, NULL, 0);
    }
    usb_pt_release_all();
    _exit(0);
}

/* killed in a port reset: its interfaces released, not yet taken back */
static void kp_reset(void)
{
    struct usb_dev *w = usb_pt_new(kp_file);

    if (w == NULL)
        _exit(3);
    pt_reset_die = 1;
    for (int k = 0; k < 4 && w->ops->reset(w) == -EAGAIN; k++)
        loop_pass();
    _exit(4);
}

/* fork fails: lent all the same, one line on stderr. The exit code a
 * bit per failure: 1 not lent, 2 not one fork tried, 4 not one line. */
static void kp_nofork(void)
{
    FILE *err = tmpfile();
    int bad = 0;
    char s[256];
    size_t n;

    if (err == NULL || dup2(fileno(err), 2) != 2)
        _exit(64);
    fork_err = 1;
    if (usb_pt_new(kp_file) == NULL)
        bad |= 1;
    fork_err = 0;
    if (fork_tries != 1)
        bad |= 2;
    fflush(stderr);
    rewind(err);
    n = fread(s, 1, sizeof(s) - 1, err);
    s[n] = '\0';
    if (n == 0 || strchr(s, '\n') != s + n - 1)
        bad |= 4;
    _exit(bad);
}

/* A DM that dies however it dies (SIGKILL, a crash: no atexit) still
 * gives back what it lent: at its first lend it forks a keeper, told
 * the usbfs node of each device it lent and, when the DM is gone (its
 * files, which hold the claims, released with it; not before), connects
 * each interface again, on that node, and exits; it keeps no fd it was
 * not given. Once the DM gave everything back itself (its exit) the
 * keeper exits doing nothing; a device the DM gave back, or lost
 * (unplugged), the keeper no longer holds, and one back on a new node
 * it holds by that node, as one killed in a port reset, its interfaces
 * released. A keeper killed first costs the DM nothing; a fork that
 * fails, one line on stderr, the lend goes on. */
static void pt_keeper(void)
{
    static const struct pt_call both[] = { { USBDEVFS_CONNECT, 0 }, { USBDEVFS_CONNECT, 1 } };
    struct kp_out o;
    ino_t ino2;
    int fd;

    usb_pt_release_all();                       /* the keeper of the lends before, if any, done */
    pt_gone = pt_gone2 = 0;
    pt_claim_err = 0;
    pt_cfg = 1;
    strcpy(pt_port, "");
    kp_main = getpid();
    TEST_ASSERT(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    strcpy(kp_path, "/tmp/usbpt-kp-XXXXXX");
    fd = mkstemp(kp_path);
    TEST_ASSERT(fd >= 0);
    if (fd < 0) {
        kp_path[0] = '\0';
        return;
    }
    close(fd);
    pt_file(kp_file2);
    ino2 = pt_ino;
    pt_file(kp_file);
    pt_ino2 = ino2;
    /* killed: the keeper forked once, gives back the device (not the
     * one the DM gave back), then exits; it held only the file it opened */
    kp_run(kp_die, &o);
    TEST_ASSERT(killed(o.dm) && !o.left);
    TEST_ASSERT(o.forks == 1);
    TEST_ASSERT(kp_calls(&o, both, 2, pt_ino) && o.early == 0);
    TEST_ASSERT(o.stray == 0);
    /* a normal exit: given back once, by the DM */
    kp_run(kp_exit, &o);
    TEST_ASSERT(exited(o.dm, 0) && !o.left && o.back == 4);
    TEST_ASSERT(o.forks == 1 && o.n == 0);
    /* unplugged, then killed: its old file not asked */
    kp_run(kp_lost, &o);
    TEST_ASSERT(killed(o.dm) && !o.left && o.n == 0);
    TEST_ASSERT(o.forks == 1);
    /* unplugged, back on a new file, then killed: given back there */
    kp_run(kp_back, &o);
    TEST_ASSERT(killed(o.dm) && !o.left);
    TEST_ASSERT(o.forks == 1);
    TEST_ASSERT(kp_calls(&o, both, 2, pt_ino2) && o.stray == 0);
    /* its pipe closed early: given back only once the DM is gone */
    kp_run(kp_late, &o);
    TEST_ASSERT(killed(o.dm) && !o.left && o.forks == 1);
    TEST_ASSERT(kp_calls(&o, both, 2, pt_ino) && o.early == 0);
    /* the keeper killed first: the DM exits as ever, given back */
    kp_run(kp_orphan, &o);
    TEST_ASSERT(exited(o.dm, 0) && o.back == 4);
    TEST_ASSERT(o.forks == 1);
    /* killed between a port reset's release and its claim: given back */
    kp_run(kp_reset, &o);
    TEST_ASSERT(killed(o.dm) && !o.left && o.forks == 1 && o.back == 2);
    TEST_ASSERT(kp_calls(&o, both, 2, pt_ino) && o.early == 0);
    /* fork fails */
    kp_run(kp_nofork, &o);
    TEST_ASSERT(WIFEXITED(o.dm) && (WEXITSTATUS(o.dm) & ~7) == 0);
    TEST_ASSERT((WEXITSTATUS(o.dm) & 1) == 0);          /* lent */
    TEST_ASSERT((WEXITSTATUS(o.dm) & 2) == 0);          /* one fork tried */
    TEST_ASSERT((WEXITSTATUS(o.dm) & 4) == 0);          /* one line on stderr */
    pt_ino2 = 0;
    strcpy(pt_port, "");
    unlink(kp_file);
    unlink(kp_file2);
    unlink(kp_path);
    kp_path[0] = '\0';
}

/* A lent device plugged in and on SuperSpeed port `port` (its PSC just
 * read), slot 1 free: the guest enumerates it anew -- port reset, Enable
 * Slot, Address Device -- and its control transfer reaches usbfs. */
static void pt_enum(unsigned port)
{
    uint64_t sc = 0x410 + 0x10 * port;          /* its PORTSC */
    struct trb e;
    unsigned slot;
    int k = pt_nctrl;

    wr32(sc, 0x200 | 0x20000);                  /* CSC cleared */
    wr32(sc, 0x200 | 0x10);                     /* PR */
    TEST_ASSERT(psc_after(port, &e) && (rd32(sc) & 3) == 3);
    wr32(sc, 0x200 | 0x200000);                 /* PRC cleared */
    TEST_ASSERT(run_cmd(9, 0, 0, &slot) == 1 && slot == 1);
    e0i = 0;
    address_ctx(3, port);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    pt_ctrl_ret = 18;
    get_desc(0x80, 0x100, 18, 18);
    TEST_ASSERT(pt_nctrl == k + 1 && pt_ctrl.wValue == 0x100);
}

#define PT_DEVPATH2 "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/2-2"

/* A device lent by its port path (sysfs's name, B-P[.P...]: numbers
 * from 1 with no leading zero, one '-', '.'s), on a controller of its
 * own: anything else that has no '/' refused before sysfs is read; a '/'
 * makes it a usbfs node, as before. A device there is lent from the
 * node its busnum and devnum name, as by that node. An empty port lends
 * a device not there (absent), at the speed of its bus's root hub, with
 * no file and no DM source, and the controller leaves its port empty --
 * no event, and no other device on it -- until the port's uevent lends
 * it (an add whose lend fails leaves it so; the bind after it lends it):
 * its new file on its first DM source, the port connected, one Port
 * Status Change, the guest enumerates it. Unplugged and plugged in again
 * it comes back as any lent device, on that same source. Before it came,
 * the DM's exit asks usbfs nothing. */
static void pt_by_port(struct pci_vdev *d)
{
    static const char *const bad[] = {
        "", "2", "2-", "-1", "a-1", "2-a", "2--1", "2-1.", "2-1..2", "2-1.x", "2-1 ", " 2-1",
        "2-03", "02-3", "2-0", "0-1", "2-1.0",  /* sysfs's numbers: 1 and up, no leading zero */
        "1-1.2.3.4.5.6.7.8.9.10.11.12.13.14",   /* past sysfs's names: 32 bytes and more */
    };
    static const struct pt_call both[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_RELEASEINTERFACE, 1 },
        { USBDEVFS_CONNECT, 0 }, { USBDEVFS_CONNECT, 1 },
    }, back0[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_CONNECT, 0 },
    };
    const uint32_t conn = 0x20000 | 4U << 10 | 0x200 | 7U << 5 | 1;    /* CSC, SuperSpeed, PP, Polling, CCS */
    char path[32], path2[32], path3[32];
    struct usb_dev *u, *v;
    struct stat st;
    struct trb e;
    uint8_t b[8];
    int n, nadd, opens, out, src, rc, fdn;
    uint64_t at;
    FILE *f;

    /* refused: not a port path, and a bus with no root hub */
    n = sys_nopen;
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++)
        TEST_ASSERT(usb_pt_new(bad[k]) == NULL && errno == EINVAL);
    TEST_ASSERT(usb_pt_new("../x") == NULL && usb_pt_new("2-1/..") == NULL && sys_nopen == n);
    TEST_ASSERT(usb_pt_new("9-1") == NULL && errno == ENOENT);
    /* 2-3.4, there: its node opened, its interfaces taken, its file
     * watched; its port path is what its loss names */
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path);
    strcpy(nl_node, "bus/usb/002/004");
    strcpy(nl_file, path);
    strcpy(pt_port, "2-3/2-3.4");
    pt_claimed = pt_nclaim = 0;
    nadd = pt_nadd;
    opens = nl_nopen;
    out = out_capture(&f);
    u = usb_pt_new("2-3.4");
    strcpy(pt_port, "");
    TEST_ASSERT(u != NULL && nl_nopen == opens + 1 && pt_claimed == 3 && pt_nclaim == 2);
    if (u == NULL) {
        (void)out_is(f, out, "");
        unlink(path);
        return;
    }
    TEST_ASSERT(u->speed == USB_SPEED_SUPER && !u->absent && pt_nadd == nadd + 1 && pt_events == POLLOUT &&
                pt_on == 1 && fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino);
    pt_gone = 1;
    TEST_ASSERT(u->ops->request(u, get_dev_desc, b, 8) == -1);
    pt_gone = 0;
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-3.4 gone\n"));
    /* empty ports: absent, at their root hub's speed (5000 Mbit/s and
     * up SuperSpeed), no node opened, no DM source, still listening;
     * nothing printed; requests and transfers fail with no usbfs call */
    out = out_capture(&f);
    nadd = pt_nadd;
    opens = nl_nopen;
    n = pt_nioctl;
    TEST_ASSERT((v = usb_pt_new("1-2")) != NULL && v->absent && v->speed == USB_SPEED_HIGH);
    TEST_ASSERT((v = usb_pt_new("3-1.2")) != NULL && v->absent && v->speed == USB_SPEED_SUPER);
    TEST_ASSERT((u = usb_pt_new("2-2")) != NULL && u->absent && u->speed == USB_SPEED_SUPER);
    if (u == NULL) {
        (void)out_is(f, out, "");
        unlink(path);
        return;
    }
    rc = u->ops->data(u, 0x81, b, 8);
    TEST_ASSERT(u->ops->request(u, get_dev_desc, b, 8) == -1 && rc < 0 && rc != -EAGAIN);
    TEST_ASSERT(pt_nadd == nadd && nl_nopen == opens && pt_nioctl == n && nl_nsock == 1 && nl_on == 1);
    TEST_ASSERT(out_is(f, out, ""));
    /* on the controller: its hooks set, its port empty, across resets */
    TEST_ASSERT(xhci_attach(d, 2, u) == -EINVAL);     /* SuperSpeed on a USB 2 port */
    TEST_ASSERT(xhci_attach(d, 3, u) == 0 && u->wake != NULL && u->detach != NULL && u->attach != NULL &&
                rd32(0x440) == 0x2a0);
    TEST_ASSERT(xhci_attach(d, 3, v) == -EBUSY);    /* port 3 kept for u */
    restart();
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    wr32(0x440, 0x200 | 0x10);                  /* a port reset: nothing there */
    TEST_ASSERT(rd32(0x440) == 0x2a0 && !next_event(&e));
    /* the DM's exit before it came: usbfs asked nothing */
    n = pt_nioctl;
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 0 && pt_nioctl == n);
    /* uevents of other ports: nothing */
    pt_file(path2);
    strcpy(nl_node, "bus/usb/002/004");
    strcpy(nl_file, path2);
    pt_claimed = pt_nclaim = 0;
    out = out_capture(&f);
    uevent("add", PT_DEVPATH2 "/2-2.1", "usb", "usb_device", "bus/usb/002/004", 0);
    uevent("add", "/devices/platform/4c000000.pcie/pci0000:00/0000:00:02.0/usb2/2-3", "usb", "usb_device",
           "bus/usb/002/004", 0);
    TEST_ASSERT(nl_nopen == opens && pt_nclaim == 0 && pt_nadd == nadd && rd32(0x440) == 0x2a0 && !next_event(&e));
    /* its add, interface 1's claim refused: interface 0 goes back, its
     * file closed (the lowest free fd the same), no DM source, the port
     * still empty */
    fdn = dup(2);
    close(fdn);
    pt_claim_err = 2;
    pt_nlog = 0;
    uevent("add", PT_DEVPATH2, "usb", "usb_device", "bus/usb/002/004", 0);
    pt_claim_err = 0;
    TEST_ASSERT(nl_nopen == opens + 1 && pt_claimed == 0 && pt_nadd == nadd && pt_nlog >= 2 &&
                log_is(back0, 2, pt_nlog - 2) && rd32(0x440) == 0x2a0 && !next_event(&e));
    TEST_ASSERT((n = dup(2)) == fdn);
    close(n);
    /* its bind: lent, its file on a DM source of its own; on its port */
    pt_claimed = pt_nclaim = 0;
    uevent("bind", PT_DEVPATH2, "usb", "usb_device", "bus/usb/002/004", 0);
    TEST_ASSERT(nl_nopen == opens + 2 && pt_claimed == 3 && pt_nclaim == 2 && pt_nadd == nadd + 1 &&
                pt_events == POLLOUT && pt_on == 1 && fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino);
    TEST_ASSERT(rd32(0x440) == conn && next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 3 && !next_event(&e));
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-2 back on /dev/bus/usb/002/004\n"));
    pt_enum(3);
    /* unplugged (the loop's reap finds ENODEV) with a control request
     * out -- gone with the old file: the next node's first request gets
     * a URB of its own (pt_enum): the port empties; the guest disables
     * its slot; plugged in again on node 002/005: the same DM source,
     * the port connected again */
    at = control(0x80, 6, 0x100, 0, 18);
    while (pt_ctrl_at() < 0 && next_event(&e))
        ;                                       /* answered at once, synchronously */
    memset(g8(at), 0, 48);                      /* off the ring the next slot reuses */
    src = pt_watched;
    out = out_capture(&f);
    pt_gone = 1;
    pt_cb(pt_arg);
    TEST_ASSERT(pt_on == 0 && (rd32(0x440) & 0x20001) == 0x20000 && next_event(&e) && type_of(&e) == 34 &&
                e.p >> 24 == 3 && !next_event(&e));
    TEST_ASSERT(run_cmd(10, 1U << 24, 0, NULL) == 1);
    pt_gone = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path3);
    strcpy(nl_node, "bus/usb/002/005");
    strcpy(nl_file, path3);
    pt_claimed = pt_nclaim = 0;
    uevent("add", PT_DEVPATH2, "usb", "usb_device", "bus/usb/002/005", 0);
    TEST_ASSERT(pt_nclaim == 2 && pt_nadd == nadd + 1 && pt_watched == src && pt_on == 1 &&
                fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino);
    TEST_ASSERT(rd32(0x440) == conn && next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 3 && !next_event(&e));
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-2 gone\ndm: usb-pt 2-2 back on /dev/bus/usb/002/005\n"));
    pt_enum(3);
    /* the DM's exit: its interfaces back to the Service VM, from the new node */
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 4 && log_is(both, 4, 0));
    unlink(path);
    unlink(path2);
    unlink(path3);
}

/* Ports by speed, as each --vusb-pt gets one (xhci_attach_free): the
 * first of its speed's two (1-2 USB 2.0, 3-4 SuperSpeed) that no device
 * has and none left to come back to -- unplugged, or not there yet; none
 * free: -EBUSY, and the device on no controller. `d` has its four ports
 * free, `t` gets a tablet on port 1. */
static void free_ports(struct pci_vdev *d, struct pci_vdev *t)
{
    static struct usb_dev hs[3], ss[3];         /* static: the controllers keep them */
    struct usb_dev *tb = usb_tablet_new(-1);

    for (int i = 0; i < 3; i++) {
        hs[i] = (struct usb_dev){ .ops = &stub_ops, .speed = i == 1 ? USB_SPEED_FULL : USB_SPEED_HIGH };
        ss[i] = (struct usb_dev){ .ops = &stub_ops, .speed = USB_SPEED_SUPER };
    }
    TEST_ASSERT(xhci_attach_free(d, &hs[0]) == 1 && hs[0].hc != NULL && xhci_attach_free(d, &hs[1]) == 2);
    TEST_ASSERT(xhci_attach_free(d, &hs[2]) == -EBUSY && hs[2].hc == NULL && hs[2].detach == NULL);
    TEST_ASSERT(xhci_attach_free(d, &ss[0]) == 3 && ss[0].detach != NULL);
    if (ss[0].detach != NULL)
        ss[0].detach(&ss[0]);                   /* unplugged: port 3 kept for it */
    TEST_ASSERT(xhci_attach_free(d, &ss[1]) == 4);
    TEST_ASSERT(xhci_attach_free(d, &ss[2]) == -EBUSY && ss[2].hc == NULL);
    /* beside the tablet: port 2 alone; port 3 kept for one not there yet */
    for (int i = 0; i < 3; i++) {
        hs[i] = (struct usb_dev){ .ops = &stub_ops, .speed = USB_SPEED_HIGH };
        ss[i] = (struct usb_dev){ .ops = &stub_ops, .speed = USB_SPEED_SUPER, .absent = i == 0 };
    }
    TEST_ASSERT(tb != NULL && xhci_attach(t, 1, tb) == 0);
    TEST_ASSERT(xhci_attach_free(t, &hs[0]) == 2 && xhci_attach_free(t, &hs[1]) == -EBUSY);
    TEST_ASSERT(xhci_attach_free(t, &ss[0]) == 3 && xhci_attach_free(t, &ss[1]) == 4);
    TEST_ASSERT(xhci_attach_free(t, &ss[2]) == -EBUSY && ss[2].hc == NULL);
}

/* Two devices lent at once, on a controller of their own, as main.c
 * lends two --vusb-pt: a, there (its usbfs node; port 2-1), then b, not
 * yet (port path 2-4) -- ports 3 and 4 in that order. b's add brings it
 * alone; each enumerates, its requests to its own file. b unplugged and
 * plugged in again leaves a's port and a's transfer in flight as they
 * were; with both gone, each one's add brings back that one only. At
 * exit both go back to the Service VM, each from its own (new) file. */
static void pt_two(struct pci_vdev *d)
{
    static const struct pt_call both[] = {
        { USBDEVFS_RELEASEINTERFACE, 0 }, { USBDEVFS_RELEASEINTERFACE, 1 },
        { USBDEVFS_CONNECT, 0 }, { USBDEVFS_CONNECT, 1 },
    };
    const uint32_t conn = 0x20000 | 4U << 10 | 0x200 | 7U << 5 | 1;    /* CSC, SuperSpeed, PP, Polling, CCS */
    char pa[32], pa2[32] = "", pb[32], pb2[32] = "", pb3[32] = "";
    void (*a_cb)(void *), (*b_cb)(void *);
    void *a_arg, *b_arg;
    struct usb_dev *a, *b;
    struct usbdevfs_urb *urb;
    ino_t ia, ib;
    uint32_t p3;
    struct trb e;
    uint8_t buf[8];
    int a_fd, b_fd, nadd, opens, n, out;
    FILE *f;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(pb);
    ib = pt_ino;
    pt_file(pa);
    ia = pt_ino;
    pt_ino2 = ib;
    /* a: there, its interfaces taken, its file watched */
    strcpy(pt_port, "2-1");
    pt_claimed = pt_nclaim = 0;
    a = usb_pt_new(pa);
    strcpy(pt_port, "");
    nadd = pt_nadd;
    a_fd = pt_watched;
    a_cb = pt_cb;
    a_arg = pt_arg;
    /* b: not there, nothing watched */
    b = usb_pt_new("2-4");
    TEST_ASSERT(a != NULL && b != NULL);
    if (a == NULL || b == NULL)
        goto out;
    TEST_ASSERT(!a->absent && a->speed == USB_SPEED_SUPER && pt_nclaim == 2);
    TEST_ASSERT(b->absent && b->speed == USB_SPEED_SUPER && pt_nadd == nadd && pt_watched == a_fd);
    /* either lent again -- a's node, b's port path, a node on b's port:
     * refused, no usbfs call, no DM source */
    n = pt_nioctl;
    strcpy(pt_port, "2-1");
    errno = 0;
    TEST_ASSERT(usb_pt_new(pa) == NULL && errno == EBUSY);
    errno = 0;
    TEST_ASSERT(usb_pt_new("2-4") == NULL && errno == EBUSY);
    strcpy(pt_port, "2-4");
    errno = 0;
    TEST_ASSERT(usb_pt_new(pa) == NULL && errno == EBUSY);
    strcpy(pt_port, "");
    TEST_ASSERT(pt_nioctl == n && pt_nclaim == 2 && pt_nadd == nadd && pt_watched == a_fd);
    TEST_ASSERT(xhci_attach_free(d, a) == 3 && xhci_attach_free(d, b) == 4);
    TEST_ASSERT(rd32(0x440) == conn && rd32(0x450) == 0x2a0);
    restart();
    *(uint64_t *)g8(DCBAA + 8) = OCTX;
    wr(0x50, 8, DCBAA);
    /* b's add: b lent on its own DM source and on port 4; a untouched */
    p3 = rd32(0x440);
    strcpy(nl_node, "bus/usb/002/007");
    strcpy(nl_file, pb);
    opens = nl_nopen;
    out = out_capture(&f);
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/007", 0);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-4 back on /dev/bus/usb/002/007\n"));
    TEST_ASSERT(nl_nopen == opens + 1 && pt_nadd == nadd + 1 && pt_watched != a_fd && pt_on == 1);
    b_fd = pt_watched;
    b_cb = pt_cb;
    b_arg = pt_arg;
    TEST_ASSERT(rd32(0x450) == conn && next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 &&
                !next_event(&e) && rd32(0x440) == p3);
    /* each enumerates, its request on its own file: b, then a */
    pt_enum(4);
    TEST_ASSERT(pt_at == ib);
    TEST_ASSERT(run_cmd(10, 1U << 24, 0, NULL) == 1);
    pt_enum(3);
    TEST_ASSERT(pt_at == ia);
    /* a's interrupt IN in flight */
    ep1_ctx(1 | 1U << 3, 0, 3);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1);
    intr_in(EP1R);
    TEST_ASSERT(pt_nfly == 1 && pt_at == ia);
    urb = pt_flying[0];
    /* b unplugged (the loop's reap on its file finds ENODEV): port 4
     * empties; a's port, a's URB and a's DM source as they were */
    p3 = rd32(0x440);
    out = out_capture(&f);
    pt_gone2 = 1;
    b_cb(b_arg);
    TEST_ASSERT((rd32(0x450) & 0x20001) == 0x20000 && next_event(&e) && type_of(&e) == 34 &&
                e.p >> 24 == 4 && !next_event(&e));
    TEST_ASSERT(rd32(0x440) == p3 && pt_nfly == 1 && pt_flying[0] == urb && (pt_fd_off >> b_fd & 1) &&
                !(pt_fd_off >> a_fd & 1));
    /* plugged in again (node 002/008): on b's same source, port 4
     * connected; a's still as it was */
    pt_gone2 = 0;
    pt_file(pb2);
    pt_ino2 = pt_ino;
    pt_ino = ia;
    strcpy(nl_node, "bus/usb/002/008");
    strcpy(nl_file, pb2);
    nadd = pt_nadd;
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/008", 0);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-4 gone\ndm: usb-pt 2-4 back on /dev/bus/usb/002/008\n"));
    TEST_ASSERT(pt_nadd == nadd && !(pt_fd_off >> b_fd & 1) && !(pt_fd_off >> a_fd & 1));
    TEST_ASSERT(rd32(0x450) == conn && next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 &&
                !next_event(&e));
    TEST_ASSERT(rd32(0x440) == p3 && pt_nfly == 1 && pt_flying[0] == urb);
    /* a's transfer completes to the guest */
    pt_complete(0x81, "hi", 2, 0);
    a_cb(a_arg);
    TEST_ASSERT(xfer(&e, 13, 6, EP1R, 3) && memcmp(g8(BUF), "hi", 2) == 0 && !next_event(&e));
    /* both unplugged: each one's port empties */
    wr32(0x450, 0x200 | 0x20000);               /* b's CSC cleared */
    out = out_capture(&f);
    pt_gone = 1;
    a_cb(a_arg);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 3 && !next_event(&e) &&
                (rd32(0x440) & 1) == 0 && (rd32(0x450) & 0x20001) == 1);
    pt_gone2 = 1;
    b_cb(b_arg);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 && !next_event(&e) &&
                (rd32(0x450) & 1) == 0);
    /* a's add (node 002/009): a back alone, on its own file; b still gone */
    pt_gone = 0;
    pt_file(pa2);
    ia = pt_ino;
    strcpy(nl_node, "bus/usb/002/009");
    strcpy(nl_file, pa2);
    opens = nl_nopen;
    uevent("add", PT_DEVPATH21, "usb", "usb_device", "bus/usb/002/009", 0);
    TEST_ASSERT(nl_nopen == opens + 1 && (rd32(0x440) & 1) == 1 && next_event(&e) && type_of(&e) == 34 &&
                e.p >> 24 == 3 && !next_event(&e) && (rd32(0x450) & 1) == 0);
    n = pt_nioctl;
    TEST_ASSERT(b->ops->request(b, get_dev_desc, buf, 8) == -1 && pt_nioctl == n);
    pt_ctrl_ret = 18;
    TEST_ASSERT(pt_req(a, get_dev_desc, buf, 8) == 8 && pt_at == ia);
    /* b's add (node 002/010): b back, a's port as it was */
    p3 = rd32(0x440);
    pt_gone2 = 0;
    pt_file(pb3);
    pt_ino2 = pt_ino;
    pt_ino = ia;
    strcpy(nl_node, "bus/usb/002/010");
    strcpy(nl_file, pb3);
    uevent("add", PT_DEVPATH24, "usb", "usb_device", "bus/usb/002/010", 0);
    TEST_ASSERT(out_is(f, out, "dm: usb-pt 2-1 gone\ndm: usb-pt 2-4 gone\n"
                               "dm: usb-pt 2-1 back on /dev/bus/usb/002/009\n"
                               "dm: usb-pt 2-4 back on /dev/bus/usb/002/010\n"));
    TEST_ASSERT((rd32(0x450) & 1) == 1 && next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 &&
                !next_event(&e) && rd32(0x440) == p3);
    TEST_ASSERT(pt_req(b, get_dev_desc, buf, 8) == 8 && pt_at == pt_ino2);
    /* the DM's exit: each gives back its two interfaces, from its own file */
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_nlog == 8 && log_is(both, 4, 0) && log_is(both, 4, 4));
    n = 0;
    for (int i = 0; i < 8; i++)
        n += pt_log_ino[i] == pt_log_ino[i & 4];
    TEST_ASSERT(n == 8 && ((pt_log_ino[0] == ia && pt_log_ino[4] == pt_ino2) ||
                           (pt_log_ino[0] == pt_ino2 && pt_log_ino[4] == ia)));
out:
    pt_ino2 = 0;
    unlink(pa);
    unlink(pa2);
    unlink(pb);
    unlink(pb2);
    unlink(pb3);
}

/* TDs of chained Normal TRBs (CH), on a controller of their own: a device
 * that moves exactly the bytes the test says, on port 4. */
#define TDR   (GPA + 0x8000)                    /* small rings, 0x200 apart */
#define BIGR  (GPA + 0xa000)                    /* rings of a few hundred TRBs */
#define BIGR2 (GPA + 0x40000)                   /* and of thousands */
#define BIGR3 (GPA + 0x50000)
#define DAT   (GPA + 0x10000)                   /* segment buffers */
#define BIG   (GPA + 0x20000)                   /* one of 128 KB - 1 */
#define TRB_ISP (1U << 2)
#define TRB_CH  (1U << 4)
#define TRB_IOC (1U << 5)
#define TRB_IDT (1U << 6)

static struct {
    struct usb_dev u;
    int ret;                    /* bytes data() moves at most, or its error */
    int calls, ep, len;         /* its calls since ring_at, the last one's */
    uint8_t out[4096];          /* the first bytes an OUT call was given */
} td;

/* The i-th byte an IN transfer returns. */
static uint8_t pat(unsigned i) { return (uint8_t)(i * 31 + 7); }

static int td_request(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len)
{
    (void)u; (void)setup; (void)data; (void)len;
    return -1;
}

static int td_data(struct usb_dev *u, int ep, uint8_t *buf, int len)
{
    int n = td.ret < len ? td.ret : len;

    (void)u;
    td.calls++;
    td.ep = ep;
    td.len = len;
    if (n < 0)
        return n;
    if (ep & 0x80)
        for (int i = 0; i < n; i++)
            buf[i] = pat((unsigned)i);
    else
        memcpy(td.out, buf, len < (int)sizeof(td.out) ? (size_t)len : sizeof(td.out));
    return n;
}

static const struct usb_dev_ops td_ops = { .request = td_request, .data = td_data };

static void normal(uint64_t at, uint64_t buf, uint32_t len, uint32_t flags)
{
    *trb(at) = (struct trb){ .p = buf, .s = len, .c = 1 << 10 | flags | 1 };
}

/* A Link TRB inside a TD: CH set, as Linux sets it. */
static void link_trb(uint64_t at, uint64_t to, uint32_t flags)
{
    *trb(at) = (struct trb){ .p = to, .c = 6 << 10 | TRB_CH | flags | 1 };
}

/* Slot 1's endpoint dci (running or halted) moved to the fresh ring at
 * `to`, cycle 1; events left over dropped, the device's calls counted
 * from 0, the segment buffers 0xee. */
static void ring_at(unsigned dci, uint64_t to)
{
    struct trb e;
    unsigned st;

    while (next_event(&e))
        ;
    st = ep_state(dci);
    if (st != 3)
        TEST_ASSERT(run_cmd(st == 2 ? 14 : 15, 1U << 24 | dci << 16, 0, NULL) == 1);
    TEST_ASSERT(run_cmd(16, 1U << 24 | dci << 16, to | 1, NULL) == 1);
    td.calls = 0;
    memset(g8(DAT), 0xee, 0x1000);
}

/* gpa holds IN bytes from..from+n-1, and the byte past them is untouched. */
static int got(uint64_t gpa, unsigned from, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        if (g8(gpa)[i] != pat(from + i))
            return 0;
    return g8(gpa)[n] == 0xee;
}

static void chained(struct pci_vdev *d)
{
    struct trb e;
    uint64_t r;

    td.u = (struct usb_dev){ .ops = &td_ops, .speed = USB_SPEED_SUPER };
    TEST_ASSERT(xhci_attach(d, 4, &td.u) == 0);
    pt_slot();                                  /* EP 0x81 at DCI 3, 0x02 at DCI 4 */
    td.ret = 0x7fffffff;
    /* IN, three TRBs, a Link with TC between the second and the third:
     * one call for all 180 bytes, scattered back in order; only the last
     * TRB (IOC) has an event; the dequeue pointer past it, cycle 0 */
    r = TDR;
    ring_at(3, r + 0x1d0);
    normal(r + 0x1d0, DAT, 100, TRB_CH | TRB_ISP);
    normal(r + 0x1e0, DAT + 0x200, 50, TRB_CH | TRB_ISP);
    link_trb(r + 0x1f0, r, 2);
    normal(r, DAT + 0x400, 30, TRB_ISP | TRB_IOC);
    trb(r)->c &= ~1U;
    *trb(r + 16) = (struct trb){ .c = 1 };      /* not handed over in cycle 0 */
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 1, 0, r, 3) && !next_event(&e));
    TEST_ASSERT(td.calls == 1 && td.ep == 0x81 && td.len == 180);
    TEST_ASSERT(got(DAT, 0, 100) && got(DAT + 0x200, 100, 50) && got(DAT + 0x400, 150, 30));
    TEST_ASSERT(ep_deq(3) == r + 16 && ep_state(3) == 1);
    /* short on the middle TRB (ISP): its event, 50 left; none after it;
     * the dequeue pointer past the whole TD */
    r = TDR + 0x200;
    ring_at(3, r);
    normal(r, DAT, 100, TRB_CH | TRB_ISP);
    normal(r + 16, DAT + 0x200, 100, TRB_CH | TRB_ISP);
    normal(r + 32, DAT + 0x400, 100, TRB_ISP | TRB_IOC);
    td.ret = 150;
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 50, r + 16, 3) && !next_event(&e));
    TEST_ASSERT(td.calls == 1 && td.len == 300 && got(DAT, 0, 100) && got(DAT + 0x200, 100, 50) &&
                g8(DAT + 0x400)[0] == 0xee && ep_deq(3) == ((r + 48) | 1));
    /* short exactly at a boundary: the TRB that got nothing is the short
     * one (100 left); an IOC TRB filled before it reports Success first */
    r = TDR + 0x400;
    ring_at(3, r);
    normal(r, DAT, 100, TRB_CH | TRB_ISP | TRB_IOC);
    normal(r + 16, DAT + 0x200, 100, TRB_CH | TRB_ISP);
    normal(r + 32, DAT + 0x400, 100, TRB_ISP | TRB_IOC);
    td.ret = 100;
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 1, 0, r, 3) && xfer(&e, 13, 100, r + 16, 3) && !next_event(&e));
    TEST_ASSERT(got(DAT, 0, 100) && g8(DAT + 0x200)[0] == 0xee && ep_deq(3) == ((r + 48) | 1));
    /* a zero-length TRB counts as filled: the next one is short */
    r = TDR + 0x600;
    ring_at(3, r);
    normal(r, DAT, 100, TRB_CH | TRB_ISP);
    normal(r + 16, DAT + 0x200, 0, TRB_CH | TRB_ISP);
    normal(r + 32, DAT + 0x400, 100, TRB_ISP | TRB_IOC);
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 100, r + 32, 3) && !next_event(&e) && ep_deq(3) == ((r + 48) | 1));
    /* short on a TRB without ISP or IOC: the event is the last TRB's
     * (IOC), its residual the whole TD's: 300 - 150 */
    r = TDR + 0x800;
    ring_at(3, r);
    normal(r, DAT, 100, TRB_CH);
    normal(r + 16, DAT + 0x200, 100, TRB_CH);
    normal(r + 32, DAT + 0x400, 100, TRB_IOC);
    td.ret = 150;
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 150, r + 32, 3) && !next_event(&e));
    TEST_ASSERT(got(DAT, 0, 100) && got(DAT + 0x200, 100, 50) && ep_deq(3) == ((r + 48) | 1));
    /* short on a middle TRB with IOC but no ISP: its event, its own
     * residual (50); none after it */
    r = TDR + 0x1400;
    ring_at(3, r);
    normal(r, DAT, 100, TRB_CH);
    normal(r + 16, DAT + 0x200, 100, TRB_CH | TRB_IOC);
    normal(r + 32, DAT + 0x400, 100, TRB_IOC);
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 13, 50, r + 16, 3) && !next_event(&e) && ep_deq(3) == ((r + 48) | 1));
    /* OUT, three TRBs and a Link: the device gets them joined in order;
     * each IOC TRB a Success event */
    r = TDR + 0xa00;
    ring_at(4, r);
    memcpy(g8(DAT), "abc", 3);
    memcpy(g8(DAT + 0x200), "defgh", 5);
    memcpy(g8(DAT + 0x400), "ijkl", 4);
    normal(r, DAT, 3, TRB_CH | TRB_IOC);
    link_trb(r + 16, r + 0x100, 0);
    normal(r + 0x100, DAT + 0x200, 5, TRB_CH);
    normal(r + 0x110, DAT + 0x400, 4, TRB_IOC);
    td.ret = 0x7fffffff;
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 1, 0, r, 4) && xfer(&e, 1, 0, r + 0x110, 4) && !next_event(&e));
    TEST_ASSERT(td.calls == 1 && td.ep == 0x02 && td.len == 12 && memcmp(td.out, "abcdefghijkl", 12) == 0 &&
                ep_deq(4) == ((r + 0x120) | 1));
    /* a TD the guest has not finished (its next TRB not handed over, past
     * a Link too): nothing, the dequeue pointer kept; finished and rung,
     * it completes */
    r = TDR + 0xc00;
    ring_at(3, r);
    normal(r, DAT, 8, TRB_CH | TRB_ISP);
    wr32(0x2004, 3);
    TEST_ASSERT(!next_event(&e) && td.calls == 0 && ep_deq(3) == (r | 1) && ep_state(3) == 1);
    link_trb(r + 16, r + 0x100, 0);
    wr32(0x2004, 3);
    TEST_ASSERT(!next_event(&e) && td.calls == 0 && ep_deq(3) == (r | 1));
    normal(r + 0x100, DAT + 0x200, 8, TRB_ISP | TRB_IOC);
    TEST_ASSERT(!next_event(&e));
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 1, 0, r + 0x100, 3) && !next_event(&e));
    TEST_ASSERT(td.calls == 1 && td.len == 16 && got(DAT, 0, 8) && got(DAT + 0x200, 8, 8) &&
                ep_deq(3) == ((r + 0x110) | 1));
    /* NAKed: the TD waits on its first TRB; the device's wake completes it */
    r = TDR + 0xe00;
    ring_at(3, r);
    normal(r, DAT, 8, TRB_CH | TRB_ISP);
    normal(r + 16, DAT + 0x200, 8, TRB_ISP | TRB_IOC);
    td.ret = -EAGAIN;
    wr32(0x2004, 3);
    TEST_ASSERT(!next_event(&e) && td.calls == 1 && ep_deq(3) == (r | 1) && ep_state(3) == 1);
    td.ret = 16;
    td.u.wake(&td.u, 0x81);
    TEST_ASSERT(xfer(&e, 1, 0, r + 16, 3) && !next_event(&e));
    TEST_ASSERT(td.calls == 2 && td.len == 16 && got(DAT, 0, 8) && got(DAT + 0x200, 8, 8) &&
                ep_deq(3) == ((r + 32) | 1));
    /* and OUT: the call that completes it gets all of it, joined */
    r = TDR + 0x1c00;
    ring_at(4, r);
    memcpy(g8(DAT), "abc", 3);
    memcpy(g8(DAT + 0x200), "defgh", 5);
    normal(r, DAT, 3, TRB_CH);
    normal(r + 16, DAT + 0x200, 5, TRB_IOC);
    td.ret = -EAGAIN;
    wr32(0x2004, 4);
    TEST_ASSERT(!next_event(&e) && td.calls == 1 && ep_deq(4) == (r | 1) && ep_state(4) == 1);
    memset(td.out, 0, sizeof(td.out));
    td.ret = 0x7fffffff;
    td.u.wake(&td.u, 0x02);
    TEST_ASSERT(xfer(&e, 1, 0, r + 16, 4) && !next_event(&e));
    TEST_ASSERT(td.calls == 2 && td.ep == 0x02 && td.len == 8 && memcmp(td.out, "abcdefgh", 8) == 0 &&
                ep_deq(4) == ((r + 32) | 1));
    /* the device stalls a TD of two TRBs: Stall Error on its first, halted */
    r = TDR + 0x1800;
    ring_at(3, r);
    normal(r, DAT, 8, TRB_CH | TRB_ISP);
    normal(r + 16, DAT + 0x200, 8, TRB_ISP | TRB_IOC);
    td.ret = -EPIPE;
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 6, 0, r, 3) && !next_event(&e) && ep_state(3) == 2 && td.calls == 1);
    /* short on a TRB without ISP or IOC, and no IOC on the last: no
     * event at all, the dequeue pointer past the TD */
    r = TDR + 0x1a00;
    ring_at(3, r);
    normal(r, DAT, 100, TRB_CH);
    normal(r + 16, DAT + 0x200, 100, TRB_CH);
    normal(r + 32, DAT + 0x400, 100, 0);
    td.ret = 150;
    wr32(0x2004, 3);
    TEST_ASSERT(!next_event(&e) && td.calls == 1 && got(DAT, 0, 100) && got(DAT + 0x200, 100, 50) &&
                ep_deq(3) == ((r + 48) | 1) && ep_state(3) == 1);
    td.ret = 0x7fffffff;
    /* TRB Error on the TD's first TRB, halted, nothing to the device: a
     * TRB not Normal inside it (Event Data); CH with IDT */
    td.ret = 0x7fffffff;
    r = TDR + 0x1000;
    ring_at(3, r);
    normal(r, DAT, 8, TRB_CH | TRB_ISP);
    *trb(r + 16) = (struct trb){ .c = 7 << 10 | TRB_IOC | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(xfer(&e, 5, 0, r, 3) && !next_event(&e) && ep_state(3) == 2 && td.calls == 0);
    r = TDR + 0x1200;
    ring_at(4, r);
    normal(r, 0x04030201, 4, TRB_CH | TRB_IDT);
    normal(r + 16, DAT, 4, TRB_IOC);
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 5, 0, r, 4) && !next_event(&e) && ep_state(4) == 2 && td.calls == 0);
    /* IDT on a later TRB of the TD, without CH: TRB Error all the same */
    r = TDR + 0x1600;
    ring_at(4, r);
    normal(r, DAT, 4, TRB_CH);
    normal(r + 16, 0x04030201, 4, TRB_IDT | TRB_IOC);
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 5, 0, r, 4) && !next_event(&e) && ep_state(4) == 2 && td.calls == 0);
    /* 1 MiB in all: taken; one byte more: TRB Error */
    r = BIGR;
    ring_at(4, r);
    for (int i = 0; i < 8; i++)
        normal(r + 16 * (unsigned)i, BIG, 0x1ffff, TRB_CH);
    normal(r + 16 * 8, BIG, 8, TRB_IOC);
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 1, 0, r + 16 * 8, 4) && !next_event(&e) && td.calls == 1 && td.len == 1 << 20);
    r = BIGR + 0x100;
    ring_at(4, r);
    for (int i = 0; i < 8; i++)
        normal(r + 16 * (unsigned)i, BIG, 0x1ffff, TRB_CH);
    normal(r + 16 * 8, BIG, 9, TRB_IOC);
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 5, 0, r, 4) && !next_event(&e) && ep_state(4) == 2 && td.calls == 0);
    /* 2064 TRBs: taken, the device gets each one's byte in order; 2065: TRB Error */
    r = BIGR2;
    ring_at(4, r);
    for (unsigned i = 0; i < 2064; i++) {
        g8(DAT)[i] = pat(i);
        normal(r + 16 * i, DAT + i, 1, i < 2063 ? TRB_CH : TRB_IOC);
    }
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 1, 0, r + 16 * 2063, 4) && !next_event(&e) && td.calls == 1 && td.len == 2064);
    int inorder = 1;
    for (unsigned i = 0; i < 2064; i++)
        inorder &= td.out[i] == pat(i);
    TEST_ASSERT(inorder);
    r = BIGR3;
    ring_at(4, r);
    for (unsigned i = 0; i < 2065; i++)
        normal(r + 16 * i, DAT + i, 1, i < 2064 ? TRB_CH : TRB_IOC);
    wr32(0x2004, 4);
    TEST_ASSERT(xfer(&e, 5, 0, r, 4) && !next_event(&e) && ep_state(4) == 2 && td.calls == 0);
}

/* A device that goes away (unplugged in the Service VM): it calls the
 * detach its controller set. It counts what is asked of it after. */
static struct {
    struct usb_dev u;
    int requests, datas, cancels, cancel_ep;
} gone;

static int gone_request(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len)
{
    (void)u; (void)setup; (void)data; (void)len;
    gone.requests++;
    return 0;
}

static int gone_data(struct usb_dev *u, int ep, uint8_t *buf, int len)
{
    (void)u; (void)ep; (void)buf; (void)len;
    gone.datas++;
    return -EAGAIN;                             /* a NAK: the transfer stays in flight */
}

static void gone_cancel(struct usb_dev *u, int ep)
{
    (void)u;
    gone.cancels++;
    gone.cancel_ep = ep;
}

static const struct usb_dev_ops gone_ops = {
    .request = gone_request, .data = gone_data, .cancel = gone_cancel,
};

/* The next event: a USB Transaction Error for the TD at `at` on slot 1's
 * endpoint dci (its residual not checked), which halted. */
static int xact_error(uint64_t at, unsigned dci)
{
    struct trb e;

    return next_event(&e) && type_of(&e) == 32 && e.s >> 24 == 4 && e.p == at && e.c >> 24 == 1 &&
           ((e.c >> 16) & 0x1f) == dci && ep_state(dci) == 2;
}

/* The device on port 4 leaves it, in slot 1 with a transfer in flight: the
 * port empties at once; the slot stays the guest's until Disable Slot,
 * its doorbells answered with no device behind them. Then once more on a
 * halted controller. */
static void unplug(struct pci_vdev *d)
{
    struct trb e;
    uint64_t at;
    int m;

    gone.u = (struct usb_dev){ .ops = &gone_ops, .speed = USB_SPEED_SUPER };
    TEST_ASSERT(xhci_attach(d, 4, &gone.u) == 0 && gone.u.detach != NULL);
    pt_slot();                                  /* EP 0x81 at DCI 3, 0x02 at DCI 4 */
    wr32(0x450, 0x200 | 0x20000 | 0x200000);    /* CSC and PRC cleared, as Linux does */
    intr_in(EP1R);
    TEST_ASSERT(!next_event(&e) && gone.datas == 1);
    wr32(0x24, 0x18);                           /* EINT and PCD cleared */
    gone.cancels = 0;
    m = msis;
    gone.u.detach(&gone.u);
    /* its transfers let go; the port: no connection, disabled, RxDetect,
     * CSC; one Port Status Change Event, interrupting as any event */
    TEST_ASSERT(gone.cancels == 1 && gone.cancel_ep == -1);
    TEST_ASSERT((rd32(0x450) & 0x203e3) == (0x20000 | 0x200 | 5U << 5));
    TEST_ASSERT((rd32(0x24) & 0x18) == 0x18 && msis == m + 1);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 && e.s >> 24 == 1);
    TEST_ASSERT(!next_event(&e));
    /* doorbells for the slot (Linux's, before its hub driver sees the
     * change): no device answers -- USB Transaction Error, halted */
    gone.requests = gone.datas = gone.cancels = 0;
    *trb(EP2R) = (struct trb){ .p = BUF, .s = 16, .c = 1 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 4);
    TEST_ASSERT(xact_error(EP2R, 4) && !next_event(&e));
    at = control(0x80, 6, 0x100, 0, 18);
    TEST_ASSERT(xact_error(at, 1) && !next_event(&e));
    /* then what Linux does on the disconnect: Stop Endpoint for the
     * transfer in flight, endpoints dropped, Disable Slot -- each Success */
    TEST_ASSERT(run_cmd(15, 1U << 24 | 3U << 16, 0, NULL) == 1 && ep_state(3) == 3);
    ep1_ctx(1, 1U << 3 | 1U << 4, 1);
    TEST_ASSERT(run_cmd(12, 1U << 24, ICTX, NULL) == 1 && ep_state(3) == 0 && ep_state(4) == 0);
    TEST_ASSERT(run_cmd(10, 1U << 24, 0, NULL) == 1 && slot_ctx3() == 0);
    /* the port stays empty: a reset enables nothing, Address Device
     * finds no device */
    wr32(0x450, 0x200 | 0x10);
    TEST_ASSERT(!next_event(&e) && (rd32(0x450) & 3) == 0);
    TEST_ASSERT(run_cmd(9, 0, 0, NULL) == 1);
    address_ctx(3, 4);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 4);
    TEST_ASSERT(gone.requests == 0 && gone.datas == 0 && gone.cancels == 0);
    /* and a controller reset leaves it empty */
    restart();
    TEST_ASSERT(rd32(0x450) == (0x200 | 5U << 5) && gone.cancels == 0);
    /* attached again, gone while the controller is halted: CSC, no event
     * -- nor when it runs; the guest reads PORTSC, as after a reset */
    TEST_ASSERT(xhci_attach(d, 4, &gone.u) == 0);
    restart();
    wr32(0x450, 0x200 | 0x20000);
    wr32(0x20, 0);
    wr32(0x24, 0x10);
    gone.u.detach(&gone.u);
    TEST_ASSERT((rd32(0x450) & 0x203e3) == (0x20000 | 0x200 | 5U << 5) && (rd32(0x24) & 0x11) == 0x11);
    TEST_ASSERT(!next_event(&e));
    wr32(0x20, 1 | 4);
    TEST_ASSERT(!next_event(&e) && (rd32(0x450) & 0x20001) == 0x20000);
}

/* The device that left port 4 comes back (its attach, the hook its
 * controller set): connected again, CSC, one Port Status Change Event;
 * the guest enumerates it as new. Told again while there: nothing. Back
 * at a speed the port cannot take: left out. Then back while the
 * controller is halted (the bits, no event), and after a controller reset
 * (the port it left remembered). */
static void replug(struct pci_vdev *d)
{
    const uint32_t conn = 0x20000 | 4U << 10 | 0x200 | 7U << 5 | 1;    /* CSC, SuperSpeed, PP, Polling, CCS */
    struct trb e;
    unsigned slot;
    uint32_t ps;
    uint64_t at;
    int m;

    TEST_ASSERT(xhci_attach(d, 4, &gone.u) == 0 && gone.u.attach != NULL);
    if (gone.u.attach == NULL)
        return;
    pt_slot();
    wr32(0x450, 0x200 | 0x20000 | 0x200000);
    gone.u.detach(&gone.u);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 && !next_event(&e));
    TEST_ASSERT(run_cmd(10, 1U << 24, 0, NULL) == 1);     /* Disable Slot, as Linux's hub driver */
    wr32(0x450, 0x200 | 0x20000);
    TEST_ASSERT((rd32(0x450) & 0x203e3) == (0x200 | 5U << 5));
    wr32(0x450, 0x200 | 0x2000000);             /* the guest's WCE: kept */
    wr32(0x24, 0x18);                           /* EINT and PCD cleared */
    m = msis;
    gone.u.attach(&gone.u);
    TEST_ASSERT(rd32(0x450) == (conn | 0x2000000) && (rd32(0x24) & 0x18) == 0x18 && msis == m + 1);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 && e.s >> 24 == 1);
    TEST_ASSERT(!next_event(&e));
    /* enumerated anew: reset, Enable Slot, Address Device, and a control
     * transfer reaches the device */
    wr32(0x450, 0x200 | 0x20000);
    wr32(0x450, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 4 && (rd32(0x450) & 3) == 3);
    TEST_ASSERT(run_cmd(9, 0, 0, &slot) == 1 && slot == 1);
    address_ctx(3, 4);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    gone.requests = 0;
    at = control(0x21, 0x0a, 0, 0, 0);          /* SET_IDLE */
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && gone.requests == 1);
    /* told again while it is there: the enabled port untouched, no event */
    wr32(0x450, 0x200 | 0x200000);
    ps = rd32(0x450);
    gone.u.attach(&gone.u);
    TEST_ASSERT(rd32(0x450) == ps && (ps & 3) == 3 && !next_event(&e));
    /* back as high speed, on a USB 3 port: left out */
    gone.u.detach(&gone.u);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && !next_event(&e));
    TEST_ASSERT(run_cmd(10, 1U << 24, 0, NULL) == 1);
    wr32(0x450, 0x200 | 0x20000);
    gone.u.speed = USB_SPEED_HIGH;
    gone.u.attach(&gone.u);
    gone.u.speed = USB_SPEED_SUPER;
    TEST_ASSERT((rd32(0x450) & 0x20003) == 0 && !next_event(&e));
    /* gone and back while halted: the bits, no event -- nor when it runs */
    TEST_ASSERT(xhci_attach(d, 4, &gone.u) == 0);
    restart();
    wr32(0x450, 0x200 | 0x20000);
    gone.u.detach(&gone.u);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && !next_event(&e));
    wr32(0x450, 0x200 | 0x20000);
    wr32(0x20, 0);
    wr32(0x24, 0x10);
    gone.u.attach(&gone.u);
    TEST_ASSERT(rd32(0x450) == conn && (rd32(0x24) & 0x11) == 0x11 && !next_event(&e));
    wr32(0x20, 1 | 4);
    TEST_ASSERT(!next_event(&e) && rd32(0x450) == conn);
    /* gone, the controller reset, then back: on the port it left */
    wr32(0x450, 0x200 | 0x20000);
    gone.u.detach(&gone.u);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && !next_event(&e));
    wr32(0x20, 0);
    wr32(0x20, 2);                              /* HCRST */
    TEST_ASSERT(rd32(0x450) == 0x2a0);
    gone.u.attach(&gone.u);
    TEST_ASSERT(rd32(0x450) == conn);
    restart();
    TEST_ASSERT(rd32(0x450) == conn && !next_event(&e));
}

/* A lent device's control requests as usbfs control URBs, the guest's
 * doorbell not waiting on the device: a second slot (the stub on port 3)
 * has its output context and EP0 ring here. */
#define OCTX3 (GPA + 0x4800)
#define EP0R3 (GPA + 0x4c00)

/* The control TD at `at`, just rung: out as a control URB -- the doorbell
 * back with no event, EP0 running on that TD, no USBDEVFS_CONTROL since
 * pt_nsync was `nsync`. Else (answered synchronously) its events drained
 * and 0: the case stops there rather than fail on in a cascade. */
static int ctl_out(uint64_t at, int nsync)
{
    struct trb e;
    int ok = pt_ctrl_at() >= 0 && pt_nsync == nsync && !next_event(&e) && ep_state(1) == 1 &&
             ep_deq(1) == (at | 1);

    TEST_ASSERT(ok && "the doorbell back with a control URB out");
    while (!ok && next_event(&e))
        ;
    return ok;
}

/* A control TD with no data stage (Setup, then Status with IOC) on EP0,
 * its doorbell not rung: the Setup TRB's address. */
static uint64_t ctl_nodata(uint8_t type, uint8_t req, uint16_t value, uint16_t index)
{
    uint64_t at = EP0R + 16 * e0i;

    *trb(EP0R + 16 * e0i++) = (struct trb){
        .p = type | req << 8 | (uint64_t)value << 16 | (uint64_t)index << 32, .s = 8, .c = 2 << 10 | 1 << 6 | 1 };
    *trb(EP0R + 16 * e0i++) = (struct trb){ .c = 4 << 10 | 1U << 16 | 1 << 5 | 1 };
    return at;
}

/* A control request of the lent device on port 4 (slot 1, just set up),
 * GET_DESCRIPTOR of `value` into BUF (0xee before it) for `len` bytes, rung
 * and out (ctl_out): its Setup TRB's address, or 0 (the case stops). */
static uint64_t ctl_get(uint16_t value, uint16_t len)
{
    uint64_t at;

    memset(g8(BUF), 0xee, 0x200);
    at = control(0x80, 6, value, 0, len);
    return ctl_out(at, pt_nsync) ? at : 0;
}

/* The request out: EP0 rung again submits nothing more; the command ring,
 * the device's interrupt IN and a stub's request (port 3, slot 2) are
 * served meanwhile. usbfs's completion, reaped by the DM's loop, ends the
 * TD: the data in the guest's buffer, then its events (a short IN: Short
 * Packet on the Data TRB, Success on the Status TRB); its URB as usbfs
 * takes one -- the setup packet first, room for wLength after it. */
static void ca_basic(void)
{
    static const uint8_t want[8] = { 0x80, 6, 0x00, 0x01, 0, 0, 18, 0 };
    struct usbdevfs_urb *c;
    struct trb e;
    unsigned slot;
    uint64_t at;
    int sub = pt_nsubmit;

    pt_slot();
    *(uint64_t *)g8(DCBAA + 16) = OCTX3;
    wr32(0x440, 0x200 | 0x10);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 34 && e.p >> 24 == 3);
    TEST_ASSERT(run_cmd(9, 0, 0, &slot) == 1 && slot == 2);
    address_ctx(3, 3);
    g32(ICTX + 64)[2] = (uint32_t)EP0R3 | 1;
    TEST_ASSERT(run_cmd(11, 2U << 24, ICTX, NULL) == 1);
    if ((at = ctl_get(0x100, 18)) == 0)
        return;
    c = pt_flying[pt_ctrl_at()];
    TEST_ASSERT(pt_nsubmit == sub + 1 && memcmp(c->buffer, want, 8) == 0 && c->buffer_length >= 8 + 18);
    wr32(0x2004, 1);
    TEST_ASSERT(pt_nsubmit == sub + 1 && !next_event(&e));
    TEST_ASSERT(run_cmd(23, 0, 0, NULL) == 1);
    *trb(EP1R) = (struct trb){ .p = BUF + 0x100, .s = 8, .c = 1 << 10 | 1 << 5 | 1 << 2 | 1 };
    wr32(0x2004, 3);
    TEST_ASSERT(pt_nfly == 2 && pt_nsubmit == sub + 2);
    pt_complete(0x81, "ab", 2, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 13, 6, EP1R, 3) && memcmp(g8(BUF + 0x100), "ab", 2) == 0 && !next_event(&e) &&
                pt_ctrl_at() >= 0);
    stub.ret = 18;
    *trb(EP0R3) = (struct trb){ .p = 0x0012000001000680ULL, .s = 8, .c = 2 << 10 | 1 << 6 | 3U << 16 | 1 };
    *trb(EP0R3 + 16) = (struct trb){ .p = BUF + 0x180, .s = 18, .c = 3 << 10 | 1U << 16 | 1 };
    *trb(EP0R3 + 32) = (struct trb){ .c = 4 << 10 | 1 << 5 | 1 };
    wr32(0x2008, 1);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 32 && e.p == EP0R3 + 32 && e.s >> 24 == 1 && e.c >> 24 == 2 &&
                stub.len == 18 && !next_event(&e));
    pt_ctrl_done("\x12\x01\x10\x02", 4, 0);
    TEST_ASSERT(!next_event(&e) && g8(BUF)[0] == 0xee);
    loop_pass();
    TEST_ASSERT(xfer(&e, 13, 14, at + 16, 1) && xfer(&e, 1, 0, at + 32, 1) && !next_event(&e));
    TEST_ASSERT(memcmp(g8(BUF), "\x12\x01\x10\x02\xee", 5) == 0 && ep_deq(1) == ((at + 48) | 1) &&
                pt_ctrl_at() < 0);
}

/* OUT: with a data stage (SET_REPORT), the guest's bytes after the setup
 * packet; without one (SET_IDLE). Each ends on its Status TRB. */
static void ca_out(void)
{
    struct usbdevfs_urb *c;
    struct trb e;
    uint64_t at;

    pt_slot();
    memcpy(g8(BUF), "xyz", 3);
    at = control(0x21, 9, 0x200, 0, 3);
    if (!ctl_out(at, pt_nsync))
        return;
    c = pt_flying[pt_ctrl_at()];
    TEST_ASSERT(c->buffer_length >= 8 + 3 && memcmp((uint8_t *)c->buffer + 8, "xyz", 3) == 0);
    pt_ctrl_done(NULL, 3, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && !next_event(&e));
    at = control(0x21, 0x0a, 0, 0, 0);
    if (!ctl_out(at, pt_nsync))
        return;
    pt_ctrl_done(NULL, 0, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 1, 0, at + 16, 1) && !next_event(&e));
}

/* Longer than any before, and again within the 8 bytes of setup packet
 * its buffer held past the last: the buffer grows each time, the
 * guest's bytes after the setup packet. */
static void ca_grow(void)
{
    static const uint16_t len[2] = { 0x40, 0x48 };
    struct usbdevfs_urb *c;
    struct trb e;
    uint64_t at;

    pt_slot();
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < len[k]; i++)
            g8(BUF)[i] = (uint8_t)(i + k);
        at = control(0x21, 9, 0x200, 0, len[k]);
        if (!ctl_out(at, pt_nsync))
            return;
        c = pt_flying[pt_ctrl_at()];
        TEST_ASSERT(c->buffer_length == 8 + len[k] &&
                    memcmp((uint8_t *)c->buffer + 8, g8(BUF), len[k]) == 0);
        pt_ctrl_done(NULL, len[k], 0);
        loop_pass();
        TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && !next_event(&e));
    }
}

/* Its Data TRB rewritten shorter while out: the device's answer reaches
 * the guest cut to the TD's new length, the bytes past it untouched. */
static void ca_shrink(void)
{
    struct trb e;
    uint64_t at;

    pt_slot();
    if ((at = ctl_get(0x200, 32)) == 0)
        return;
    trb(at + 16)->s = 4;
    pt_ctrl_done("0123456789", 10, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 1, 0, at + 32, 1) && !next_event(&e) && memcmp(g8(BUF), "0123\xee", 5) == 0);
}

/* The device stalls it: EP0 halted, the guest's buffer untouched. */
static void ca_stall(void)
{
    struct trb e;
    uint64_t at;

    pt_slot();
    if ((at = ctl_get(0x300, 4)) == 0)
        return;
    pt_ctrl_done(NULL, 0, -EPIPE);
    loop_pass();
    TEST_ASSERT(xfer(&e, 6, 0, at, 1) && ep_state(1) == 2 && !next_event(&e) && g8(BUF)[0] == 0xee);
}

/* Completed, not yet reaped, when the guest stops EP0: it ends first (as
 * a bulk transfer does), then the command, no URB left. */
static void ca_stop_done(void)
{
    struct trb e;
    uint64_t at;

    pt_slot();
    if ((at = ctl_get(0x100, 18)) == 0)
        return;
    pt_ctrl_done("hi", 2, 0);
    *trb(CMD + 16 * ci) = (struct trb){ .c = 15U << 10 | 1U << 24 | 1U << 16 | 1 };
    wr32(0x2000, 0);
    TEST_ASSERT(xfer(&e, 13, 16, at + 16, 1) && xfer(&e, 1, 0, at + 32, 1) && memcmp(g8(BUF), "hi\xee", 3) == 0);
    TEST_ASSERT(next_event(&e) && type_of(&e) == 33 && e.s >> 24 == 1 && e.p == CMD + 16 * ci++);
    TEST_ASSERT(pt_nfly == 0 && pt_ndone == 0 && ep_state(1) == 3);
}

/* Stopped while out (Linux's timeout or unlink): discarded, no event, and
 * what it moved before the kill stays the DM's; EP0 stopped on the TD.
 * Past it (Set TR Dequeue) the next request gets a URB of its own. */
static void ca_stop(void)
{
    struct usbdevfs_urb *c;
    struct trb e;
    uint64_t at;

    pt_slot();
    if ((at = ctl_get(0x200, 32)) == 0)
        return;
    pt_discard_n = 9;
    TEST_ASSERT(run_cmd(15, 1U << 24 | 1U << 16, 0, NULL) == 1);
    pt_discard_n = 0;
    TEST_ASSERT(pt_ctrl_at() < 0 && pt_ndone == 1 && ep_state(1) == 3 && ep_deq(1) == (at | 1));
    loop_pass();
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0 && g8(BUF)[0] == 0xee && g8(BUF)[8] == 0xee);
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, (EP0R + 16 * e0i) | 1, NULL) == 1);
    at = control(0x80, 6, 0x301, 0x409, 8);
    if (!ctl_out(at, pt_nsync))
        return;
    c = pt_flying[pt_ctrl_at()];
    TEST_ASSERT(memcmp(c->buffer, "\x80\x06\x01\x03\x09\x04\x08\x00", 8) == 0);
    pt_ctrl_done("s", 1, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 13, 7, at + 16, 1) && xfer(&e, 1, 0, at + 32, 1) && g8(BUF)[0] == 's' &&
                g8(BUF)[1] == 0xee);
}

/* `cmd` (Reset Device 17, Disable Slot 10; 0: a controller reset) while
 * out: discarded with what it moved, no event, the guest's buffer
 * untouched. After Reset Device, addressed again (EP0's ring from its
 * start), the next request a URB of its own. */
static void ca_reset(unsigned cmd)
{
    struct trb e;
    uint64_t at;

    pt_slot();
    if (ctl_get(0x100, 18) == 0)
        return;
    pt_discard_n = 4;
    if (cmd != 0)
        TEST_ASSERT(run_cmd(cmd, 1U << 24, 0, NULL) == 1);
    else
        restart();
    pt_discard_n = 0;
    memset(g8(BUF), 0xee, 0x40);                /* a controller reset: guest RAM cleared by start() */
    TEST_ASSERT(pt_ctrl_at() < 0 && pt_ndone == 1);
    loop_pass();
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0 && g8(BUF)[0] == 0xee && g8(BUF)[3] == 0xee);
    if (cmd != 17)
        return;
    e0i = 0;
    address_ctx(3, 4);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    if ((at = ctl_get(0x100, 18)) == 0)
        return;
    pt_ctrl_done("\x12", 1, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 13, 17, at + 16, 1) && xfer(&e, 1, 0, at + 32, 1) && g8(BUF)[0] == 0x12);
}

/* Answered for a TD the guest then rewrote, malformed, and rang: EP0
 * halts on it (TRB Error), and its Reset Endpoint drops the answer. Past
 * it (Set TR Dequeue) the next TD gets a URB of its own and its own data,
 * not the old request's. */
static void ca_halt(void)
{
    struct usbdevfs_urb *c;
    struct trb e;
    uint64_t at;

    pt_slot();
    if ((at = ctl_get(0x100, 18)) == 0)
        return;
    pt_ctrl_done("old", 3, 0);
    trb(at)->c &= ~(1U << 6);                   /* no IDT: not a Setup TRB Linux writes */
    wr32(0x2004, 1);
    TEST_ASSERT(xfer(&e, 5, 0, at, 1) && ep_state(1) == 2 && !next_event(&e));
    loop_pass();                                /* reaped: EP0 halted, no one asks */
    TEST_ASSERT(!next_event(&e) && pt_ndone == 0 && g8(BUF)[0] == 0xee);
    TEST_ASSERT(run_cmd(14, 1U << 24 | 1U << 16, 0, NULL) == 1 && ep_state(1) == 3);
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, (EP0R + 16 * e0i) | 1, NULL) == 1);
    at = control(0x80, 6, 0x300, 0, 4);
    if (!ctl_out(at, pt_nsync))
        return;
    c = pt_flying[pt_ctrl_at()];
    TEST_ASSERT(memcmp(c->buffer, "\x80\x06\x00\x03\x00\x00\x04\x00", 8) == 0);
    pt_ctrl_done("\x04\x03", 2, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 13, 2, at + 16, 1) && xfer(&e, 1, 0, at + 32, 1) &&
                memcmp(g8(BUF), "\x04\x03\xee", 3) == 0);
}

/* The DM exits (usb_pt_release_all) with a request out: discarded first,
 * before the interfaces go back to their drivers; nothing left in flight. */
static void ca_exit(const char *path)
{
    struct usb_dev *w = usb_pt_new(path);
    uint8_t buf[18];

    TEST_ASSERT(w != NULL);
    if (w == NULL)
        return;
    TEST_ASSERT(w->ops->request(w, get_dev_desc, buf, 18) == -EAGAIN && pt_ctrl_at() >= 0);
    pt_nlog = 0;
    usb_pt_release_all();
    TEST_ASSERT(pt_ctrl_at() < 0 && pt_nlog >= 2 && pt_log[0].req == USBDEVFS_DISCARDURB &&
                pt_log[1].req == USBDEVFS_RELEASEINTERFACE);
    loop_pass();                                /* reaped, for nothing */
    TEST_ASSERT(pt_ndone == 0);
}

/* Unplugged while out: usbfs kills it (-ESHUTDOWN, with the bytes it had)
 * and then answers ENODEV: no data and no success for the guest, one Port
 * Status Change, the port empty. Last: the device stays gone. */
static void ca_unplug(void)
{
    struct trb e;
    int n = 0;

    pt_slot();
    wr32(0x450, 0x200 | 0x20000 | 0x200000);    /* CSC and PRC cleared, as Linux does */
    if (ctl_get(0x100, 18) == 0)
        return;
    pt_gone = 1;
    pt_ctrl_done("zzzz", 4, -ESHUTDOWN);
    loop_pass();
    while (next_event(&e)) {
        TEST_ASSERT(type_of(&e) != 32 || (e.s >> 24 != 1 && e.s >> 24 != 13));
        n += type_of(&e) == 34 && e.p >> 24 == 4;
    }
    TEST_ASSERT(n == 1 && g8(BUF)[0] == 0xee && (rd32(0x450) & 1) == 0);
    pt_gone = 0;
}

/* A lent device's control requests as usbfs control URBs: the guest's
 * doorbell returns with one out, the rest of the guest served meanwhile,
 * and it ends -- or is cancelled, leaving the guest's buffer alone --
 * as each case says. The device on port 4, a stub on port 3; never a
 * USBDEVFS_CONTROL, nor a URB usbfs would refuse or must not get. */
static void pt_ctrl_async(struct pci_vdev *d)
{
    char path[32];
    struct usb_dev *u;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_bad_urb = 0;
    pt_file(path);
    u = usb_pt_new(path);
    stub.u = (struct usb_dev){ .ops = &stub_ops, .speed = USB_SPEED_SUPER };
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0 && xhci_attach(d, 3, &stub.u) == 0);
    if (u != NULL) {
        ca_basic();
        ca_out();
        ca_grow();
        ca_shrink();
        ca_stall();
        ca_stop_done();
        ca_stop();
        ca_reset(17);
        ca_reset(10);
        ca_reset(0);
        ca_halt();
        ca_unplug();
        ca_exit(path);
        TEST_ASSERT(pt_bad_urb == 0);
    }
    unlink(path);
}

/* The requests usbfs takes only as its own calls, synchronous and as slow
 * as the device (SET_INTERFACE, CLEAR_FEATURE(ENDPOINT_HALT)): at most one
 * per pass of the DM's loop. Four TDs on one doorbell end over passes,
 * in order, each call made once; one left when the guest stops EP0 is
 * never made; EP0 serves a control URB after. */
static void pt_ctrl_sync(struct pci_vdev *d)
{
    static const uint16_t req[4][3] = { { 11, 1, 1 }, { 1, 0, 0x81 }, { 11, 0, 1 }, { 1, 0, 0x02 } };
    static const unsigned want[4] = { 0x101, 0x10081, 0x100, 0x10002 };
    char path[32];
    struct usb_dev *u;
    struct trb e;
    uint64_t at[4];
    int got = 0, calls, k, ok;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_bad_urb = 0;
    pt_file(path);
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0);
    if (u == NULL)
        goto out;
    pt_slot();
    for (k = 0; k < 4; k++)
        at[k] = ctl_nodata(req[k][0] == 11 ? 0x01 : 0x02, (uint8_t)req[k][0], req[k][1], req[k][2]);
    loop_pass();
    pt_nsync_log = 0;
    wr32(0x2004, 1);
    TEST_ASSERT(pt_nsync_log <= 1 && "at most one of usbfs's own calls on a doorbell");
    for (int pass = 0; pass < 8; pass++) {
        calls = pt_nsync_log;
        if (pass > 0) {
            loop_pass();
            TEST_ASSERT(pt_nsync_log - calls <= 1);
        }
        while (next_event(&e)) {
            TEST_ASSERT(got < 4 && type_of(&e) == 32 && e.s >> 24 == 1 && e.p == at[got] + 16 &&
                        ((e.c >> 16) & 0x1f) == 1);
            got++;
        }
    }
    TEST_ASSERT(got == 4 && pt_nsync_log == 4 && memcmp(pt_sync_log, want, sizeof(want)) == 0 &&
                ep_deq(1) == ((at[3] + 32) | 1));
    /* two more, EP0 stopped with the second not yet made: never made */
    e0i = 0;
    TEST_ASSERT(run_cmd(15, 1U << 24 | 1U << 16, 0, NULL) == 1);
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, EP0R | 1, NULL) == 1);
    memset(g8(EP0R), 0, 0x100);
    at[0] = ctl_nodata(0x01, 11, 1, 1);
    at[1] = ctl_nodata(0x01, 11, 0, 1);
    loop_pass();
    pt_nsync_log = 0;
    wr32(0x2004, 1);
    ok = pt_nsync_log <= 1;
    TEST_ASSERT(ok && "at most one of usbfs's own calls on a doorbell");
    if (!ok)
        goto out;
    for (got = 0; next_event(&e); got++)
        TEST_ASSERT(got == 0 && type_of(&e) == 32 && e.s >> 24 == 1 && e.p == at[0] + 16);
    TEST_ASSERT(run_cmd(15, 1U << 24 | 1U << 16, 0, NULL) == 1 && ep_state(1) == 3);
    for (k = 0; k < 4; k++)
        loop_pass();
    TEST_ASSERT(pt_nsync_log == got && !next_event(&e) && ep_deq(1) == (at[got] | 1));
    /* past them: a control URB, answered */
    TEST_ASSERT(run_cmd(16, 1U << 24 | 1U << 16, (EP0R + 16 * e0i) | 1, NULL) == 1);
    pt_ctrl_ret = 18;
    get_desc(0x80, 0x100, 18, 18);
    TEST_ASSERT(pt_ctrl.wValue == 0x100 && pt_bad_urb == 0);
    /* a pass is a pass, not a doorbell: one made from a callback (a
     * control URB reaped, EP0 on to a SET_INTERFACE) leaves the doorbell
     * after it, in the same pass, none; the next pass makes it */
    for (k = 0; k < 2; k++)
        loop_pass();
    at[0] = control(0x80, 6, 0x100, 0, 18);
    if (!ctl_out(at[0], pt_nsync))
        goto out;
    at[1] = ctl_nodata(0x01, 11, 1, 1);
    pt_nsync_log = 0;
    pt_ctrl_done("\x12", 1, 0);
    loop_pass();
    TEST_ASSERT(xfer(&e, 13, 17, at[0] + 16, 1) && xfer(&e, 1, 0, at[0] + 32, 1) &&
                xfer(&e, 1, 0, at[1] + 16, 1) && pt_nsync_log == 1);
    at[2] = ctl_nodata(0x02, 1, 0, 0x81);
    wr32(0x2004, 1);
    TEST_ASSERT(pt_nsync_log == 1 && !next_event(&e) && ep_deq(1) == (at[2] | 1));
    loop_pass();
    TEST_ASSERT(pt_nsync_log == 2 && pt_sync_log[1] == 0x10081 && xfer(&e, 1, 0, at[2] + 16, 1) &&
                !next_event(&e));
out:
    unlink(path);
}

/* Two lent devices share a pass's one call: a's SET_INTERFACE made, b's
 * and a's next left for the next pass, which wakes both; the first to ask
 * then makes its call, the other a pass later. Each made once. */
static struct usb_dev *woke[4];
static int nwoke;

static void share_wake(struct usb_dev *u, int ep)
{
    TEST_ASSERT(ep == 0x80);
    if (nwoke < 4)
        woke[nwoke++] = u;
}

static void pt_ctrl_share(void)
{
    static const uint8_t setif[8] = { 0x01, 11, 1, 0, 0, 0, 0, 0 };
    char pa[32], pb[32];
    struct usb_dev *a, *b, *w;
    ino_t ia, ib;

    pt_gone = pt_gone2 = 0;
    pt_file(pb);
    ib = pt_ino;
    pt_file(pa);
    ia = pt_ino;
    pt_ino2 = ib;
    a = usb_pt_new(pa);
    b = usb_pt_new(pb);
    TEST_ASSERT(a != NULL && b != NULL);
    if (a == NULL || b == NULL)
        goto out;
    a->wake = b->wake = share_wake;
    loop_pass();                                /* a pass of their own */
    nwoke = 0;
    pt_nsync_log = 0;
    TEST_ASSERT(a->ops->request(a, setif, NULL, 0) == 0 && pt_at == ia);
    TEST_ASSERT(b->ops->request(b, setif, NULL, 0) == -EAGAIN && a->ops->request(a, setif, NULL, 0) == -EAGAIN);
    TEST_ASSERT(pt_nsync_log == 1 && nwoke == 0);
    loop_pass();
    TEST_ASSERT(nwoke == 2 && woke[0] != woke[1] && pt_nsync_log == 1);
    if (nwoke != 2)
        goto out;
    w = woke[1];
    nwoke = 0;
    TEST_ASSERT(woke[0]->ops->request(woke[0], setif, NULL, 0) == 0 &&
                w->ops->request(w, setif, NULL, 0) == -EAGAIN && pt_nsync_log == 2);
    loop_pass();
    TEST_ASSERT(nwoke == 1 && woke[0] == w && w->ops->request(w, setif, NULL, 0) == 0 &&
                pt_nsync_log == 3 && pt_at == (w == a ? ia : ib));
    loop_pass();
    TEST_ASSERT(nwoke == 1);                    /* none left */
out:
    unlink(pa);
    unlink(pb);
}

/* Where in the call log since pt_nlog was 0: the first USBDEVFS_RESET
 * (-1: none); the interfaces released before it, and taken with
 * DISCONNECT_CLAIM or given back (USBDEVFS_CONNECT) after it, as bits. */
struct reset_log {
    int at, released, claimed, connected;
};

static struct reset_log reset_log(void)
{
    struct reset_log r = { -1, 0, 0, 0 };

    for (int k = 0; k < pt_nlog && k < PT_LOG; k++) {
        unsigned long req = pt_log[k].req;
        int bit = pt_log[k].ifno >= 0 ? 1 << pt_log[k].ifno : 0;

        if (req == USBDEVFS_RESET && r.at < 0)
            r.at = k;
        else if (req == USBDEVFS_RELEASEINTERFACE && r.at < 0)
            r.released |= bit;
        else if (req == USBDEVFS_DISCONNECT_CLAIM && r.at >= 0)
            r.claimed |= bit;
        else if (req == USBDEVFS_CONNECT && r.at >= 0)
            r.connected |= bit;
    }
    return r;
}

/* The lent device on port 4 (slot 1, just set up), its port's change bits
 * cleared, and this pass's synchronous usbfs call spent on a CLEAR_HALT
 * the guest rang (its TD's events drained): a port reset now waits for
 * the next pass. 0 if the call was not made (the case stops). */
static int spend_pass(void)
{
    struct trb e;
    int ok;

    wr32(0x450, 0x200 | 0x20000 | 0x200000);
    loop_pass();
    (void)ctl_nodata(0x02, 1, 0, 0x81);
    pt_nsync_log = 0;
    wr32(0x2004, 1);
    ok = pt_nsync_log == 1 && pt_sync_log[0] == 0x10081;
    TEST_ASSERT(ok && "a CLEAR_HALT made on its doorbell");
    while (next_event(&e))
        TEST_ASSERT(type_of(&e) == 32);
    return ok;
}

/* The guest resets the lent device's port (PORTSC.PR: Linux's
 * hub_port_reset, at every enumeration -- after a reboot too -- and in
 * usb_reset_device) while a transfer is out on each of its endpoints:
 * the reset reaches the device as usbfs's USBDEVFS_RESET -- what a
 * device left inside a bulk-only transfer by a guest that rebooted needs.
 * Before it, every URB of the device is dropped and reaped (none in
 * flight at the reset, none ends a guest TD) and its interfaces released, so that
 * usbcore rebinds none to the Service VM's own driver (as libusb's
 * op_reset_device); after it they are taken again with
 * DISCONNECT_CLAIM, which wins over a driver that bound meanwhile. It is
 * one of usbfs's synchronous calls, at most one a pass with SET_INTERFACE
 * and CLEAR_HALT: until it is made the port reads PR set, PED and PRC
 * clear, and no event comes, however often the guest polls or writes PR;
 * then PR clear, enabled, U0, PRC, one Port Status Change. No URB goes out
 * afterwards for a TD rung before it. A controller reset (HCRST, as the
 * VM's reset) while it waits leaves the port as reset leaves it, with no
 * event; a halted controller gets its PRC but no event. The device's
 * interface usbfs will not hand back after it: what was taken goes back
 * to the Service VM and the device leaves the guest's port. */
static void pt_port_reset(struct pci_vdev *d)
{
    char path[32];
    struct usb_dev *u;
    struct reset_log r;
    struct trb e;
    FILE *err = stderr;
    char *said = NULL;
    size_t nsaid = 0;
    int n0, k, psc, calls, ok;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_claim_err = 0;
    pt_bad_urb = 0;
    pt_file(path);
    pt_claimed = pt_nclaim = 0;
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0 && pt_claimed == 3);
    if (u == NULL)
        goto out;
    pt_slot();
    wr32(0x450, 0x200 | 0x20000 | 0x200000);    /* CSC and PRC cleared, as Linux does */
    /* out: interrupt IN, bulk OUT and a control request */
    intr_in(EP1R);
    *trb(EP2R) = (struct trb){ .p = BUF, .s = 16, .c = 1 << 10 | 1 << 5 | 1 };
    wr32(0x2004, 4);
    (void)control(0x80, 6, 0x100, 0, 18);
    TEST_ASSERT(pt_nfly == 3 && !next_event(&e));
    pt_host_drv = 1;                            /* interface 0 has a Service VM driver (usbhid) */
    pt_late_bind = 1;
    pt_host_probe = 0;
    pt_host_bound = 0;
    pt_discard_late = 1;                        /* the drops land only once reaped */
    loop_pass();                                /* a pass of its own */
    n0 = pt_nreset;
    pt_nlog = 0;
    wr32(0x450, 0x200 | 0x10);
    for (k = 0, ok = 1; k < 4 && pt_nreset == n0 && ok; k++) {
        ok = (rd32(0x450) & 0x200013) == 0x11 && !next_event(&e);
        TEST_ASSERT(ok && "PR set, PED and PRC clear, no event, until the device's reset is made");
        loop_pass();
    }
    TEST_ASSERT(pt_nreset == n0 + 1 && "the port reset reaches the device");
    TEST_ASSERT(pt_fly_at_reset == 0 && "no URB in flight at the device's reset");
    for (k = 0; k < 3; k++)
        loop_pass();                            /* what was dropped, reaped */
    TEST_ASSERT(pt_nreset == n0 + 1 && pt_nfly == 0 && pt_ndone == 0 && pt_nsubmit == pt_submit_at_reset &&
                pt_bad_urb == 0);
    /* PR clear, PED, U0, CCS, PRC; one Port Status Change; no TD done */
    TEST_ASSERT((rd32(0x450) & (0x200013 | 0x1e0)) == 0x200003);
    for (psc = 0; next_event(&e);)
        if (type_of(&e) == 34 && e.p >> 24 == 4)
            psc++;
        else
            TEST_ASSERT(!(type_of(&e) == 32 && (e.s >> 24 == 1 || e.s >> 24 == 13)));
    TEST_ASSERT(psc == 1);
    r = reset_log();
    TEST_ASSERT(r.at >= 0 && r.released == 3 && r.claimed == 3 && pt_nlog <= PT_LOG);
    TEST_ASSERT(pt_claimed == 3 && pt_host_probe == 0 && pt_host_bound == 0);
    pt_host_drv = 0;
    pt_late_bind = 0;
    pt_discard_late = 0;
    /* then Linux's Reset Device and Address Device: the device answers */
    wr32(0x450, 0x200 | 0x200000);
    TEST_ASSERT(run_cmd(17, 1U << 24, 0, NULL) == 1);
    loop_pass();
    while (next_event(&e))
        ;
    e0i = 0;
    address_ctx(3, 4);
    TEST_ASSERT(run_cmd(11, 1U << 24, ICTX, NULL) == 1);
    pt_ctrl_ret = 18;
    get_desc(0x80, 0x100, 18, 18);
    TEST_ASSERT(pt_ctrl.wValue == 0x100);

    /* the pass's call spent: PR waits, polled and written again; one
     * reset on a later pass, never two calls in one */
    if (!spend_pass())
        goto out;
    n0 = pt_nreset;
    wr32(0x450, 0x200 | 0x10);
    for (k = 0; k < 8; k++)
        (void)rd32(0x450);
    wr32(0x450, 0x200 | 0x10);
    TEST_ASSERT(pt_nsync_log == 1 && pt_nreset == n0 && (rd32(0x450) & 0x200013) == 0x11 && !next_event(&e));
    for (k = 0, psc = 0; k < 4; k++) {
        calls = pt_nsync_log;
        loop_pass();
        TEST_ASSERT(pt_nsync_log - calls <= 1);
        while (next_event(&e))
            psc += type_of(&e) == 34 && e.p >> 24 == 4;
    }
    TEST_ASSERT(pt_nreset == n0 + 1 && psc == 1 && pt_nsync_log == 2 && pt_sync_log[1] == 0x20000 &&
                pt_claimed == 3 && (rd32(0x450) & 0x200013) == 0x200003);

    /* HCRST while it waits: the port as a controller reset leaves it (CCS,
     * no PR, PED or PRC), no event, the device's interfaces still taken */
    pt_slot();
    if (!spend_pass())
        goto out;
    n0 = pt_nreset;
    wr32(0x450, 0x200 | 0x10);
    restart();
    for (k = 0; k < 4; k++)
        loop_pass();
    TEST_ASSERT(pt_nreset - n0 <= 1 && !next_event(&e) && (rd32(0x450) & 0x200013) == 0x1 && pt_claimed == 3);

    /* halted (R/S clear) while it waits: done, PRC set, but no event */
    pt_slot();
    if (!spend_pass())
        goto out;
    n0 = pt_nreset;
    wr32(0x450, 0x200 | 0x10);
    wr32(0x20, 4);
    for (k = 0; k < 4; k++)
        loop_pass();
    TEST_ASSERT(pt_nreset == n0 + 1 && !next_event(&e) && (rd32(0x450) & 0x200013) == 0x200003);

    /* a transfer usbfs completes while the reset waits ends no TD: its
     * data never reaches the guest, no URB follows it */
    pt_slot();
    intr_in(EP1R);
    if (!spend_pass())
        goto out;
    wr32(0x450, 0x200 | 0x10);
    pt_complete(0x81, "abcdefgh", 8, 0);
    calls = pt_nsubmit;
    for (k = 0, psc = 0; k < 4; k++) {
        loop_pass();
        while (next_event(&e))
            psc += type_of(&e) == 32;
    }
    TEST_ASSERT(psc == 0 && pt_nsubmit == calls && *g8(BUF) == 0xee && (rd32(0x450) & 0x200013) == 0x200003);

    /* usbfs refuses interface 1 back after the reset: both go back to
     * the Service VM, the device leaves the guest's port. A driver that
     * does not come back is told on the DM's stderr stream, not on fd 2:
     * the guest is waiting (dm_log.c) */
    pt_slot();
    wr32(0x450, 0x200 | 0x20000 | 0x200000);
    loop_pass();
    n0 = pt_nreset;
    pt_nlog = 0;
    pt_claim_err = 2;
    pt_connect_err = EIO;
    stderr = open_memstream(&said, &nsaid);
    wr32(0x450, 0x200 | 0x10);
    for (k = 0; k < 4; k++)
        loop_pass();
    (void)fclose(stderr);
    stderr = err;
    pt_claim_err = pt_connect_err = 0;
    TEST_ASSERT(strstr(said, "interface 0 connect: ") != NULL && strstr(said, "interface 1 connect: ") != NULL);
    free(said);
    r = reset_log();
    ok = pt_nreset == n0 + 1 && (rd32(0x450) & 0x220013) == 0x20000;
    TEST_ASSERT(ok && "a device usbfs takes back only in part leaves the port");
    TEST_ASSERT(r.connected == 3 && (pt_claimed & 1) == 0);
out:
    unlink(path);
}

/* stderr into a file of its own until err_end, which gives its lines */
static int err_saved = -1;
static FILE *err_file;

static void err_begin(void)
{
    fflush(stderr);
    err_file = tmpfile();
    err_saved = dup(2);
    TEST_ASSERT(err_file != NULL && err_saved >= 0 && dup2(fileno(err_file), 2) == 2);
}

static int err_end(char *buf, size_t len)
{
    size_t n = 0;
    int lines = 0;

    fflush(stderr);
    if (err_saved >= 0 && dup2(err_saved, 2) == 2)
        close(err_saved);
    err_saved = -1;
    if (err_file != NULL) {
        rewind(err_file);
        n = fread(buf, 1, len - 1, err_file);
        fclose(err_file);
        err_file = NULL;
    }
    buf[n] = '\0';
    for (size_t k = 0; k < n; k++)
        lines += buf[k] == '\n';
    return lines;
}

/* The device's reset fails, but not with ENODEV (usbcore refused it):
 * its interfaces are taken back all the same, the port's reset is done
 * (enabled, PRC, one event), and stderr has one line. */
static void pt_reset_fails(struct pci_vdev *d)
{
    char path[32], err[256];
    struct usb_dev *u;
    struct reset_log r;
    struct trb e;
    int n0, k, psc = 0, lines;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_claim_err = 0;
    pt_file(path);
    pt_claimed = 0;
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0);
    if (u == NULL)
        goto out;
    restart();
    wr32(0x450, 0x200 | 0x20000);
    loop_pass();
    n0 = pt_nreset;
    pt_nlog = 0;
    pt_reset_err = EINVAL;
    err_begin();
    wr32(0x450, 0x200 | 0x10);
    for (k = 0; k < 4; k++) {
        loop_pass();
        while (next_event(&e))
            psc += type_of(&e) == 34 && e.p >> 24 == 4;
    }
    lines = err_end(err, sizeof(err));
    pt_reset_err = 0;
    r = reset_log();
    TEST_ASSERT(pt_nreset == n0 + 1 && r.released == 3 && r.claimed == 3 && pt_claimed == 3 && r.connected == 0);
    TEST_ASSERT(psc == 1 && (rd32(0x450) & 0x220013) == 0x200003);
    TEST_ASSERT(lines == 1 && strstr(err, " reset: ") != NULL);
out:
    unlink(path);
}

/* A device of three interfaces whose middle one usbfs will not hand back
 * after the reset (another claimant has it): interface 0, taken back,
 * is released again; then all three are connected to their Service VM
 * drivers -- interface 1 left to its holder (CONNECT: EBUSY), interface
 * 2, released at the reset, not left without a driver -- and the device
 * leaves the guest's port. */
static void pt_reset_refused(struct pci_vdev *d)
{
    static const uint8_t desc3[] = {
        18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x27, 0x06, 0x01, 0x00, 0, 0, 1, 2, 0, 1,
        9, 2, 36, 0, 3, 1, 0, 0xa0, 50,
        9, 4, 0, 0, 0, 0xff, 0, 0, 0,
        9, 4, 1, 0, 0, 0xff, 0, 0, 0,
        9, 4, 2, 0, 0, 0xff, 0, 0, 0,
    };
    char path[32], err[256];
    struct usb_dev *u;
    struct reset_log r;
    int n0, k, fd, rel_after = 0;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_claim_err = 0;
    pt_file(path);
    fd = open(path, O_WRONLY | O_TRUNC);
    TEST_ASSERT(fd >= 0 && write(fd, desc3, sizeof(desc3)) == (ssize_t)sizeof(desc3) && close(fd) == 0);
    pt_claimed = 0;
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0 && pt_claimed == 7);
    if (u == NULL)
        goto out;
    restart();
    wr32(0x450, 0x200 | 0x20000);
    loop_pass();
    n0 = pt_nreset;
    pt_nlog = 0;
    pt_claim_err = 2;
    pt_connect_busy = 1;
    err_begin();
    wr32(0x450, 0x200 | 0x10);
    for (k = 0; k < 4; k++)
        loop_pass();
    (void)err_end(err, sizeof(err));
    pt_claim_err = 0;
    pt_connect_busy = -1;
    r = reset_log();
    for (k = r.at + 1; r.at >= 0 && k < pt_nlog && k < PT_LOG; k++)
        if (pt_log[k].req == USBDEVFS_RELEASEINTERFACE)
            rel_after |= 1 << pt_log[k].ifno;
    TEST_ASSERT(pt_nreset == n0 + 1 && r.released == 7 && r.claimed == 3 && rel_after == 1);
    TEST_ASSERT(r.connected == 7 && (pt_claimed & 5) == 0 && (rd32(0x450) & 0x220013) == 0x20000);
    TEST_ASSERT(strstr(err, "interface 1 not taken back") != NULL);
out:
    unlink(path);
}

/* The reset finds the device's descriptors changed (usbcore re-enumerates
 * it: ENODEV): gone, as an unplug -- off the guest's port, no claim made
 * on the old file, the uevents heard for its return. */
static void pt_reset_gone_case(struct pci_vdev *d)
{
    char path[32];
    struct usb_dev *u;
    struct reset_log r;
    struct trb e;
    int n0, k, psc = 0;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path);
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0);
    if (u == NULL)
        goto out;
    pt_slot();
    wr32(0x450, 0x200 | 0x20000 | 0x200000);
    loop_pass();
    n0 = pt_nreset;
    pt_nlog = 0;
    pt_reset_gone = 1;
    wr32(0x450, 0x200 | 0x10);
    for (k = 0; k < 4; k++) {
        loop_pass();
        while (next_event(&e))
            psc += type_of(&e) == 34 && e.p >> 24 == 4;
    }
    pt_reset_gone = 0;
    r = reset_log();
    TEST_ASSERT(pt_nreset == n0 + 1 && r.claimed == 0 && psc == 1 && (rd32(0x450) & 0x220013) == 0x20000 &&
                nl_on == 1);
out:
    pt_gone = 0;
    unlink(path);
}

/* The DM exits (usb_pt_release_all) while a port reset waits: each
 * interface goes back to the Service VM once, and no reset or claim
 * follows. In a child: the exit gives back every device lent so far. */
static void pt_reset_exit(void)
{
    struct pci_vdev *d;
    char path[32];
    struct usb_dev *u;
    int k, status, connects = 0, after = 0, first = -1;
    pid_t pid = fork();

    TEST_ASSERT(pid >= 0);
    if (pid != 0) {
        TEST_ASSERT(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                    WEXITSTATUS(status) == 0 && "the DM's exit while a port reset waits");
        return;
    }
    tests_failed = 0;
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(pci_emul_add(&ctx, 13, &pci_ops_xhci, NULL, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path);
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0);
    if (u != NULL) {
        pt_slot();
        if (spend_pass()) {
            wr32(0x450, 0x200 | 0x10);
            pt_nlog = 0;
            usb_pt_release_all();
            for (k = 0; k < 4; k++)
                loop_pass();
            for (k = 0; k < pt_nlog && k < PT_LOG; k++) {
                if (pt_log_ino[k] != pt_ino)
                    continue;
                if (pt_log[k].req == USBDEVFS_CONNECT) {
                    connects++;
                    first = first < 0 ? k : first;
                } else if (first >= 0 && (pt_log[k].req == USBDEVFS_RESET ||
                                          pt_log[k].req == USBDEVFS_DISCONNECT_CLAIM ||
                                          pt_log[k].req == USBDEVFS_CLAIMINTERFACE)) {
                    after++;
                }
            }
            TEST_ASSERT(connects == 2 && after == 0);
        }
    }
    unlink(path);
    fflush(stdout);                             /* _exit flushes nothing */
    _exit(tests_failed != 0);
}

/* The guest resets two lent devices' ports in one pass (ports 3 and 4):
 * the first device is reset then, the other on the next pass, each once
 * and on its own file; each port's Port Status Change comes once its
 * device's reset is made. */
static void pt_reset_two(struct pci_vdev *d)
{
    char pa[32], pb[32];
    struct usb_dev *a, *b;
    struct trb e;
    ino_t ia, ib;
    int psc3 = 0, psc4 = 0, ra = 0, rb = 0, k, calls;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(pb);
    ib = pt_ino;
    pt_file(pa);
    ia = pt_ino;
    pt_ino2 = ib;
    a = usb_pt_new(pa);
    b = usb_pt_new(pb);
    TEST_ASSERT(a != NULL && b != NULL && xhci_attach(d, 3, a) == 0 && xhci_attach(d, 4, b) == 0);
    if (a == NULL || b == NULL)
        goto out;
    restart();
    loop_pass();                                /* a pass of their own */
    pt_nlog = 0;
    pt_nsync_log = 0;
    wr32(0x440, 0x200 | 0x10);
    wr32(0x450, 0x200 | 0x10);
    TEST_ASSERT(pt_nsync_log == 1 && "one device's reset this pass");
    for (k = 0; k < 4; k++) {
        calls = pt_nsync_log;
        loop_pass();
        TEST_ASSERT(pt_nsync_log - calls <= 1);
        while (next_event(&e)) {
            psc3 += type_of(&e) == 34 && e.p >> 24 == 3;
            psc4 += type_of(&e) == 34 && e.p >> 24 == 4;
        }
    }
    for (k = 0; k < pt_nlog && k < PT_LOG; k++)
        if (pt_log[k].req == USBDEVFS_RESET) {
            ra += pt_log_ino[k] == ia;
            rb += pt_log_ino[k] == ib;
        }
    TEST_ASSERT(ra == 1 && rb == 1 && pt_nsync_log == 2 && psc3 == 1 && psc4 == 1);
    TEST_ASSERT((rd32(0x440) & 0x200013) == 0x200003 && (rd32(0x450) & 0x200013) == 0x200003);
out:
    pt_ino2 = 0;
    unlink(pa);
    unlink(pb);
}

/* Unplugged while its port reset waits: no reset made; the device off
 * its port (no PR, no connection, CSC), one Port Status Change. */
static void pt_reset_unplug(struct pci_vdev *d)
{
    char path[32];
    struct usb_dev *u;
    struct trb e;
    int n0, k, psc = 0;

    pt_gone = pt_gone2 = 0;
    pt_nfly = pt_ndone = 0;
    pt_file(path);
    u = usb_pt_new(path);
    TEST_ASSERT(u != NULL && xhci_attach(d, 4, u) == 0);
    if (u == NULL)
        goto out;
    pt_slot();
    if (!spend_pass())
        goto out;
    n0 = pt_nreset;
    wr32(0x450, 0x200 | 0x10);
    pt_gone = 1;
    for (k = 0; k < 4; k++) {
        loop_pass();
        while (next_event(&e))
            psc += type_of(&e) == 34 && e.p >> 24 == 4;
    }
    TEST_ASSERT(pt_nreset == n0 && psc == 1 && (rd32(0x450) & 0x220013) == 0x20000);
out:
    pt_gone = 0;
    unlink(path);
}

/* The tablet's port reset: the device back in its default state --
 * unconfigured, report protocol, its idle rate as it started. */
static void tab_port_reset(struct pci_vdev *d)
{
    static const uint8_t set_cfg[8] = { 0x00, 9, 1 }, set_boot[8] = { 0x21, 0x0b },
        set_idle[8] = { 0x21, 0x0a, 0, 0x7d }, get_cfg[8] = { 0x80, 8, 0, 0, 0, 0, 1 },
        get_proto[8] = { 0xa1, 3, 0, 0, 0, 0, 1 }, get_idle[8] = { 0xa1, 2, 0, 0, 0, 0, 1 };
    struct usb_dev *t = usb_tablet_new(-1);
    uint8_t idle0 = 0xff, cfg = 0xff, proto = 0xff, idle = 0xff;
    struct trb e;

    TEST_ASSERT(t != NULL && xhci_attach(d, 1, t) == 0);
    if (t == NULL)
        return;
    restart();
    TEST_ASSERT(t->ops->request(t, get_idle, &idle0, 1) == 1);
    TEST_ASSERT(t->ops->request(t, set_cfg, NULL, 0) == 0 && t->ops->request(t, set_boot, NULL, 0) == 0 &&
                t->ops->request(t, set_idle, NULL, 0) == 0);
    wr32(0x420, 0x200 | 0x10);
    TEST_ASSERT(psc_after(1, &e));
    TEST_ASSERT(t->ops->request(t, get_cfg, &cfg, 1) == 1 && t->ops->request(t, get_proto, &proto, 1) == 1 &&
                t->ops->request(t, get_idle, &idle, 1) == 1);
    TEST_ASSERT(cfg == 0 && proto == 1 && idle == idle0 && "the tablet's port reset: its default state");
}

/* The DM has no device deinit: a device's state lives until exit, though
 * init_pci frees its vdev between the cases here (volatile: kept stores). */
static void *volatile state[PCI_SLOTMAX + 1];

/* A controller on `slot`. */
static int add(int slot, struct pci_vdev **d)
{
    int rc = pci_emul_add(&ctx, slot, &pci_ops_xhci, NULL, d);

    if (rc == 0)
        state[slot] = (*d)->arg;
    return rc;
}

int main(void)
{
    struct pci_vdev *d, *t;

    /* with MSI-X (arm64's vITS) */
    msix_on = true;
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(1, &d) == 0);
    bar0 = d->bar[0].addr;
    bar2 = d->bar[2].addr;
    TEST_ASSERT(d->bar[0].size == 0x10000 && bar2 != 0 && d->msix.capoff != 0);
    identity(1);
    reset_state();
    registers();
    /* an event before the guest turned MSI-X on: no message, and no INTx
     * line to raise either */
    unsigned long long c0, e0, i0;
    start();
    cmd(CMD, 23, 1, 0);
    wr32(0x2000, 0);
    xhci_counts(d, &c0, &e0, &i0);
    TEST_ASSERT(e0 == 1 && i0 == 0 && msis == 0 && !d->lintr.asserted);
    /* MSI-X on, vector 0 unmasked */
    int mc = d->msix.capoff;
    cfgwr(1, mc + 2, 2, 0x8000);
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = bar2 + 12, .size = 4, .value = 0 };
    emulate_mem(&ctx, &r);
    TEST_ASSERT(d->msix.enabled);
    rings(d);
    faults();
    walk();
    /* a masked vector is held, then sent once unmasked */
    start();
    msis = 0;
    r.value = 1;
    emulate_mem(&ctx, &r);
    cmd(CMD, 23, 1, 0);
    wr32(0x2000, 0);
    unsigned long long c, e, i;
    xhci_counts(d, &c, &e, &i0);
    TEST_ASSERT(msis == 0 && (d->msix.pba & 1));
    r.value = 0;
    emulate_mem(&ctx, &r);
    xhci_counts(d, &c, &e, &i);
    TEST_ASSERT(msis == 1 && i == i0 + 1);      /* counted once sent */
    attach(d);
    enumerate();
    slot_errors();
    tablet();
    stub_device(d);
    evdev_tablet(d);
    evdev_ranges();
    usb_pt(d);
    pt_release();
    pt_replug();
    pt_ident();
    pt_follow();
    pt_keeper();
    /* chained TDs: a controller of their own, its four ports free */
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(3, &d) == 0);
    bar0 = d->bar[0].addr;
    chained(d);
    /* a device that goes away: a controller of its own, MSI-X on */
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(4, &d) == 0);
    bar0 = d->bar[0].addr;
    bar2 = d->bar[2].addr;
    cfgwr(4, d->msix.capoff + 2, 2, 0x8000);
    r = (struct hv_hsm_io_req){ .dir = HV_HSM_IO_DIR_WRITE, .addr = bar2 + 12, .size = 4, .value = 0 };
    emulate_mem(&ctx, &r);
    TEST_ASSERT(d->msix.enabled);
    unplug(d);
    replug(d);
    /* a device lent by port path: a controller of its own */
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(5, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_by_port(d);
    /* ports by speed: two controllers, one with a tablet; then two
     * devices lent at once: a controller of their own */
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(6, &d) == 0 &&
                add(7, &t) == 0);
    free_ports(d, t);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(8, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_two(d);
    /* control requests out while the guest runs on: a controller each */
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(9, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_ctrl_async(d);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(10, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_ctrl_sync(d);
    pt_ctrl_share();
    /* the guest's port resets reach the device: a controller each */
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(11, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_port_reset(d);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(12, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_reset_gone_case(d);
    pt_reset_exit();
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(14, &d) == 0);
    bar0 = d->bar[0].addr;
    tab_port_reset(d);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(15, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_reset_two(d);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(16, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_reset_unplug(d);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(17, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_reset_fails(d);
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(18, &d) == 0);
    bar0 = d->bar[0].addr;
    pt_reset_refused(d);

    /* without (x86 here): INTx */
    msix_on = false;
    msis = 0;
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(add(2, &d) == 0);
    bar0 = d->bar[0].addr;
    TEST_ASSERT(d->msix.capoff == 0 && d->bar[2].size == 0 && cfgrd(2, PCIR_INTPIN, 1) == 1);
    intx(d);

    printf("xhci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

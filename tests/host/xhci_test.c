/* SPDX-License-Identifier: BSD-3-Clause */
/* the DM's xHCI controller on the PCI core, arm64 bus window: identity,
 * capability registers and the Supported Protocol capabilities, reset and
 * run, the command ring (No Op, others TRB Error, Link TRBs, the cycle
 * bit), the event ring (wrap, EHB, full), its interrupt as MSI-X or INTx,
 * guest memory faults, and the root ports without a device. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "host_test.h"
#include "guest_layout.h"
#include "mem.h"
#include "xhci.h"

int tests_run;
int tests_failed;

/* guest RAM: the command ring, the ERST, one event segment of 16 TRBs */
#define GPA   0x40000000ULL
#define CMD   (GPA + 0x0000)
#define ERST  (GPA + 0x1000)
#define EVT   (GPA + 0x2000)
#define NEVT  16
static uint8_t gmem[0x4000] __attribute__((aligned(64)));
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
static uint32_t gsi_last;

bool pci_msix_supported(void) { return msix_on; }
int vm_inject_msi(struct vmctx *c, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)c; (void)addr; (void)data; (void)devid;
    msis++;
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
    /* any other command: TRB Error */
    cmd(CMD + 32, 9, 1, 0);                     /* Enable Slot */
    wr32(0x2000, 0);
    TEST_ASSERT(trb(EVT + 32)->s >> 24 == 5 && trb(EVT + 32)->p == CMD + 32 && msis == 3);
    wr(0x1038, 8, (EVT + 48) | 8);
    /* a doorbell for anything but the command ring runs nothing */
    cmd(CMD + 48, 23, 1, 0);
    wr32(0x2000, 1);                            /* DB0 target 1: reserved */
    wr32(0x2004, 0);                            /* slot 1: no slots yet */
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

int main(void)
{
    struct pci_vdev *d;

    /* with MSI-X (arm64's vITS) */
    msix_on = true;
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(pci_emul_add(&ctx, 1, &pci_ops_xhci, NULL, &d) == 0);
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

    /* without (x86 here): INTx */
    msix_on = false;
    msis = 0;
    init_pci(&ctx, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    TEST_ASSERT(pci_emul_add(&ctx, 2, &pci_ops_xhci, NULL, &d) == 0);
    bar0 = d->bar[0].addr;
    TEST_ASSERT(d->msix.capoff == 0 && d->bar[2].size == 0 && cfgrd(2, PCIR_INTPIN, 1) == 1);
    intx(d);

    printf("xhci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

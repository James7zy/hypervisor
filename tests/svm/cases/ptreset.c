/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "ptreset": a PCI function the hypervisor takes back from a VM
 * must not go on doing what that VM told it to. QEMU's igb (it has FLR) at
 * 00:04.0, given to VM1 at run time; its link partner is VM1's own e1000 at
 * 00:05.0 (SMMU_PTRESET), on a QEMU hub with no other port: no frame
 * leaves QEMU.
 *
 *   boot 1  VM1's static boot parks; the Service VM destroys VM1, creates
 *           it again, assigns igb, starts it.
 *   boot 2  "A" gives igb a receive ring of 7 buffers, its queue off, and
 *           sends it a frame from the partner; QEMU holds it, igb cannot
 *           take it. A turns bus mastering off, the queue on, parks.
 *           Destroyed (both quiesced, the SMMU domain released), created,
 *           assigned again:
 *   boot 3  "B", the next VM in the slot. Its RAM backs the same addresses
 *           A's did, so B zeroes A's ring and buffers, turns ONLY bus
 *           mastering on and counts the words of that memory written. Then
 *           B arms igb as A did; the Service VM resets VM1 (HC_VM_RESET,
 *           what a guest's reboot does: igb stays, quiesced):
 *   boot 4  the same check.
 * Reset when it goes back (FLR), igb has no ring base and writes nothing:
 * "kept=0 written=0". Not reset, it still has A's ring and delivers the
 * held frame into the next owner's memory at A's addresses.
 *
 * Run: make test-qemu-ptreset
 */
#include "../svm_lib.h"

#include <hypercall.h>

#define ECAM     (0x3f000000UL + (0x20UL << 12))    /* 00:04.0 */
#define ECAM2    (ECAM + (0x08UL << 12))             /* 00:05.0, the partner */
#define RING     0x40380000UL                       /* 8 receive descriptors */
#define TXR      0x40381000UL
#define PKT      0x40382000UL
#define BUF      0x40384000UL                       /* 8 buffers of 2 KB */
#define AREA_END (BUF + 0x4000UL)

static volatile unsigned long boots = 0x10UL;       /* .data: survives destroy/create */
static unsigned long bar, bar2;
static long fails;

static void w32(unsigned long a, unsigned int v) { *(volatile unsigned int *)a = v; }
static unsigned int r32(unsigned long a) { return *(volatile unsigned int *)a; }
static void w64(unsigned long a, unsigned long v) { *(volatile unsigned long *)a = v; }

/* A BAR is read with memory decoding on: a function just reset may hold
 * it at 0 until then. */
static unsigned long bar_of(unsigned long ecam)
{
    w32(ecam + 0x04, 0x406U);                       /* memory, bus master, no INTx */
    return r32(ecam + 0x10) & ~0xFUL;
}

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static unsigned long ms(unsigned long n)
{
    unsigned long f;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return now() + f / 1000UL * n;
}

static void wait_ms(unsigned long n)
{
    unsigned long end = ms(n);

    while (now() < end)
        ;
}

static void put_dec(unsigned long v)
{
    char buf[21];
    unsigned int i = sizeof(buf) - 1U;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (unsigned int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(&buf[i]);
}

static void say(const char *a, unsigned long x, const char *b, unsigned long y)
{
    svm_puts(a);
    put_dec(x);
    svm_puts(b);
    put_dec(y);
    svm_puts("\n");
}

/* Ring and buffers with the queue off, a frame sent (igb cannot take it),
 * bus master off, queue on: the frame waits in QEMU for the next bus master
 * on. RDT and RCTL writes make QEMU deliver what it holds, bus master or
 * not (the DMA is then lost), so neither comes after the frame. */
static void arm(void)
{
    unsigned long end = ms(2000UL);

    bar = bar_of(ECAM);
    bar2 = bar_of(ECAM2);
    if ((r32(bar + 0x08) & 2U) == 0U)               /* STATUS.LU: no link, autonegotiate */
        w32(bar + 0x20, (1U << 21) | 0x04000000U | 0x1340U);   /* MDIC: PHY BMCR */
    while ((r32(bar + 0x08) & 2U) == 0U && now() < end)
        ;
    for (unsigned long i = 0; i < 8UL; i++) {
        w64(RING + 16UL * i, BUF + 2048UL * i);
        w64(RING + 16UL * i + 8UL, 0UL);
    }
    w32(bar + 0xC000, (unsigned int)RING);
    w32(bar + 0xC004, 0U);
    w32(bar + 0xC008, 128U);
    w32(bar + 0xC00C, 0x02000000U | 2U);            /* SRRCTL: one 2 KB buffer */
    w32(bar + 0xC028, 0U);                          /* RXDCTL: queue off */
    w32(bar + 0xC010, 0U);
    w32(bar + 0xC018, 7U);                          /* 7 free buffers */
    w32(bar + 0x0100, 0x0400801AU);                 /* RCTL: EN UPE MPE BAM SECRC */
    for (unsigned long i = 0; i < 60UL; i++)        /* broadcast, type 0x88B5 */
        *(volatile unsigned char *)(PKT + i) = i < 6UL ? 0xFFU : i == 12UL ? 0x88U :
                                               i == 13UL ? 0xB5U : 0U;
    w64(TXR, PKT);                                  /* the partner's legacy descriptor */
    w64(TXR + 8UL, 0x0B000000UL | 60UL);            /* RS IFCS EOP, 60 bytes */
    w32(bar2 + 0x3800, (unsigned int)TXR);
    w32(bar2 + 0x3804, 0U);
    w32(bar2 + 0x3808, 128U);
    w32(bar2 + 0x3810, 0U);
    w32(bar2 + 0x3818, 0U);
    w32(bar2 + 0x0400, 0x0AU);                      /* TCTL: EN PSP */
    w32(bar2 + 0x3818, 1U);
    while (r32(bar2 + 0x3810) != 1U && now() < end)
        ;
    w32(ECAM + 0x04, 0x402U);                       /* bus master off */
    w32(bar + 0xC028, 0x02000000U);                 /* RXDCTL: queue on */
    say("PT: vm1 boot ", boots - 0x10UL, " link=", (r32(bar + 0x08) >> 1) & 1U);
    say("PT: vm1 boot ", boots - 0x10UL, " sent=", r32(bar2 + 0x3810));
}

static void check(void)
{
    unsigned long n = 0;

    for (unsigned long a = RING; a < AREA_END; a += 8UL)
        w64(a, 0UL);
    w32(ECAM + 0x04, 0x4U);                         /* bus master only */
    wait_ms(100UL);
    for (unsigned long a = RING; a < AREA_END; a += 8UL)
        n += *(volatile unsigned long *)a != 0UL;
    bar = bar_of(ECAM);
    say("PT: vm1 boot ", boots - 0x10UL, " kept=", r32(bar + 0xC000) == (unsigned int)RING);
    say("PT: vm1 boot ", boots - 0x10UL, " written=", n);
}

static void guest(void)
{
    boots++;
    if (boots > 0x11UL) {
        if (boots > 0x12UL)
            check();
        if (boots < 0x14UL)
            arm();
    }
    svm_done(0x100UL + boots);                      /* parks, still running */
}

static void ok(long rc, unsigned long step)
{
    if (rc == 0L)
        return;
    fails++;
    say("PT: vm0 FAIL step ", step, " rc=-", (unsigned long)-rc);
}

static long vm1(unsigned long nr, unsigned long a2)
{
    return (long)svm_hvc4(SVM_HC(nr), 1UL, a2, 0UL);
}

/* Pause VM1, then `nr` once its vCPUs are confirmed out. */
static long stop(unsigned long nr)
{
    unsigned long end = ms(2000UL);
    long rc;

    (void)vm1(HC_VM_PAUSE, 0UL);
    do
        rc = vm1(nr, 0UL);
    while (rc == HC_EBUSY && now() < end);
    return rc;
}

static void service(void)
{
    for (unsigned long b = 2; b <= 4UL; b++) {
        wait_ms(b == 2UL ? 500UL : 1500UL);         /* the last boot parked */
        if (b < 4UL) {
            ok(stop(HC_VM_DESTROY), 10UL * b);
            ok(vm1(HC_VM_CREATE, 0UL), 10UL * b + 1UL);
            ok(vm1(HC_DEV_ASSIGN, 0x20UL), 10UL * b + 2UL);     /* 00:04.0 */
        } else {
            ok(stop(HC_VM_RESET), 10UL * b);
        }
        ok(vm1(HC_VM_START, 0UL), 10UL * b + 3UL);
    }
    wait_ms(1000UL);
    say("PT: vm0 fails=", (unsigned long)fails, " boots=", 4UL);
    svm_done((unsigned long)fails);
}

void SVM_ENTRY _start(void)
{
    /* Only the Service VM may query vmid 0 from elsewhere. */
    if ((long)svm_hvc4(SVM_HC(HC_VM_QUERY), 0UL, 0UL, 0UL) == HC_EPERM)
        guest();
    else
        service();
}

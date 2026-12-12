/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "throttle": the Service VM rate-limits another VM's
 * interrupt injection with HC_VM_IRQ_THROTTLE.
 *
 * ONE binary for both VMs of svm_dual (as hcall): HC_VM_QUERY of vmid 0
 * answers only the Service VM. VM0 storms VM1's DM edge line 40 through
 * HC_VM_IRQLINE and closes each phase with a pulse on line 41:
 *   A  200 ms storm, unthrottled;
 *   B  the same storm under a 5 ms throttle: at most 200/5 + 2 deliveries
 *      of line 40 (each window one, plus the held one at the last end);
 *   C  a 300 ms throttle, two pulses on 40 and the marker back to back:
 *      the first goes at once, the second and the marker are held and
 *      arrive together ~300 ms later -- coalesced, not lost.
 * Last, VM0 holds VM1's level line 42 high while VM1 keeps it disabled,
 * then marks; VM1 discards the pending line with GICD_ICPENDR and enables
 * it -- a line still high is pending again, so it must arrive.
 * VM1 counts per line and judges. What the storm costs VM1 is not the
 * count it sees -- the vGIC's pending bit coalesces most pulses -- but the
 * kick every pulse sends its pCPU: VM1 measures its longest stall (loop
 * turn to loop turn), ~100-200 ms in A, under the window in B. Negative
 * checks: VM0 targeting itself, an unknown vmid and an over-range
 * interval; VM1 calling at all.
 *
 * Run: make test-qemu-throttle   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

#include <hypercall.h>

#define GICD        0x08000000UL
#define STORM_LINE  40U
#define MARK_LINE   41U
#define LEVEL_LINE  42U
#define STORM_MS    200UL
#define B_PERIOD_US 5000UL
#define B_BOUND     (STORM_MS * 1000UL / B_PERIOD_US + 2UL)
#define C_PERIOD_US 300000UL

static int fails;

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
    return n * (f / 1000UL);
}

static void wait_ms(unsigned long n)
{
    unsigned long until = now() + ms(n);

    while (now() < until)
        ;
}

static long hvc3(unsigned long nr, unsigned long a1, unsigned long a2,
                 unsigned long a3)
{
    return (long)svm_hvc4(SVM_HC(nr), a1, a2, a3);
}

static long throttle(unsigned long vmid, unsigned long us)
{
    return hvc3(HC_VM_IRQ_THROTTLE, vmid, us, 0);
}

static long pulse(unsigned long line)
{
    return hvc3(HC_VM_IRQLINE, 1, line, HC_IRQLINE_PULSE);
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

static void report(const char *what, long rc)
{
    svm_puts("THROTTLE: ");
    svm_puts(what);
    svm_puts(" rc=");
    if (rc < 0) {
        svm_puts("-");
        rc = -rc;
    }
    put_dec((unsigned long)rc);
    svm_puts("\n");
}

static void verdict(int ok, const char *what)
{
    svm_puts(ok ? "THROTTLE: vm1 " : "THROTTLE: FAIL vm1 ");
    svm_puts(what);
    svm_puts("\n");
    fails += !ok;
}

/* VM1's handler: count per line; time the marker and phase C's first 40. */
static volatile unsigned long n40, n41, t41, c_first, n42;

void svm_irq_handler(void)
{
    unsigned long iar, id;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    id = iar & 0xFFFFFFUL;
    if (id == STORM_LINE) {
        n40++;
        if (n41 == 2UL && c_first == 0UL)
            c_first = now();
    } else if (id == MARK_LINE) {
        t41 = now();
        n41++;
    } else if (id == LEVEL_LINE) {
        /* still high: disabled, or it is taken again at once */
        *(volatile unsigned int *)(GICD + 0x184UL) = 1U << (LEVEL_LINE - 32U);
        n42++;
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(iar) : "memory");
}

/* VM1: wait for the k-th marker, at most 5 s, keeping the longest time
 * between two loop turns: how long the storm stalled this vCPU. */
static unsigned long gap;

static int marker(unsigned long k)
{
    unsigned long until = now() + ms(5000), last = now(), t;

    gap = 0;
    while (n41 < k) {
        t = now();
        if (t - last > gap)
            gap = t - last;
        last = t;
        if (t > until)
            return 0;
    }
    return 1;
}

static void storm(void)
{
    unsigned long until = now() + ms(STORM_MS);

    while (now() < until)
        if (pulse(STORM_LINE) != 0L)
            fails++;
}

static void service(void)
{
    wait_ms(300);                       /* VM1 has its lines enabled */
    report("vm0 self", throttle(0, 1000));
    report("vm0 bad vmid", throttle(7, 1000));
    report("vm0 range", throttle(1, HC_IRQ_THROTTLE_MAX_US + 1UL));

    /* Each marker 50 ms after its storm: every storm delivery is in. */
    storm();                            /* A */
    wait_ms(50);
    fails += pulse(MARK_LINE) != 0L;
    wait_ms(50);
    fails += throttle(1, B_PERIOD_US) != 0L;
    storm();                            /* B */
    wait_ms(50);
    fails += pulse(MARK_LINE) != 0L;
    wait_ms(50);
    fails += throttle(1, C_PERIOD_US) != 0L;
    wait_ms(50);                        /* B's last window closed */
    fails += pulse(STORM_LINE) != 0L;   /* C */
    fails += pulse(STORM_LINE) != 0L;
    fails += pulse(MARK_LINE) != 0L;
    wait_ms(400);
    fails += throttle(1, 0) != 0L;
    fails += hvc3(HC_VM_IRQLINE, 1, LEVEL_LINE, HC_IRQLINE_HIGH) != 0L;
    wait_ms(50);
    fails += pulse(MARK_LINE) != 0L;
    wait_ms(1500);                      /* VM1 prints and finishes */
    svm_done((unsigned long)fails);
}

static void guest(void)
{
    unsigned long a, b, c, ga, gb;

    svm_gic_el1_init();
    __asm__ volatile("msr ICC_CTLR_EL1, %0" :: "r"(0UL));   /* EOI deactivates */
    *(volatile unsigned int *)(GICD + 0x084UL) =             /* IGROUPR1 */
        (1U << (STORM_LINE - 32U)) | (1U << (MARK_LINE - 32U)) |
        (1U << (LEVEL_LINE - 32U));
    *(volatile unsigned char *)(GICD + 0x400UL + STORM_LINE) = 0xA0U;
    *(volatile unsigned char *)(GICD + 0x400UL + MARK_LINE) = 0xA0U;
    *(volatile unsigned int *)(GICD + 0x104UL) =             /* ISENABLER1 */
        (1U << (STORM_LINE - 32U)) | (1U << (MARK_LINE - 32U));
    __asm__ volatile("dsb sy\n\tisb\n\tmsr daifclr, #2" ::: "memory");

    long rc = throttle(1, 1000);       /* not the Service VM */

    if (!marker(1)) {
        verdict(0, "marker A missing");
        svm_done(0x100UL | 1UL);
    }
    a = n40;
    ga = gap;
    if (!marker(2)) {
        verdict(0, "marker B missing");
        svm_done(0x100UL | 2UL);
    }
    b = n40 - a;
    gb = gap;
    if (!marker(3)) {
        verdict(0, "marker C missing (held interrupt lost)");
        svm_done(0x100UL | 3UL);
    }
    wait_ms(20);                        /* the held 40 came with the marker */
    c = n40 - a - b;

    report("vm1 call", rc);
    svm_puts("THROTTLE: vm1 counts A=");
    put_dec(a);
    svm_puts(" B=");
    put_dec(b);
    svm_puts(" C=");
    put_dec(c);
    svm_puts(" stall us A=");
    put_dec(ga * 1000UL / ms(1));
    svm_puts(" B=");
    put_dec(gb * 1000UL / ms(1));
    svm_puts(" C delay ms=");
    put_dec((t41 - c_first) / ms(1));
    svm_puts("\n");
    /* The unthrottled storm kicks this vCPU out at every pulse; throttled,
     * it is interrupted at most once a window. */
    verdict(gb < ga && gb < ms(B_PERIOD_US / 1000UL), "throttle shortened the stall");
    verdict(b >= 1UL && b <= B_BOUND, "throttled storm within bound");
    verdict(c == 2UL && t41 - c_first >= ms(C_PERIOD_US / 1000UL - 50UL),
            "held edge delivered at window end");

    unsigned int lbit = 1U << (LEVEL_LINE - 32U);
    if (!marker(4)) {
        verdict(0, "marker D missing");
        svm_done(0x100UL | 4UL);
    }
    unsigned int held = *(volatile unsigned int *)(GICD + 0x204UL) & lbit;
    *(volatile unsigned int *)(GICD + 0x284UL) = lbit;        /* ICPENDR1 */
    *(volatile unsigned int *)(GICD + 0x104UL) = lbit;        /* ISENABLER1 */
    for (unsigned long until = now() + ms(200); n42 == 0UL && now() < until; )
        ;
    verdict(held != 0U && n42 == 1UL, "level line still high pends again after ICPENDR");
    svm_done(0x100UL | (unsigned long)fails);
}

void SVM_ENTRY _start(void)
{
    /* Only the Service VM may query vmid 0 (itself); a guest is refused. */
    if (svm_hvc(SVM_HC(HC_VM_QUERY), 0) == 0UL)
        service();
    guest();
}

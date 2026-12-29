/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "kick": a VM whose vCPUs interrupt each other without end does
 * not take the time of the VM that shares its pCPUs.
 * Profile svm_kick: VM0's four vCPUs on pCPU0-3, VM1's two on pCPU0 and 1.
 * One image for both VMs (HC_VM_QUERY tells them apart).
 *
 * Each SGI may cost the target's pCPU a kick, an exit from whatever guest
 * runs there. Two ways to lose VM1's time with them: the kicks keep the
 * EL2 timer from being taken, so that VM0's time slice never ends; or VM1
 * is switched in and each of its guest entries ends at the next kick.
 * A third way needs no kick: VM1's timer line is high, its PPI 27 disabled.
 * VM0's vCPU 2 and 3 enable PPI 27 of vCPU 0 and 1, which wait for VM1's
 * slice to end: enabled at the pCPU, it interrupts VM1 each time.
 *
 * Nobody here ever yields, so VM1 gets half of each pCPU. Both VMs see the
 * same CNTVCT and keep to one timetable, from their own first instruction
 * (some 10 ms apart, which the gaps cover), a set of five windows:
 *   quiet; vCPU 1-3 of VM0 send to vCPU 0 (pCPU0, whose timer gic_init set
 *   up); vCPU 2-3 send to vCPU 0 and 1 (pCPU1 too: secondary_main); vCPU 2-3
 *   enable PPI 27 of vCPU 0 and 1; quiet.
 * The third is the longest: only there do kicks reach pCPU1, and with its
 * timer alone left as it was, short windows gave VM1 up to 38 %.
 * VM1 adds up what it ran in each: the steps of CNTVCT under 1 ms between
 * two reads. Each vCPU has to get, in each SGI storm, 60 % of what it got in
 * the quiet windows; with both ways shut it gets 96 % and more. A window it
 * never ran in counts as 0: all is reckoned from the timetable, not from
 * its first read.
 * The PPIs take a few microseconds each, between any two reads: that storm
 * is measured by how many reads VM1 did: on QEMU 65 % and more of the quiet
 * ones with the way shut, 14-29 % with it open. The limit is 45 %.
 *
 * A quiet window with less than 80 % of VM1's half tells of a busy host: that
 * set proves nothing. A first good set passes, two bad ones fail; one of
 * each, and the last of the three decides.
 *
 * After these sets three more, of another kind: VM1's vCPU 0 sleeps in WFI
 * with no timer, and only its device wakes it: the passed-through SPI, one
 * edge after another, each made by vCPU 1 (GICD_ISPENDR) once the last one was
 * taken. Meanwhile VM0's vCPU 0 has pCPU0 to itself, and vCPU 2-3 send to it.
 * Among equal priorities QEMU's GIC takes the lowest INTID, the kick: an SPI
 * waited 200 to 500 ms, and 2 to 9 came in a storm of 500 ms, not 48. One that
 * is not held back waits for VM0's slice of 10 ms at the most, as the quiet
 * windows show.
 * A set is bad with a wait over 100 ms and less than half the interrupts of a
 * quiet window: a host that stalls once does the first alone, and such a set
 * tells as little as one with 40 ms in a quiet window.
 *
 * Run: make test-qemu-kick   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#define PSCI_CPU_ON_64  0xC4000003UL
#define PSCI_CPU_OFF    0x84000002UL
#define SETS            3UL
#define FIRST_MS        200UL           /* after a VM's first instruction: all vCPUs are up by then */
#define SET_MS          2750UL
#define SHARE           60UL            /* per cent, of the time */
#define SHARE_READS     45UL            /* per cent, of the reads */
#define SENT_MIN        1000UL
enum { QUIET1, THREE_ON_1, TWO_ON_2, PPI_ON_2, QUIET2, WINDOWS };
static const struct { unsigned long at, len; } win[WINDOWS] = {     /* ms, in a set */
    { 0, 400 }, { 450, 400 }, { 900, 900 }, { 1850, 400 }, { 2300, 400 } };
#define GICD            0x08000000UL
#define SPI             100UL           /* BOARD_TEST_SPI, VM1's */
#define WAIT_SET_MS     1200UL
#define WAIT_MAX        100UL           /* ms, in the storm */
#define WAIT_QUIET      40UL            /* ms, else the host is busy */
enum { WQUIET1, WSTORM, WQUIET2, WAITS };
static const struct { unsigned long at, len; } wwin[WAITS] = {      /* ms, in such a set */
    { 0, 250 }, { 300, 500 }, { 900, 250 } };

static volatile unsigned long sent[SETS][WINDOWS][4];   /* VM0: by vCPU */
static volatile unsigned long ran[SETS][WINDOWS][2];    /* VM1: per mille, by vCPU */
static volatile unsigned long reads[SETS][WINDOWS][2];  /* VM1: of CNTVCT per ms, by vCPU */
static volatile unsigned long first;                    /* CNTVCT at this VM's first instruction */
static volatile unsigned long over[4];                  /* sets a vCPU is done with */
static volatile unsigned long wsent[SETS][4];           /* VM0: by vCPU, while VM1 waits */
static volatile unsigned long taken, taken_at;          /* VM1: SPIs, CNTVCT at the last one */
static volatile unsigned long all_waited;               /* VM1: vCPU 1 is done */
static unsigned long waits[SETS][WAITS], longest[SETS][WAITS];  /* VM1: SPIs, CNTVCT ticks */
static unsigned char stacks[4][0x2000] __attribute__((aligned(16), used));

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

static unsigned long start_of(unsigned long set, unsigned long w)
{
    return first + ms(FIRST_MS + set * SET_MS + win[w].at);
}

static unsigned long wstart_of(unsigned long set, unsigned long w)
{
    return start_of(SETS, 0) + ms(200UL + set * WAIT_SET_MS + wwin[w].at);
}

static void put(const char *s, unsigned long v)
{
    char b[21];
    unsigned int i = sizeof(b) - 1U;

    b[i] = '\0';
    do {
        b[--i] = (char)('0' + (unsigned int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(s);
    svm_puts(&b[i]);
}

/* VM0: SGI 1 to vCPU 0, or to 0 and 1, or GICR_ISENABLER0 bit 27 of one of
 * them, as fast as the traps go */
static void storms(unsigned long cpu)
{
    for (unsigned long s = 0; s < SETS; s++) {
        for (unsigned long w = THREE_ON_1; w <= PPI_ON_2; w++) {
            unsigned long t = start_of(s, w), n = 0;
            unsigned long sgi = (1UL << 24) | (w == TWO_ON_2 ? 3UL : 1UL);
            volatile unsigned int *isenabler0 =
                (volatile unsigned int *)(0x080B0100UL + (cpu & 1UL) * 0x20000UL);

            if (cpu == 0UL || (cpu == 1UL && w != THREE_ON_1))
                continue;                       /* a target */
            while (now() < t)
                ;
            for (; now() < t + ms(win[w].len); n += 16UL)
                for (int k = 0; k < 16; k++) {
                    if (w == PPI_ON_2)
                        *isenabler0 = 1U << 27;
                    else
                        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"(sgi));
                }
            sent[s][w][cpu] = n;
        }
        over[cpu] = s + 1UL;
    }
}

/* VM0's vCPU 2, 3: SGI 1 to vCPU 0 while VM1's vCPU 0 waits for its SPI */
static void wait_storms(unsigned long cpu)
{
    for (unsigned long s = 0; s < SETS; s++) {
        unsigned long t = wstart_of(s, WSTORM), n = 0;

        while (now() < t)
            ;
        for (; now() < t + ms(wwin[WSTORM].len); n += 16UL)
            for (int k = 0; k < 16; k++)
                __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"((1UL << 24) | 1UL));
        wsent[s][cpu] = n;
        over[cpu] = SETS + s + 1UL;
    }
}

/* VM1's vCPU 0: asleep but for the SPI, which it takes by hand */
static void sleeper(void)
{
    unsigned long i;

    __asm__ volatile("msr CNTV_CTL_EL0, xzr\n\tisb");
    svm_gic_el1_init_timer_off();
    *(volatile unsigned int *)(GICD + 0x80UL + 4UL * (SPI / 32UL)) = 1U << (SPI % 32UL);    /* IGROUPR */
    *(volatile unsigned char *)(GICD + 0x400UL + SPI) = 0xA0U;
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * SPI) = 0UL;                         /* IROUTER: here */
    *(volatile unsigned int *)(GICD + 0x100UL + 4UL * (SPI / 32UL)) = 1U << (SPI % 32UL);   /* ISENABLER */
    while (all_waited == 0UL) {
        __asm__ volatile("dsb sy\n\twfi\n\tmrs %0, ICC_IAR1_EL1" : "=r"(i));
        if ((i & 0xFFFFFFUL) != SPI)
            continue;
        taken_at = now();
        __asm__ volatile("dmb ish" ::: "memory");
        taken = taken + 1UL;
        __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(i));
    }
    __asm__ volatile("dmb ish" ::: "memory");
}

/* one SPI for vCPU 0; how long till it is there. Lost: no more to do. */
static unsigned long wake_sleeper(unsigned long end)
{
    unsigned long was = taken, t = now();

    *(volatile unsigned int *)(GICD + 0x200UL + 4UL * (SPI / 32UL)) = 1U << (SPI % 32UL);   /* ISPENDR */
    while (taken == was)
        if (now() > end + ms(1000)) {
            svm_puts("KICK1: CHECK FAILED an SPI never came, a second after the storm\n");
            for (;;)
                __asm__ volatile("wfi");
        }
    __asm__ volatile("dmb ish" ::: "memory");
    return taken_at - t;
}

/* VM1's vCPU 1: vCPU 0's device */
static void device(void)
{
    for (unsigned long s = 0; s < SETS; s++)
        for (unsigned long w = 0; w < WAITS; w++) {
            unsigned long t = wstart_of(s, w), end = t + ms(wwin[w].len);

            while (now() < t)
                ;
            while (now() < end) {
                unsigned long d = wake_sleeper(end);

                waits[s][w]++;
                longest[s][w] = d > longest[s][w] ? d : longest[s][w];
                /* 1 to 3 ms, for it to sleep again, at any point of VM0's slice */
                for (t = now() + ms(1) + (waits[s][w] % 7UL) * ms(1) / 3UL; now() < t; )
                    ;
            }
        }
    __asm__ volatile("dmb ish" ::: "memory");   /* the results first */
    all_waited = 1UL;
    (void)wake_sleeper(now());
}

/* VM1: the time it ran in each window, its timer line high */
static void measure(unsigned long cpu)
{
    __asm__ volatile("msr CNTV_CVAL_EL0, xzr\n\tmsr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    for (unsigned long s = 0; s < SETS; s++) {
        for (unsigned long w = 0; w < WINDOWS; w++) {
            unsigned long last = start_of(s, w), end = last + ms(win[w].len), sum = 0, n = 0, t;

            while (now() < last)
                ;
            for (; (t = now()) < end; last = t, n++)
                if (t - last < ms(1))
                    sum += t - last;
            ran[s][w][cpu] = sum * 1000UL / ms(win[w].len);
            reads[s][w][cpu] = n / win[w].len;
        }
        over[cpu] = s + 1UL;
    }
}

static void secondary_main(unsigned long arg) __attribute__((used, noreturn));
static void secondary_main(unsigned long arg)           /* its index, + 4 for VM1 */
{
    if (arg < 4UL) {
        storms(arg);
        if (arg == 1UL)                         /* pCPU1 for VM1's vCPU 1 */
            (void)svm_hvc(PSCI_CPU_OFF, 0);
        wait_storms(arg);
    } else {
        measure(arg - 4UL);
        device();
    }
    for (;;)
        __asm__ volatile("yield");
}

extern char kick_secondary_entry[];
__asm__(
    ".global kick_secondary_entry\n"
    "kick_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x1, =stacks + 0x2000\n"
    "   and x2, x0, #3\n"
    "   add x1, x1, x2, lsl #13\n"
    "   mov sp, x1\n"
    "   b secondary_main\n"
);

static void cpu_on(unsigned long cpu, unsigned long arg)
{
    if (svm_hvc4(PSCI_CPU_ON_64, cpu, (unsigned long)kick_secondary_entry, arg) != 0UL)
        svm_puts("KICK: CHECK FAILED CPU_ON\n");
}

static void vm0(void)
{
    unsigned long low = ~0UL;

    svm_gic_el1_init_timer_off();
    for (unsigned long i = 1; i < 4UL; i++)
        cpu_on(i, i);
    for (unsigned long s = 0; s < SETS; s++) {
        while (over[1] <= s || over[2] <= s || over[3] <= s)
            ;                                   /* busy: VM1 gets its half, no more */
        for (unsigned long w = THREE_ON_1; w <= PPI_ON_2; w++)
            for (unsigned long i = w == THREE_ON_1 ? 1UL : 2UL; i < 4UL; i++)   /* its senders */
                if (sent[s][w][i] < low)
                    low = sent[s][w][i];
    }
    for (unsigned long s = 0; s < SETS; s++)
        for (unsigned long i = 2; i < 4UL; i++) {
            while (over[i] <= SETS + s)
                ;                               /* busy: the target */
            if (wsent[s][i] < low)
                low = wsent[s][i];
        }
    put("KICK0: began at ms ", first / ms(1));
    put("\nKICK0: fewest writes of a sender in a storm: ", low);
    svm_puts(low >= SENT_MIN ? "\nKICK0: every sender sent 1000 or more in each storm\n" :
                               "\nKICK0: CHECK FAILED no storm\n");
}

/* The set tells something, and what: 0 nothing, 1 VM1 had its time, 2 not. */
static int verdict(unsigned long s)
{
    static const char *const at[2] = { "KICK1: pCPU0 ran", "KICK1: pCPU1 ran" };
    int busy = 0, bad = 0;

    while (over[0] <= s || over[1] <= s)
        ;
    for (int c = 0; c < 2; c++) {
        unsigned long q1 = ran[s][QUIET1][c], q2 = ran[s][QUIET2][c];

        svm_puts(at[c]);
        for (int w = 0; w < WINDOWS; w++)
            put(" ", ran[s][w][c]);
        svm_puts(" per mille, reads per ms");
        for (int w = 0; w < WINDOWS; w++)
            put(" ", reads[s][w][c]);
        svm_puts("\n");
        if (q1 < 400UL || q2 < 400UL)           /* 80 % of a half */
            busy = 1;
        for (int w = THREE_ON_1; w <= TWO_ON_2; w++)
            if (ran[s][w][c] * 200UL < (q1 + q2) * SHARE)
                bad = 1;
        if (reads[s][PPI_ON_2][c] * 200UL < (reads[s][QUIET1][c] + reads[s][QUIET2][c]) * SHARE_READS)
            bad = 1;
    }
    return busy ? 0 : bad ? 2 : 1;
}

/* the same of a set of waits */
static int wait_verdict(unsigned long s)
{
    const unsigned long *l = longest[s], *n = waits[s];

    svm_puts("KICK1: waits for an SPI, longest us");
    for (int w = 0; w < WAITS; w++)
        put(" ", l[w] * 1000UL / ms(1));
    svm_puts(", taken");
    for (int w = 0; w < WAITS; w++)
        put(" ", n[w]);
    svm_puts("\n");
    if (l[WQUIET1] > ms(WAIT_QUIET) || l[WQUIET2] > ms(WAIT_QUIET))
        return 0;
    if (l[WSTORM] <= ms(WAIT_MAX))
        return 1;
    return n[WSTORM] * 2UL < n[WQUIET1] + n[WQUIET2] ? 2 : 0;   /* the quiet ones are 500 ms together */
}

static void vm1(void)
{
    int n[3] = { 0, 0, 0 }, k[3] = { 0, 0, 0 }; /* sets, by verdict */

    cpu_on(1UL, 5UL);
    measure(0UL);
    sleeper();
    put("KICK1: began at ms ", first / ms(1));
    svm_puts("\n");
    for (unsigned long s = 0; s < SETS && n[1] <= n[2] && n[2] < 2; s++)
        n[verdict(s)]++;
    svm_puts(n[1] > n[2] ? "KICK1: its share of its quiet time or more in each storm\n" :
             n[2] > 1 ? "KICK1: CHECK FAILED under its share of its quiet time in a storm\n" :
                      "KICK1: CHECK FAILED environment: the host is too busy to tell\n");
    for (unsigned long s = 0; s < SETS && k[1] <= k[2] && k[2] < 2; s++)
        k[wait_verdict(s)]++;
    svm_puts(k[1] > k[2] ? "KICK1: no SPI waited for the end of a storm\n" :
             k[2] > 1 ? "KICK1: CHECK FAILED an SPI waited for the end of a storm\n" :
                      "KICK1: CHECK FAILED environment: the host is too busy to tell the waits\n");
}

void SVM_ENTRY _start(void)
{
    first = now();
    if (svm_hvc(SVM_HC(HC_VM_QUERY), 0) == 0UL)
        vm0();                                  /* the Service VM's call */
    else
        vm1();
    svm_done(0);
}

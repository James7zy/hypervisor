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
 * Run: make test-qemu-kick   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#define PSCI_CPU_ON_64  0xC4000003UL
#define SETS            3UL
#define FIRST_MS        200UL           /* after a VM's first instruction: all vCPUs are up by then */
#define SET_MS          2750UL
#define SHARE           60UL            /* per cent, of the time */
#define SHARE_READS     45UL            /* per cent, of the reads */
#define SENT_MIN        1000UL
enum { QUIET1, THREE_ON_1, TWO_ON_2, PPI_ON_2, QUIET2, WINDOWS };
static const struct { unsigned long at, len; } win[WINDOWS] = {     /* ms, in a set */
    { 0, 400 }, { 450, 400 }, { 900, 900 }, { 1850, 400 }, { 2300, 400 } };

static volatile unsigned long sent[SETS][WINDOWS][4];   /* VM0: by vCPU */
static volatile unsigned long ran[SETS][WINDOWS][2];    /* VM1: per mille, by vCPU */
static volatile unsigned long reads[SETS][WINDOWS][2];  /* VM1: of CNTVCT per ms, by vCPU */
static volatile unsigned long first;                    /* CNTVCT at this VM's first instruction */
static volatile unsigned long over[4];                  /* sets a vCPU is done with */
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
    if (arg < 4UL)
        storms(arg);
    else
        measure(arg - 4UL);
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

static void vm1(void)
{
    int n[3] = { 0, 0, 0 };                     /* sets, by verdict */

    cpu_on(1UL, 5UL);
    measure(0UL);
    put("KICK1: began at ms ", first / ms(1));
    svm_puts("\n");
    for (unsigned long s = 0; s < SETS && n[1] <= n[2] && n[2] < 2; s++)
        n[verdict(s)]++;
    svm_puts(n[1] > n[2] ? "KICK1: its share of its quiet time or more in each storm\n" :
             n[2] > 1 ? "KICK1: CHECK FAILED under its share of its quiet time in a storm\n" :
                      "KICK1: CHECK FAILED environment: the host is too busy to tell\n");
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

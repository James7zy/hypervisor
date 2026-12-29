/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "msi_storm": a VM whose passed-through device sends MSIs without
 * end does not take the time of the VM that shares its pCPU.
 * Profile svm_smmu, SMMU_MSI_STORM=1: VM0's vCPU 0 on pCPU0; VM1, which has
 * the edu, on pCPU0 and 2. One image for both VMs (HC_VM_QUERY tells them
 * apart).
 *
 * The MSI is event 0 of VM1's vITS, to its vCPU 0: the physical LPI goes to
 * pCPU0, whoever runs there. VM1's vCPU 1 has edu raise it as fast as the
 * writes go. Nobody yields but where it says so, and both VMs keep to one
 * timetable, each from its own first instruction, a set of four windows:
 *   quiet; the storm, VM1's vCPU 0 busy; quiet; the storm, VM1's vCPU 0 in
 *   WFI and the event DISCARDed: an MSI may wake it, to use its own half.
 * VM0 adds up what it ran in each: the steps of CNTVCT under 1 ms between two
 * reads. In the first storm that has to be 80 % of what it got in the quiet
 * windows (on QEMU 95 %, and 2 % with nothing done about the MSIs), in the
 * second 400 per mille of the window.
 *
 * A quiet window with less than 80 % of VM0's half tells of a busy host: that
 * set proves nothing. A first good set passes, two bad ones fail; one of
 * each, and the last of the three decides.
 *
 * What keeps the MSIs away must not lose one: after the sets VM1 maps the
 * event again and raises 200 single ones, now with its vCPU 0 current and now
 * without; each has to arrive before the next.
 *
 * Run: make test-qemu-msi-storm   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#define PSCI_CPU_ON_64  0xC4000003UL
#define ECAM            0x3F010000UL    /* 00:02.0, edu */
#define BAR             0x10000000UL
#define EDU_RAISE       (BAR + 0x60UL)
#define EDU_ACK         (BAR + 0x64UL)
#define ITS             0x08080000UL
#define GICR            0x080A0000UL
#define PROPS           0x40340000UL    /* VM1's tables, in its RAM past the image */
#define PENDS           0x40350000UL    /* two, 64 KB each */
#define DEVICES         0x40370000UL
#define COLLECTIONS     0x40371000UL
#define ITT             0x40372000UL
#define CMDQ            0x40373000UL
#define DEV             (0x10UL << 32)
#define VALID           (1UL << 63)
#define LPI             8192UL
#define MAPD            0x08UL
#define MAPC            0x09UL
#define MAPTI           0x0AUL
#define DISCARD         0x0FUL

#define SETS            3UL
#define FIRST_MS        300UL           /* after a VM's first instruction: both are up by then */
#define SET_MS          1900UL
#define SHARE           80UL            /* per cent */
#define ASLEEP_MIN      400UL           /* per mille */
#define SENT_MIN        1000UL
#define EDGES           200UL
enum { QUIET1, STORM, QUIET2, ASLEEP, WINDOWS };
static const struct { unsigned long at, len; } win[WINDOWS] = {     /* ms, in a set */
    { 0, 400 }, { 450, 400 }, { 900, 400 }, { 1400, 400 } };

static volatile unsigned long first;                    /* CNTVCT at this VM's first instruction */
static volatile unsigned long taken;                    /* VM1's vCPU 0: MSIs */
static unsigned long cwriter;
static unsigned char stack1[0x2000] __attribute__((aligned(16), used));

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

static void wait_till(unsigned long t)
{
    while (now() < t)
        ;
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

static unsigned int r32(unsigned long a) { return *(volatile unsigned int *)a; }
static void w32(unsigned long a, unsigned int v) { *(volatile unsigned int *)a = v; }
static void w64(unsigned long a, unsigned long v) { *(volatile unsigned long *)a = v; }

/* VM0: what it ran in each window of a set. 0: the set tells nothing, 1: it
 * had its time, 2: not. */
static int measure(unsigned long s)
{
    unsigned long ran[WINDOWS], quiet;

    for (unsigned long w = 0; w < WINDOWS; w++) {
        unsigned long last = start_of(s, w), end = last + ms(win[w].len), sum = 0, t;

        wait_till(last);
        for (; (t = now()) < end; last = t)
            if (t - last < ms(1))
                sum += t - last;
        ran[w] = sum * 1000UL / ms(win[w].len);
    }
    svm_puts("MSTORM0: ran");
    for (int w = 0; w < WINDOWS; w++)
        put(" ", ran[w]);
    svm_puts(" per mille\n");
    quiet = ran[QUIET1] + ran[QUIET2];
    if (ran[QUIET1] < 400UL || ran[QUIET2] < 400UL)     /* 80 % of a half */
        return 0;
    return ran[STORM] * 200UL >= quiet * SHARE && ran[ASLEEP] >= ASLEEP_MIN ? 1 : 2;
}

static void vm0(void)
{
    int n[3] = { 0, 0, 0 };                     /* sets, by verdict */

    for (unsigned long s = 0; s < SETS && n[1] <= n[2] && n[2] < 2; s++)
        n[measure(s)]++;
    svm_puts(n[1] > n[2] ? "MSTORM0: its share of its quiet time or more in each storm\n" :
             n[2] > 1 ? "MSTORM0: CHECK FAILED under its share of its quiet time in a storm\n" :
                      "MSTORM0: CHECK FAILED environment: the host is too busy to tell\n");
    for (;;)
        __asm__ volatile("isb");                /* busy: VM1's single MSIs come in a shared pCPU */
}

/* VM1 */
static void its_cmd(unsigned long d0, unsigned long d1, unsigned long d2)
{
    w64(CMDQ + cwriter, d0);
    w64(CMDQ + cwriter + 8UL, d1);
    w64(CMDQ + cwriter + 16UL, d2);
    w64(CMDQ + cwriter + 24UL, 0);
    cwriter = (cwriter + 32UL) & 0xFFFUL;
    __asm__ volatile("dsb sy" ::: "memory");
    w64(ITS + 0x88UL, cwriter);
}

static void lpis_on(unsigned long gicr, unsigned long pend)
{
    svm_gic_el1_init_timer_off();
    w64(gicr + 0x70UL, PROPS | 13UL);
    w64(gicr + 0x78UL, pend);
    w32(gicr, r32(gicr) | 1U);
}

static void raise(void)
{
    w32(EDU_RAISE, 1U);
    w32(EDU_ACK, 1U);
}

void svm_irq_handler(void)
{
    unsigned long i;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(i));
    if ((i & 0xFFFFFFUL) == 1023UL)
        return;
    if ((i & 0xFFFFFFUL) == LPI)
        taken++;
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(i));
}

static unsigned long storm(unsigned long s, unsigned long w)
{
    unsigned long n = 0;

    wait_till(start_of(s, w));
    for (; now() < start_of(s, w) + ms(win[w].len); n++)
        raise();
    return n;
}

static void storm_main(void) __attribute__((used, noreturn));
static void storm_main(void)                    /* VM1's vCPU 1 */
{
    unsigned long low = ~0UL, lost = 0, worst = 0;

    for (unsigned long s = 0; s < SETS; s++) {
        unsigned long a = storm(s, STORM), b;

        wait_till(start_of(s, ASLEEP) - ms(30));        /* vCPU 0 is on its way to WFI */
        its_cmd(DISCARD | DEV, 0, 0);
        b = storm(s, ASLEEP);
        its_cmd(MAPTI | DEV, LPI << 32, 0);
        wait_till(start_of(s, ASLEEP) + ms(win[ASLEEP].len + 20UL));
        raise();                                        /* wakes it */
        low = a < low ? a : low;
        low = b < low ? b : low;
    }
    wait_till(start_of(SETS, QUIET1));
    for (unsigned long i = 0; i < EDGES && lost < 3UL; i++) {
        unsigned long was = taken, t = now(), d;

        raise();
        while (taken == was && now() - t < ms(500))
            ;
        d = now() - t;
        lost += taken == was ? 1UL : 0UL;
        worst = d > worst ? d : worst;
        wait_till(now() + ms(1) + (i % 7UL) * ms(1) / 3UL);
    }
    put("MSTORM1: fewest MSIs raised in a storm ", low);
    put(", taken in all ", taken);
    put("; single ones: lost ", lost);
    put(", the slowest us ", worst * 1000UL / ms(1));
    svm_puts(low >= SENT_MIN ? "\nMSTORM1: 1000 or more MSIs in each storm\n" : "\nMSTORM1: CHECK FAILED no storm\n");
    svm_puts(lost == 0UL ? "MSTORM1: each single MSI arrived\n" : "MSTORM1: CHECK FAILED a single MSI is lost\n");
    svm_done(0);
}

extern char mstorm_entry[];
__asm__(
    ".global mstorm_entry\n"
    "mstorm_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x1, =stack1 + 0x2000\n"
    "   mov sp, x1\n"
    "   b storm_main\n"
);

static void vm1(void)
{
    unsigned int cap;

    for (unsigned long a = PROPS; a < CMDQ + 0x1000UL; a += 8UL)
        w64(a, 0);
    *(volatile unsigned char *)PROPS = 0xA1U;   /* LPI 8192: enabled */
    lpis_on(GICR, PENDS);
    w64(ITS + 0x100UL, VALID | DEVICES);
    w64(ITS + 0x108UL, VALID | COLLECTIONS);
    w64(ITS + 0x80UL, VALID | CMDQ);
    w32(ITS, 1U);
    its_cmd(MAPD | DEV, 0, VALID | ITT);
    its_cmd(MAPC, 0, VALID);
    its_cmd(MAPTI | DEV, LPI << 32, 0);
    cap = r32(ECAM + 0x34UL) & 0xFCU;
    while (cap != 0U && (r32(ECAM + cap) & 0xFFU) != 5U)        /* MSI */
        cap = (r32(ECAM + cap) >> 8) & 0xFCU;
    if (cap == 0U)
        svm_puts("MSTORM1: CHECK FAILED edu has no MSI\n");
    w32(ECAM + 4UL, r32(ECAM + 4UL) | 6U);
    w32(ECAM + cap + 4UL, (unsigned int)(ITS + 0x10040UL));
    w32(ECAM + cap + 8UL, 0U);
    w32(ECAM + cap + 0xCUL, 0U);
    w32(ECAM + cap, r32(ECAM + cap) | (1U << 16));
    __asm__ volatile("msr daifclr, #2\n\tisb");
    if (svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)mstorm_entry, 0) != 0UL)
        svm_puts("MSTORM1: CHECK FAILED CPU_ON\n");
    for (unsigned long s = 0; s < SETS; s++) {
        unsigned long end = start_of(s, ASLEEP) + ms(win[ASLEEP].len);

        wait_till(start_of(s, ASLEEP) - ms(20));
        while (now() < end) {                   /* masked: the MSI that wakes it is not taken before the WFI */
            __asm__ volatile("msr daifset, #2\n\twfi\n\tmsr daifclr, #2\n\tisb");
        }
    }
    for (;;)
        __asm__ volatile("isb");
}

void SVM_ENTRY _start(void)
{
    first = now();
    if (svm_hvc(SVM_HC(HC_VM_QUERY), 0) == 0UL)
        vm0();                                  /* the Service VM's call */
    else
        vm1();
}

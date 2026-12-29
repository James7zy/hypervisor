/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "storm": a passed-through device that interrupts without
 * end does not take the time of the VM that shares its pCPU, and none of its
 * single interrupts is lost. Profile svm_x86_storm: VM0's two vCPUs on pCPU0
 * and 2, VM1's one on pCPU0; VM0 has QEMU's edu at 0:4.0. One image for both
 * VMs (HC_VM_QUERY tells them apart), started as kick.c's are.
 *
 * Both VMs see the same TSC and keep to one timetable, from their own first
 * instruction (some 10 ms apart, which the gaps cover). A set of windows:
 *   QUIET1, QUIET2: no storm, vCPU 0 spins;
 *   INTX: the device holds its line, and VM0's vCPU 1, on pCPU2, writes the
 *     I/O APIC pin's entry edge and back to level, which ends the interrupt
 *     as an EOI does, so the line interrupts again;
 *   INTX_CTL: the same writes, the line low;
 *   INTX_SLEEP, SLEEP_CTL: the same two, while vCPU 0 is halted.
 * vCPU 0 spins or is halted, and takes nothing. VM1 reads the TSC all the
 * time and adds up, for each window, the steps under 1 ms (the time it ran)
 * and those under 0.5 us (the time nobody disturbed it). Then, while VM1
 * spins on, vCPU 1 asks for 150 single interrupts, each to arrive.
 *
 * The verdict: a storm leaves VM1 85 % or more of the undisturbed time it
 * has in the storm's control window. A set tells nothing if VM1 did not have
 * about half of pCPU0 in the quiet windows and nearly all of it in SLEEP_CTL,
 * or if a control window was disturbed itself: a busy host. Nor does a good
 * set with a storm of fewer than ROUNDS_MIN rounds: where each round takes
 * VM1's time, that many are needed to take the 15 % (measured with INTx left
 * on vCPU 0's pCPU: 1533 at most on SVM, 2391 on VMX). VM0 counts them, and
 * halts vCPU 0 in QUIET2 to tell VM1. Such a set is run again, up to SETS in
 * all. More good sets than bad ones pass, two bad ones fail; a bad set
 * counts, however few its rounds.
 *
 * Both VMs power off at the end, which ends QEMU.
 * Run: make test-x86 [X86=vmx]
 */
#include "smp.h"

#define SETS        5UL             /* at most: 3 s each, half of X86_TEST_SECS */
#define FIRST_MS    300UL           /* after a VM's first instruction: all vCPUs are up by then */
#define WINDOW_MS   300UL
#define STEP_MS     340UL
#define SINGLES_MS  1000UL
#define SET_MS      (WINDOWS * STEP_MS + SINGLES_MS)
#define FINE        (MS / 2000UL)   /* 0.5 us */
#define ROUNDS_MIN  2500UL
#define SHARE       85U             /* per cent */
#define SINGLES     150U
#define WAKE        0x61U           /* vCPU 1's IPI: the window is over */
#define VEC_INTX    0x52U
#define LEVEL       (0xA000U | VEC_INTX)            /* level, active low, to vCPU 0 */
#define EDGE        (0x2000U | VEC_INTX)
#define MASKED      0x10000U
#define EDU         0x80002000U     /* 0:4.0, its INTx on the guest's GSI 16 */
enum { QUIET1, INTX_CTL, INTX, SLEEP_CTL, INTX_SLEEP, QUIET2, WINDOWS };
static const char *const name[WINDOWS] = {
    "quiet", "intx-control", "intx", "asleep-control", "intx-asleep", "quiet" };
static const u8 control[WINDOWS] = { [INTX] = INTX_CTL, [INTX_SLEEP] = SLEEP_CTL };

static volatile u64 first;                      /* TSC at this VM's first instruction */
static volatile u32 service_vm;                 /* 1 in VM0 */
static volatile u8 *bar;                        /* VM0: the device's registers */
static volatile u64 enough;                     /* VM0: the last set with ROUNDS_MIN in each storm, plus 1 */
static volatile u32 nintx;                      /* VM0: interrupts vCPU 0 took */

static u64 start_of(u64 set, u32 w) { return first + (FIRST_MS + set * SET_MS + w * STEP_MS) * MS; }
static bool asleep(u32 w) { return w == SLEEP_CTL || w == INTX_SLEEP; }

/* ---- VM0 -------------------------------------------------------------- */
static inline u32 inl(unsigned short p)
{
    u32 v;

    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline void outl(unsigned short p, u32 v) { __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(p)); }
static u32 cfg_read(u32 off)
{
    outl(0xCF8, EDU | off);
    return inl(0xCFC);
}
static void cfg_write(u32 off, u32 v)
{
    outl(0xCF8, EDU | off);
    outl(0xCFC, v);
}
static void rte(u32 lo)                         /* pin 16's low half; the high half stays 0 */
{
    *(volatile u32 *)0xFEC00000UL = 0x30U;
    *(volatile u32 *)0xFEC00010UL = lo;
}
static void raise(void) { *(volatile u32 *)(bar + 0x60) = 1; }
static void ack(void) { *(volatile u32 *)(bar + 0x64) = 1; }

/* An interrupt gate's entry around a C function; it ends the interrupt. */
#define ISR(fn) \
    __asm__(".text\n" #fn "_e: push %rax; push %rcx; push %rdx; push %rsi; push %rdi; push %r8; push %r9;" \
            "push %r10; push %r11; cld; call " #fn "\n" \
            "pop %r11; pop %r10; pop %r9; pop %r8; pop %rdi; pop %rsi; pop %rdx; pop %rcx; pop %rax; iretq\n"); \
    extern const char fn##_e[]; \
    void fn(void); \
    void fn(void)
ISR(on_intx)
{
    ack();
    nintx++;
    wrmsr(0x80BU, 0);
}
ISR(on_wake) { wrmsr(0x80BU, 0); }
static void gate(u32 vec, const char *entry)
{
    volatile u32 *e = (volatile u32 *)(0x1013000UL + vec * 16U);        /* boot.S's IDT page */
    u64 a = (u64)entry;

    e[0] = 0x80000U | (a & 0xFFFFU);
    e[1] = (a & 0xFFFF0000U) | 0x8E00U;
}

static bool storm(u32 w, u64 end)               /* vCPU 1's, on pCPU2; false: too few rounds */
{
    u64 n = 0;
    bool few;

    ack();
    rte(MASKED | LEVEL);
    if (w == INTX || w == INTX_SLEEP) {
        raise();
        rte(LEVEL);
    }
    for (; now() < end; n++) {                  /* the pin's index stays: two exits a round, not four */
        *(volatile u32 *)0xFEC00010UL = EDGE;
        *(volatile u32 *)0xFEC00010UL = LEVEL;
    }
    ack();
    rte(MASKED | LEVEL);
    puts_("STORM0: ");
    puts_(name[w]);
    put(", rounds ", n);
    few = control[w] != 0U && n < ROUNDS_MIN;
    puts_(few ? ", too few to tell\n" : "\n");
    return !few;
}
/* One interrupt at a time. One that is late by seconds is the host's doing;
 * one that never comes is lost. */
static void singles(const char *what, volatile u32 *count, void (*one)(void))
{
    u64 sum = 0, worst = 0, late = 0, lost = 0;

    for (u32 i = 0; i < SINGLES && lost == 0U; i++) {
        u32 was = *count;
        u64 t = now(), d;

        one();
        while (*count == was && now() - t < 3000U * MS)
            __asm__ volatile("pause");
        d = now() - t;
        lost += *count == was;
        late += d > 500U * MS;
        worst = d > worst ? d : worst;
        sum += d;
        wait_until(now() + MS + (i % 7U) * MS / 3U);
    }
    put("STORM0: ", SINGLES);
    puts_(what);
    put(": lost ", lost);
    put(", mean us ", sum * 1000U / MS / SINGLES);
    put(", worst us ", worst * 1000U / MS);
    puts_("\n");
    if (lost != 0U)
        puts_("STORM0: CHECK FAILED an interrupt is lost\n");
    else if (late != 0U)
        puts_("STORM0: environment: an interrupt took more than 500 ms\n");
}
static void vcpu1(void)
{
    u64 q;

    for (u64 s = 0; s < SETS; s++) {
        bool ok = true;

        for (u32 w = 0; w < WINDOWS; w++) {
            wait_until(start_of(s, w));
            if (w != QUIET1 && w != QUIET2)
                ok &= storm(w, start_of(s, w) + WINDOW_MS * MS);
            if (w == INTX_SLEEP && ok)
                enough = s + 1U;
            wait_until(start_of(s, w) + WINDOW_MS * MS);        /* QUIET2: it may be halted there too */
            icr(0, WAKE);
        }
        wait_until(start_of(s, WINDOWS));
        ack();
        rte(LEVEL);
        singles(" single INTx", &nintx, raise);
        rte(MASKED | LEVEL);
        wait_until(start_of(s + 1U, 0) - 100U * MS);
        if (query(1, &q) == 0U && ((q >> 36) & 0xFU) == 1U)             /* the event: it powered off */
            break;
    }
    puts_("STORM0: done\n");
    power_off();
}
static void vcpu0(void)
{
    for (u64 s = 0; ; s++) {
        for (u32 w = 0; w < WINDOWS; w++) {
            u64 end = start_of(s, w) + WINDOW_MS * MS;

            wait_until(start_of(s, w) - 20U * MS);
            if (asleep(w) || (w == QUIET2 && enough != s + 1U)) {       /* the second tells VM1 */
                wrmsr(0x808U, 0x50U);           /* the device's vectors wait, the wake-up does not */
                while (now() < end)
                    __asm__ volatile("sti; hlt; cli");
                wrmsr(0x808U, 0);
            }
            wait_until(end);
        }
        __asm__ volatile("sti");
        wait_until(start_of(s + 1U, 0) - 50U * MS);
        __asm__ volatile("cli");
    }
}
static void vm0(void)
{
    u64 *pd = (u64 *)0x1015000UL, cr3;

    for (u64 i = 0; i < 512U; i++)              /* 3-4 GB, uncached */
        pd[i] = (0xC0000000UL + (i << 21)) | 0x9BU;
    ((u64 *)0x1011000UL)[3] = 0x1015003UL;      /* boot.S's PDPT */
    __asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
    gate(VEC_INTX, on_intx_e);
    gate(WAKE, on_wake_e);
    bar = (volatile u8 *)(u64)(cfg_read(0x10) & ~0xFU);
    cfg_write(0x04, 0x0006);                    /* memory, bus master */
    rte(MASKED | LEVEL);
    start_aps(2U);
    vcpu0();
}

/* ---- VM1 -------------------------------------------------------------- */
static u32 ran[WINDOWS], calm[WINDOWS], longest[WINDOWS];      /* per mille, per mille, 0.1 ms */

static void measure(u64 s)
{
    for (u32 w = 0; w < WINDOWS; w++) {
        u64 last = start_of(s, w), end = last + WINDOW_MS * MS, run = 0, fine = 0, gap = 0, t, d;

        while (now() < last)
            ;
        do {                                    /* a window it never ran in: one long step */
            t = now();
            d = (t < end ? t : end) - last;
            if (d < MS)
                run += d;
            if (d < FINE)
                fine += d;
            if (d > gap)
                gap = d;
            last = t;
            for (u32 i = 0; i < 100U; i++)      /* QEMU's TCG has one lock for all TSC reads: leave it to pCPU2 */
                __asm__ volatile("");
        } while (t < end);
        ran[w] = (u32)(run / (WINDOW_MS * MS / 1000U));
        calm[w] = (u32)(fine / (WINDOW_MS * MS / 1000U));
        longest[w] = (u32)(gap / (MS / 10U));
    }
}
/* What the set tells: 0 nothing, 1 VM1 was left alone, 2 not. */
static u32 verdict(u64 s)
{
    bool told = ran[SLEEP_CTL] >= 900U && calm[SLEEP_CTL] >= 800U, good = true;
    bool few = ran[QUIET2] >= 900U;             /* VM0 slept through it: too few rounds */

    for (u32 w = 0; w < WINDOWS; w++) {
        put("STORM1: set ", s);
        puts_(" ");
        puts_(name[w]);
        put(": ran ", ran[w]);
        put(" undisturbed ", calm[w]);
        put(" per mille, longest step 0.1 ms ", longest[w]);
        puts_("\n");
        if (w == QUIET1 || (w == QUIET2 && !few))
            told &= ran[w] >= 400U && ran[w] <= 600U;
        if (control[w] == 0U)
            continue;
        told &= calm[control[w]] >= 350U;
        if (calm[w] * 100U < calm[control[w]] * SHARE) {
            good = false;
            put("STORM1: set ", s);
            puts_(": disturbed: ");
            puts_(name[w]);
            puts_("\n");
        }
    }
    /* Disturbed by few rounds is disturbed: only a good set needs them all. */
    return !told ? 0U : !good ? 2U : few ? 0U : 1U;
}
static void vm1(void)
{
    u32 n[3] = { 0, 0, 0 };                     /* sets, by verdict */

    for (u64 s = 0; s < SETS && n[1] <= n[2] && n[2] < 2U; s++) {
        measure(s);
        n[verdict(s)]++;
        while (now() < start_of(s + 1U, 0) - 200U * MS)
            ;                                   /* VM0's single interrupts share pCPU0 */
    }
    puts_(n[1] > n[2] ? "STORM1: a storm leaves VM1 its time\n" :
          n[2] > 1U ? "STORM1: CHECK FAILED a storm takes VM1's time\n" :
                      "STORM1: CHECK FAILED environment: the host is too busy to tell\n");
    power_off();
}

/* ---- both ------------------------------------------------------------- */
void ap_main(u32 id);
void ap_main(u32 id)
{
    (void)id;
    x2apic_on();
    vcpu1();
}
void kick_main(void);
void kick_main(void)
{
    u64 q;

    first = now();
    service_vm = query(0, &q) == 0U;            /* the Service VM's call */
    x2apic_on();
    if (service_vm != 0U)
        vm0();
    else
        vm1();
}

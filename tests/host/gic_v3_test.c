/* SPDX-License-Identifier: BSD-3-Clause */
/* The physical GIC driver's waits for hardware: GICD_CTLR.RWP after a
 * disable, GICR_WAKER.ChildrenAsleep after a wake. Each must sit out a slow
 * GIC and a stalled host, and give up on a dead one: one BUG line, a halt.
 *
 * gic_v3.c is compiled with -fsanitize=thread but linked without its
 * runtime: the compiler's calls ahead of each access land here, so the two
 * bits follow a clock that only the driver's own reads move. No signal, no
 * thread: a wait without a limit ends at HANG_S of that clock.
 * And the priorities gic_init gives this pCPU's private interrupts. */
#include <setjmp.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include "host_test.h"
#include <board.h>
#include <cpu.h>
#include <gic_v3.h>
#include <printk.h>

int tests_run;
int tests_failed;

#define NCPU    4U
#define STRIDE  0x20000U
#define HZ      1000000000ULL           /* 10 s of it do not fit 32 bits */
#define MS      (HZ / 1000U)            /* what one read costs */
#define T0      0x4FFFFFFFFULL          /* the low half wraps at once */
#define HANG_S  20U
#define NEVER   (~0ULL)
#define SPI     40U                     /* word 1, bit 8 */
#define WAKER0  0x80000007U             /* asleep; bits 31 and 0 are IMP DEF */

unsigned char fake_gicd[0x10000] __attribute__((aligned(65536)));
unsigned char fake_gicr[NCPU * STRIDE] __attribute__((aligned(65536)));

/* weak: a driver without it fails its cases here, not the link */
void gic_rdist_wake(u32 cpu) __attribute__((weak));

enum end { RETURNED, HALTED, HUNG };
static jmp_buf out;
static u64 now, deadline;
static u64 freq = HZ;                  /* what CNTFRQ_EL0 reads */
static u64 delay;                       /* the bit clears this long after... */
static u64 asked;                       /* ...this write; 0: not yet */
static u32 stall_at, accesses;          /* an hour passes after that access */
static u32 cpu;                         /* whose redistributor is woken */
static bool rwp;                        /* the wait is for RWP, not for a wake */
static u32 bugs, early;
static char msg[256];

static u32 *reg32(unsigned char *frame, u32 off)
{
    return (u32 *)(void *)(frame + off);
}

static u32 *waker(u32 c)
{
    return reg32(fake_gicr, c * STRIDE + GICR_WAKER);
}

static bool busy(void)
{
    if (!rwp && (*waker(cpu) & GICR_WAKER_PROC_SLEEP) != 0U)
        return true;                    /* never asked to wake */
    return asked != 0U && (delay == NEVER || now - asked < delay);
}

static void pass_time(void)
{
    now += MS;
    if (++accesses == stall_at) {
        now += 3600U * HZ;
        deadline += 3600U * HZ;
    }
    if (now > deadline)
        longjmp(out, HUNG);
}

u64 cpu_arch_timer_freq(void)
{
    return freq;
}

u64 cpu_arch_now(void)
{
    const u64 t = now;

    pass_time();                        /* a stall comes after the read */
    return t;
}

void cpu_arch_halt(void)
{
    longjmp(out, HALTED);
}

int printk(const char *fmt, ...)
{
    va_list ap;

    if (strstr(fmt, "BUG") != NULL) {
        bugs++;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    }
    return 0;
}

/* Ahead of a load: the two status bits get the value they have now. */
void __tsan_read4(void *addr)
{
    u32 *const r = addr;

    if (rwp && r == reg32(fake_gicd, GICD_CTLR))
        *r = busy() ? (*r | GICD_CTLR_RWP) : (*r & ~GICD_CTLR_RWP);
    if (!rwp && r == waker(cpu))
        *r = busy() ? (*r | GICR_WAKER_CHILD_ASLEEP) : (*r & ~GICR_WAKER_CHILD_ASLEEP);
    pass_time();
}

/* Ahead of a store: what starts a wait, and what must not come before its end. */
static void on_write(const void *addr)
{
    const unsigned long d = (unsigned long)addr - (unsigned long)fake_gicd;
    const unsigned long r = (unsigned long)addr - (unsigned long)waker(cpu) + GICR_WAKER;

    if (rwp && d == GICD_ICENABLER + (SPI / 32U) * 4U)
        asked = now;
    else if (rwp && ((d >= GICD_ISENABLER && d < GICD_ICENABLER) ||
                     (d >= GICD_ICFGR && d < GICD_ICFGR + 0x100U) ||
                     (d >= GICD_IROUTER && d < GICD_IROUTER + 0x2000U)))
        early += (asked == 0U || busy()) ? 1U : 0U;
    else if (!rwp && r == GICR_WAKER)
        asked = now;
    else if (!rwp && r >= GICR_SGI_OFFSET && r < STRIDE)
        early += (asked == 0U || busy()) ? 1U : 0U;
}

void __tsan_read8(void *addr)       { (void)addr; pass_time(); }
void __tsan_write1(void *addr)      { on_write(addr); }
void __tsan_write4(void *addr)      { on_write(addr); }
void __tsan_write8(void *addr)      { on_write(addr); }
void __tsan_func_entry(void *pc)    { (void)pc; }
void __tsan_func_exit(void)         { }
void __tsan_init(void)              { }

static void do_disable(void) { gic_spi_disable(SPI); }
static void do_config(void)  { gic_spi_config(SPI, false, 1); }
static void do_wake1(void)   { gic_rdist_wake(1); }

static const struct entry {
    const char *name, *reg, *wait;
    void (*fn)(void);
    bool rwp;
    u32 cpu;
} entries[] = {
    { "gic_spi_disable",   "GICD_CTLR",  "GICD_CTLR.RWP",             do_disable, true,  0 },
    { "gic_spi_config",    "GICD_CTLR",  "GICD_CTLR.RWP",             do_config,  true,  0 },
    { "gic_init",          "GICR_WAKER", "GICR_WAKER.ChildrenAsleep", gic_init,   false, 0 },
    { "gic_rdist_wake(1)", "GICR_WAKER", "GICR_WAKER.ChildrenAsleep", do_wake1,   false, 1 },
};

static void check(bool ok, const struct entry *e, const char *when, const char *what)
{
    tests_run++;
    if (!ok) {
        tests_failed++;
        printf("FAIL %s, %s %s: %s\n", e->name, e->wait, when, what);
    }
}

static enum end run(const struct entry *e, u64 clears_after, u32 stall)
{
    memset(fake_gicd, 0, sizeof(fake_gicd));
    memset(fake_gicr, 0, sizeof(fake_gicr));
    for (u32 c = 0; c < NCPU; c++) {
        *(u64 *)(void *)(fake_gicr + c * STRIDE + GICR_TYPER) =
            gic_typer_aff(BOARD_PCPU_MPIDR(c)) << 32;
        *waker(c) = WAKER0;
    }
    rwp = e->rwp;
    cpu = e->cpu;
    delay = clears_after;
    stall_at = stall;
    now = T0;
    deadline = T0 + HANG_S * HZ;
    asked = 0;
    accesses = bugs = early = 0;
    msg[0] = '\0';

    const int end = setjmp(out);
    if (end != 0)
        return (enum end)end;
    e->fn();
    return RETURNED;
}

/* What holds however the wait ended. */
static void check_regs(const struct entry *e, const char *when)
{
    check(asked != 0U, e, when, "the write it waits for is missing");
    check(early == 0U, e, when, "a register written before the wait was over");
    if (e->rwp) {
        check(*reg32(fake_gicd, GICD_ICENABLER + (SPI / 32U) * 4U) == 1U << (SPI % 32U),
              e, when, "ICENABLER lacks the line");
        return;
    }
    for (u32 c = 0; c < NCPU; c++)
        check((*waker(c) | GICR_WAKER_CHILD_ASLEEP) ==
              (c == e->cpu ? WAKER0 & ~GICR_WAKER_PROC_SLEEP : WAKER0),
              e, when, "not exactly this pCPU's ProcessorSleep cleared");
}

static void test_clears(const struct entry *e, const char *when, u64 after, u32 stall)
{
    const enum end end = run(e, after, stall);

    check(end != HALTED && bugs == 0U, e, when, "given up on a working GIC");
    check(end != HUNG, e, when, "still polled after the bit cleared");
    if (end == RETURNED)
        check(!busy(), e, when, "returned with the bit still set");
    check_regs(e, when);
}

static void test_stuck(const struct entry *e, const char *when)
{
    const enum end end = run(e, NEVER, 0);
    char val[64];

    check(end != HUNG, e, when, "polled for 20 s without a limit");
    check(end != RETURNED, e, when, "returned as if it had cleared");
    check(bugs == 1U, e, when, "not exactly one BUG line");
    snprintf(val, sizeof(val), "0x%lx reads 0x%x",
             (unsigned long)(e->rwp ? reg32(fake_gicd, GICD_CTLR) : waker(e->cpu)),
             e->rwp ? *reg32(fake_gicd, GICD_CTLR) : *waker(e->cpu));
    check(strstr(msg, e->reg) != NULL && strstr(msg, val) != NULL, e, when,
          "the BUG line lacks the register, its address or its value");
    check_regs(e, when);
}

/* The EL2 timer ends the time slices. Which of two pending interrupts of one
 * priority is taken first is the GIC's choice (IHI 0069, 4.8), so kicks
 * without a gap could hold the timer off for good: it goes above every other
 * private interrupt. Four bits are the fewest a GIC has with two security
 * states, seen from the Non-secure one. */
static void test_timer_prio(const struct entry *e)
{
    const u8 *p = fake_gicr + GICR_SGI_OFFSET + GICR_IPRIORITYR;
    const enum end end = run(e, 0, 0);
    const u32 hyp = p[BOARD_HYP_TIMER_IRQ] & 0xF0U;
    u32 others = 0;
    char what[80];

    check(end == RETURNED && hyp != 0U, e, "clear at once",
          "the EL2 timer's priority is not set, or is the highest there is");
    for (u32 i = 0; i < 32U; i++) {
        if (i == BOARD_HYP_TIMER_IRQ || p[i] == 0U)
            continue;                   /* 0: never written, never enabled */
        others++;
        snprintf(what, sizeof(what), "the EL2 timer (0x%x) does not go before INTID %u (0x%x)",
                 p[BOARD_HYP_TIMER_IRQ], i, p[i]);
        check(hyp < (p[i] & 0xF0U), e, "clear at once", what);
    }
    check(others >= 3U && p[BOARD_KICK_SGI] == 0xA0U, e, "clear at once",
          "the kick's priority is not 0xA0, or too few are set");
    /* PPI 30, the EL1 physical timer's: ready for a real-time VM to enable */
    check(p[30] == 0xA0U && (*reg32(fake_gicr, GICR_SGI_OFFSET + GICR_IGROUPR0) & (1U << 30)) != 0U &&
              (*reg32(fake_gicr, GICR_SGI_OFFSET + GICR_ISENABLER0) & (1U << 30)) == 0U,
          e, "clear at once", "PPI 30 is not Group 1, priority 0xA0 and disabled");
}

int main(void)
{
    alarm(10);      /* a loop that reads neither clock nor register */
    for (u32 i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        const struct entry *const e = &entries[i];

        if (e->fn == do_wake1 && gic_rdist_wake == NULL) {
            check(false, e, "always", "no such function");
            continue;
        }
        test_clears(e, "clear at once", 0, 0);
        test_clears(e, "clear after 3 ms", 3U * MS, 0);
        test_clears(e, "clear after 5 s", 5U * HZ, 0);
        /* the host stops this CPU for an hour between any two reads */
        for (u32 k = 1; k <= 12U; k++)
            test_clears(e, "clear after a stall of 1 h", HZ, k);
        test_stuck(e, "stuck");
        /* firmware left CNTFRQ_EL0 at 0: the limit must not be 0 with it */
        freq = 0;
        test_clears(e, "clear after 3 ms, CNTFRQ 0", 3U * MS, 0);
        test_stuck(e, "stuck, CNTFRQ 0");
        freq = HZ;
        if (e->fn == gic_init)
            test_timer_prio(e);
    }
    printf("gic_v3: %d run, %d failed\n", tests_run, tests_failed);
    return tests_failed != 0;
}

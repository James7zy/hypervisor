/* SPDX-License-Identifier: BSD-3-Clause */
/* Guest-observable regression: the Service VM injects virtual SPIs
 * into VM1 through HC_VM_IRQLINE (the 0.4 INJECT_IRQ is retired);
 * VM1 enables them and counts the handler.
 * VM1 also starts its vCPU1 and routes 43/44 there through
 * GICD_IROUTER; VM0 never starts its secondary.
 * VM0 holds VM1's line 46 high, then low: a level line is
 * delivered again after each guest EOI while high, and stops once low.
 * At the sixth passthrough delivery VM1 fills its three list registers
 * with Active ones (the HW-linked line plus 40/41 by ISACTIVER), queues a
 * self-SGI and deactivates the HW-linked one by DIR (EOImode=1): the SGI
 * must be listed on return from that DIR.
 * Last, the storm: VM1's vCPU0 moves line 45 between its two vCPUs in a
 * loop while VM0 pends the passed-through SPI STORM_N times as level and
 * STORM_N times as edge, each once the last one is neither pending nor
 * active; VM1 must take every one exactly once.
 * Then the line changes owner under VM1's copy, once per way VM1 can act
 * through it (wd_run): VM1 holds the passed-through SPI, VM0 releases it,
 * binds it to its own line, takes it and holds it; VM1 then acts on its
 * old copy. VM0's interrupt must stay Active until VM0 ends it, and come
 * once. */
typedef unsigned int u32;
typedef unsigned long u64;

#include <board.h>

#define UART BOARD_UART_BASE
#define GICD BOARD_GIC_DIST_BASE
#define GICR BOARD_GIC_RDIST_BASE
#define SGI_FRAME 0x10000UL
#define INJ_INTID 40U
#define INJ_INTID_B 41U
#define INJ_INTID_C 42U   /* one more than the old depth-2 queue */
#define CPU1_INTID   43U   /* routed to vCPU1 before it is injected */
#define MOVED_INTID  44U   /* injected towards vCPU0, then rerouted to vCPU1 */
#define PSCI_CPU_ON_64 0xC4000003UL
#define PT_VIRT      45U   /* VM1's line for the passed-through SPI */
#define PT_PHYS      BOARD_TEST_SPI
#define SVM_PTDEV_HVC 0x8600FFFDUL
#define SELF_SGI 1U
#define LVL_INTID    46U   /* a DM-driven level line */
#define STORM_N      2000U /* pends per trigger mode in the storm */
#define WD_SIG       47U   /* VM0 -> VM1: act on the old copy, then finish */
#define WD_VIRT      48U   /* VM0's own line for the line it takes over */
#define PSCI_CPU_OFF 0x84000002UL
#define HC_EBUSY     (-5L)
/* arm64 wire ids = 0x86000000 | call number (ADR-0034). */
#define HC_VM_INJECT_IRQ_RETIRED 0x86000400UL
#define HC_IRQ_OWNER_QUERY 0x86000401UL
#define HC_VM_IRQLINE      0x86000402UL
#define HC_IRQLINE_LOW     0UL
#define HC_IRQLINE_HIGH    1UL
#define HC_IRQLINE_PULSE   2UL
#define HC_PTDEV_ASSIGN    0x86000404UL
#define HC_PTDEV_RELEASE   0x86000405UL

#define READ(reg) ({ u64 v; __asm__ volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE(reg, v) __asm__ volatile("msr " #reg ", %0" :: "r"((u64)(v)) : "memory")

static void w32(u64 a, u32 v) { __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(a) : "memory"); }
static void __attribute__((unused)) w64(u64 a, u64 v) { __asm__ volatile("str %0, [%1]" :: "r"(v), "r"(a) : "memory"); }
static void puts(const char *s) { while (*s) w32(UART, (u32)*s++); }
static void decimal(u32 n)
{
    char s[10]; u32 i = 0;
    do { s[i++] = '0' + n % 10; n /= 10; } while (n);
    while (i) w32(UART, (u32)s[--i]);
}
static void marker(const char *s)
{
    puts("IRQINJ VM"); decimal(IRQINJ_VM_ID); puts(" "); puts(s); puts("\n");
}
#define RXFE (1U << 4)
u32 r32(u64 a) { u32 v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static u64 now(void)
{
    __asm__ volatile("isb" ::: "memory");
    return READ(cntvct_el0);
}
void wait_char(void)
{
    while (r32(UART + 0x18) & RXFE) { }
    (void)r32(UART);
}
void delay_ms(u32 ms)
{
    u64 f = READ(cntfrq_el0);
    u64 start = now();
    while (now() - start < f * ms / 1000U) { }
}

static void idle(void) __attribute__((noreturn));
static void idle(void) { for (;;) __asm__ volatile("wfi"); }

extern char irqinj_vectors[];

static volatile u32 got;
static volatile u32 sgis;
static volatile u32 bad;
static volatile u32 got1;      /* vCPU1: bit 0 = SPI 43, bit 1 = SPI 44 */
static volatile u32 pt_n;      /* passthrough deliveries, either vCPU */
static volatile u32 pt_discard;
static volatile u32 cpu1_up;
static volatile u32 lvl_n;     /* level-line deliveries */
static volatile u32 storm_on;  /* VM1 moves line 45 around: count only */
static volatile u32 storm_n[2];/* its deliveries on vCPU0, vCPU1 */
/* how VM1 acts on its old copy, one case each */
enum { WD_EOIR, WD_DIR, WD_ICACTIVER, WD_ISPENDR, WD_ICPENDR, WD_CPU_OFF, WD_N };
static volatile u32 wd_case = WD_N; /* VM1: the case running (WD_N: none) */
static volatile u32 wd_sig;         /* VM1: WD_SIGs taken this case */
static volatile u32 wd_held;        /* VM1: case + 1 once its copy is held */
static volatile u32 wd_ended;       /* VM1: case + 1 once vCPU1 ended it */
static volatile u32 wd_left;        /* VM1: a copy of its own still pending then */
static volatile u32 wd_again;       /* VM1: such copies taken and ended */
static volatile u32 wd_n;           /* VM0: copies of its line taken */
static volatile u64 wd_iar[4];      /* VM0: the first four, held */

/* Sixth passthrough delivery: the SGI queued behind three Active slots is
 * listed as soon as DIR frees the HW-linked one (ICC_HPPIR1_EL1 reads the
 * list registers only). Returns the INTIDs seen before and after. */
static u32 pt_dir_refill(u64 iar)
{
    u32 bits = (1U << (INJ_INTID % 32U)) | (1U << (INJ_INTID_B % 32U));
    u32 before, after;

    w32(GICD + 0x300U + (INJ_INTID / 32U) * 4U, bits);   /* ISACTIVER1 */
    WRITE(icc_sgi1r_el1, ((u64)SELF_SGI << 24) | 1U);    /* queued: no free LR */
    __asm__ volatile("isb" ::: "memory");
    before = (u32)READ(icc_hppir1_el1) & 0xffffffU;
    WRITE(icc_ctlr_el1, 2);                              /* EOImode=1 */
    __asm__ volatile("isb" ::: "memory");
    WRITE(icc_eoir1_el1, iar);                           /* priority drop */
    WRITE(icc_dir_el1, iar);                             /* deactivate */
    __asm__ volatile("isb" ::: "memory");
    after = (u32)READ(icc_hppir1_el1) & 0xffffffU;
    WRITE(icc_ctlr_el1, 0);
    w32(GICD + 0x380U + (INJ_INTID / 32U) * 4U, bits);   /* ICACTIVER1 */
    __asm__ volatile("isb" ::: "memory");
    return (before << 16) | after;
}

static void irqinj_fail(const char *s)
{
    marker(s);
    idle();
}

static void wd_say(const char *what, u32 c)
{
    puts("IRQINJ VM1 wd ");
    puts(what);
    puts(" ");
    decimal(c);
    puts("\n");
}

/* VM1: VM0 has sent WD_SIG n times this case */
static void wd_wait(u32 n)
{
    while (wd_sig < n) { }
}

/* VM1, in the handler, interrupts masked: hold the passed-through copy
 * while VM0 releases the line, binds it and takes it; at the first WD_SIG
 * act on the copy as wd_case says, at the second end it. ICPENDR acts on
 * a copy never taken (wd_icpendr). */
static void wd_hold(u64 iar)
{
    u32 c = wd_case, bit = 1U << (PT_VIRT % 32U), off = (PT_VIRT / 32U) * 4U;

    wd_held = c + 1U;
    if (c == WD_DIR) {
        WRITE(icc_ctlr_el1, 2);                           /* EOImode=1 */
        __asm__ volatile("isb" ::: "memory");
        WRITE(icc_eoir1_el1, iar);                        /* priority drop only */
    }
    wd_say("held", c);
    wd_wait(1U);
    if (c == WD_EOIR)
        WRITE(icc_eoir1_el1, iar);                        /* EOImode=0: deactivates */
    else if (c == WD_DIR)
        WRITE(icc_dir_el1, iar);
    else if (c == WD_ICACTIVER)
        w32(GICD + 0x380U + off, bit);
    else if (c == WD_ISPENDR)
        w32(GICD + 0x200U + off, bit);
    __asm__ volatile("isb" ::: "memory");
    wd_say("acted", c);
    if (c == WD_CPU_OFF) {
        register u64 x0 __asm__("x0") = PSCI_CPU_OFF;

        __asm__ volatile("hvc #0" : "+r"(x0) :: "memory");
        irqinj_fail("FAIL wd cpu_off returned");
    }
    wd_wait(2U);
    if (c == WD_DIR)
        WRITE(icc_ctlr_el1, 0);
    else if (c != WD_EOIR)
        WRITE(icc_eoir1_el1, iar);                        /* VM0 has looked */
    __asm__ volatile("isb" ::: "memory");
    /* its ISPENDR's copy once the line has gone: a software SPI of this
     * VM, routed here, so this read sees it (pending set or live LR) */
    wd_left = (r32(GICD + 0x200U + off) & bit) != 0U ? 1U : 0U;
    __asm__ volatile("dsb sy" ::: "memory");
    wd_ended = c + 1U;
}

void irqinj_irq_handler(void)
{
    u64 iar = READ(icc_iar1_el1);
    u32 id = (u32)iar & 0xffffffU;

    if (id == 1023U)
        return;
    if (IRQINJ_VM_ID == 0 && id == WD_VIRT) {
        if (wd_n < 4U)
            wd_iar[wd_n] = iar;
        wd_n++;
        return;                    /* held: wd_run ends it */
    }
    if (id == WD_SIG) {
        wd_sig++;
    } else if (id == PT_VIRT && wd_case != WD_N && wd_held != wd_case + 1U) {
        wd_hold(iar);
        return;
    } else if (id == PT_VIRT && wd_case != WD_N) {
        /* a copy pended again after the first (ISPENDR): taken and ended */
        WRITE(icc_eoir1_el1, iar);
        __asm__ volatile("isb; dsb sy" ::: "memory");
        wd_again++;
        return;
    } else if (id == LVL_INTID) {
        lvl_n++;                   /* EOI below; the line may still be high */
    } else if (id == PT_VIRT && storm_on != 0U) {
        storm_n[(READ(mpidr_el1) & 0xffU) == 1U ? 1 : 0]++;
    } else if (id == PT_VIRT) {
        /* the physical SPI, hardware-linked. Report where it
         * landed; after the second one, send the line to vCPU0. The EOI
         * below deactivates it, which must free the physical SPI (the
         * sixth by DIR instead, in pt_dir_refill). */
        u32 n = ++pt_n;

        puts("IRQINJ VM1 pt cpu");
        decimal((u32)(READ(mpidr_el1) & 0xffU));
        puts(" n=");
        decimal(n);
        puts("\n");
        if (n == 2U)
            w64(GICD + 0x6000U + PT_VIRT * 8U, 0U);       /* IROUTER -> vCPU0 */
        if (n == 3U)                  /* resend it, as Linux's retrigger */
            w32(GICD + 0x200U + (PT_VIRT / 32U) * 4U, 1U << (PT_VIRT % 32U));
        pt_discard = n == 4U;
        if (n == 6U) {
            u32 r = pt_dir_refill(iar);

            if (r == ((1023U << 16) | SELF_SGI))
                puts("IRQINJ VM1 pt DIR listed the queued SGI\n");
            else {
                puts("IRQINJ VM1 pt DIR hppir ");
                decimal(r >> 16);
                puts(" -> ");
                decimal(r & 0xffffU);
                puts("\n");
                irqinj_fail("FAIL pt DIR refill");
            }
            return;                    /* EOIR and DIR done above */
        }
    } else if ((READ(mpidr_el1) & 0xffU) == 1U) {
        if (id == CPU1_INTID || id == MOVED_INTID)
            got1 |= 1U << (id - CPU1_INTID);
        else
            bad = 1000U + id;              /* vCPU1 took someone else's */
    } else if (id == INJ_INTID || id == INJ_INTID_B || id == INJ_INTID_C) {
        got++;
    } else if (id == SELF_SGI) {
        sgis++;
    } else {
        bad = id;
    }
    WRITE(icc_eoir1_el1, iar);
    if (pt_discard) {
        /* With the line disabled, pend it (EL2 acknowledges the physical
         * SPI and holds the copy), then discard the copy: the physical
         * must not stay Active, or the pend after re-enabling -- the fifth
         * delivery -- never comes. */
        u32 bit = 1U << (PT_VIRT % 32U), off = (PT_VIRT / 32U) * 4U;

        pt_discard = 0;
        w32(GICD + 0x180U + off, bit);                    /* ICENABLER */
        w32(GICD + 0x200U + off, bit);                    /* ISPENDR */
        for (volatile u32 i = 0; i < 100000U; i++) { }    /* EL2 takes it */
        w32(GICD + 0x280U + off, bit);                    /* ICPENDR */
        w32(GICD + 0x100U + off, bit);                    /* ISENABLER */
        w32(GICD + 0x200U + off, bit);                    /* ISPENDR */
    }
    __asm__ volatile("isb" ::: "memory");
}

void irqinj_exception(void)
{
    irqinj_fail("FAIL exception");
}

#if IRQINJ_VM_ID == 0
static long query_owner(u64 intid, u64 *owner)
{
    register u64 x0 __asm__("x0") = HC_IRQ_OWNER_QUERY;
    register u64 x1 __asm__("x1") = intid;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1) :: "memory");
    *owner = x1;
    return (long)x0;
}
#endif

#if IRQINJ_VM_ID == 1
extern char irqinj_secondary[];

static long cpu_on(u64 mpidr, u64 entry)
{
    register u64 x0 __asm__("x0") = PSCI_CPU_ON_64;
    register u64 x1 __asm__("x1") = mpidr;
    register u64 x2 __asm__("x2") = entry;
    register u64 x3 __asm__("x3") = 0;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory");
    return (long)x0;
}

/* ICPENDR: vCPU0, interrupts masked, never takes the copy: it waits
 * listed, pending, until this vCPU discards it (WD_SIG goes to vCPU1). */
static void wd_icpendr(void)
{
    u32 bit = 1U << (PT_VIRT % 32U), off = (PT_VIRT / 32U) * 4U;

    __asm__ volatile("msr daifset, #2; isb" ::: "memory");
    wd_say("ready", WD_ICPENDR);
    while ((r32(GICD + 0x200U + off) & bit) == 0U) { }
    wd_held = WD_ICPENDR + 1U;
    wd_say("held", WD_ICPENDR);
    wd_wait(1U);
    w32(GICD + 0x280U + off, bit);
    __asm__ volatile("isb" ::: "memory");
    wd_say("acted", WD_ICPENDR);
    wd_wait(2U);
    __asm__ volatile("msr daifclr, #2; isb" ::: "memory");
}
#endif

/* vCPU1 (only VM1 starts it): take Group 1 interrupts, then idle. */
void irqinj_secondary_main(void)
{
    WRITE(vbar_el1, irqinj_vectors);
    WRITE(icc_sre_el1, 7);
    __asm__ volatile("isb" ::: "memory");
    WRITE(icc_pmr_el1, 0xf0);
    WRITE(icc_ctlr_el1, 0);
    WRITE(icc_igrpen1_el1, 1);
    __asm__ volatile("isb; msr daifclr, #2" ::: "memory");
    cpu1_up = 1;
    idle();
}

#if IRQINJ_VM_ID == 0
static long pt_op(u64 op, u64 phys, u64 virt)
{
    register u64 x0 __asm__("x0") = SVM_PTDEV_HVC;
    register u64 x1 __asm__("x1") = op;
    register u64 x2 __asm__("x2") = 1;          /* VM1 */
    register u64 x3 __asm__("x3") = phys;
    register u64 x4 __asm__("x4") = virt;
    register u64 x5 __asm__("x5") = 1;          /* level */

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                     "+r"(x4), "+r"(x5) :: "memory");
    return (long)x0;
}

/* the real passthrough calls; the test hook keeps only the
 * physical trigger and state read-back. */
static long pt_assign_to(u64 vmid, u64 phys, u64 virt, u64 level)
{
    register u64 x0 __asm__("x0") = HC_PTDEV_ASSIGN;
    register u64 x1 __asm__("x1") = vmid;
    register u64 x2 __asm__("x2") = phys;
    register u64 x3 __asm__("x3") = virt;
    register u64 x4 __asm__("x4") = level;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                     "+r"(x4) :: "memory");
    return (long)x0;
}

static long pt_release_from(u64 vmid, u64 phys)
{
    register u64 x0 __asm__("x0") = HC_PTDEV_RELEASE;
    register u64 x1 __asm__("x1") = vmid;
    register u64 x2 __asm__("x2") = phys;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2) :: "memory");
    return (long)x0;
}

static long pt_assign(u64 phys, u64 virt, u64 level) { return pt_assign_to(1, phys, virt, level); }
static long pt_release(u64 phys) { return pt_release_from(1, phys); }

static u64 hvc3(u64 id, u64 a1, u64 a2, u64 a3)
{
    register u64 x0 __asm__("x0") = id;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;

    /* x1 carries the return payload, so it must be in-out or GCC reuses a
     * value the hypervisor already overwrote. */
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     : : "memory");
    return x0;
}

/* a pulse on virq line `virq` of `vmid`. */
static u64 inject(u64 vmid, u64 virq)
{
    return hvc3(HC_VM_IRQLINE, vmid, virq, HC_IRQLINE_PULSE);
}

/* The storm's VM0 side, the SPI bound with trigger `level`: pend it
 * STORM_N times, each once the last one is neither pending nor active
 * (VM1 took and deactivated it). One not done within a second, or busy
 * again just after (a copy that should not exist), stops it. */
static void storm(u64 level, const char *mode)
{
    u64 f = READ(cntfrq_el0);
    u32 i;

    if (pt_assign(PT_PHYS, PT_VIRT, level) != 0)
        irqinj_fail("FAIL storm assign");
    for (i = 0; i < STORM_N; i++) {
        u64 t0 = now();

        if (pt_op(2, PT_PHYS, 0) != 0)
            irqinj_fail("FAIL pt pend");
        while ((pt_op(3, PT_PHYS, 0) & 0xAL) != 0 && now() - t0 < f) { }
        if ((pt_op(3, PT_PHYS, 0) & 0xAL) != 0)
            break;
    }
    puts("IRQINJ VM0 storm ");
    puts(mode);
    puts(" sent=");
    decimal(i);
    puts("\n");
    if (i != STORM_N)
        irqinj_fail("FAIL storm stuck");
    if (pt_release(PT_PHYS) != 0)
        irqinj_fail("FAIL pt release");
}

/* a bind the hypervisor may answer EBUSY to at first ("not yet": the
 * line's last owner has not let go of it), retried for up to a second */
static long pt_bind(u64 vmid, u64 virt)
{
    long rc = HC_EBUSY;

    for (u32 i = 0; rc == HC_EBUSY && i < 1000U; i++) {
        rc = pt_assign_to(vmid, PT_PHYS, virt, 0);
        if (rc == HC_EBUSY)
            delay_ms(1);
    }
    return rc;
}

/* Case c (VM1's wd_hold, wd_icpendr): the line, edge-triggered, to VM1
 * until VM1 holds its copy; then released, bound to VM0's WD_VIRT and
 * taken by VM0, which holds it while VM1 acts on its old copy. Reports
 * whether the line was still Active before VM0 ended it, and how many
 * more copies VM0 took after. The runner's bytes tell VM1's progress. */
static void wd_run(const char *name)
{
    u64 f = READ(cntfrq_el0), t0;
    long st;
    u32 n;

    wait_char();                       /* 'w': VM1 is ready */
    if (pt_bind(1, PT_VIRT) != 0)
        irqinj_fail("FAIL wd assign VM1");
    if (pt_op(2, PT_PHYS, 0) != 0)
        irqinj_fail("FAIL wd pend");
    wait_char();                       /* 'h': VM1 holds its copy */
    st = pt_op(3, PT_PHYS, 0);         /* a HW copy: EL2 took the line */
    if (st < 0 || (st & 2L) == 0)
        irqinj_fail("FAIL wd VM1's copy not physical");
    if (pt_release_from(1, PT_PHYS) != 0)
        irqinj_fail("FAIL wd release VM1");
    if (pt_bind(0, WD_VIRT) != 0)
        irqinj_fail("FAIL wd assign VM0");
    wd_n = 0;
    if (pt_op(2, PT_PHYS, 0) != 0)
        irqinj_fail("FAIL wd pend");
    for (t0 = now(); wd_n == 0U && now() - t0 < f; ) { }
    if (wd_n == 0U)
        irqinj_fail("FAIL wd not taken");
    if (inject(1, WD_SIG) != 0)        /* VM1: act */
        irqinj_fail("FAIL wd signal");
    wait_char();                       /* 'a': VM1 acted */
    delay_ms(50);
    st = pt_op(3, PT_PHYS, 0);
    WRITE(icc_eoir1_el1, wd_iar[0]);   /* EOImode=0: VM0 ends its copy */
    __asm__ volatile("isb" ::: "memory");
    delay_ms(200);
    n = wd_n;
    for (u32 i = 1; i < n && i < 4U; i++)
        WRITE(icc_eoir1_el1, wd_iar[i]);
    __asm__ volatile("isb" ::: "memory");
    puts("IRQINJ VM0 wd ");
    puts(name);
    puts(" active=");
    decimal((st & 2L) != 0 ? 1U : 0U);
    puts(" extra=");
    decimal(n - 1U);
    puts("\n");
    if (pt_release_from(0, PT_PHYS) != 0)
        irqinj_fail("FAIL wd release VM0");
    if (inject(1, WD_SIG) != 0)        /* VM1: finish */
        irqinj_fail("FAIL wd signal");
}
#endif

void irqinj_main(void)
{
    WRITE(vbar_el1, irqinj_vectors);
    WRITE(icc_sre_el1, 7);
    __asm__ volatile("isb" ::: "memory");
    WRITE(icc_pmr_el1, 0xf0);
    WRITE(icc_ctlr_el1, 0);           /* combined EOI */
    WRITE(icc_igrpen1_el1, 0);
    w32(GICD, 0x12);                  /* EnableGrp1NS | ARE_NS */
    w32(GICR + 0x14, 0);              /* GICR_WAKER: clear ProcessorSleep */

#if IRQINJ_VM_ID == 0
    /* Wait for the runner: VM1 must be armed and its console quiet. */
    wait_char();
    if (inject(1, INJ_INTID) != 0 || inject(1, INJ_INTID_B) != 0 ||
        inject(1, INJ_INTID_C) != 0 || inject(1, CPU1_INTID) != 0 ||
        inject(1, MOVED_INTID) != 0)
        irqinj_fail("FAIL inject rc");
    /* Let VM1's handler print before this marker (shared console). */
    delay_ms(500);
    marker("inject ok");
    delay_ms(100);

    /* the retired INJECT_IRQ number answers HC_ENOSYS (-3). */
    if (hvc3(HC_VM_INJECT_IRQ_RETIRED, 1, 40, 0) != (u64)-3)
        irqinj_fail("FAIL retired call accepted");
    marker("retired call rejected");

    /* 15 is an SGI: the hypervisor must reject it with HC_EINVAL (-1). */
    if (inject(1, 15) != (u64)-1)
        irqinj_fail("FAIL sgi accepted");
    marker("sgi rejected");

    /* VM1's console line, owned by the vuart: the Service VM
     * may not inject into another source's line. */
    if (inject(1, BOARD_PL011_IRQ) != (u64)-1)
        irqinj_fail("FAIL console line accepted");
    marker("console line rejected");

    /* EL2's console SPI, 40 is unassigned, 1024 is invalid. */
    u64 w = 0;

    if (query_owner(BOARD_PL011_IRQ, &w) != 0 || w != 1ULL)
        irqinj_fail("FAIL owner 33");
    marker("owner 33 el2");
    if (query_owner(40, &w) != 0 || w != 0ULL)
        irqinj_fail("FAIL owner 40");
    marker("owner 40 free");
    if (query_owner(1024, &w) != -1)
        irqinj_fail("FAIL owner range");
    marker("owner range rejected");

    /* pass physical SPI 100 through to VM1's line 45 (VM1
     * routed it to vCPU1). Five physical pends: two delivered on vCPU1,
     * one on vCPU0 after VM1 reroutes, none after the release, one after
     * the rebind (the sixth delivery). VM1's GICD_ISPENDR resend and its
     * discarded-then-pended copy are deliveries four and five. */
    wait_char();                       /* 'p': VM1 has enabled line 45 */
    if (pt_assign(PT_PHYS, PT_VIRT, 1) != 0)
        irqinj_fail("FAIL pt assign");
    /* Physical side: enabled, inactive, routed to VM1 vCPU1's pCPU (3). */
    if (pt_op(3, PT_PHYS, 0) != (1L | (3L << 8)))
        irqinj_fail("FAIL pt physical config");
    marker("pt assigned");
    for (u32 i = 0; i < 3U; i++) {
        if (pt_op(2, PT_PHYS, 0) != 0)
            irqinj_fail("FAIL pt pend");
        delay_ms(300);
    }
    /* VM1 moved the line to vCPU0: the physical route followed (pCPU 2),
     * and every delivery was deactivated through the HW link. */
    if (pt_op(3, PT_PHYS, 0) != (1L | (2L << 8)))
        irqinj_fail("FAIL pt physical reroute");
    marker("pt rerouted");
    if (pt_release(PT_PHYS) != 0)
        irqinj_fail("FAIL pt release");
    /* Released: the source is disabled at the distributor. */
    if ((pt_op(3, PT_PHYS, 0) & 3L) != 0)
        irqinj_fail("FAIL pt not quiesced");
    if (pt_op(2, PT_PHYS, 0) != 0)
        irqinj_fail("FAIL pt pend");
    delay_ms(300);
    marker("pt released");
    /* Bound again, edge-triggered this time: the pending state just set on
     * the released line is no one's, so the new binding must not take it;
     * a new edge it must, once, deactivated by VM1's DIR (EL2's
     * gic_deactivate). */
    if (pt_assign(PT_PHYS, PT_VIRT, 0) != 0)
        irqinj_fail("FAIL pt reassign");
    delay_ms(300);
    if (pt_op(3, PT_PHYS, 0) != (1L | 4L | (2L << 8)))
        irqinj_fail("FAIL pt edge config");
    marker("pt reassigned");
    if (pt_op(2, PT_PHYS, 0) != 0)
        irqinj_fail("FAIL pt pend");
    delay_ms(300);
    if ((pt_op(3, PT_PHYS, 0) & 2L) != 0)
        irqinj_fail("FAIL pt edge still active");
    if (pt_release(PT_PHYS) != 0)
        irqinj_fail("FAIL pt release");
    marker("pt released again");
    /* Only SPIs pass through: PPI 23 is unclaimed, yet refused. */
    if (pt_assign(23, PT_VIRT, 1) == 0)
        irqinj_fail("FAIL pt ppi accepted");
    marker("pt ppi rejected");

    /* hold VM1's level line high for 100 ms, then drop it. */
    if (hvc3(HC_VM_IRQLINE, 1, LVL_INTID, HC_IRQLINE_HIGH) != 0)
        irqinj_fail("FAIL level high");
    delay_ms(100);
    if (hvc3(HC_VM_IRQLINE, 1, LVL_INTID, HC_IRQLINE_LOW) != 0)
        irqinj_fail("FAIL level low");
    /* VM1 prints both its lines within ~400 ms of the drop (shared
     * console: printing at the same time garbles both). */
    delay_ms(600);
    marker("level driven");

    wait_char();                       /* 's': VM1 moves line 45 around */
    storm(1, "level");
    storm(0, "edge");
    marker("storm done");

    /* the line changes owner under VM1's copy: VM0 takes it on WD_VIRT */
    static const char *const wd_name[WD_N] = {
        [WD_EOIR] = "eoir", [WD_DIR] = "dir", [WD_ICACTIVER] = "icactiver",
        [WD_ISPENDR] = "ispendr", [WD_ICPENDR] = "icpendr", [WD_CPU_OFF] = "cpu_off",
    };
    w32(GICD + 0x080U + (WD_VIRT / 32U) * 4U,
        r32(GICD + 0x080U + (WD_VIRT / 32U) * 4U) | (1U << (WD_VIRT % 32U)));   /* IGROUPR */
    w32(GICD + 0x400U + WD_VIRT, 0xA0);                                        /* priority */
    w32(GICD + 0x100U + (WD_VIRT / 32U) * 4U, 1U << (WD_VIRT % 32U));         /* ISENABLER */
    WRITE(icc_igrpen1_el1, 1);
    __asm__ volatile("isb; msr daifclr, #2" ::: "memory");
    for (u32 c = 0; c < WD_N; c++)
        wd_run(wd_name[c]);
    delay_ms(300);                     /* VM1 prints its own "wd done" first */
    marker("wd done");
#else
    /* group + priority are set, but ISENABLER is deliberately left
     * clear: an injected SPI must stay pending, not fire. */
    w32(GICD + 0x084, (1U << (INJ_INTID - 32U)) |
                      (1U << (INJ_INTID_B - 32U)) |
                      (1U << (INJ_INTID_C - 32U)) |
                      (1U << (CPU1_INTID - 32U)) |
                      (1U << (MOVED_INTID - 32U)) |
                      (1U << (PT_VIRT - 32U)) |
                      (1U << (LVL_INTID - 32U)));          /* IGROUPR1 */
    w32(GICD + 0x400U + INJ_INTID, 0xA0);                 /* priority */
    /* vCPU1 up, and 43 routed to it (Aff0 = 1) before VM0
     * injects; 44 keeps the reset route (vCPU0) until 'e'. */
    if (cpu_on(1, (u64)irqinj_secondary) != 0)
        irqinj_fail("FAIL cpu_on");
    while (cpu1_up == 0) { }
    w64(GICD + 0x6000U + CPU1_INTID * 8U, 1U);            /* IROUTER */
    w64(GICD + 0x6000U + PT_VIRT * 8U, 1U);
    WRITE(icc_igrpen1_el1, 1);
    __asm__ volatile("isb; msr daifclr, #2" ::: "memory");
    marker("masked");

    wait_char();                       /* 'e': enable now */
    if (got != 0 || bad != 0)
        irqinj_fail("FAIL delivered while disabled");
    /* hold everything pending at once -- three SPIs plus a
     * self-SGI is one more than the three list registers they share -- then
     * unmask and expect every one of them. */
    __asm__ volatile("msr daifset, #2; isb" ::: "memory");
    w64(GICD + 0x6000U + MOVED_INTID * 8U, 1U);           /* reroute pending 44 */
    w32(GICR + SGI_FRAME + 0x080, 1U << SELF_SGI);         /* IGROUPR0 */
    w32(GICR + SGI_FRAME + 0x100, 1U << SELF_SGI);         /* ISENABLER0 */
    w32(GICD + 0x104, (1U << (INJ_INTID - 32U)) |
                      (1U << (INJ_INTID_B - 32U)) |
                      (1U << (INJ_INTID_C - 32U)) |
                      (1U << (CPU1_INTID - 32U)) |
                      (1U << (MOVED_INTID - 32U)) |
                      (1U << (PT_VIRT - 32U)) |
                      (1U << (LVL_INTID - 32U)));          /* ISENABLER1 */
    WRITE(icc_sgi1r_el1, ((u64)SELF_SGI << 24) | 1U);      /* to vCPU0 = self */
    __asm__ volatile("isb; msr daifclr, #2" ::: "memory");

    for (u64 spin = 0;
         spin < 2000000000UL && (got < 3 || sgis < 1 || got1 != 3U) && bad == 0;
         spin++)
        __asm__ volatile("" ::: "memory");
    if (bad != 0)
        irqinj_fail("FAIL unexpected intid");
    if (got < 3 || sgis < 1 || got1 != 3U) {
        puts("IRQINJ VM1 got=");
        decimal(got);
        puts(" sgi=");
        decimal(sgis);
        puts(" cpu1=");
        decimal(got1);
        puts(" bad=");
        decimal(bad);
        puts("\n");
        irqinj_fail("FAIL no irq after enable");
    }
    puts("IRQINJ VM1 irq 40/41/42 count=");
    decimal(got);
    puts(" sgi1=");
    decimal(sgis);
    puts("\n");
    puts("IRQINJ VM1 cpu1 irq 43/44 mask=");
    decimal(got1);
    puts("\n");

    /* an edge would arrive once; a level line held high keeps
     * coming back after each EOI. Once VM0 drops it, no more for 200 ms. */
    while (lvl_n < 3U) { }
    marker("level resampled");
    for (u32 n = lvl_n;; n = lvl_n) {
        delay_ms(200);
        if (lvl_n == n)
            break;
    }
    if (sgis != 2U)                    /* the first one, and pt_dir_refill's */
        irqinj_fail("FAIL pt DIR sgi lost");
    marker("level quiet");

    /* the storm: line 45 to vCPU1, to vCPU0, ... until the runner's 'x'
     * (polled every 64 moves: the console is trapped too). */
    storm_on = 1;
    u32 moves = 0;

    do {
        w64(GICD + 0x6000U + PT_VIRT * 8U, (moves & 1U) == 0U ? 1U : 0U);
        moves++;
    } while ((moves & 63U) != 0U || (r32(UART + 0x18) & RXFE) != 0U);
    (void)r32(UART);
    delay_ms(100);                     /* a last one in flight lands */
    puts("IRQINJ VM1 storm got=");
    decimal(storm_n[0] + storm_n[1]);
    puts(" cpu0=");
    decimal(storm_n[0]);
    puts(" cpu1=");
    decimal(storm_n[1]);
    puts(" moves=");
    decimal(moves);
    puts("\n");

    /* the line changes owner under this VM's copy (VM0's wd_run): held
     * on vCPU1, which acts on it from its handler (wd_hold) at VM0's
     * WD_SIG to vCPU0; for ICPENDR never taken, on vCPU0 (wd_icpendr). */
    storm_on = 0;
    w32(GICD + 0x084U, r32(GICD + 0x084U) | (1U << (WD_SIG - 32U)));   /* IGROUPR1 */
    w32(GICD + 0x104U, 1U << (WD_SIG - 32U));                          /* ISENABLER1 */
    for (u32 c = 0; c < WD_N; c++) {
        u32 hold = c == WD_ICPENDR ? 0U : 1U;

        wd_sig = 0;
        wd_held = 0;
        wd_ended = 0;
        wd_left = 0;
        wd_again = 0;
        w64(GICD + 0x6000U + PT_VIRT * 8U, hold);
        w64(GICD + 0x6000U + WD_SIG * 8U, hold ^ 1U);
        __asm__ volatile("dsb sy" ::: "memory");
        wd_case = c;
        if (c == WD_ICPENDR)
            wd_icpendr();
        else
            wd_say("ready", c);
        wd_wait(2U);
        /* still case c until vCPU1 has seen the second signal and ended
         * its copy, and taken and ended any its ISPENDR left: a copy left
         * over would be the next case's held one */
        if (c != WD_ICPENDR && c != WD_CPU_OFF)
            while (wd_ended != c + 1U || wd_again < wd_left) { }
    }
    wd_case = WD_N;
    puts("IRQINJ VM1 wd done\n");
#endif
    idle();
}

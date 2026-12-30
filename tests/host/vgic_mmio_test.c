/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtual distributor and redistributors (vgic_v3_mmio.c) under
 * random guest accesses, built with ASan and UBSan: whatever a guest
 * writes, the model must not index past its own arrays (an overrun by one
 * element through a pointer, inside struct vm, is not seen), and what it hands
 * the physical GIC, the scheduler and the rest of the vGIC must name an
 * INTID, a vCPU and a pCPU that exist. The rest of the vGIC is stubbed;
 * each stub checks its arguments. */
#include <stdio.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <board.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "vgic_its.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include "host_test.h"

int tests_run, tests_failed;

struct vm vm[NR_VMS];
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];

static mmio_handler_t gicd, gicr;
static u32 bad, calls;
static u64 seed = 0x2545F4914F6CDD1DULL;

static u64 rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static bool vcpu_ok(const struct vcpu *v)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            if (v == &vm[i].vcpu[j])
                return true;
    return false;
}

static void check(bool ok)
{
    __atomic_fetch_add(&calls, 1U, __ATOMIC_RELAXED);    /* also from the race threads */
    if (!ok)
        __atomic_fetch_add(&bad, 1U, __ATOMIC_RELAXED);
}

int printk(const char *fmt, ...) { (void)fmt; return 0; }

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)len; (void)ctx;
    if (base == BOARD_GIC_DIST_BASE)
        gicd = h;
    else if (base == BOARD_GIC_RDIST_BASE)
        gicr = h;
    return 0;
}

static u32 kicks, wakes;

void gic_kick_pcpu(u32 cpu) { kicks++; check(cpu < (u32)NR_CPUS); }
void gic_ppi_set_enable(u32 cpu, u32 intid, bool enable)
{
    (void)enable;
    check(cpu < (u32)NR_CPUS && intid >= 16U && intid < 32U);
}
/* SPI 72 changing owner under a guest's write (owner_races): the write's
 * first physical action on it, and its deactivate (`stall_act`), stall
 * until the line is VM0's or 50 ms passed; any action on it once VM0's is
 * a stray. Or a bind of SPI 73 (owner_hold) holds pt_lock as the write
 * starts, until `release` or `hold_ms` passed, and moves SPI 72 to VM0
 * inside if `hold_move`. While `watch`, VM1 has a pending copy of SPI 40
 * to discard (vgic_spi_clear). */
static bool watch, stall, stall_act, hold_bind, hold_move;
static u32 stalled, rebound, stray, held, hold_done, release, actives;
static long hold_ms;
static bool more(u32 r, u32 rounds, const struct timespec *t0, long ms);

static void owner_check(u32 intid, bool active)
{
    struct timespec t0;

    if (intid != 72U || !__atomic_load_n(&watch, __ATOMIC_ACQUIRE))
        return;
    if (active)
        __atomic_fetch_add(&actives, 1U, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&stall, false, __ATOMIC_ACQ_REL) ||
        (active && __atomic_exchange_n(&stall_act, false, __ATOMIC_ACQ_REL))) {
        __atomic_store_n(&stalled, 1U, __ATOMIC_RELEASE);
        (void)timespec_get(&t0, TIME_UTC);
        while (__atomic_load_n(&rebound, __ATOMIC_ACQUIRE) == 0U && more(1U, 1U, &t0, 50))
            thrd_yield();
    }
    if (vgicd_spi_phys(&vm[0], 42U) == 72U)
        __atomic_fetch_add(&stray, 1U, __ATOMIC_RELAXED);
}
/* in a bind's pt_lock section: SPI 72 leaves VM1's SPI 40 for VM0's 42,
 * as a release and a bind would that took the lock in between a write's
 * binding read and its own lock */
static void owner_hold(u32 intid)
{
    struct timespec t0;

    if (intid != 73U || !__atomic_exchange_n(&hold_bind, false, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&held, 1U, __ATOMIC_RELEASE);
    (void)timespec_get(&t0, TIME_UTC);
    while (__atomic_load_n(&release, __ATOMIC_ACQUIRE) == 0U && more(1U, 1U, &t0, hold_ms))
        thrd_yield();
    if (hold_move) {
        __atomic_store_n(&vm[1].arch.vgicd.pt_phys[40U - 32U], 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&vm[0].arch.vgicd.pt_phys[42U - 32U], 72U, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&hold_done, 1U, __ATOMIC_RELEASE);
}
void gic_spi_clear_active(u32 intid) { check(intid >= 32U && intid < 1020U); owner_check(intid, true); }
void gic_spi_clear_pending(u32 intid) { check(intid >= 32U && intid < 1020U); owner_check(intid, false); }
void gic_spi_set_pending(u32 intid) { check(intid >= 32U && intid < 1020U); owner_check(intid, false); }
/* the physical SPIs' enable and route, as the GIC holds them, and the
 * steps in order (D disable, R route, E enable, C config) while `logging` */
static u8 hw_en[1020], hw_route[1020];
static char hw_log[16];
static u32 hw_n;
static bool logging, quiet;

/* in the race threads: each holds its step a while, so the other side's
 * steps land inside it */
static void hold(u32 n)
{
    if (__atomic_load_n(&quiet, __ATOMIC_RELAXED))
        for (volatile u32 i = 0; i < n; i++)
            ;
}

static void hw_step(char c)
{
    if (logging && hw_n < sizeof(hw_log) - 1U)
        hw_log[hw_n++] = c;
}

void gic_spi_disable(u32 intid)
{
    check(intid >= 32U && intid < 1020U);
    __atomic_store_n(&hw_en[intid % 1020U], 0U, __ATOMIC_SEQ_CST);
    hw_step('D');
}
/* never an enabled SPI's: GIC-600 erratum 1494863 */
void gic_spi_route(u32 intid, u32 pcpu)
{
    check(intid >= 32U && intid < 1020U && pcpu < (u32)NR_CPUS &&
          __atomic_load_n(&hw_en[intid % 1020U], __ATOMIC_SEQ_CST) == 0U);
    __atomic_store_n(&hw_route[intid % 1020U], (u8)pcpu, __ATOMIC_SEQ_CST);
    hold(300U);
    hw_step('R');
}
/* configured, routed to `pcpu` and enabled */
void gic_spi_config(u32 intid, bool level, u32 pcpu)
{
    (void)level;
    check(intid >= 32U && intid < 1020U && pcpu < (u32)NR_CPUS);
    __atomic_store_n(&hw_route[intid % 1020U], (u8)pcpu, __ATOMIC_SEQ_CST);
    __atomic_store_n(&hw_en[intid % 1020U], 1U, __ATOMIC_SEQ_CST);
    hold(1000U);    /* long enough for a reroute to queue behind a bind */
    owner_hold(intid);
    hw_step('C');
}
void gic_spi_enable(u32 intid)
{
    check(intid >= 32U && intid < 1020U);
    __atomic_store_n(&hw_en[intid % 1020U], 1U, __ATOMIC_SEQ_CST);
    hw_step('E');
}
void sched_wake(struct vcpu *v) { wakes++; check(vcpu_ok(v)); }
void vgic_activate(u32 base, u32 mask) { (void)mask; check(base < 1024U && (base % 32U) == 0U); }
void vgic_vtimer_set_pending(struct vcpu *v, bool pending) { (void)v; (void)pending; }
/* [0] unmasks (ISENABLER0 bit 27), [1] masks (ICENABLER0 bit 27): a mask
 * only for the writer's own frame, on its own pCPU -- the frame's pCPU may
 * run another VM's vCPU */
static u32 vt_masks[2];
void vgic_vtimer_mask(struct vcpu *v, u32 pcpu, bool mask)
{
    check(vcpu_ok(v) && pcpu < (u32)NR_CPUS &&
          (!mask || (v == current_vcpu() && pcpu == current_vcpu_id())));
    vt_masks[mask ? 1 : 0]++;
}
void vgic_cntp_enable(struct vcpu *v) { check(vcpu_ok(v)); }
static u32 vt_deact;
void vgic_vtimer_clear_active(struct vcpu *v) { vt_deact++; check(v == current_vcpu()); }
/* it writes this pCPU's live list registers: only ever the current vCPU */
void vgic_flush(struct vcpu *v) { check(v == current_vcpu()); }
void vgic_inject_spi(struct vcpu *t, u32 intid) { check(vcpu_ok(t) && intid >= 32U && intid < 1020U); }
bool vgic_spi_follow(struct vm *m, u32 id)
{
    check(m >= &vm[0] && m < &vm[NR_VMS] && id >= 32U && id < 1020U &&
          __atomic_load_n(&m->arch.vgic_lock.next, __ATOMIC_RELAXED) !=
              __atomic_load_n(&m->arch.vgic_lock.owner, __ATOMIC_RELAXED));
    return (rnd() & 1U) != 0U;
}
void vgic_spi_notify(struct vcpu *t) { check(vcpu_ok(t)); }
void vgic_sgi_clear_pending(struct vcpu *v, u32 mask) { (void)mask; check(vcpu_ok(v)); }
void vgic_sgi_putback(struct vcpu *v, u32 bits) { (void)bits; check(vcpu_ok(v)); }
u32 vgic_lr_clr_withdraw(struct vcpu *v, u32 base, u32 mask) { (void)mask; check(vcpu_ok(v) && base == 0U); return 0U; }
bool vgic_spi_any(struct vcpu *v) { check(vcpu_ok(v)); return (rnd() & 1U) != 0U; }
/* any INTID its pending set has bits for: ICPENDR0 clears 0..31, never set */
bool vgic_spi_clear(struct vcpu *v, u32 intid)
{
    check(vcpu_ok(v) && intid < VGIC_SPI_WORDS * 64U);
    if (__atomic_load_n(&watch, __ATOMIC_ACQUIRE))
        return v == &vm[1].vcpu[1] && intid == 40U;
    return !__atomic_load_n(&quiet, __ATOMIC_RELAXED) && (rnd() & 1U) != 0U;
}
u32 vgic_spi_state(struct vm *m, u32 idx, bool active)
{
    (void)active;
    check(m >= &vm[0] && m < &vm[NR_VMS] && idx < 32U);
    return (u32)rnd();
}
u32 vgic_ppi_state(struct vcpu *v, bool active) { (void)active; check(vcpu_ok(v)); return (u32)rnd(); }
void virq_eoi(struct vm *m, u32 virq) { check(m >= &vm[0] && m < &vm[NR_VMS] && virq >= 32U && virq < 1020U); }

/* up to three completed level lines from the SPIs asked about, as the
 * real one reports them (at most one per list register) */
u32 vgic_lr_clear_vcpu(struct vcpu *v, u32 base, u32 mask, bool active, u32 *done, bool *freed,
                       bool *asked)
{
    u32 n = 0U;

    (void)active;
    check(vcpu_ok(v) && base < 1024U && (base % 32U) == 0U);
    if ((rnd() & 7U) == 0U) {          /* running on another pCPU: asked */
        *asked = true;
        return 0U;
    }
    for (u32 b = 0; b < 32U && n < 3U; b++)
        if ((mask & (1U << b)) != 0U && base + b >= 32U && base + b < 1020U && (rnd() & 3U) == 0U)
            done[n++] = base + b;
    *freed = n != 0U;
    return n;
}

bool vits_present(const struct vm *m) { return m == &vm[1]; }
void vits_mmio_init(void) { }
void vits_vm_init(struct vm *m) { (void)m; }
static u64 propbaser;
u64 vits_propbaser(struct vm *m) { (void)m; return propbaser; }
void vits_set_propbaser(struct vm *m, u64 val) { (void)m; propbaser = val; }
void vits_lpis_enabled(struct vm *m) { check(m == &vm[1]); }

static u64 access(mmio_handler_t h, u64 off, u8 size, bool write, u64 data)
{
    struct mmio_access a = { .offset = off, .size = size, .is_write = write, .data = data };

    TEST_ASSERT(h(&a, NULL) == 0);
    return a.data;
}

/* a GICD offset: one in two in the registers' first 4 KB, one in four
 * in IROUTER, else anywhere in the 64 KB */
static u64 gicd_off(u64 o, u8 size)
{
    u64 off = ((o & 1U) != 0U) ? ((o >> 8) % 0x1000U) :
              ((o & 2U) != 0U) ? (0x6100U + (o >> 8) % (988U * 8U)) : ((o >> 8) % VGICD_SIZE);

    return off & ~(u64)(size - 1U);
}

/* a GICR offset: a frame (one in eight from all NR_CPUS frames, so some
 * past the VM's vCPUs), then one in two among the RD or SGI page's
 * registers, else anywhere in the frame */
static u64 gicr_off(u64 o, u8 size)
{
    u64 frames = ((o & 7U) != 0U) ? VCPUS_PER_VM : (VGICR_SIZE / VGICR_STRIDE);
    u64 page = (((o >> 8) & 1U) != 0U) ? VGICR_SGI_OFFSET : 0U;
    /* the registers: the RD page's first 0x80 bytes, the SGI page's first 0xC10 */
    u64 regs = (page != 0U) ? 0xC10U : 0x80U;
    u64 in = ((o & 8U) != 0U) ? (page + (o >> 12) % regs) : ((o >> 12) % VGICR_STRIDE);
    u64 frame = (o >> 4) % frames;

    return (frame * VGICR_STRIDE + in) & ~(u64)(size - 1U);
}

/* SPI 40 of VM1 behind physical SPI 72: its IROUTER, 64-bit */
#define PT_ROUTER (0x6100U + 8U * 8U)

/*
 * GICR_PROPBASER / GICR_PENDBASER attributes read back as EL2 reaches the
 * tables (Normal Write-Back, Inner Shareable): Shareability Inner
 * Shareable and OuterCache "same as inner" whatever was written;
 * InnerCache Device-nGnRnE or Non-cacheable reads RaWaWb, a cacheable
 * value as written. Sanitised where the registers are written, here;
 * vits_set_propbaser keeps what it is given.
 */
#define RATTR_IN  7
#define RATTR_OUT 56
#define RATTR_SH  10
#define RATTR     (7ULL << RATTR_IN | 7ULL << RATTR_OUT | 3ULL << RATTR_SH)

static u64 rattr_want(u64 v)
{
    u64 in = v >> RATTR_IN & 7ULL;

    return (v & ~RATTR) | (in < 2ULL ? 7ULL : in) << RATTR_IN | 1ULL << RATTR_SH;
}

/* every attribute value on top of `base`, whole and by halves, at the
 * RD-page offset `off` of the current vCPU's frame (`frame`); `wo` reads
 * as 0 (PENDBASER PTZ) */
static void rattr_reg(u64 frame, u64 off, u64 base, u64 wo)
{
    u32 bad64 = 0, bad32 = 0, badhalf = 0;
    u64 o = frame * VGICR_STRIDE + off;

    for (u64 a = 0; a < 256; a++) {
        u64 v = (base & ~RATTR) | (a & 7) << RATTR_IN | (a >> 3 & 7) << RATTR_OUT |
                (a >> 6) << RATTR_SH;
        u64 want = rattr_want(v & ~wo);

        (void)access(gicr, o, 8, true, v);
        bad64 += access(gicr, o, 8, false, 0) != want;
        (void)access(gicr, o, 4, true, (u32)v);
        (void)access(gicr, o + 4, 4, true, (u32)(v >> 32));
        bad32 += access(gicr, o, 8, false, 0) != want ||
                 access(gicr, o, 4, false, 0) != (u32)want ||
                 access(gicr, o + 4, 4, false, 0) != (u32)(want >> 32);
        (void)access(gicr, o, 8, true, base);
        (void)access(gicr, o + 4, 4, true, (u32)(v >> 32));
        badhalf += access(gicr, o, 8, false, 0) !=
                   rattr_want(((rattr_want(base & ~wo) & 0xFFFFFFFFULL) | (v & ~0xFFFFFFFFULL)) & ~wo);
    }
    if (bad64 + bad32 + badhalf != 0)
        printf("  attributes of GICR 0x%llx: %u / %u / %u of 256 wrong (64-bit, halves, one half)\n",
               (unsigned long long)off, bad64, bad32, badhalf);
    TEST_ASSERT(bad64 == 0 && bad32 == 0 && badhalf == 0);
}

static void test_lpi_table_attrs(void)
{
    const u64 prop = 0x40030000ULL, pend = 0x40050000ULL;

    /* reset: the fixed fields already read so (PROPBASER's: vits_test) */
    TEST_ASSERT(access(gicr, VGICR_STRIDE + VGICR_PENDBASER, 8, false, 0) == rattr_want(0));
    /* address and IDbits untouched; PTZ write-only */
    rattr_reg(1, VGICR_PROPBASER, prop | 15, 0);
    rattr_reg(1, VGICR_PENDBASER, pend | 1ULL << 62, 1ULL << 62);
    /* the value Linux (its_cpu_init_lpis) and U-Boot write reads back as written */
    (void)access(gicr, VGICR_STRIDE + VGICR_PROPBASER, 8, true, prop | 7ULL << 7 | 1ULL << 10 | 15);
    TEST_ASSERT(access(gicr, VGICR_STRIDE + VGICR_PROPBASER, 8, false, 0) ==
                (prop | 7ULL << 7 | 1ULL << 10 | 15));
    TEST_ASSERT(propbaser == (prop | 7ULL << 7 | 1ULL << 10 | 15));   /* what the vITS reads */
    (void)access(gicr, VGICR_STRIDE + VGICR_PENDBASER, 8, true, pend | 7ULL << 7 | 1ULL << 10);
    TEST_ASSERT(access(gicr, VGICR_STRIDE + VGICR_PENDBASER, 8, false, 0) ==
                (pend | 7ULL << 7 | 1ULL << 10));
    propbaser = 0;
    vm[1].arch.vgicr[1].pendbaser = 0;
}

static u32 go, arrived;         /* the rerouter's round, and whether it did it */

/* SPI 40 to vCPU `to`, as the vCPU running on this thread */
static void reroute_once(u64 to)
{
    struct mmio_access a = { .offset = PT_ROUTER, .size = 8, .is_write = true, .data = to };

    check(gicd(&a, NULL) == 0);         /* not access(): its count is one thread's */
}

/* *p's value once it is no longer `v`: a short spin, so the two sides of
 * a round start together on many CPUs, then a yield, so the other side
 * runs on one or two */
static u32 wait_change(const u32 *p, u32 v)
{
    u32 g;

    for (u32 k = 0; (g = __atomic_load_n(p, __ATOMIC_ACQUIRE)) == v; k++)
        if (k >= 256U)
            thrd_yield();
    return g;
}

/* one IROUTER write per round `go` names, to vCPU round & 1: the other
 * vCPU each round; ~0 stops. */
static int rerouter(void *arg)
{
    u32 seen = 0U;

    (void)arg;
    for (;;) {
        u32 g = wait_change(&go, seen);

        if (g == ~0U)
            return 0;
        reroute_once(g & 1U);
        seen = g;
        __atomic_store_n(&arrived, g, __ATOMIC_RELEASE);
    }
}

/* round r: the rerouter writes while this thread binds (r odd) or
 * unbinds, or, if !bind, reroutes too, to the other vCPU; started a
 * little later each round. Then waits for the rerouter. */
static void round_go(u32 r, bool bind)
{
    __atomic_store_n(&go, r, __ATOMIC_RELEASE);
    for (volatile u32 i = 0; i < (r >> 1) % 128U; i++)
        ;
    if (!bind)
        reroute_once((r & 1U) ^ 1U);
    else if ((r & 1U) != 0U)
        vgicd_spi_bind(&vm[1], 40U, 72U, true);
    else
        vgicd_spi_unbind(&vm[1], 40U, 72U);
    (void)wait_change(&arrived, r - 1U);
}

static bool line_held(void)
{
    return (__atomic_load_n(&vm[1].arch.vgicd.pt_held[0], __ATOMIC_SEQ_CST) & (1ULL << 40)) != 0ULL;
}

/* the line enabled, or held till its vCPU is current, and routed as the
 * register says; or released, off and not held */
static bool line_ok(bool bound)
{
    bool en = __atomic_load_n(&hw_en[72], __ATOMIC_SEQ_CST) != 0U;

    if (!bound)
        return !en && !line_held();
    return en != line_held() &&
           __atomic_load_n(&hw_route[72], __ATOMIC_SEQ_CST) ==
           cfg[1].vcpu_pcpu[vgicd_spi_target(&vm[1], 40U)];
}

/* `rounds` more, unless `ms` have passed since *t0 (a loaded host or
 * a CPU or two: fewer rounds, fewer races caught, never a hang) */
static bool more(u32 r, u32 rounds, const struct timespec *t0, long ms)
{
    struct timespec t;

    (void)timespec_get(&t, TIME_UTC);
    return r <= rounds && (t.tv_sec - t0->tv_sec) * 1000000000L + (t.tv_nsec - t0->tv_nsec) <
                          ms * 1000000L;
}

/* A reroute against the real bind and unbind, each round both at once:
 * a released line stays disabled, a bound one ends enabled or held and
 * routed as the register says (bind does not use a route the reroute changed).
 * Then two vCPUs rerouting at once (this thread the second): the same.
 * Two threads only. */
static void reroute_races(void)
{
    thrd_t a;
    struct timespec t0;
    u32 wrong = 0U, r = 1U, n1, n2;

    __atomic_store_n(&quiet, true, __ATOMIC_RELAXED);
    TEST_ASSERT(thrd_create(&a, rerouter, NULL) == thrd_success);
    (void)timespec_get(&t0, TIME_UTC);
    for (; more(r, 1000000U, &t0, 1500); r++) {
        round_go(r, true);
        wrong += line_ok((r & 1U) != 0U) ? 0U : 1U;
    }
    n1 = r - 1U;
    vgicd_spi_bind(&vm[1], 40U, 72U, true);
    (void)timespec_get(&t0, TIME_UTC);
    for (; more(r - n1, 200000U, &t0, 500); r++) {
        round_go(r, false);
        wrong += line_ok(true) ? 0U : 1U;
    }
    n2 = r - 1U - n1;
    __atomic_store_n(&go, ~0U, __ATOMIC_RELEASE);
    TEST_ASSERT(thrd_join(a, NULL) == thrd_success);
    TEST_ASSERT(wrong == 0U);
    __atomic_store_n(&quiet, false, __ATOMIC_RELAXED);
    printf("vgic_mmio races: %u bind/unbind rounds, %u two-vCPU rounds\n", n1, n2);
}

/* once the guest's write stalls: SPI 72 leaves VM1's SPI 40 for VM0's 42 */
static int rebinder(void *arg)
{
    (void)arg;
    (void)wait_change(&stalled, 0U);
    vgicd_spi_unbind(&vm[1], 40U, 72U);
    vgicd_spi_bind(&vm[0], 42U, 72U, true);
    __atomic_store_n(&rebound, 1U, __ATOMIC_RELEASE);
    return 0;
}

/* VM0's SPI 43 bound to 73, holding pt_lock a while (owner_hold) */
static int holder(void *arg)
{
    (void)arg;
    vgicd_spi_bind(&vm[0], 43U, 73U, true);
    return 0;
}

/* A guest's ICPENDR and ISPENDR on its passthrough SPI 40 while the line
 * is released and bound to another VM: the physical action reaches VM1's
 * line or none, never VM0's (it would pend VM0 a stray interrupt, drop
 * one VM0 has pending, or deactivate one VM0 is handling). Two threads,
 * one hand-off each, at most 50 ms. Twice: the line moved while the write
 * acts, then while the write waits for pt_lock (its binding read must be
 * under the lock). */
static void owner_races(void)
{
    static const u64 offs[] = { VGICD_ICPENDR_BASE + 4U, VGICD_ISPENDR_BASE + 4U };

    host_this_percpu = &percpu[3];
    percpu[3].cur_vcpu = &vm[1].vcpu[1];
    for (u32 n = 0; n < 2U * sizeof(offs) / sizeof(offs[0]); n++) {
        u32 i = n % 2U;
        bool wait = n >= 2U;            /* the line moves before the write's lock */
        thrd_t a;

        __atomic_store_n(&stalled, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&rebound, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&held, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&stray, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&actives, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&release, 0U, __ATOMIC_RELAXED);
        hold_ms = 50;
        hold_move = true;
        __atomic_store_n(&stall, !wait, __ATOMIC_RELAXED);
        __atomic_store_n(&stall_act, !wait && i == 0U, __ATOMIC_RELAXED);    /* the deactivate too */
        __atomic_store_n(&hold_bind, wait, __ATOMIC_RELAXED);
        __atomic_store_n(&watch, true, __ATOMIC_RELEASE);
        TEST_ASSERT(vgicd_spi_phys(&vm[1], 40U) == 72U);
        TEST_ASSERT(thrd_create(&a, wait ? holder : rebinder, NULL) == thrd_success);
        if (wait)
            (void)wait_change(&held, 0U);
        (void)access(gicd, offs[i], 4, true, 1U << (40U - 32U));
        if (!wait)
            TEST_ASSERT(__atomic_load_n(&stalled, __ATOMIC_ACQUIRE) == 1U);   /* the stub was reached */
        if (!wait && i == 0U)
            TEST_ASSERT(__atomic_load_n(&actives, __ATOMIC_RELAXED) != 0U);   /* VM1's copy deactivated */
        __atomic_store_n(&stalled, 1U, __ATOMIC_RELEASE);                 /* never a hung join */
        TEST_ASSERT(thrd_join(a, NULL) == thrd_success);
        __atomic_store_n(&watch, false, __ATOMIC_RELEASE);
        if (stray != 0U)
            printf("vgic_mmio: %s acted on SPI 72 after VM0 took it%s (%u times)\n",
                   i == 0U ? "ICPENDR" : "ISPENDR", wait ? ", read before" : "", stray);
        TEST_ASSERT(stray == 0U && vgicd_spi_phys(&vm[0], 42U) == 72U);
        vgicd_spi_unbind(&vm[0], 42U, 72U);
        vgicd_spi_bind(&vm[1], 40U, 72U, true);
        if (wait)
            vgicd_spi_unbind(&vm[0], 43U, 73U);
    }
    /* A write to an unbound SPI, or to word 0 (SGIs and PPIs), takes no
     * pt_lock: it ends while a bind holds the lock (up to 2 s), so a VM's
     * own SPIs never wait for another VM's bind or reroute. */
    static const u64 soft[] = { VGICD_ICPENDR_BASE, VGICD_ICPENDR_BASE + 4U, VGICD_ISPENDR_BASE + 4U };
    for (u32 k = 0; k < sizeof(soft) / sizeof(soft[0]); k++) {
        thrd_t a;
        u32 done;

        __atomic_store_n(&held, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&hold_done, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&release, 0U, __ATOMIC_RELAXED);
        hold_ms = 2000;
        hold_move = false;
        __atomic_store_n(&hold_bind, true, __ATOMIC_RELEASE);
        TEST_ASSERT(vgicd_spi_phys(&vm[1], 41U) == 0U);
        TEST_ASSERT(thrd_create(&a, holder, NULL) == thrd_success);
        (void)wait_change(&held, 0U);
        (void)access(gicd, soft[k], 4, true, k == 0U ? 1U << 5 : 1U << (41U - 32U));
        done = __atomic_load_n(&hold_done, __ATOMIC_ACQUIRE);
        __atomic_store_n(&release, 1U, __ATOMIC_RELEASE);
        TEST_ASSERT(thrd_join(a, NULL) == thrd_success);
        vgicd_spi_unbind(&vm[0], 43U, 73U);
        if (done != 0U)
            printf("vgic_mmio: %s of %s waited for pt_lock\n", k == 2U ? "ISPENDR" : "ICPENDR",
                   k == 0U ? "word 0" : "an unbound SPI");
        TEST_ASSERT(done == 0U);
    }
}

static u32 hw_acted;
static void hw_act(u32 intid) { hw_acted = intid; }

/* The rule before a flush took all 32 at once; vgicv3_irq_enabled may use what is tested. */
static bool old_enabled(const struct vm *m, u32 vcpu, u32 intid)
{
    const struct vgicv3_redist *r = &m->arch.vgicr[vcpu];
    u32 bit = 1U << (intid % 32U);

    if ((m->arch.vgicd.ctlr & 0x3U) == 0U)
        return false;
    return (r->isenabler0 & bit) != 0U && (r->igroupr0 & bit) != 0U;
}

static void priv_mask(void)
{
    u32 ctlrs = 0, wrong = 0;

    for (u32 n = 0; n < 4000U; n++) {
        u32 m = (u32)(rnd() % (u64)NR_VMS), c = (u32)(rnd() % (u64)VCPUS_PER_VM), old = 0, one = 0;

        vm[m].arch.vgicd.ctlr = (u32)rnd();
        vm[m].arch.vgicr[c].isenabler0 = (u32)rnd();
        vm[m].arch.vgicr[c].igroupr0 = (u32)rnd();
        ctlrs |= 1U << (vm[m].arch.vgicd.ctlr & 3U);
        for (u32 i = 0; i < 32U; i++) {
            old |= (u32)old_enabled(&vm[m], c, i) << i;
            one |= (u32)vgicv3_irq_enabled(m, c, i) << i;
        }
        wrong += (vgicv3_priv_enabled(&vm[m], c) != old || one != old) ? 1U : 0U;
    }
    TEST_ASSERT(wrong == 0U && ctlrs == 0xFU);    /* EnableGrp0, 1: all four */
}

int main(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &cfg[i];
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            vm[i].vcpu[j] = (struct vcpu){ .owner = &vm[i], .vcpu_idx = j };
        vgic_vm_init(&vm[i]);
    }
    for (u32 c = 0; c < (u32)NR_CPUS; c++)
        percpu[c].cpu_id = c;
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            vm[i].vcpu[j].state = VCPU_RUNNING;
    vgicv3_mmio_init();
    TEST_ASSERT(gicd != NULL && gicr != NULL);

    /* the handlers act on the current vCPU's VM: VM1's vCPU1 on pCPU3 */
    host_this_percpu = &percpu[3];
    percpu[3].cur_vcpu = &vm[1].vcpu[1];
    TEST_ASSERT((access(gicd, 0x0, 4, false, 0) & 0x50U) == 0x50U);        /* ARE, DS */
    access(gicd, 0x6100U + 8U * 3U, 8, true, 1U);                          /* SPI 35 -> vCPU1 */
    TEST_ASSERT(vgicd_spi_target(&vm[1], 35U) == 1U && vgicd_spi_target(&vm[0], 35U) == 0U);
    TEST_ASSERT((access(gicr, VGICR_STRIDE + 0x8U, 8, false, 0) >> 32) == 1U);   /* TYPER Aff0 */
    TEST_ASSERT(access(gicr, 2U * VGICR_STRIDE + 0x8U, 8, false, 0) == 0U);      /* no frame 2 */
    TEST_ASSERT((access(gicr, VGICR_STRIDE + 0x8U, 8, false, 0) & 0x10U) != 0U); /* Last */
    test_lpi_table_attrs();

    /* a 1-vCPU VM: one redistributor, the Last; no route to slot 1 */
    static const struct vm_config one = { .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 1 };
    vm[1].config = &one;
    percpu[3].cur_vcpu = &vm[1].vcpu[0];
    TEST_ASSERT((access(gicr, 0x8U, 8, false, 0) & 0x10U) != 0U);
    TEST_ASSERT(access(gicr, VGICR_STRIDE + 0x8U, 8, false, 0) == 0U);
    access(gicd, 0x6100U + 8U * 3U, 8, true, 1U);
    TEST_ASSERT(vgicd_spi_target(&vm[1], 35U) == 0U);
    vm[1].config = &cfg[1];
    percpu[3].cur_vcpu = &vm[1].vcpu[1];

    /* passthrough SPIs, so the physical side is reached too */
    vgicd_spi_bind(&vm[1], 40U, 72U, true);
    vgicd_spi_bind(&vm[0], 41U, 73U, false);
    TEST_ASSERT(hw_en[72] == 1U && hw_route[72] == 2U && hw_en[73] == 1U && hw_route[73] == 0U);
    /* a changed route: disabled around the IROUTER write, which follows
     * the target to its pCPU, and held if that vCPU (vCPU0) is not current
     * there; an unchanged one touches nothing, nor does one of a released
     * line */
    logging = true;
    static const struct { u64 off; u8 size; u64 val; const char *steps; u8 pcpu, en; } rt[] = {
        { PT_ROUTER, 8, 1U, "DRE", 3U, 1U },
        { PT_ROUTER, 8, 1U, "", 3U, 1U },
        { PT_ROUTER + 4U, 4, 0U, "", 3U, 1U },    /* the high half, Aff3: still vCPU1 */
        { PT_ROUTER, 4, 0U, "DR", 2U, 0U },
        { PT_ROUTER, 4, 0x80000000U, "", 2U, 0U }, /* IRM=1: vCPU0 */
    };
    for (u32 i = 0; i < sizeof(rt) / sizeof(rt[0]); i++) {
        hw_n = 0U;
        (void)access(gicd, rt[i].off, rt[i].size, true, rt[i].val);
        hw_log[hw_n] = '\0';
        TEST_ASSERT(strcmp(hw_log, rt[i].steps) == 0 && hw_route[72] == rt[i].pcpu &&
                    hw_en[72] == rt[i].en && line_held() == (rt[i].en == 0U));
    }
    hw_n = 0U;
    vgicd_spi_unbind(&vm[1], 40U, 72U);
    (void)access(gicd, PT_ROUTER, 8, true, 1U);
    TEST_ASSERT(hw_n == 1U && hw_log[0] == 'D' && hw_en[72] == 0U);
    /* bound again: routed as the register says now */
    hw_n = 0U;
    vgicd_spi_bind(&vm[1], 40U, 72U, true);
    TEST_ASSERT(hw_n == 1U && hw_log[0] == 'C' && hw_route[72] == 3U && hw_en[72] == 1U);
    logging = false;
    /* a HW list register's physical action, only while the binding is
     * still that line (it may be a copy from before a release) */
    hw_acted = 0U;
    TEST_ASSERT(vgicd_spi_hw(&vm[1], 40U, 72U, hw_act) && hw_acted == 72U);
    hw_acted = 0U;
    TEST_ASSERT(!vgicd_spi_hw(&vm[0], 40U, 72U, hw_act));     /* another VM's */
    TEST_ASSERT(!vgicd_spi_hw(&vm[1], 40U, 73U, hw_act));     /* another line */
    TEST_ASSERT(!vgicd_spi_hw(&vm[1], 1020U, 72U, hw_act) && !vgicd_spi_hw(&vm[1], 31U, 72U, hw_act));
    vgicd_spi_unbind(&vm[1], 40U, 72U);
    TEST_ASSERT(!vgicd_spi_hw(&vm[1], 40U, 72U, hw_act) && hw_acted == 0U);
    vgicd_spi_bind(&vm[1], 40U, 72U, true);
    reroute_races();
    owner_races();
    for (u32 i = 0; i < 400000U; i++) {
        u64 r = rnd(), v = rnd(), o = rnd();
        u8 size = (u8)(1U << ((r >> 14) & 3U));                 /* 1, 2, 4 or 8 bytes */
        u32 c = (u32)(r >> 60) % (u32)NR_CPUS;

        host_this_percpu = &percpu[c];
        percpu[c].cur_vcpu = &vm[c / 2U].vcpu[c % 2U];
        /* some vCPU OFF or BLOCKED, with SGIs waiting: kicks, flushes, wakes */
        if ((r & 0xF0000U) == 0U) {
            struct vcpu *x = &vm[(r >> 20) & 1U].vcpu[(r >> 21) & 1U];

            x->state = (enum vcpu_state)((v >> 56) % (VCPU_BLOCKED_IO + 1U));
            x->arch.sgi_pending = (u32)(v >> 40) & 0xFFFFU;
        }
        /* a value naming a vCPU (IROUTER Aff0, IRM) one GICD write in two:
         * a random 64-bit route names one once in 2^33 */
        if ((r & 0x3000U) != 0U)
            (void)access(gicd, gicd_off(o, size), size, (r & 0x800U) != 0U,
                         ((r & 0x400U) != 0U) ? (v & 0x80000003ULL) : v);
        else
            (void)access(gicr, gicr_off(o, size), size, (r & 0x800U) != 0U, v);
        /* now and then the vtimer bit on the writer's own frame: gicr_off
         * spreads over every frame, so the two bit-27 paths are rare */
        if ((r & 0x3FF0000ULL) == 0x10000ULL)
            (void)access(gicr, (u64)(c % 2U) * VGICR_STRIDE + VGICR_SGI_OFFSET +
                         (((r >> 31) & 1U) != 0U ? VGICR_ICACTIVER0
                          : ((r >> 30) & 1U) != 0U ? VGICR_ICENABLER0 : VGICR_ISENABLER0), 4, true,
                         1ULL << BOARD_VTIMER_IRQ);
        if ((r & 0xFFFFU) == 0U)
            vgic_vm_reset(&vm[c / 2U]);
        /* advisory, any arguments: it bounds them itself */
        (void)vgicv3_irq_enabled((u32)(v >> 40) & 3U, (u32)(v >> 44) & 3U, (u32)(v >> 48) & 0x7FFU);
        if (vgicd_spi_target(&vm[c / 2U], 32U + (u32)(v >> 52) % 988U) >= (u32)VCPUS_PER_VM)
            bad++;
    }
    TEST_ASSERT(bad == 0U && calls > 100000U && kicks > 100U && wakes > 10U);
    TEST_ASSERT(vt_masks[0] != 0U && vt_masks[1] != 0U && vt_deact != 0U);   /* every bit-27 write reached */
    priv_mask();

    printf("vgic_mmio %s (%d assertions, %u checked calls)\n", tests_failed ? "FAIL" : "PASS",
           tests_run, calls);
    return tests_failed != 0;
}

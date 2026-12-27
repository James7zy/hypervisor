/* SPDX-License-Identifier: BSD-3-Clause */
/* The whole virtual GIC (vgic.c, vgic_v3_mmio.c, vgic_sgi.c,
 * vgic_lr_place.c) driven from real threads, one per pCPU, under
 * ThreadSanitizer: two VMs of two vCPUs on two pCPUs, as vgic_fuzz_test
 * lays them out, with its lowest layer -- each pCPU's ICH_* registers and
 * the guest's virtual CPU interface on them -- kept per thread. Each
 * thread is its pCPU: its guest acknowledges, completes and writes its
 * GIC (enables, pends, clears, priorities, routes, both redistributor
 * frames, SGIs), device models raise SPIs of either VM, its vCPUs switch,
 * block, go off and are turned on, and the kicks other pCPUs send it are
 * taken as they come.
 *
 * Checked, per VM and INTID (per vCPU for SGIs), on a clock every event
 * ticks (relaxed: it orders nothing the code under test relies on):
 *   - TSan: no data race in the code under test;
 *   - an interrupt reaches only its own VM (VM m sends only its own
 *     INTIDs), never more often than it was sent;
 *   - one sent only before a clear (ICPENDR, ICPENDR0, the vCPU's CPU_OFF
 *     to its next load) is not delivered after that clear returned and
 *     the vCPU then took a kick or a restore;
 *   - after the threads stop and every vCPU is turned on, enabled and run
 *     dry: one sent after the last clear returned was delivered after it
 *     was sent (one pending bit may merge many sends into one delivery);
 *   - a vINTID sits in at most one valid list register of its pCPU.
 * VGICRACE_OPS: steps per thread; VGICRACE_SEED; VGICRACE_ROUNDS: runs;
 * VGICRACE_TRACE: the events from before the clear a stale delivery broke. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <board.h>
#include <virq.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "vgic_its.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include "host_test.h"
#include <arch/sysreg.h>   /* last: the shim's register file */

int tests_run, tests_failed;

#define NVM   2U
#define NVC   2U
#define NP    2U
#define SPI0  32U    /* VM m's edge SPIs: SPI0 + 16m .. + 15 */
#define NSPI  32U
#define VTR   ((4ULL << 29) | (4ULL << 26) | 3ULL)   /* 5 priority bits, 4 LRs */
#define VMCR_VENG1 (1ULL << 1)
#define VMCR_BOOT  ((0xFFULL << 24) | VMCR_VENG1)
#define LR_ST(lr)  ((u32)((lr) >> 62))
#define LR_ID(lr)  ((u32)((lr) & ICH_LR_VINTID_MASK))
#define LR_PRIO(lr) ((u32)(((lr) >> ICH_LR_PRIO_SHIFT) & 0xFFULL))
#define RLX __ATOMIC_RELAXED

struct vm vm[NR_VMS];
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 1, 0 }, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
_Thread_local struct percpu *host_this_percpu;   /* each thread its pCPU */

/* ---- the hardware: each pCPU's registers, touched by its thread only -- */
static struct { u64 sr[FZ_SR_NR]; u8 ppi_en[32], ppi_act[32], ppi_pend[32]; } pc[NR_CPUS];
static u32 kick;                   /* pCPUs a kick is pending on */
static _Thread_local u32 me;
static _Thread_local u64 rng;

static u64 bad;
static void fail(const char *what, int line)
{
    if (__atomic_fetch_add(&bad, 1, RLX) < 8U)
        printf("FAIL line %d: %s\n", line, what);
}
#define FZ(c) do { if (!(c)) fail(#c, __LINE__); } while (0)

static u32 rnd(u32 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (u32)(rng % n);
}

static void on(u32 p)
{
    me = p;
    host_this_percpu = &percpu[p];
}

static u64 *live(u32 p) { return &pc[p].sr[FZ_SR_ICH_LR0_EL2]; }
static struct vcpu *cur(u32 p) { return __atomic_load_n(&percpu[p].cur_vcpu, __ATOMIC_ACQUIRE); }
static enum vcpu_state st(struct vcpu *v) { return __atomic_load_n(&v->state, __ATOMIC_ACQUIRE); }
static void set_st(struct vcpu *v, enum vcpu_state s) { __atomic_store_n(&v->state, s, __ATOMIC_RELEASE); }
static bool cas_st(struct vcpu *v, enum vcpu_state from, enum vcpu_state to)
{
    return __atomic_compare_exchange_n(&v->state, &from, to, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}

u64 fz_sysreg_read(enum fz_sysreg r) { return r == FZ_SR_ICH_VTR_EL2 ? VTR : pc[me].sr[r]; }
static bool tracing;
static void ev(u32 code, u32 a, u32 b);
static void (*on_lr_write)(void);   /* once, at the next LR write */
void fz_sysreg_write(enum fz_sysreg r, u64 v)
{
    void (*hook)(void) = on_lr_write;

    /* a list register write: its slot, state bits, VM and vCPU; new and old vINTID */
    if (tracing && r >= FZ_SR_ICH_LR0_EL2 && r <= FZ_SR_ICH_LR0_EL2 + 3 && pc[me].sr[r] != v)
        ev(15, (u32)(r - FZ_SR_ICH_LR0_EL2) << 28 | (u32)(v >> 60) << 24 |
               (u32)percpu[me].cur_vcpu->owner->id << 8 | percpu[me].cur_vcpu->vcpu_idx,
           LR_ID(v) | (pc[me].sr[r] != 0U ? LR_ID(pc[me].sr[r]) : 0xFFFFU) << 16);
    if (r != FZ_SR_ICH_VTR_EL2)
        pc[me].sr[r] = v;
    if (hook != NULL && r >= FZ_SR_ICH_LR0_EL2 && r <= FZ_SR_ICH_LR0_EL2 + 3) {
        on_lr_write = NULL;
        hook();
    }
}

/* no line is passed through here */
void gic_spi_config(u32 i, bool level, u32 pcpu) { (void)i; (void)level; (void)pcpu; FZ(0); }
void gic_spi_route(u32 i, u32 pcpu) { (void)i; (void)pcpu; FZ(0); }
void gic_spi_enable(u32 i) { (void)i; FZ(0); }
void gic_spi_disable(u32 i) { (void)i; FZ(0); }
void gic_spi_clear_active(u32 i) { (void)i; FZ(0); }
void gic_spi_set_pending(u32 i) { (void)i; FZ(0); }
void gic_spi_clear_pending(u32 i) { (void)i; FZ(0); }
bool gic_spi_pending(u32 i) { (void)i; FZ(0); return false; }
void gic_priority_drop(u32 i) { (void)i; }
/* a redistributor's PPI registers: any pCPU may write them */
void gic_deactivate(u32 i) { if (i < 32U) __atomic_store_n(&pc[me].ppi_act[i], 0, RLX); }
void gic_ppi_set_enable(u32 cpu, u32 i, bool en)
{
    FZ(cpu < NR_CPUS && i < 32U);      /* a third pCPU in one directed case */
    if (cpu < NR_CPUS && i < 32U)
        __atomic_store_n(&pc[cpu].ppi_en[i], en, RLX);
}
bool gic_ppi_get_active(u32 cpu, u32 i)
{
    FZ(cpu == me && i < 32U);
    return __atomic_load_n(&pc[me].ppi_act[i % 32U], RLX) != 0U;
}
void gic_ppi_set_pending(u32 cpu, u32 i, bool p)
{
    FZ(cpu == me && i < 32U);
    __atomic_store_n(&pc[me].ppi_pend[i % 32U], p, RLX);
}
void gic_ppi_set_active(u32 cpu, u32 i, bool a)
{
    FZ(cpu < NR_CPUS && i < 32U);
    if (cpu < NR_CPUS)
        __atomic_store_n(&pc[cpu].ppi_act[i % 32U], a, RLX);
}
/* an SGI after the sender's dsb: what it wrote before is seen by the
 * handler there */
void gic_kick_pcpu(u32 cpu)
{
    FZ(cpu < NR_CPUS);
    __atomic_fetch_or(&kick, 1U << (cpu % NR_CPUS), __ATOMIC_RELEASE);
}

int printk(const char *fmt, ...) { (void)fmt; return 0; }
void cpu_arch_halt(void) { printf("FAIL: cpu_arch_halt\n"); exit(1); }
void sched_wake(struct vcpu *v)
{
    FZ(v != NULL && v->owner != NULL);
    (void)cas_st(v, VCPU_BLOCKED, VCPU_RUNNABLE);
}
bool vm_arch_pmu(const struct vm *m) { (void)m; return false; }
void virq_eoi(struct vm *m, u32 id) { (void)m; (void)id; FZ(0); }   /* no level line */
bool vits_present(const struct vm *m) { (void)m; return false; }
void vits_mmio_init(void) {}
void vits_vm_init(struct vm *m) { (void)m; }
u64  vits_propbaser(struct vm *m) { (void)m; FZ(0); return 0; }
void vits_set_propbaser(struct vm *m, u64 v) { (void)m; (void)v; FZ(0); }
void vits_lpis_enabled(struct vm *m) { (void)m; FZ(0); }
bool vits_lpi_enabled(struct vm *m, u32 i) { (void)m; (void)i; FZ(0); return false; }
u8   vits_lpi_prio(struct vm *m, u32 i) { (void)m; (void)i; FZ(0); return 0; }
bool vits_lpi_vcpu(struct vm *m, u32 i, u32 *v) { (void)m; (void)i; (void)v; FZ(0); return false; }
bool vits_lpi_off(struct vm *m, u32 i, u32 f, u32 *t) { (void)m; (void)i; (void)f; (void)t; FZ(0); return false; }

static mmio_handler_t gicd, gicr;
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)len; (void)ctx;
    if (base == BOARD_GIC_DIST_BASE)
        gicd = h;
    else if (base == BOARD_GIC_RDIST_BASE)
        gicr = h;
    return 0;
}

/* ---- the accounting ---------------------------------------------------- */
/* clr: the clear that returned last, its end tick << 32 | its start tick */
struct acct { u64 sends, done, last_send, last_send_end, acks, last_ack, clr, rr; };
static struct acct spa[NVM][NSPI], sga[NVM][NVC][16];
static u64 clk;
static u64 tick(void) { return __atomic_add_fetch(&clk, 1, RLX); }
static void amax(u64 *p, u64 v)
{
    u64 o = __atomic_load_n(p, RLX);

    while (o < v && !__atomic_compare_exchange_n(p, &o, v, true, RLX, RLX))
        ;
}
static struct acct *spi_acct(u32 m, u32 id) { return &spa[m][id - SPI0]; }
static bool own_spi(u32 m, u32 id) { return id >= SPI0 + 16U * m && id < SPI0 + 16U * m + 16U; }
static bool own_sgi(u32 m, u32 id) { return id >= 8U * m && id < 8U * m + 8U; }

static void send_begin(struct acct *a)
{
    __atomic_fetch_add(&a->sends, 1, RLX);
    amax(&a->last_send, tick());
}
static void send_end(struct acct *a)
{
    amax(&a->last_send_end, tick());
    __atomic_fetch_add(&a->done, 1, RLX);
}
static void clr_mark(struct acct *a, u64 start) { amax(&a->clr, tick() << 32 | start); }

/* per vCPU, its pCPU's thread only: the last kick or restore taken (every
 * clear asked of its list before then is applied), when it went off */
static u64 seen[NVM][NVC], off_at[NVM][NVC];

/* VGICRACE_TRACE: every event in a ring, the ones from just before the
 * clear a stale delivery broke printed with it (a: VM << 8 | vCPU or
 * frame, b: INTID). Debug only: the ring itself is unsynchronised. */
static struct ev { u64 t; u32 p, code, a, b; } ring[1U << 16];
static u64 ring_n;
static void ev(u32 code, u32 a, u32 b)
{
    if (!tracing)
        return;
    u64 i = __atomic_fetch_add(&ring_n, 1, RLX) % (1U << 16);
    ring[i] = (struct ev){ tick(), me, code, a, b };
}
static void dump(u64 from)
{
    static const char *const nm[] = { "spi-clr", "spi-clr-end", "sgi-clr", "sgi-clr-end", "send",
        "send-end", "ack", "kick", "switch", "off", "on", "load", "block", "restore", "inject",
        "lr-write", "gic-op" };
    u64 n = __atomic_load_n(&ring_n, RLX);

    for (u64 i = n > (1U << 16) ? n - (1U << 16) : 0U; tracing && i < n; i++) {
        struct ev *e = &ring[i % (1U << 16)];

        if (e->t + 150U >= from)
            printf("  %6llu p%u %-11s %x %x\n", (unsigned long long)e->t, e->p, nm[e->code], e->a, e->b);
    }
}
static u64 n_ack, n_kick, n_stale_tol;

/* a delivery of `a` to vCPU (m, c) */
static void delivered(struct acct *a, u32 m, u32 c, u32 id)
{
    u64 t = tick();
    u64 n = __atomic_add_fetch(&a->acks, 1, RLX);
    u64 clr = __atomic_load_n(&a->clr, RLX);
    u64 ce = clr >> 32, cs = clr & 0xFFFFFFFFULL;

    FZ(n <= __atomic_load_n(&a->sends, RLX));        /* never more often than sent */
    if (clr != 0U && ce < seen[m][c]) {
        u64 sends = __atomic_load_n(&a->sends, RLX);
        u64 rr = __atomic_load_n(&a->rr, RLX);
        /* every send finished before the clear began: it took them all.
         * A reroute overlapping the clear may move a copy past it (the
         * documented spurious edge, vgicd post-run). shortcut: only the
         * latest-ending reroute is kept, so an overlapping one followed by
         * a later one is not tolerated; keep every window if that flakes. */
        if (__atomic_load_n(&a->done, RLX) == sends &&
            __atomic_load_n(&a->last_send_end, RLX) < cs &&
            !((rr >> 32) >= cs && (rr & 0xFFFFFFFFULL) <= ce))
        {
            FZ(!"delivered after its clear");   /* a stale copy */
            printf("  vm%u vcpu%u id %u: clr %llu..%llu seen %llu sends %llu/%llu last %llu..%llu at %llu\n",
                   m, c, id, (unsigned long long)cs, (unsigned long long)ce,
                   (unsigned long long)seen[m][c], (unsigned long long)sends,
                   (unsigned long long)a->done, (unsigned long long)a->last_send,
                   (unsigned long long)a->last_send_end, (unsigned long long)t);
            dump(cs);
        }
        else
            __atomic_fetch_add(&n_stale_tol, 1, RLX);
    }
    amax(&a->last_ack, t);
    __atomic_fetch_add(&n_ack, 1, RLX);
}

/* ---- the guest's virtual CPU interface, on pCPU p (EOImode 0) --------- */
static struct guest { u32 act[16], nact; u8 aprio[16]; } g[NVM][NVC];

static bool running(u32 p)
{
    struct vcpu *v = cur(p);

    return v != NULL && st(v) == VCPU_RUNNING &&
           (pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_EN) != 0ULL;
}

static u32 gprio(u32 prio) { return prio >> 3; }

static void ap_set(u32 p, u32 prio, bool set)
{
    u64 *r = &pc[p].sr[FZ_SR_ICH_AP1R0_EL2];

    *r = set ? *r | (1ULL << gprio(prio)) : *r & ~(1ULL << gprio(prio));
}

static bool guest_ack(u32 p)
{
    u64 *lr = live(p);
    int best = -1;

    if (!running(p) || (pc[p].sr[FZ_SR_ICH_VMCR_EL2] & VMCR_VENG1) == 0ULL)
        return false;
    for (u32 j = 0; j < 4U; j++)
        if (LR_ST(lr[j]) == 1U && (lr[j] & ICH_LR_GROUP1) != 0ULL &&
            (best < 0 || LR_PRIO(lr[j]) < LR_PRIO(lr[best])))
            best = (int)j;
    if (best < 0)
        return false;

    struct vcpu *v = cur(p);
    u32 m = v->owner->id, c = v->vcpu_idx;
    struct guest *gs = &g[m][c];
    u32 prio = LR_PRIO(lr[best]), id = LR_ID(lr[best]);

    if (gs->nact >= 16U || prio >= (pc[p].sr[FZ_SR_ICH_VMCR_EL2] >> 24) ||
        (gs->nact != 0U && gprio(prio) >= gprio(gs->aprio[gs->nact - 1U])))
        return false;
    FZ((lr[best] & ICH_LR_HW) == 0ULL);
    lr[best] = (lr[best] & ~(3ULL << 62)) | ICH_LR_STATE_ACTIVE;
    ap_set(p, prio, true);
    gs->act[gs->nact] = id;
    gs->aprio[gs->nact++] = (u8)prio;
    ev(6, m << 8 | c, id);
    if (id < 16U && own_sgi(m, id))
        delivered(&sga[m][c][id], m, c, id);
    else if (id < 1020U && own_spi(m, id))
        delivered(spi_acct(m, id), m, c, id);
    else
        FZ(!"an INTID this VM never sent");
    return true;
}

static bool guest_eoi(u32 p)
{
    if (!running(p))
        return false;

    struct vcpu *v = cur(p);
    struct guest *gs = &g[v->owner->id][v->vcpu_idx];
    u64 *lr = live(p);

    if (gs->nact == 0U)
        return false;
    gs->nact--;
    ap_set(p, gs->aprio[gs->nact], false);
    for (u32 j = 0; j < 4U; j++)
        if (LR_ID(lr[j]) == gs->act[gs->nact] && (lr[j] & ICH_LR_STATE_ACTIVE) != 0ULL) {
            lr[j] &= ~ICH_LR_STATE_ACTIVE;
            break;
        }
    return true;
}

/* the maintenance interrupt's condition */
static bool maint_cond(u32 p)
{
    u64 *lr = live(p);
    u32 valid = 0;
    bool eoi = false;

    if ((pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_EN) == 0ULL)
        return false;
    for (u32 j = 0; j < 4U; j++) {
        valid += LR_ST(lr[j]) != 0U;
        eoi = eoi || (LR_ST(lr[j]) == 0U && (lr[j] & ICH_LR_HW) == 0ULL &&
                      (lr[j] & ICH_LR_EOI) != 0ULL);
    }
    return eoi || ((pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_UIE) != 0ULL && valid <= 1U);
}

static void maint(u32 p)
{
    struct vcpu *v = cur(p);

    if (v == NULL || st(v) == VCPU_OFF || st(v) == VCPU_ON_PENDING || !maint_cond(p))
        return;
    vgic_flush(v);
    FZ(!maint_cond(p));       /* else it storms */
}

static void check_lists(u32 p)
{
    const u64 *lr = live(p);
    struct vcpu *v = cur(p);

    if (v == NULL || st(v) == VCPU_OFF || st(v) == VCPU_ON_PENDING)
        return;
    for (u32 j = 0; j < 4U; j++)
        for (u32 k = j + 1U; LR_ST(lr[j]) != 0U && k < 4U; k++)
            FZ(LR_ST(lr[k]) == 0U || LR_ID(lr[k]) != LR_ID(lr[j]));
}

/* ---- the run loop ------------------------------------------------------ */
static struct vcpu *on_pcpu(u32 m, u32 p)
{
    for (u32 i = 0; i < NVC; i++)
        if (cfg[m].vcpu_pcpu[i] == p)
            return &vm[m].vcpu[i];
    return NULL;
}

/* vcpu_arch_put / load / resume around a switch to n on pCPU p */
static void switch_in(u32 p, struct vcpu *n)
{
    struct vcpu *o = cur(p);
    u32 m = n->owner->id, c = n->vcpu_idx;

    if (o != n && st(o) == VCPU_RUNNING) {
        vgic_save(o);
        set_st(o, VCPU_RUNNABLE);
    } else if (o != n) {
        (void)cas_st(o, VCPU_BLOCKED, VCPU_RUNNABLE);   /* saved at its block */
    }
    __atomic_store_n(&percpu[p].cur_vcpu, n, __ATOMIC_SEQ_CST);
    if (st(n) == VCPU_ON_PENDING) {
        vgic_init(n);
        vgic_restore(n);
        pc[p].sr[FZ_SR_ICH_VMCR_EL2] = VMCR_BOOT;
        g[m][c] = (struct guest){ 0 };
        /* the SGIs pending on it since it went off are gone */
        for (u32 id = 8U * m; id < 8U * m + 8U; id++)
            clr_mark(&sga[m][c][id], off_at[m][c]);
        seen[m][c] = tick();
        ev(11, m << 8 | c, 0);
    } else if (o != n || st(n) == VCPU_RUNNABLE) {
        seen[m][c] = tick();
        ev(13, m << 8 | c, o != n);
        if (o != n)
            vgic_restore(n);
    }
    if (st(n) != VCPU_OFF)
        set_st(n, VCPU_RUNNING);
}

static void cpu_on(struct vcpu *v)
{
    if (cas_st(v, VCPU_OFF, VCPU_ON_PENDING))
        gic_kick_pcpu(cfg[v->owner->id].vcpu_pcpu[v->vcpu_idx]);
}

/* irq_handler.c's kick branch */
static void kick_take(u32 p)
{
    struct vcpu *v = cur(p);

    if ((__atomic_fetch_and(&kick, ~(1U << p), __ATOMIC_ACQUIRE) & (1U << p)) == 0U)
        return;
    __atomic_fetch_add(&n_kick, 1, RLX);
    if (v == NULL || st(v) == VCPU_OFF)
        return;
    seen[v->owner->id][v->vcpu_idx] = tick();
    ev(7, v->owner->id << 8 | v->vcpu_idx, 0);
    vgic_lr_clear_asked(v);
    vgic_flush(v);
    if (st(v) == VCPU_ON_PENDING)
        switch_in(p, v);
}

static void wr(bool dist, u64 off, u32 size, u64 data)
{
    struct mmio_access a = { .offset = off, .size = (u8)size, .is_write = true, .data = data };

    (void)(dist ? gicd : gicr)(&a, NULL);
}

static u32 rd(bool dist, u64 off)
{
    struct mmio_access a = { .offset = off, .size = 4, .is_write = false };

    (void)(dist ? gicd : gicr)(&a, NULL);
    return (u32)a.data;
}

static u64 sgi_frame(u32 c, u64 reg) { return (u64)c * VGICR_STRIDE + VGICR_SGI_OFFSET + reg; }

/* the guest on pCPU p writes its GIC */
static void guest_gic(u32 p)
{
    struct vcpu *v = cur(p);
    u32 m = v->owner->id, f = rnd(NVC), c0 = v->vcpu_idx;
    u32 id = SPI0 + 16U * m + rnd(16), s = 8U * m + rnd(8);
    u64 w = 4U * (id / 32U), t;
    static const u8 prios[] = { 0x00, 0x40, 0x80, 0xA0 };

    u32 op = rnd(18);

    ev(16, m << 8 | op, op >= 8U && op <= 11U ? s | f << 8 : id);
    switch (op) {
    case 0: case 1:
        send_begin(spi_acct(m, id));
        ev(4, m << 8 | 9, id);
        wr(true, VGICD_ISPENDR_BASE + w, 4, 1ULL << (id % 32U));
        send_end(spi_acct(m, id));
        break;
    case 2: case 3:
        t = tick();
        ev(0, m << 8 | c0, id);
        wr(true, VGICD_ICPENDR_BASE + w, 4, 1ULL << (id % 32U));
        clr_mark(spi_acct(m, id), t);
        ev(1, m << 8 | c0, id);
        break;
    case 4: wr(true, VGICD_ISENABLER_BASE + w, 4, 1ULL << (id % 32U)); break;
    case 5: if (rnd(4) == 0U) wr(true, VGICD_ICENABLER_BASE + w, 4, 1ULL << (id % 32U)); break;
    case 6: wr(true, VGICD_IPRIORITYR_BASE + id, 1, prios[rnd(4)]); break;
    case 7:
        t = tick();
        wr(true, VGICD_IROUTER_BASE + 8U * (id - 32U), 8, rnd(NVC));
        amax(&spi_acct(m, id)->rr, tick() << 32 | t);
        break;
    case 8:
        send_begin(&sga[m][f][s]);
        ev(4, m << 8 | f, s);
        wr(false, sgi_frame(f, VGICR_ISPENDR0), 4, 1ULL << s);
        send_end(&sga[m][f][s]);
        break;
    case 9:
        t = tick();
        ev(2, m << 8 | f, s);
        wr(false, sgi_frame(f, VGICR_ICPENDR0), 4, 1ULL << s);
        clr_mark(&sga[m][f][s], t);
        ev(3, m << 8 | f, s);
        break;
    case 10: wr(false, sgi_frame(f, VGICR_IPRIORITYR_BASE) + s, 1, prios[rnd(4)]); break;
    case 11:
        if (rnd(4) == 0U)
            wr(false, sgi_frame(f, VGICR_ICENABLER0), 4, 1ULL << s);
        else
            wr(false, sgi_frame(f, VGICR_ISENABLER0), 4, 1ULL << s);
        break;
    /* state reads (each vCPU's list, live or saved) and ICACTIVER */
    case 12: (void)rd(true, VGICD_ISPENDR_BASE + w); break;
    case 13: (void)rd(true, VGICD_ISACTIVER_BASE + w); break;
    case 14: (void)rd(false, sgi_frame(f, rnd(2) != 0U ? VGICR_ISPENDR0 : VGICR_ISACTIVER0)); break;
    case 15:
        if (rnd(4) != 0U)
            break;
        if (rnd(2) != 0U)
            wr(true, VGICD_ICACTIVER_BASE + w, 4, 1ULL << (id % 32U));
        else
            wr(false, sgi_frame(f, VGICR_ICACTIVER0), 4, 1ULL << s);
        break;
    default: {                      /* ICC_SGI1R_EL1: a target list */
        u32 tl = 1U + rnd(3);

        for (u32 i = 0; i < NVC; i++)
            if ((tl & (1U << i)) != 0U)
                send_begin(&sga[m][i][s]);
        ev(4, m << 8 | tl << 4 | 8, s);
        vgic_sgi_trap(((u64)s << 24) | tl, true);
        for (u32 i = 0; i < NVC; i++)
            if ((tl & (1U << i)) != 0U)
                send_end(&sga[m][i][s]);
        break;
    }
    }
}

static void step(u32 p)
{
    struct vcpu *v = cur(p);
    u32 r = rnd(100), m = v->owner->id;

    kick_take(p);
    maint(p);
    if (r < 30U) {
        if (running(p))
            guest_gic(p);
    } else if (r < 45U) {
        (void)guest_ack(p);
    } else if (r < 58U) {
        (void)guest_eoi(p);
    } else if (r < 72U) {                    /* a device model's edge SPI */
        u32 t = rnd(NVM), id = SPI0 + 16U * t + rnd(16);
        struct acct *a = spi_acct(t, id);

        send_begin(a);
        ev(14, t << 8 | vgicd_spi_target(&vm[t], id), id);
        vgic_inject_spi(&vm[t].vcpu[vgicd_spi_target(&vm[t], id)], id);
        send_end(a);
    } else if (r < 82U) {                    /* the scheduler */
        struct vcpu *n = on_pcpu(rnd(NVM), p);

        if (st(n) == VCPU_OFF)
            return;
        if (rnd(3) == 0U && running(p)) {    /* the guest's WFI */
            if (vgic_has_pending(v))
                return;
            set_st(v, VCPU_BLOCKED);
            ev(12, m << 8 | v->vcpu_idx, 0);
            vgic_flush(v);                   /* vcpu_arch_block */
            vgic_save(v);
            if (vgic_spi_any(v))
                (void)cas_st(v, VCPU_BLOCKED, VCPU_RUNNABLE);   /* the wake that raced it */
            if (rnd(2) != 0U)
                return;
        }
        switch_in(p, n);
    } else if (r < 85U) {
        if (running(p) && rnd(2) == 0U) {    /* PSCI CPU_OFF */
            off_at[m][v->vcpu_idx] = tick();
            ev(9, m << 8 | v->vcpu_idx, 0);
            vgic_cpu_off();
            set_st(v, VCPU_OFF);
            g[m][v->vcpu_idx] = (struct guest){ 0 };
        } else {
            cpu_on(&vm[rnd(NVM)].vcpu[rnd(NVC)]);
        }
    }
    check_lists(p);
}

static u32 ops;
static u64 seed;

static void *pcpu_main(void *arg)
{
    u32 p = (u32)(uintptr_t)arg;

    on(p);
    rng = seed * 0x9E3779B97F4A7C15ULL + p + 1U;
    for (u32 i = 0; i < ops; i++)
        step(p);
    return NULL;
}

/* VM m's guest boot: groups and enables, as vgic_fuzz_test's boot_regs */
static void boot_regs(u32 m)
{
    struct vcpu *was = percpu[0].cur_vcpu;

    percpu[0].cur_vcpu = on_pcpu(m, 0);
    on(0);
    wr(true, VGICD_CTLR, 4, 2);
    for (u32 w = 1; w < 4U; w++) {
        wr(true, VGICD_IGROUPR_BASE + 4U * w, 4, ~0U);
        wr(true, VGICD_ISENABLER_BASE + 4U * w, 4, ~0U);
    }
    for (u32 c = 0; c < NVC; c++) {
        wr(false, sgi_frame(c, VGICR_IGROUPR0), 4, ~0U);
        wr(false, sgi_frame(c, VGICR_ISENABLER0), 4, ~0U);
    }
    percpu[0].cur_vcpu = was;
}

static void setup(void)
{
    memset(vm, 0, sizeof(vm));
    memset(percpu, 0, sizeof(percpu));
    memset(pc, 0, sizeof(pc));
    memset(spa, 0, sizeof(spa));
    memset(sga, 0, sizeof(sga));
    memset(seen, 0, sizeof(seen));
    memset(off_at, 0, sizeof(off_at));
    memset(g, 0, sizeof(g));
    kick = 0;
    for (u32 p = 0; p < NP; p++)
        percpu[p].cpu_id = p;
    for (u32 m = 0; m < NVM; m++) {
        vm[m].id = m;
        vm[m].config = &cfg[m];
        for (u32 c = 0; c < (u32)VCPUS_PER_VM; c++) {
            vm[m].vcpu[c].owner = &vm[m];
            vm[m].vcpu[c].vcpu_idx = c;
        }
        vgic_vm_init(&vm[m]);
    }
    vgicv3_mmio_init();
    on(0);
    vgic_probe();
    for (u32 p = 0; p < NP; p++)
        percpu[p].cur_vcpu = on_pcpu(0, p);
    for (u32 m = 0; m < NVM; m++) {
        for (u32 c = 0; c < NVC; c++)
            vm[m].vcpu[c].state = VCPU_ON_PENDING;
        boot_regs(m);
    }
    for (u32 p = 0; p < NP; p++) {
        on(p);
        switch_in(p, on_pcpu(0, p));
    }
}

/* every vCPU on, every line enabled, every vCPU run until nothing is left */
static void drain(void)
{
    for (u32 m = 0; m < NVM; m++)
        for (u32 c = 0; c < NVC; c++)
            cpu_on(&vm[m].vcpu[c]);
    for (u32 round = 0; round < 64U; round++) {
        bool any = false;

        for (u32 p = 0; p < NP; p++) {
            on(p);
            for (u32 m = 0; m < NVM; m++) {
                struct vcpu *n = on_pcpu(m, p);

                switch_in(p, n);
                kick_take(p);
                if (round == 0U) {
                    wr(true, VGICD_ISENABLER_BASE + 4U, 4, ~0U);
                    wr(false, sgi_frame(n->vcpu_idx, VGICR_ISENABLER0), 4, ~0U);
                }
                while (guest_eoi(p))
                    any = true;
                maint(p);
                while (guest_ack(p)) {
                    any = true;
                    (void)guest_eoi(p);
                    maint(p);
                }
            }
        }
        if (!any && __atomic_load_n(&kick, RLX) == 0U && round > 2U)
            break;
    }
}

static void lost_check(struct acct *a, const char *what, u32 m, u32 c, u32 id)
{
    u64 ce = a->clr >> 32;

    if (a->sends != 0U && a->last_send > ce && a->last_ack < a->last_send) {
        fail("sent after its last clear, never delivered", __LINE__);
        printf("  %s vm%u vcpu%u id %u: sends %llu acks %llu\n", what, m, c, id,
               (unsigned long long)a->sends, (unsigned long long)a->acks);
        if (getenv("VGICRACE_DBG") != NULL && id < 16U) {
            struct vcpu *v = &vm[m].vcpu[c];
            u32 p = cfg[m].vcpu_pcpu[c];
            printf("  st %d cur %d sgip %x en %x prio %x lr %llx %llx %llx %llx sv %llx %llx %llx %llx hcr %llx vmcr %llx ap %llx nact %u clr %llx last %llx\n",
                   (int)v->state, percpu[p].cur_vcpu == v, v->arch.sgi_pending,
                   vm[m].arch.vgicr[c].isenabler0, vm[m].arch.vgicr[c].ipriorityr[id / 4U],
                   (unsigned long long)live(p)[0], (unsigned long long)live(p)[1],
                   (unsigned long long)live(p)[2], (unsigned long long)live(p)[3],
                   (unsigned long long)v->arch.ich_lr[0], (unsigned long long)v->arch.ich_lr[1],
                   (unsigned long long)v->arch.ich_lr[2], (unsigned long long)v->arch.ich_lr[3],
                   (unsigned long long)pc[p].sr[FZ_SR_ICH_HCR_EL2], (unsigned long long)pc[p].sr[FZ_SR_ICH_VMCR_EL2],
                   (unsigned long long)pc[p].sr[FZ_SR_ICH_AP1R0_EL2], g[m][c].nact,
                   (unsigned long long)a->clr, (unsigned long long)a->last_send);
        }
    }
}

static void run(void)
{
    pthread_t t[NP];

    setup();
    for (u32 p = 0; p < NP; p++)
        FZ(pthread_create(&t[p], NULL, pcpu_main, (void *)(uintptr_t)p) == 0);
    for (u32 p = 0; p < NP; p++)
        FZ(pthread_join(t[p], NULL) == 0);
    drain();
    for (u32 m = 0; m < NVM; m++) {
        for (u32 id = SPI0 + 16U * m; id < SPI0 + 16U * m + 16U; id++)
            lost_check(spi_acct(m, id), "spi", m, 0, id);
        for (u32 c = 0; c < NVC; c++)
            for (u32 id = 8U * m; id < 8U * m + 8U; id++)
                lost_check(&sga[m][c][id], "sgi", m, c, id);
    }
}

/* pCPU1's guest (VM0's vCPU1) clears SPI 33 of the distributor */
static void remote_icpendr33(void)
{
    u32 was = me;

    on(1);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 1);
    on(was);
}

u32 *race_lock_at;
static void (*on_lock)(void);
void race_lock_hook(void)
{
    __atomic_store_n(&race_lock_at, NULL, RLX);
    on_lock();
}

/* A three-vCPU VM: a CPU_OFF of vCPU 2 lands inside vCPU 1's ICPENDR,
 * after its clear was recorded on vCPU 0 and before vCPU 2's. The copy
 * vCPU 2 hands to vCPU 0 (routed there) is no new send: vCPU 0's record
 * must stay and clear the older copy listed there. */
static const struct vm_config cfg3 = { .vcpu_pcpu = { 0, 1, 2 }, .nr_vcpus = 3 };

static void cpu_off_vcpu2(void)
{
    u32 was = me;

    on(2);
    vgic_cpu_off();
    set_st(&vm[0].vcpu[2], VCPU_OFF);
    on(was);
}

static void case_clear_keeps_target_record(void)
{
    struct vcpu *t = &vm[0].vcpu[0], *v = &vm[0].vcpu[2];
    bool listed = false;

    setup();
    vm[0].config = &cfg3;
    percpu[2].cpu_id = 2;
    percpu[2].cur_vcpu = v;
    set_st(v, VCPU_ON_PENDING);
    on(2);
    switch_in(2, v);
    for (u32 c = 0; c < 3U; c++) {
        on(c);
        vgic_inject_spi(&vm[0].vcpu[c], 33);   /* listed on each */
    }
    wr(true, VGICD_IROUTER_BASE + 8U, 8, 0);   /* 33 to vCPU 0 */
    on_lr_write = cpu_off_vcpu2;                /* at vCPU 1's own clear */
    on(1);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 1);
    FZ(on_lr_write == NULL && st(v) == VCPU_OFF);   /* it landed */
    on(0);
    kick_take(0);
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) != 0U);
    FZ(!listed);
    FZ(!vgic_spi_clear(t, 33));
    vm[0].config = &cfg[0];
    percpu[2] = (struct percpu){ 0 };
    __atomic_store_n(&kick, 0U, RLX);
}

/* A clear of an SPI listed on a switched-out vCPU is recorded for its
 * restore; a read right after already shows it gone. */
static void case_clear_saved_read(void)
{
    struct vcpu *v = &vm[0].vcpu[0];
    bool listed = false;

    setup();
    on(0);
    vgic_inject_spi(v, 33);
    switch_in(0, on_pcpu(1, 0));           /* vCPU 0 switched out, 33 saved */
    on(1);
    FZ((rd(true, VGICD_ISPENDR_BASE + 4U) & 2U) != 0U);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 1);
    FZ((rd(true, VGICD_ISPENDR_BASE + 4U) & 2U) == 0U);
    on(0);
    switch_in(0, v);
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) != 0U);
    FZ(!listed);                           /* the restore applied it */
}

/* A CPU_OFF hands a listed SPI to the vCPU it is routed to now; an ICPENDR
 * from that vCPU lands between the take of the clears asked of the one
 * going off and the pend, as that vCPU's spi_lock is next taken. The
 * clear must cover the handed copy; a send after it still stands. */
static void case_clear_cpu_off(void)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1];
    bool listed = false;

    setup();                               /* no clear: handed on, its pCPU kicked */
    on(0);
    vgic_inject_spi(v, 33);
    wr(true, VGICD_IROUTER_BASE + 8U, 8, 1);
    __atomic_store_n(&kick, 0U, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    FZ((__atomic_load_n(&kick, RLX) & 2U) != 0U);
    on(1);
    FZ(vgic_spi_clear(t, 33));

    setup();
    on(0);
    vgic_inject_spi(v, 33);
    wr(true, VGICD_IROUTER_BASE + 8U, 8, 1);   /* 33 to vCPU 1 */
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) == 1U);
    FZ(listed);                            /* still with vCPU 0 */
    on_lock = remote_icpendr33;
    __atomic_store_n(&race_lock_at, &t->arch.spi_lock.next, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    FZ(__atomic_load_n(&race_lock_at, RLX) == NULL);   /* it landed */
    on(1);
    FZ(!vgic_spi_clear(t, 33));            /* cleared, not handed on */
    vgic_inject_spi(t, 33);                /* a device, after the clear */
    listed = false;
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(1)[j]) == 33U && LR_ST(live(1)[j]) == 1U);
    FZ(listed);
}

/* An ICPENDR landing in a flush that has both copies of one vINTID in
 * hand: the one listed, evicted by a higher priority, and a second one
 * pended meanwhile, taken from the pending set and left unplaced. The
 * remote clear is recorded once; both copies must go. */
static void case_clear_two_copies(void)
{
    struct vcpu *v = &vm[0].vcpu[0];

    setup();
    on(0);
    wr(true, VGICD_IPRIORITYR_BASE + 33U, 1, 0xC0);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0x00);
    for (u32 id = 33; id <= 35; id++)
        vgic_inject_spi(v, id);          /* listed: 33, 34, 35 */
    on(1);
    vgic_inject_spi(v, 33);              /* a device, again: 33 in the set too */
    vgic_inject_spi(v, 36);              /* evicts 33 */
    on(0);
    on_lr_write = remote_icpendr33;
    vgic_flush(v);                       /* the kick's */
    kick_take(0);                        /* the clear's own */
    bool listed = false;
    for (u32 j = 0; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) != 0U);
    FZ(!listed);
    FZ(!vgic_spi_clear(v, 33));          /* cleared, not pending again */
    on_lr_write = NULL;
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

int main(void)
{
    u32 rounds = (u32)env("VGICRACE_ROUNDS", 4);

    seed = env("VGICRACE_SEED", (u64)time(NULL));
    tracing = getenv("VGICRACE_TRACE") != NULL;
    ops = (u32)env("VGICRACE_OPS", 20000);
    case_clear_two_copies();
    case_clear_cpu_off();
    case_clear_saved_read();
    case_clear_keeps_target_record();
    for (u32 i = 0; i < rounds && bad == 0U; i++, seed++)
        run();
    printf("vgic_race: seed %llu, %u rounds x %u steps x %u pCPUs: %llu acks, %llu kicks, "
           "%llu acks after a clear and a later send\n", (unsigned long long)(seed - 1U), rounds, ops, NP,
           (unsigned long long)n_ack, (unsigned long long)n_kick,
           (unsigned long long)n_stale_tol);
    if (bad != 0U) {
        printf("FAIL vgic_race: %llu failures\n", (unsigned long long)bad);
        return 1;
    }
    printf("PASS vgic_race\n");
    return 0;
}

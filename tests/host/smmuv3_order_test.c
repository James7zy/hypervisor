/* SPDX-License-Identifier: BSD-3-Clause */
/* The order in which the real SMMUv3 driver (smmuv3.c, smmuv3_tbl.c,
 * s2_table.c, pgpool.c) writes its tables and registers, on a model of the SMMU.
 *
 * As gic_v3_test: the driver is built with -fsanitize=thread but no libtsan,
 * so each of its accesses is announced here first, and each `dsb` is a call
 * (smmuv3_order_fake.h). Tables and registers are at the board's addresses.
 * For each table word the model keeps every value memory may hold (all since
 * the last `dsb st`) and every value the SMMU may hold: all stored since the
 * CFGI that a completed CMD_SYNC covers. A command is executed only when the
 * driver has polled CMDQ_CONS SLOW times for it, so one that is not waited
 * for, or for a fixed few polls without a look at CONS, changes nothing.
 * GBPA and CR0ACK follow a clock that only the driver's accesses move.
 *
 * Not modelled: the TLB (stage2_race_test), and what the compiler reorders
 * or splits in the uninstrumented product. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "host_test.h"
#include <board.h>
#include <cpu.h>
#include <hv_timer.h>
#include <iommu.h>
#include <percpu.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include "smmuv3_tbl.h"

int tests_run;
int tests_failed;

/* What is checked; row 0 is the test itself. */
enum { MODEL, A1, A2, A3, A4, A5, A6, A7, A8, A9, A10, NROWS };
static const char *const rows[NROWS] = {
    [MODEL] = "the model saw every store, the driver ended",
    [A1]  = "first attach: no new STE word 0 beside an old word",
    [A2]  = "attach to another VM: no new STE word 0 beside an old word",
    [A3]  = "attach and detach have taken effect on return",
    [A4]  = "an L1 descriptor points at STEs that are in memory",
    [A5]  = "GBPA stuck, SMMU left on: refused, CR0 untouched",
    [A6]  = "GBPA stuck, SMMU off: refused, CR0 untouched",
    [A7]  = "slow GBPA and CR0ACK: on, never in bypass",
    [A8]  = "GBPA busy at entry: not written before Update clears",
    [A9]  = "CR0 stuck: refused",
    [A10] = "event records read before EVENTQ_CONS frees them",
};
/* Shared with the child each case runs in (the driver boots only once). */
static struct { u32 ran[NROWS], failed[NROWS]; } *res;
static const char *what;
static u32 row;

static void __attribute__((format(printf, 3, 4))) check(bool ok, u32 r, const char *f, ...)
{
    static const char *told[16];        /* each message once a case */
    static u32 n;
    va_list a;

    res->ran[r]++;
    if (ok)
        return;
    res->failed[r]++;
    for (u32 i = 0; i < n; i++)
        if (told[i] == f)
            return;
    if (n < 16U)
        told[n++] = f;
    printf("FAIL smmuv3_order A%u [%s]: ", r, what);
    va_start(a, f);
    vprintf(f, a);
    va_end(a);
    printf("\n");
}

/* ---- memory ---- */

#define MEM      ((u64 *)BOARD_SMMU_MEM_PA)
#define NW       (0x4000U / 8U + CONFIG_IOMMU_POOL_PAGES * 512U)    /* struct smmu_mem */
#define NL1      1024U
#define PTR      0x000FFFFFFFFFFFC0ULL
#define JUNK     0xDULL                 /* left in RAM: V, Config = stage 2 */
#define IS_S2(v) (((v) & 0xFU) == 0xDU)

struct set { u32 n; u64 v[6]; };
static struct word { u64 now; struct set mem, unit, after; } w[NW];
static bool cfgi[NW];                   /* a CFGI covers it, no CMD_SYNC yet */
static u32 mix_row;                     /* who answers for a mixed STE; 0: not checked */
static u32 cur_sid;                     /* the only STE the running call may write */

static void add(struct set *s, u64 v)
{
    for (u32 k = 0; k < s->n; k++)
        if (s->v[k] == v)
            return;
    if (s->n < 6U)
        s->v[s->n++] = v;
    else
        check(false, MODEL, "more than 6 values in one word");
}

static u32 index_of(u64 pa) { return (u32)((pa - BOARD_SMMU_MEM_PA) / 8U); }

/* The first word of what an L1 descriptor points at; 0: nothing. */
static u32 l2_of(u32 l1)
{
    const u64 pa = w[l1].now & PTR;

    return pa >= BOARD_SMMU_MEM_PA + 0x4000U && index_of(pa) + 512U <= NW ? index_of(pa) : 0U;
}

static void set_word(u32 i, u64 v)      /* RAM's content, not a step of the driver */
{
    MEM[i] = v;
    w[i].now = v;
    w[i].mem = w[i].unit = w[i].after = (struct set){ 1U, { v } };
}

static void stored(u32 i)
{
    w[i].now = MEM[i];
    add(&w[i].mem, w[i].now);
    add(&w[i].unit, w[i].now);
    add(&w[i].after, w[i].now);
    if (i < NL1 && w[i].now != 0U) {
        const u32 t = l2_of(i);
        u32 late = 0, live = 0;

        check(t != 0U, A4, "L1 descriptor %u: 0x%lx is no table page", i, w[i].now);
        for (u32 k = 0; t != 0U && k < 512U; k++) {
            late += w[t + k].mem.n != 1U ? 1U : 0U;
            live += k % 8U == 0U && w[t + k].now != 1U ? 1U : 0U;
            w[t + k].unit = w[t + k].mem;       /* it could not be cached before */
        }
        check(late == 0U, A4, "L1 descriptor %u written with %u STE words not yet in memory: "
              "no dsb st before it", i, late);
        check(live == 0U, A4, "L1 descriptor %u written with %u STEs that do not abort", i, live);
    }
    for (u32 l = 0; i >= 0x800U && l < NL1; l++) {
        const u32 t = l2_of(l), s = i & ~7U;

        if (t == 0U || i < t || i >= t + 512U)
            continue;
        const u32 sid = l * 64U + (i - t) / 8U;

        check(sid == cur_sid, A2, "StreamID 0x%x's STE written for 0x%x", sid, cur_sid);
        bool on = false;
        for (u32 k = 0; k < w[s].unit.n; k++)
            on = on || IS_S2(w[s].unit.v[k]);
        for (u32 j = 1; mix_row != 0U && on && j < 8U; j++)
            check(w[s + j].unit.n == 1U, mix_row, "StreamID 0x%x: the new word 0 may meet an "
                  "old word %u (0x%lx or 0x%lx): no CFGI_STE + CMD_SYNC between them",
                  sid, j, w[s + j].unit.v[0], w[s + j].unit.v[1]);
    }
}

/* ---- registers ---- */

#define R_CR0       0x20U
#define R_CR0ACK    0x24U
#define R_GBPA      0x44U
#define R_CMDQ_PROD 0x98U
#define R_CMDQ_CONS 0x9CU
#define R_EVTQ_PROD 0x100A8U
#define R_EVTQ_CONS 0x100ACU
#define REGS     0x20000U
#define REG(o)   (*(volatile u32 *)(BOARD_SMMUV3_BASE + (o)))
#define REG64(o) (*(volatile u64 *)(BOARD_SMMUV3_BASE + (o)))
#define ABORT    (1U << 20)
#define UPDATE   (1U << 31)
#define SMMUEN   1U
#define EVTQEN   4U
#define CMDQEN   8U
#define NEVER    (~0U)
#define SLOW     1000U
#define LIMIT    8000000U               /* accesses: 4 waits of a million, twice over */

static u32 polls;                       /* of CMDQ_CONS, see consume() */
static u32 ticks, gbpa_delay, gbpa_left, gbpa_old, cr0_delay, cr0_left, cr0_stuck;
static bool aborting;                   /* GBPA.ABORT is in effect */
static bool sealed;                     /* init has refused */
static u32 stale, stale_cfgi;           /* firmware's: 1 configuration, 2 translations */
static bool rec_owed, prod_owed, rec_read;  /* dsb ld: after the records, after PROD */
static u32 pend_reg;
static u64 pend_at, pend_end;           /* the announced store, not yet done */
static jmp_buf out;

/* The registers the SMMU ignores or may misread while `en` is on (6.3). */
static const struct { u32 off, en; } fixed[] = {
    { 0x28U, SMMUEN }, { 0x2CU, SMMUEN }, { 0x80U, SMMUEN }, { 0x88U, SMMUEN },
    { 0x90U, CMDQEN }, { R_CMDQ_CONS, CMDQEN }, { 0xA0U, EVTQEN }, { R_EVTQ_PROD, EVTQEN },
};

static void cfgi_word(u32 i)
{
    w[i].after = w[i].mem;
    cfgi[i] = true;
}

/* One command, executed late: at the SLOWth poll of CONS since the last one
 * or since the doorbell. */
static void consume(void)
{
    const u32 cons = REG(R_CMDQ_CONS);

    if (++polls < SLOW)
        return;
    polls = 0;
    if ((REG(R_CR0ACK) & CMDQEN) == 0U || smmu_q_empty(REG(R_CMDQ_PROD), cons, SMMU_CMDQ_LOG2))
        return;
    const u32 q = index_of(REG64(0x90U) & ~0x1FULL) + (cons & 255U) * 2U;
    const u64 c = w[q].now;
    const u32 sid = (u32)(c >> 32), t = l2_of((sid >> 6) % NL1);

    switch (c & 0xFFU) {
    case 0x03U:                         /* CFGI_STE; Leaf = 0: the L1 descriptor too */
        for (u32 j = 0; t != 0U && j < 8U; j++)
            cfgi_word(t + (sid & 63U) * 8U + j);
        if ((w[q + 1U].now & 1U) == 0U)
            cfgi_word((sid >> 6) % NL1);
        break;
    case 0x04U:                         /* CFGI_ALL */
        for (u32 i = 0; i < NW; i++)
            cfgi_word(i);
        stale_cfgi |= 1U;
        break;
    case 0x30U:                         /* TLBI_NSNH_ALL */
        stale_cfgi |= 2U;
        break;
    case 0x28U:                         /* TLBI_S12_VMALL */
        break;
    case 0x46U:                         /* CMD_SYNC */
        for (u32 i = 0; i < NW; i++)
            if (cfgi[i]) {
                w[i].unit = w[i].after;
                cfgi[i] = false;
            }
        stale &= ~stale_cfgi;
        stale_cfgi = 0;
        break;
    default:
        check(false, row, "command 0x%lx", c);
        break;
    }
    REG(R_CMDQ_CONS) = smmu_q_inc(cons, SMMU_CMDQ_LOG2);
}

static void reg_written(u32 r)
{
    if (r == R_GBPA) {
        if ((gbpa_old & UPDATE) != 0U || (REG(r) & UPDATE) == 0U)
            REG(r) = gbpa_old;          /* ignored */
        else
            gbpa_left = gbpa_delay;
    } else if (r == R_CR0) {
        cr0_left = cr0_delay;
        if ((REG(r) & SMMUEN) == 0U)
            return;
        u32 bad = 0;
        for (u32 i = 0; i < NL1; i++)
            bad += w[i].mem.n != 1U || w[i].now != 0U ? 1U : 0U;
        check(bad == 0U, row, "SMMUEN set with %u L1 descriptors not cleared in memory", bad);
        check(REG64(0x80U) == BOARD_SMMU_MEM_PA && REG(0x88U) == (1U << 16 | 6U << 6 | 16U), row,
              "SMMUEN set with STRTAB_BASE 0x%lx, _CFG 0x%x", REG64(0x80U), REG(0x88U));
        check(stale == 0U, row, "SMMUEN set with firmware's %s still cached",
              (stale & 1U) != 0U ? "configuration" : "translations");
    } else if (r == R_CMDQ_PROD && REG(r) != 0U) {
        const bool taken = (REG(R_CR0ACK) & CMDQEN) != 0U;

        check(taken, row, "a command before CMDQEN is acknowledged");
        if (!taken)
            return;
        polls = 0;
        const u32 q = index_of(REG64(0x90U) & ~0x1FULL) + ((REG(r) - 1U) & 255U) * 2U;

        check(w[q].mem.n == 1U && w[q + 1U].mem.n == 1U, row,
              "CMDQ_PROD written before command %u is in memory: no dsb st", REG(r) - 1U);
    }
}

/* The announced store is done, and time passes. */
static void step(void)
{
    const u64 at = pend_at, end = pend_end;
    const u32 r = pend_reg;

    pend_at = pend_end = 0;
    pend_reg = 0;
    for (u64 a = at & ~7ULL; a < end; a += 8U)
        stored(index_of(a));
    if (r != 0U)
        reg_written(r);
    if (gbpa_left != 0U && gbpa_left != NEVER && --gbpa_left == 0U) {
        aborting = (REG(R_GBPA) & ABORT) != 0U;
        REG(R_GBPA) &= ~UPDATE;
    }
    if (cr0_left != 0U && --cr0_left == 0U)
        REG(R_CR0ACK) = (REG(R_CR0ACK) & cr0_stuck) | (REG(R_CR0) & ~cr0_stuck);
    if (++ticks > LIMIT)
        longjmp(out, 2);
}

static void announce(const void *p, u64 len, bool write)
{
    const u64 a = (u64)(uintptr_t)p;

    step();
    if (a >= BOARD_SMMU_MEM_PA && a < BOARD_SMMU_MEM_PA + NW * 8U) {
        if (write) {
            pend_at = a;
            pend_end = a + len;
        } else if (a - (REG64(0xA0U) & ~0x1FULL) < 0x1000U) {
            check(!prod_owed, row, "event record read with no dsb ld after EVENTQ_PROD");
            rec_owed = rec_read = true;
        }
        return;
    }
    if (a < BOARD_SMMUV3_BASE || a >= BOARD_SMMUV3_BASE + REGS)
        return;
    const u32 r = (u32)(a - BOARD_SMMUV3_BASE);

    if (!write) {
        if (r == R_CMDQ_CONS)
            consume();
        prod_owed = prod_owed || r == R_EVTQ_PROD;
        return;
    }
    pend_reg = r;
    for (u32 i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        if (r == fixed[i].off)
            check(((REG(R_CR0) | REG(R_CR0ACK)) & fixed[i].en) == 0U, row,
                  "register 0x%x written with CR0 bit 0x%x on", r, fixed[i].en);
    if (r == R_GBPA) {
        gbpa_old = REG(r);
        check((gbpa_old & UPDATE) == 0U, row,
              "GBPA written while Update is 1: no wait for the update before");
    }
    if (r == R_CR0) {
        check(aborting, row, "CR0 written before GBPA.ABORT took effect: "
              "Update has not cleared after it");
        check(!sealed, row, "CR0 written after the refusal");
    }
    if (r == R_EVTQ_CONS && REG(R_CR0) != 0U)
        check(!rec_owed, row, "EVENTQ_CONS written with no dsb ld after the last record read");
}

void order_barrier(const char *text);
void order_barrier(const char *text)
{
    const bool all = strncmp(text, "\"dsb sy\"", 8) == 0;

    step();
    if (all || strncmp(text, "\"dsb st\"", 8) == 0) {
        for (u32 i = 0; i < NW; i++)
            w[i].mem = (struct set){ 1U, { w[i].now } };
        if (!all)
            return;
    }
    check(all || strncmp(text, "\"dsb ld\"", 8) == 0, MODEL, "unknown asm %s", text);
    rec_owed = prod_owed = false;
}

#define TSAN(n) \
void __tsan_read##n(void *p)  { announce(p, n, false); } \
void __tsan_write##n(void *p) { announce(p, n, true); }
TSAN(1)
TSAN(2)
TSAN(4)
TSAN(8)
TSAN(16)
void __tsan_read_range(void *p, unsigned long n)  { announce(p, n, false); }
void __tsan_write_range(void *p, unsigned long n) { announce(p, n, true); }
void __tsan_atomic64_store(volatile void *p, long v, int order)
{
    (void)order;
    announce((const void *)p, 8, true);
    *(volatile long *)p = v;
}
void __tsan_func_entry(void *pc) { (void)pc; }
void __tsan_func_exit(void)      { }
void __tsan_init(void)           { }

/* ---- the rest of the hypervisor ---- */

static struct percpu me;
struct percpu *host_this_percpu = &me;
struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS];
static struct hv_timer *timer;
static char lines[1024];
static u32 faults;

int printk(const char *fmt, ...)
{
    const size_t n = strlen(lines);
    va_list a;

    va_start(a, fmt);
    vsnprintf(lines + n, sizeof(lines) - n, fmt, a);
    va_end(a);
    return 0;
}

void cpu_arch_halt(void)        { longjmp(out, 1); }
u64  cpu_arch_now(void)         { return 0; }
u64  cpu_arch_timer_freq(void)  { return 1000; }
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 at) { (void)pcpu; (void)at; timer = t; }
bool iommu_arch_msi_window(u64 *iova, u64 *pa) { (void)iova; (void)pa; return false; }

void iommu_fault(u32 dev, u64 addr, bool write)
{
    faults += dev == 0x10U && addr == 0xABC000U && write ? 1U : 0U;
}

u32 iommu_fault_count(u32 dev, u32 kind, const char **who)
{
    (void)kind;
    *who = "VM1";
    faults += dev == 0x11U ? 0x100U : 0U;
    return 0;
}

/* ---- the cases ---- */

struct boot { u32 row; const char *what; u32 cr0, gbpa, busy, cr0_delay, cr0_stuck; };

static void boot(const struct boot *b)
{
    row = b->row;
    what = b->what;
    for (u32 i = 0; i < NW; i++)
        set_word(i, JUNK);
    REG(0x00) = (1U << 27) | (2U << 2) | 1U;            /* 2-level, AArch64, S2P */
    REG(0x04) = (8U << 21) | (7U << 16) | 16U;          /* queues, SIDSIZE */
    REG(0x14) = (1U << 4) | 2U;                         /* 4 KB, 40 bits */
    REG(R_CR0) = REG(R_CR0ACK) = b->cr0;
    REG(R_GBPA) = b->busy != 0U ? UPDATE : 0U;
    REG(R_CMDQ_PROD) = REG(R_CMDQ_CONS) = REG(R_EVTQ_PROD) = REG(R_EVTQ_CONS) = 5;
    gbpa_left = b->busy;
    gbpa_delay = b->gbpa;
    cr0_delay = b->cr0_delay;
    cr0_stuck = b->cr0_stuck;
    stale = 3;
    for (u32 v = 0; v < NR_VMS; v++) {
        vm[v].id = v;
        vm[v].config = &vm_configs[v];
    }
    smmuv3_init();
    step();
}

/* On return the SMMU holds one value of each word of the STE and of its L1
 * descriptor, the right one; m NULL: aborted. */
static void settled(u32 sid, const struct vm *m)
{
    const u32 t = l2_of(sid >> 6), s = t + (sid & 63U) * 8U;
    u64 e[8];

    step();
    check(t != 0U, A3, "StreamID 0x%x has no STE", sid);
    if (t == 0U)
        return;
    check(w[sid >> 6].unit.n == 1U, A3, "StreamID 0x%x: its old L1 descriptor may still be "
          "cached on return", sid);
    for (u32 j = 0; j < 8U; j++)
        check(w[s + j].unit.n == 1U, A3, "StreamID 0x%x: an old STE word %u may still be cached "
              "on return: no CFGI_STE + CMD_SYNC after it", sid, j);
    if (m == NULL) {
        check(w[s].now == 1U, A3, "StreamID 0x%x: word 0 is 0x%lx, no abort", sid, w[s].now);
        return;
    }
    smmu_ste_s2(e, (const u64 *)(uintptr_t)w[s + 3U].now, (u16)(m->id + 1U));
    for (u32 j = 0; j < 8U; j++)
        check(w[s + j].now == e[j], A3, "StreamID 0x%x: word %u is 0x%lx, not 0x%lx", sid, j,
              w[s + j].now, e[j]);
    check(w[s + 3U].now >= BOARD_SMMU_MEM_PA + 0x4000U && w[s + 3U].now != (w[sid >> 6].now & PTR),
          A3, "StreamID 0x%x: root 0x%lx", sid, w[s + 3U].now);
}

static void attach(u32 v, u32 sid, u32 mixed)
{
    mix_row = mixed;
    cur_sid = sid;
    check(iommu_arch_attach(&vm[v], sid) == 0, A3, "attach of 0x%x failed", sid);
    settled(sid, &vm[v]);
}

static void up(void)
{
    check(iommu_arch_present() && REG(R_CR0ACK) == (SMMUEN | EVTQEN | CMDQEN), row,
          "a working SMMU is not on: %s", lines);
    check(REG(R_EVTQ_PROD) == 0U && REG(R_EVTQ_CONS) == 0U, row, "the event queue is not empty");
}

static const struct boot normal = { .gbpa = 2, .cr0_delay = 2 };

static void first_attach(void)
{
    struct boot b = normal;

    b.row = A1;
    b.what = "first attach";
    boot(&b);
    up();
    attach(1, 0x10, A1);
    attach(1, 0x11, A1);                /* the same L2 page */
    attach(2, 0x105, A1);               /* another one, under a live table */
    settled(0x10, &vm[1]);
    settled(0x11, &vm[1]);
}

static void other_vm(void)
{
    struct boot b = normal;

    b.row = A2;
    b.what = "attach to another VM";
    boot(&b);
    up();
    attach(1, 0x10, 0);
    attach(2, 0x11, 0);
    mix_row = A2;                       /* detach may not mix them either */
    cur_sid = 0x10;
    iommu_arch_detach(0x10);
    settled(0x10, NULL);
    iommu_arch_unmap_all(&vm[1]);
    attach(3, 0x10, A2);
    settled(0x11, &vm[2]);
    cur_sid = 0x11;
    iommu_arch_detach(0x11);
    settled(0x11, NULL);
    settled(0x10, &vm[3]);
}

static void events(void)
{
    struct boot b = normal;

    b.row = A10;
    b.what = "events";
    boot(&b);
    up();
    const u32 q = index_of(REG64(0xA0U) & ~0x1FULL);

    check(timer != NULL, A10, "nothing polls the event queue");
    if (timer == NULL)
        return;
    set_word(q, 0x10ULL | 0x10ULL << 32);               /* F_TRANSLATION, a write */
    set_word(q + 1U, 0);
    set_word(q + 2U, 0xABC000U);
    set_word(q + 4U, 0x02ULL | 0x11ULL << 32);          /* C_BAD_STREAMID */
    REG(R_EVTQ_PROD) = UPDATE | 2U;                     /* two records, OVFLG */
    timer->fn(timer);
    step();
    check(rec_read && faults == 0x101U, A10, "the records were not both read: 0x%x", faults);
    check(REG(R_EVTQ_CONS) == (UPDATE | 2U), A10, "EVENTQ_CONS is 0x%x", REG(R_EVTQ_CONS));
}

/* Firmware's state, and how long GBPA and CR0ACK take, in accesses. */
static const struct boot works[] = {
    { A7, "GBPA and CR0ACK after 1000 accesses", SMMUEN, 1000, 0, 1000, 0 },
    { A7, "the same, SMMU left off", 0, 1000, 0, 1000, 0 },
    { A8, "GBPA busy for 500 accesses", SMMUEN, 2, 500, 2, 0 },
};
static const struct boot dead[] = {
    { A5, "GBPA stuck, SMMU left on", SMMUEN, NEVER, 0, 2, 0 },
    { A6, "GBPA stuck, SMMU off", 0, NEVER, 0, 2, 0 },
    { A8, "GBPA busy for good", SMMUEN, 2, NEVER, 2, 0 },
    { A9, "SMMUEN does not clear", SMMUEN, 2, 0, 2, SMMUEN },
    { A9, "CMDQEN does not set", 0, 2, 0, 2, CMDQEN },
    { A9, "EVENTQEN does not set", 0, 2, 0, 2, EVTQEN },
    { A9, "SMMUEN does not set", 0, 2, 0, 2, SMMUEN },
};

static void refused(const struct boot *b)
{
    boot(b);
    const char *const nl = strchr(lines, '\n');
    const char *const reg = b->row == A9 ? "CR0" : "GBPA";

    check(!iommu_arch_present(), row, "present() is true");
    check(nl != NULL && nl[1] == '\0' && strstr(lines, "no DMA passthrough") != NULL &&
          strstr(lines, reg) != NULL, row,
          "not one line with %s and \"no DMA passthrough\": %s", reg, lines);
    sealed = true;                      /* nothing turns translation on from here */
    const u32 cr0 = REG(R_CR0);

    cur_sid = 0x10;
    check(iommu_arch_attach(&vm[1], 0x10) == -1, row, "attach after the timeout is not -1");
    gbpa_left = 1;                      /* the update ends after all: too late */
    check(iommu_arch_attach(&vm[1], 0x10) == -1, row, "attach after a late GBPA is not -1");
    check(iommu_arch_map(&vm[1], 0x40000000U, 0x40000000U, 0x1000U) == -1, row,
          "map after the timeout is not -1");
    if (timer != NULL)
        timer->fn(timer);
    step();
    check(REG(R_CR0) == cr0, row, "CR0 changed after the refusal");
}

static void *map_at(u64 pa, size_t len)
{
    return mmap((void *)(uintptr_t)pa, len, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
}

static void run(void (*fn)(void), const struct boot *b, bool ok, u32 r)
{
    int st = 0;

    fflush(stdout);
    const pid_t pid = fork();

    if (pid == 0) {
        const int end = (alarm(5), setjmp(out));    /* a loop with no access in it */

        if (end != 0)
            check(false, row, end == 1 ? "halted: %s" : "still waiting after 8 million "
                  "accesses: a wait without a limit%s", end == 1 ? lines : "");
        else if (fn != NULL)
            fn();
        else if (ok) {
            boot(b);
            up();
        } else
            refused(b);
        for (u32 i = 0; end == 0 && i < NW; i++)
            check(MEM[i] == w[i].now, MODEL, "a store to table word 0x%x was not announced", i);
        fflush(stdout);
        _exit(0);
    }
    if (pid < 0 || waitpid(pid, &st, 0) != pid || st != 0) {
        what = b != NULL ? b->what : rows[r];
        check(false, r, "the case died: wait status 0x%x", (unsigned)st);
    }
}

int main(void)
{
    res = mmap(NULL, sizeof(*res), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (res == MAP_FAILED || map_at(BOARD_SMMU_MEM_PA, NW * 8U) == MAP_FAILED ||
        map_at(BOARD_SMMUV3_BASE, REGS) == MAP_FAILED) {
        printf("FAIL smmuv3_order: the board's addresses are taken\n");
        return 1;
    }
    run(first_attach, NULL, true, A1);
    run(other_vm, NULL, true, A2);
    run(events, NULL, true, A10);
    for (u32 i = 0; i < sizeof(works) / sizeof(works[0]); i++)
        run(NULL, &works[i], true, works[i].row);
    for (u32 i = 0; i < sizeof(dead) / sizeof(dead[0]); i++)
        run(NULL, &dead[i], false, dead[i].row);
    for (u32 r = 0; r < NROWS; r++) {
        tests_run++;
        if (res->failed[r] != 0U || res->ran[r] == 0U) {
            tests_failed++;
            printf("smmuv3_order A%u FAIL: %s\n", r, rows[r]);
        }
    }
    printf("smmuv3_order: %d run, %d failed\n", tests_run, tests_failed);
    return tests_failed != 0;
}

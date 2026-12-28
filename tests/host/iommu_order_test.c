/* SPDX-License-Identifier: BSD-3-Clause */
/* What an IOMMU finds in memory while its tables are edited: the real VT-d
 * driver (vtd.c, vtd_tbl.c, npt.c, pgpool.c), or with ORDER_AMD the real
 * AMD-Vi one (amd_iommu.c, amdvi_tbl.c, pgpool.c), on a model of the cache.
 * The driver is built with -fsanitize=thread but no libtsan: the callbacks
 * are here, so every store is a step of the model, and so is every clflush
 * (iommu_order_asm.h). For each word of the driver's .bss (section drvbss)
 * the model keeps every value memory may hold: the one last written back
 * and all stored since, as a dirty line may be evicted at any time. After
 * each step the unit walks all of them. Checked:
 *   O1 a device reaches only what its VM has mapped, through driver tables;
 *   O2 a page mapped before a call and not taken back by it never faults,
 *      and one mapped by the call is there when it returns;
 *   O3 when unmap or detach returns, the unit has cached nothing of what
 *      was taken back since the invalidation it waited for;
 *   O4 a blocked device never translates, no context entry or DTE is half
 *      new;
 *   O5 no store to the driver's memory escaped the model.
 * Not modelled: mfence (a clflush is done at once), the interrupt tables,
 * the compiler's store order in the uninstrumented product.
 * argv[1]: seed of the random steps, argv[2]: how many. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <types.h>
#include <hv_timer.h>
#include <iommu.h>
#include <vm.h>

#define REGS   0xFED90000ULL
#define REG32(o) (*(volatile u32 *)(REGS + (o)))
#define REG64(o) (*(volatile u64 *)(REGS + (o)))
#define CUR(a) (*(volatile u64 *)(uintptr_t)(a))
#define ADDR   0x000FFFFFFFFFF000ULL
#define PAGE   0x1000ULL
#define M2     0x200000ULL
#define JUNK   0x6BAD0BAD0BAD0E07ULL    /* what the loader left; .bss was zeroed in the cache */
#define NDEV   3U
#define NSEG   24U
#define NHELD  128U
#define NVAL   8U
#define RAM(v) ((u64)(v) << 32)         /* VM v's pages: hpa >> 32 names it */

/* ---- the two units ---- */

#ifdef ORDER_AMD
#define UNIT      "AMD-Vi"
#define UNIT_ACPI "IVRS"
#define UNIT_ON   ((REG64(0x18) & 1U) != 0U)
#define CTX       "DTE"
#define CTX_SNOOP ((REG64(0x18) & (1U << 10)) != 0U)    /* Control.Coherent */
#define PT_SNOOP  true                                  /* DTE.SD = 0 */
static bool is_leaf(u64 e, u32 lvl) { (void)lvl; return ((e >> 9) & 7U) == 0U; }
static bool ctx_valid(u64 e)        { return (e & 3U) == 3U; }      /* else untranslated */
static bool ctx_on(u64 e)           { return ((e >> 61) & 3U) != 0U; }
static bool ctx_whole(u64 ce, u32 v)
{
    return (CUR(ce + 8U) & 0xFFFFU) == v + 1U && (CUR(ce + 16U) & 1U) != 0U;
}
#else
#define UNIT      "VT-d"
#define UNIT_ACPI "DMAR"
#define UNIT_ON   ((REG32(0x1C) >> 31) != 0U)
#define CTX       "context entry"
#define CTX_SNOOP false                                 /* ECAP.C = 0 */
#define PT_SNOOP  false
static bool is_leaf(u64 e, u32 lvl) { return lvl == 0U || (e & 0x80U) != 0U; }
static bool ctx_valid(u64 e)        { (void)e; return true; }
static bool ctx_on(u64 e)           { return (e & 1U) != 0U; }
static bool ctx_whole(u64 ce, u32 v) { return CUR(ce + 8U) == (2U | (u64)(v + 1U) << 8); }
#endif

/* ---- memory ---- */

struct word { u32 n; bool lost; u64 v[NVAL]; };
extern char __start_drvbss[], __stop_drvbss[];
static struct word *mem;
static u64 lo, hi, step;
static const char *what = "init";
static u8 *used;                        /* per page: the VMs whose tables were there */

static bool in(u64 a) { return a >= lo && a < hi; }
static struct word *word(u64 a) { return &mem[(a - lo) / 8U]; }

static void __attribute__((noreturn, format(printf, 1, 2))) die(const char *f, ...)
{
    va_list a;

    printf("FAIL iommu_order %s [%s] step %lu: ", UNIT, what, step);
    va_start(a, f);
    vprintf(f, a);
    va_end(a);
    printf("\n");
    exit(1);
}

/* An address or entry, without what ASLR changes. */
static const char *name(u64 a, u32 v)
{
    static char b[8][64];
    static u32 n;
    char *s = b[n++ % 8U];
    u64 off = (a & (ADDR | (PAGE - 1U))) - lo;
    u32 o = in(a & ADDR) ? used[off / PAGE] & ~(1U << v) : 0U;

    if (!in(a & ADDR))
        snprintf(s, 64, "0x%lx%s", a, a == JUNK ? " (boot junk)" : "");
    else if (o == 0U)
        snprintf(s, 64, "bss+0x%lx", off);
    else
        snprintf(s, 64, "bss+0x%lx (once VM%d's)", off, __builtin_ctz(o));
    return s;
}

static void may_hold(u64 a, u64 v)
{
    struct word *w = word(a);

    for (u32 i = 0; i < w->n; i++)
        if (w->v[i] == v)
            return;
    if (w->n == NVAL) {                 /* the queue: never flushed, always snooped */
        memmove(w->v, w->v + 1, sizeof(w->v) - sizeof(w->v[0]));
        w->n--;
        w->lost = true;
    }
    w->v[w->n++] = v;
}

/* What a read of the word may return; *one is room for the snooped value. */
static u32 vals(u64 a, bool snoop, const u64 **v, u64 *one)
{
    *one = CUR(a);
    *v = snoop ? one : word(a)->v;
    if (!snoop && word(a)->lost)
        die("bss+0x%lx is walked, but was stored more than %u times unflushed", a - lo, NVAL);
    return snoop ? 1U : word(a)->n;
}

/* ---- what each VM has, and what the unit may have cached ---- */

/* sure: must be reachable now. Since the unit last forgot the VM --
 * seen: it reached part of it; hole: an end of it could fault. */
static struct seg { u64 gpa, hpa, len; bool on, sure, seen, hole; } segs[NR_VMS][NSEG];
static const u32 devs[NDEV] = { 0x20, 0x28, 0x130 };
static u32 owner[NDEV];                 /* VM id, 0: blocked */
static bool live[NDEV];                 /* attach has returned */
static u64 cached[NDEV];                /* the root in a cached context entry / DTE */
static struct held { u64 t, gpa, from, step; u32 lvl, vm; } held[NHELD];
static u32 nheld, reused;

static void forget(u32 v)               /* 0: every VM */
{
    u32 n = 0;

    for (u32 i = 0; i < nheld; i++)
        if (v != 0U && held[i].vm != v)
            held[n++] = held[i];
    nheld = n;
    for (u32 m = 0; m < NR_VMS; m++)
        for (u32 i = 0; i < NSEG && (v == 0U || m == v); i++)
            segs[m][i].seen = segs[m][i].hole = false;
}

static bool allowed(u32 v, u64 gpa, u64 hpa, u64 len)
{
    for (u64 end = gpa + len; gpa < end; ) {
        struct seg *s = segs[v];

        while (s < &segs[v][NSEG] && !(s->on && gpa >= s->gpa && gpa < s->gpa + s->len))
            s++;
        if (s == &segs[v][NSEG] || s->hpa + (gpa - s->gpa) != hpa)
            return false;
        s->seen = true;
        hpa += s->gpa + s->len - gpa;
        gpa = s->gpa + s->len;
    }
    return true;
}

/* O1: everything the table at t may lead to; `from` is the entry naming it. */
static void walk(u32 v, u64 t, u32 lvl, u64 gpa, u64 from)
{
    u64 size = PAGE << (9U * lvl), one;
    struct held *h = held;
    const u64 *val;

    while (h < &held[nheld] && !(h->t == t && h->lvl == lvl && h->vm == v && h->gpa == gpa))
        h++;
    if (h == &held[nheld]) {
        if (nheld++ == NHELD)
            die("NHELD is too small");
        *h = (struct held){ t, gpa, from, 0, lvl, v };
        reused += (used[(t - lo) / PAGE] & ~(1U << v)) != 0U;
        used[(t - lo) / PAGE] |= (u8)(1U << v);
    }
    if (h->step == step)
        return;
    h->step = step;
    for (u32 i = 0; i < 512U; i++) {
        for (u32 k = vals(t + 8U * i, PT_SNOOP, &val, &one); k-- > 0U; ) {
            u64 e = val[k], g = gpa + i * size;
            bool leaf = is_leaf(e, lvl);

            if ((e & 1U) == 0U)
                continue;
            if (leaf ? !allowed(v, g, e & ADDR, size) : !in(e & ADDR))
                die("VM%u's device reaches what is not its VM's at gpa 0x%lx: entry %s names "
                    "level %u table %s, where memory may still hold [%u] = %s", v, g,
                    name(from, v), lvl, name(t, v), i, name(e, v));
            if (!leaf)
                walk(v, e & ADDR, lvl - 1U, g, t + 8U * i);
        }
    }
}

/* The entry at which a walk of gpa from t may miss hpa, or 0. */
static u64 miss(u64 t, u32 lvl, u64 gpa, u64 hpa)
{
    u64 a = t + 8U * ((gpa >> (12U + 9U * lvl)) & 511U), one, r = 0;
    u64 mask = (PAGE << (9U * lvl)) - 1U;
    const u64 *val;

    for (u32 k = vals(a, PT_SNOOP, &val, &one); k-- > 0U && r == 0U; ) {
        if ((val[k] & 1U) == 0U)
            r = a;
        else if (is_leaf(val[k], lvl))
            r = (val[k] & ADDR & ~mask) + (gpa & mask) == hpa ? 0U : a;
        else
            r = miss(val[k] & ADDR, lvl - 1U, gpa, hpa);
    }
    return r;
}

static u64 ctx_addr(u32 dev)
{
#ifdef ORDER_AMD
    return (REG64(0) & ADDR) + dev * 32U;
#else
    u64 r = (REG64(0x20) & ADDR) + (dev >> 8) * 16U;

    if (word(r)->n != 1U)
        die("the root entry of bus %u may not be in memory", dev >> 8);
    return (word(r)->v[0] & ADDR) + (dev & 0xFFU) * 16U;
#endif
}

static void look(u32 d)
{
    u64 ce = ctx_addr(devs[d]), one;
    const u64 *val;
    u32 v = owner[d];

    for (u32 k = vals(ce, CTX_SNOOP, &val, &one); k-- > 0U; ) {
        u64 e = val[k];

        if (!ctx_valid(e) || (v == 0U && ctx_on(e)))
            die("device 0x%x is not blocked: its " CTX " bss+0x%lx may be %s in memory, %s in "
                "the cache", devs[d], ce - lo, name(e, v), name(CUR(ce), v));
        if (live[d] && !ctx_on(e))
            die("device 0x%x is VM%u's, but its " CTX " may be %s in memory", devs[d], v,
                name(e, v));
        if (ctx_on(e))
            cached[d] = e & ADDR;
        for (struct seg *s = segs[v]; live[d] && s < &segs[v][NSEG]; s++) {
            u64 a = !s->on ? 0U : miss(e & ADDR, 3, s->gpa, s->hpa), z = s->len - PAGE;

            if (s->on && a == 0U)
                a = miss(e & ADDR, 3, s->gpa + z, s->hpa + z);
            if (a != 0U && s->sure)
                die("VM%u's device may fault in 0x%lx + 0x%lx, which it has: entry %s may be stale "
                    "in memory (%s in the cache)", v, s->gpa, s->len, name(a, v), name(CUR(a), v));
            s->hole |= a != 0U;
        }
    }
    if (v != 0U && ctx_on(CUR(ce)) && !ctx_whole(ce, v))
        die("half of device 0x%x's " CTX " is new", devs[d]);
    if (cached[d] != 0U)
        walk(v, cached[d], 3, 0, ce);
}

static void unit(void)
{
    step++;
    if (!UNIT_ON)
        return;
    for (u32 d = 0; d < NDEV; d++)
        look(d);
    for (u32 i = 0; i < nheld; i++)     /* tables reached before, still cached */
        walk(held[i].vm, held[i].t, held[i].lvl, held[i].gpa, held[i].from);
}

/* The driver reads *p: if that is the status its last command writes, the
 * unit does the commands now, no earlier. Its own writes are coherent. */
static void poll(u64 p)
{
#ifdef ORDER_AMD
    u32 h = REG32(0x2000), tail = REG32(0x2008);
    u64 q = REG64(8) & ADDR;

    if (h == tail || (CUR(q + (tail - 16U) % 4096U) & 0xFFFFFFFFFFFF8ULL) != p)
        return;
    for (; h != tail; h = (h + 16U) % 4096U) {
        u64 a = CUR(q + h), b = CUR(q + h + 8U);

        if ((a >> 60) == 1U) {
            CUR(p) = b;
            may_hold(p, b);
        }
        for (u32 d = 0; d < NDEV; d++)
            if ((a >> 60) == 8U || ((a >> 60) == 2U && (a & 0xFFFFU) == devs[d]))
                cached[d] = 0;
        if ((a >> 60) == 3U && b == 0x7FFFFFFFFFFFF003ULL && ((a >> 32) & 0xFFFFU) != 0U)
            forget((u32)((a >> 32) & 0xFFFFU) - 1U);
        if ((a >> 60) == 8U)
            forget(0);
        unit();
    }
    REG32(0x2000) = h;
#else
    static u32 h;
    u32 tail = REG32(0x88);
    u64 q = REG64(0x90) & ADDR;

    if (h == tail || CUR(q + (tail - 16U) % 4096U + 8U) != p)
        return;
    for (; h != tail; h = (h + 16U) % 4096U) {
        u64 a = CUR(q + h);

        if ((a & 0xFU) == 5U) {
            *(volatile u32 *)(uintptr_t)p = (u32)(a >> 32);
            may_hold(p & ~7ULL, CUR(p & ~7ULL));
        }
        if ((a & 0x3FU) == 0x11U)
            memset(cached, 0, sizeof(cached));
        if ((a & 0x3FU) == 0x12U)
            forget(0);
        unit();
    }
#endif
}

/* ---- the driver's stores and flushes ---- */

static u64 pend;                        /* a callback comes before its store */
static u32 pend_n;

static void commit(void)
{
    u64 a = pend & ~7ULL, end = pend + pend_n;

    pend = 0;
    if (a >= REGS && a < REGS + 0x3000U) {
#ifndef ORDER_AMD
        REG32(0x1C) = REG32(0x18);      /* GSTS follows GCMD */
#endif
        unit();
    } else if (in(a)) {
        for (; a < end; a += 8U)
            may_hold(a, CUR(a));
        unit();
    }
}

static void load(void *p)
{
    commit();
    poll((u64)(uintptr_t)p);
}

static void store(void *p, u64 n)
{
    commit();
    pend = (u64)(uintptr_t)p;
    pend_n = (u32)n;
}

void order_flush(u64 a);
void order_flush(u64 a)
{
    bool dirty = false;

    commit();
    for (u64 w = a & ~63ULL; in(a) && w < (a & ~63ULL) + 64U; w += 8U) {
        dirty |= word(w)->n != 1U;
        *word(w) = (struct word){ .n = 1, .v = { CUR(w) } };
    }
    if (dirty)
        unit();
}
__asm__(".text\n.globl order_clflush\norder_clflush:\n"
    "push %rax\npush %rcx\npush %rdx\npush %rsi\npush %r8\npush %r9\npush %r10\npush %r11\n"
    "push %rbp\n"
    "mov %rsp,%rbp\nand $-16,%rsp\ncall order_flush\nmov %rbp,%rsp\n"
    "pop %rbp\n"
    "pop %r11\npop %r10\npop %r9\npop %r8\npop %rsi\npop %rdx\npop %rcx\npop %rax\nret\n");

/* A callback missing here does not link. */
#define RW(n) \
    void __tsan_read##n(void *p);  void __tsan_read##n(void *p)  { load(p); } \
    void __tsan_write##n(void *p); void __tsan_write##n(void *p) { store(p, n); }
#define UNALIGNED(n) \
    void __tsan_unaligned_read##n(void *p); \
    void __tsan_unaligned_read##n(void *p) { load(p); } \
    void __tsan_unaligned_write##n(void *p); \
    void __tsan_unaligned_write##n(void *p) { store(p, n); }
RW(1) RW(2) RW(4) RW(8) RW(16) UNALIGNED(2) UNALIGNED(4) UNALIGNED(8) UNALIGNED(16)
#define ATOMIC(n) \
    u##n __tsan_atomic##n##_load(const volatile u##n *p, int o); \
    u##n __tsan_atomic##n##_load(const volatile u##n *p, int o) { (void)o; commit(); return *p; } \
    void __tsan_atomic##n##_store(volatile u##n *p, u##n v, int o); \
    void __tsan_atomic##n##_store(volatile u##n *p, u##n v, int o) \
    { (void)o; store((void *)(uintptr_t)p, n / 8); *p = v; commit(); } \
    u##n __tsan_atomic##n##_fetch_add(volatile u##n *p, u##n v, int o); \
    u##n __tsan_atomic##n##_fetch_add(volatile u##n *p, u##n v, int o) \
    { u##n r = *p; __tsan_atomic##n##_store(p, r + v, o); return r; }
ATOMIC(32) ATOMIC(64)
void __tsan_init(void);            void __tsan_init(void) {}
void __tsan_func_entry(void *p);   void __tsan_func_entry(void *p) { (void)p; commit(); }
void __tsan_func_exit(void);       void __tsan_func_exit(void) { commit(); }
void __tsan_read_range(void *p, unsigned long n);
void __tsan_read_range(void *p, unsigned long n) { (void)p; (void)n; commit(); }
void __tsan_write_range(void *p, unsigned long n);
void __tsan_write_range(void *p, unsigned long n) { store(p, n); }

/* ---- the hypervisor around the driver ---- */

void x86_iommu_init(void);
struct vm vm[NR_VMS];
u32 pci_n_pdevs;
char pci_pdevs[64];

int printk(const char *f, ...) { (void)f; return 0; }
void cpu_arch_halt(void) { die("the driver halted: a command never completed"); }
u64 cpu_arch_now(void) { return 0; }
u64 cpu_arch_timer_freq(void) { return 0; }
void hv_timer_add(struct hv_timer *t, u32 p, u64 d) { (void)t; (void)p; (void)d; }
void iommu_fault(u32 d, u64 a, bool w) { (void)d; (void)a; (void)w; }
u32 iommu_fault_count(u32 d, u32 k, const char **w) { (void)d; (void)k; *w = ""; return 0; }
bool pci_pt_hyp(const void *p);
bool pci_pt_hyp(const void *p) { (void)p; return false; }
u32 pci_cfg_read(u16 b, u32 o, u32 s);
u32 pci_cfg_read(u16 b, u32 o, u32 s) { (void)b; (void)o; (void)s; return ~0U; }

const u8 *acpi_find(const char *sig);
const u8 *acpi_find(const char *sig)
{
    static u8 t[72] = {
        [4] = 72,
#ifdef ORDER_AMD
        [48] = 0x10, [50] = 24, [52] = 2, [58] = 0xD9, [59] = 0xFE,
#else   /* a DRHD for all of segment 0, and its I/O APIC */
        [50] = 24, [52] = 1, [58] = 0xD9, [59] = 0xFE, [64] = 3, 8, [69] = 0xF0, 0x1F, 7,
#endif
    };
    return memcmp(sig, UNIT_ACPI, 4) == 0 ? t : NULL;
}

/* ---- the cases ---- */

static u32 refused;

static void done(void)                  /* a hook returned: O5, then O1, O2, O4 */
{
    commit();
    for (u64 a = lo; a < hi; a += 8U) {
        u32 i = 0;

        while (i < word(a)->n && word(a)->v[i] != CUR(a))
            i++;
        if (i == word(a)->n)
            die("a store to bss+0x%lx escaped the model: is the driver instrumented?", a - lo);
    }
    unit();
}

static u32 dev_of(u32 v)                /* its index, or NDEV */
{
    u32 d = 0;

    while (d < NDEV && owner[d] != v)
        d++;
    return d;
}

static void detach(u32 d)
{
    u32 v = owner[d];

    live[d] = false;
    for (u32 i = 0; i < NSEG; i++)
        segs[v][i].sure = false;
    iommu_arch_detach(devs[d]);
    done();
    if (cached[d] != 0U)
        die("detach returned with device 0x%x's " CTX " still cached", devs[d]);
    for (u32 i = 0; i < nheld; i++)
        if (held[i].vm == v)
            die("detach returned with VM%u's table %s still cached", v, name(held[i].t, v));
    owner[d] = 0;
    done();
}

static void clear(u32 v)                /* as iommu.c: detached first */
{
    if (dev_of(v) != NDEV)
        detach(dev_of(v));
    iommu_arch_unmap_all(&vm[v]);
    memset(segs[v], 0, sizeof(segs[v]));
    done();
}

static bool attach(u32 v, u32 d)
{
    owner[d] = v;
    live[d] = iommu_arch_attach(&vm[v], devs[d]) == 0;
    if (!live[d]) {
        refused++;
        owner[d] = 0;
    }
    done();
    return live[d];
}

static struct seg *seg_new(u32 v, u64 gpa, u64 hpa, u64 len, bool sure)
{
    struct seg *s = segs[v];

    while (s->on)
        if (++s == &segs[v][NSEG])
            die("NSEG is too small");
    *s = (struct seg){ .gpa = gpa, .hpa = hpa, .len = len, .on = true, .sure = sure };
    return s;
}

/* A refused call: VT-d's changed nothing, AMD-Vi's may have done a part,
 * and iommu.c blocks the VM. */
static void refuse(u32 v)
{
    refused++;
#ifdef ORDER_AMD
    clear(v);
#else
    (void)v;
#endif
}

static bool map(u32 v, u64 gpa, u64 hpa, u64 len)
{
    struct seg *s = seg_new(v, gpa, hpa, len, false);
    bool ok = iommu_arch_map(&vm[v], gpa, hpa, len) == 0;

    commit();
    unit();
    if (ok && s->hole)
        die("map returned, but the unit may have cached 0x%lx as absent", gpa);
    s->sure = ok;
    if (!ok) {
        refuse(v);
        s->on = false;
    }
    done();
    return ok;
}

static bool unmap(u32 v, struct seg *s, u64 off, u64 len)
{
    struct seg o = *s;
    bool ok;

    s->on = false;
    if (off != 0U)
        (void)seg_new(v, o.gpa, o.hpa, off, true);
    if (off + len != o.len)
        (void)seg_new(v, o.gpa + off + len, o.hpa + off + len, o.len - off - len, true);
    s = seg_new(v, o.gpa + off, o.hpa + off, len, false);
    s->seen = o.seen;
    unit();
    ok = iommu_arch_unmap(&vm[v], o.gpa + off, len) == 0;
    commit();
    unit();
    if (ok && s->seen)
        die("unmap returned, but the unit may have cached 0x%lx + 0x%lx", s->gpa, len);
    s->on = !ok;
    s->sure = !ok;
    if (!ok)
        refuse(v);
    done();
    return ok;
}

#define MUST(c) do { if (!(c)) die("%s", #c); } while (0)

static void directed(void)
{
    struct seg *s = segs[3];

    what = "static VM1";
    MUST(map(1, 0x1000000, RAM(1), 4 * M2) && attach(1, 0));
    what = "VM2, scattered pages";
    for (u32 i = 0; i < 3U; i++)
        MUST(map(2, 0x8000000 + i * M2, RAM(2) + PAGE + i * M2, 2 * PAGE));
    MUST(attach(2, 1));
    what = "VM2 goes";
    clear(2);
    what = "VM3 gets a device, then RAM, in VM2's old table pages";
    reused = 0;
    MUST(attach(3, 1) && map(3, 0x8000000, RAM(3), M2));
    MUST(map(3, 0x8000000 + M2, RAM(3) + M2 + PAGE, 2 * PAGE));         /* a new PT */
    MUST(map(3, 0x40000000, RAM(3) + 2 * M2 + PAGE, PAGE));             /* a new PD, PT */
    MUST(reused != 0U || !"no table page was used again");
    what = "part of VM3's RAM is taken back";
    MUST(unmap(3, &s[1], PAGE, PAGE));
#ifndef ORDER_AMD
    what = "a 2 MB block is split under a live device";
    MUST(s[0].len == M2 && unmap(3, &s[0], 5 * PAGE, 2 * PAGE));
#endif
    what = "the table pool runs out";
    for (u64 g = 1ULL << 39; map(3, g, RAM(3) + 8 * M2, PAGE); g += M2) {
    }                                   /* the first: a new PDPT, PD, PT */
#ifndef ORDER_AMD
    MUST(!map(3, 0x40000000 + M2 - PAGE, RAM(3) + PAGE, 2 * PAGE));     /* half of it fits */
    MUST(!unmap(1, &segs[1][0], PAGE, PAGE));                           /* no split */
#endif
    clear(1);
    clear(3);
}

static void random_steps(u32 n)
{
    what = "random";
    while (n-- > 0U) {
        u32 v = 1U + (u32)rand() % 3U, op = (u32)rand() % 8U, used_segs = 0;
        u64 len = rand() % 3 != 0 ? PAGE * (1U + (u32)rand() % 3U) : M2;
        u64 gpa = ((u64)(rand() % 3) << 30) + (u32)rand() % 4U * M2;
        u64 hpa = RAM(v) + (u32)rand() % 512U * M2;
        struct seg *some = NULL;
        bool hit = false;

        if (len != M2) {
            gpa += PAGE * ((u32)rand() % 509U);
            hpa += PAGE * ((u32)rand() % 509U);
        }
        for (struct seg *s = segs[v]; s < &segs[v][NSEG]; s++) {
            used_segs += s->on;
            hit |= s->on && gpa < s->gpa + s->len && s->gpa < gpa + len;
            if (s->on && (some == NULL || rand() % 3 == 0))
                some = s;
        }
        if (op < 4U && !hit && used_segs < NSEG - 4U) {
            (void)map(v, gpa, hpa, len);
        } else if (op >= 4U && op < 6U && some != NULL && used_segs < NSEG - 4U) {
            u64 np = some->len / PAGE, first = (u32)rand() % np;

            (void)unmap(v, some, first * PAGE, (1U + (u32)rand() % (np - first)) * PAGE);
        } else if (op == 6U && dev_of(v) == NDEV) {
            (void)attach(v, v - 1U);
        } else if (op == 7U) {
            clear(v);
        }
    }
    for (u32 v = 1; v < NR_VMS; v++)
        clear(v);
}

int main(int argc, char **argv)
{
    u32 seed = argc > 1 ? (u32)atoi(argv[1]) : 1U, n = argc > 2 ? (u32)atoi(argv[2]) : 60U;

    lo = (u64)(uintptr_t)__start_drvbss & ~(PAGE - 1U);
    hi = ((u64)(uintptr_t)__stop_drvbss + 7U) & ~7ULL;
    mem = calloc((hi - lo) / 8U, sizeof(*mem));
    used = calloc((hi - lo) / PAGE + 1U, 1);
    if (mem == NULL || used == NULL ||
        mmap((void *)REGS, 0x3000, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)REGS)
        die("no memory, or 0x%llx is taken", REGS);
    for (u64 a = lo; a < hi; a += 8U)
        *word(a) = (struct word){ .n = 2, .v = { JUNK, CUR(a) } };
#ifdef ORDER_AMD
    REG64(0x18) = 1U << 10;             /* reset value */
    REG64(0x30) = 1U << 6;              /* INVALIDATE_IOMMU_ALL */
#else
    REG64(0x08) = (1ULL << 10) | (1ULL << 34);  /* 4-level, 2 MB pages */
    REG64(0x10) = 0xA;                  /* queue, interrupt remapping; C = 0: no snoop */
#endif
    for (u32 i = 0; i < NR_VMS; i++)
        vm[i].id = i;
    x86_iommu_init();
    done();
    MUST(iommu_arch_present() && UNIT_ON);
    directed();
    srand(seed);
    random_steps(n);
    MUST(refused != 0U);
    printf("iommu_order %s: ok, %lu steps, %u calls refused, seed %u\n", UNIT, step, refused, seed);
    return 0;
}

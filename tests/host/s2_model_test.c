/* SPDX-License-Identifier: BSD-3-Clause */
/* The five walkers of second-stage and I/O page tables (s2_table.c, npt.c
 * with its NPT, EPT and VT-d formats, amdvi_tbl.c) against one reference:
 * a sorted list of runs, address -> PA and attributes. Random map, unmap,
 * protect, lookup, set/way walk and teardown, bad arguments included, on a
 * pool of 5 to 63 pages, for every other seed of 16 at most. After each call:
 *   I1 the tables, decoded here from the architecture's formats, hold the
 *      reference: no page more or less, no stray bit, the largest leaves the
 *      addresses allow after a map;
 *   I2 the answer is the reference's; "no page" only if the pool said so;
 *   I3 a call that failed changed no translation (AMD-Vi: its caller
 *      empties the domain, iommu.c block_all; so does this test);
 *   I4 the pages in use are those the root reaches, none of them empty,
 *      each given out zeroed and freed once;
 *   I5 *flush is set if an entry a walker may have cached changed or its
 *      table page was freed, and a protect that changed nothing leaves it.
 * What the formats and the reference take from the code, not from an
 * architecture: which PAT index is which type (NPT), FC in AMD-Vi leaves.
 * Not covered: PAs a CPU's PARange or MAXPHYADDR refuses, the order of the
 * stores (iommu_order_test), 1 GB leaves on x86 (never made).
 * S2MODEL_SEED, S2MODEL_SEEDS, S2MODEL_STEPS, S2MODEL_FMT (a name below). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <vm_mem.h>
#include <pgpool.h>
#include "s2_table.h"
#include "npt.h"
#include "ept.h"
#include "vtd_tbl.h"
#include "amdvi_tbl.h"

#define PG    0x1000ULL
#define MB2   0x200000ULL
#define GB1   0x40000000ULL
#define NP    CONFIG_PGTABLE_POOL_PAGES
#define ENTS  512U
#define EINV  (-1)                      /* every walker's EINVAL and ENOMEM */
#define ENOM  (-2)
_Static_assert(S2_EINVAL == EINV && NPT_EINVAL == EINV && AMDVI_EINVAL == EINV &&
               S2_ENOMEM == ENOM && NPT_ENOMEM == ENOM && AMDVI_ENOMEM == ENOM, "one set of codes");
#define ULL(x) ((unsigned long long)(x))

int printk(const char *fmt, ...) { (void)fmt; return 0; }
void vtd_publish(const u64 *t) { (void)t; }

static u64 rng;
static u64 rnd(u64 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng % n;
}

/* attributes in the reference: write, execute, the VM_MEM_* type */
#define A_W    1U
#define A_X    2U
#define A_DEV  (1U << 2)
#define A_WC   (2U << 2)
#define A_TYPE (3U << 2)
#define A_BAD  0xFFU                    /* no attribute word at all: refused */

/* ---- the formats ----------------------------------------------------------- */
static struct pg_pool pool;
static u64 mem[NP][ENTS] __attribute__((aligned(4096)));
static u64 *root;

static u32 prot(u32 at)
{
    if (at == A_BAD)
        return VM_MEM_W;                /* R missing */
    return VM_MEM_R | ((at & A_W) != 0U ? VM_MEM_W : 0U) | ((at & A_X) != 0U ? VM_MEM_X : 0U) |
           ((at >> 2) << VM_MEM_TYPE_SHIFT);
}

/* Levels here: 0 holds 4 KB leaves, 1 2 MB, 2 1 GB. The descriptor of a leaf
 * and of a table entry, written from the architecture's field list; `at` is
 * one of the values at_ok() lets through. */
struct fmt {
    const char *name;
    u32 top, max_leaf;                  /* the root's level, the highest with leaves */
    u64 ia_limit, pa_limit;
    bool rw_only;                       /* no attributes: a device's domain */
    u64 (*leaf)(u32 lvl, u32 at);
    u64 table_bits, table_ignored;      /* of a table entry; bits it may have besides */
    int (*map)(u64 ia, u64 pa, u64 len, u32 at, bool *flush);
    int (*unmap)(u64 ia, u64 len, bool *flush);
    int (*protect)(u64 ia, u64 len, u32 at, bool *flush);
    int (*look)(u64 ia, bool write, u64 *pa);
    bool (*writes)(u32 at);             /* what look's `write` accepts */
    void (*teardown)(void);
};
static const struct fmt *f;

/* ARM DDI0487 D8.3: MemAttr [5:2], S2AP [7:6], SH [9:8], AF 10, XN 54 */
static u64 arm_leaf(u32 lvl, u32 at, u64 wb)
{
    u64 type = (at & A_TYPE) == A_DEV ? 1ULL << 2 | 2ULL << 8 :     /* Device-nGnRE, OSH */
               (at & A_TYPE) == A_WC  ? 5ULL << 2 | 3ULL << 8 :     /* Normal NC, ISH */
                                        wb << 2 | 3ULL << 8;        /* Normal WB, ISH */

    return type | (lvl == 0U ? 3ULL : 1ULL) | 1ULL << 6 | 1ULL << 10 |
           ((at & A_W) != 0U ? 1ULL << 7 : 0U) | ((at & A_X) == 0U ? 1ULL << 54 : 0U);
}
static u64 s2_leaf(u32 lvl, u32 at)  { return arm_leaf(lvl, at, 0xFU); }
static u64 fwb_leaf(u32 lvl, u32 at) { return arm_leaf(lvl, at, 6U); }

/* APM vol. 2, 5.3 and 15.25: P, RW, US (every nested walk is a user's), PWT,
 * PCD, PS, NX; the PAT index in PCD:PWT is 0 WB, 1 WC, 3 UC (cpu init) */
static u64 npt_leaf(u32 lvl, u32 at)
{
    return 5U | ((at & A_W) != 0U ? 2U : 0U) | ((at & A_X) == 0U ? 1ULL << 63 : 0U) |
           ((at & A_TYPE) == A_DEV ? 3U << 3 : (at & A_TYPE) == A_WC ? 1U << 3 : 0U) |
           (lvl != 0U ? 1U << 7 : 0U);
}

/* SDM vol. 3C, 29.3.2: R W X, memory type [5:3], ignore PAT 6 (a guest's WC
 * must not win over a device's UC), 2 MB page 7 */
static u64 ept_leaf(u32 lvl, u32 at)
{
    return 1U | ((at & A_W) != 0U ? 2U : 0U) | ((at & A_X) != 0U ? 4U : 0U) |
           ((at & A_TYPE) == A_DEV ? 1U << 6 : (at & A_TYPE) == A_WC ? 1U << 3 : 6U << 3) |
           (lvl != 0U ? 1U << 7 : 0U);
}

/* VT-d 9.8: R, W, 2 MB page 7. AMD IOMMU 2.2.3: PR, NextLevel [11:9] (0: a
 * leaf), FC 60, IR 61, IW 62. */
static u64 vtd_leaf(u32 lvl, u32 at) { (void)at; return 3U | (lvl != 0U ? 1U << 7 : 0U); }
static u64 amd_leaf(u32 lvl, u32 at) { (void)lvl; (void)at; return 1U | 7ULL << 60; }

static u32 s2_word(u32 at)
{
    u32 w = s2_attr_from_prot(prot(at));

    if (at == A_BAD && rnd(2) != 0U)
        return 3U | S2_PROT_RW;         /* a selector there is no type for */
    return strcmp(f->name, "s2fwb") == 0 && (at & A_TYPE) == 0U ? w | S2_FWB : w;
}
static int arm_map(u64 ia, u64 pa, u64 len, u32 at, bool *fl)
{
    return s2_map(root, &pool, ia, pa, len, s2_word(at), fl);
}
static int arm_unmap(u64 ia, u64 len, bool *fl) { return s2_unmap(root, &pool, ia, len, fl); }
static int arm_protect(u64 ia, u64 len, u32 at, bool *fl)
{
    return s2_protect(root, &pool, ia, len, s2_word(at), fl);
}
static int arm_look(u64 ia, bool w, u64 *pa) { return (w ? s2_lookup_ram : s2_lookup)(root, ia, pa); }
static bool arm_writes(u32 at) { return (at & (A_W | A_TYPE)) == A_W; }     /* the VM's own RAM */
static void arm_teardown(void) { s2_teardown(root, &pool); }

static const struct npt_fmt *nf(void)
{
    return strcmp(f->name, "npt") == 0 ? &npt_fmt_svm : strcmp(f->name, "ept") == 0 ? &ept_fmt : &vtd_fmt;
}
static u64 npt_word(u32 at)
{
    if (at == A_BAD && rnd(2) != 0U)
        return 2ULL << 3;               /* no memory type used here, nor any other bit */
    return f->rw_only && at != A_BAD ? VTD_SL_W : npt_attr_from_prot(nf(), prot(at));
}
static int x86_map(u64 ia, u64 pa, u64 len, u32 at, bool *fl)
{
    return npt_map(nf(), &pool, root, ia, pa, len, npt_word(at), fl);
}
static int x86_unmap(u64 ia, u64 len, bool *fl) { return npt_unmap(nf(), &pool, root, ia, len, fl); }
static int x86_protect(u64 ia, u64 len, u32 at, bool *fl)
{
    return npt_protect(nf(), &pool, root, ia, len, npt_word(at), fl);
}
static int x86_look(u64 ia, bool w, u64 *pa)
{
    return w ? npt_lookup_access(nf(), root, ia, true, pa) : npt_lookup(root, ia, pa);
}
static bool x86_writes(u32 at) { return (at & A_W) != 0U; }
static void x86_teardown(void) { npt_teardown(&pool, root); }

/* its caller (amd_iommu.c) invalidates whatever the answer */
static int amd_map(u64 ia, u64 pa, u64 len, u32 at, bool *fl)
{
    (void)at;
    *fl = true;
    return amdvi_pt_map(&pool, root, ia, pa, len);
}
static int amd_unmap(u64 ia, u64 len, bool *fl)
{
    *fl = true;
    return amdvi_pt_unmap(&pool, root, ia, len);
}
static int amd_look(u64 ia, bool w, u64 *pa) { (void)w; return amdvi_pt_lookup(root, ia, pa); }
static void amd_teardown(void) { amdvi_pt_teardown(&pool, root); }

#define ARM(n, l) { .name = n, .top = 2, .max_leaf = 2, .ia_limit = 1ULL << 39, .pa_limit = 1ULL << 48, \
    .leaf = l, .table_bits = 3, .map = arm_map, .unmap = arm_unmap, .protect = arm_protect,             \
    .look = arm_look, .writes = arm_writes, .teardown = arm_teardown }
#define X86(n, l, tb, ti, rw) { .name = n, .top = 3, .max_leaf = 1, .ia_limit = 1ULL << 48,                  \
    .pa_limit = 1ULL << 52, .rw_only = rw, .leaf = l, .table_bits = tb, .table_ignored = ti,             \
    .map = x86_map,                                                                                      \
    .unmap = x86_unmap, .protect = x86_protect, .look = x86_look, .writes = x86_writes,                  \
    .teardown = x86_teardown }
static const struct fmt fmts[] = {
    ARM("s2", s2_leaf),
    ARM("s2fwb", fwb_leaf),
    X86("npt", npt_leaf, 7, 0, false),
    X86("ept", ept_leaf, 7, 0, false),
    X86("vtd", vtd_leaf, 3, 4, true),         /* bit 2: execute, ignored in a legacy-mode domain */
    { .name = "amdvi", .top = 3, .max_leaf = 1, .ia_limit = 1ULL << 48, .pa_limit = 1ULL << 52,
      .rw_only = true, .leaf = amd_leaf, .table_bits = 1U | 3ULL << 61, .map = amd_map,
      .unmap = amd_unmap, .look = amd_look, .writes = x86_writes, .teardown = amd_teardown },
};
#define AMD    (&fmts[5])
#define IS_ARM (f <= &fmts[1])

/* ---- failures -------------------------------------------------------------- */
static u64 seed, stepno, bad;           /* bad: in this format */
static char doing[200];

static __attribute__((format(printf, 2, 3))) void fail(const char *inv, const char *fmt, ...)
{
    va_list ap;

    if (bad++ >= 4U)
        return;
    printf("FAIL s2_model %s ", f->name);
    if (stepno == 0U)
        printf("directed");
    else
        printf("seed %llu step %llu", ULL(seed), ULL(stepno));
    printf(" [%s] %s: ", doing, inv);
    va_start(ap, fmt);
    (void)vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}
#define CHECK(c, inv, ...) do { if (!(c)) fail(inv, __VA_ARGS__); } while (0)

/* ---- the pool -------------------------------------------------------------- */
static bool live[NP], was_live[NP];
static u64 was[NP][ENTS];
static u32 made, freed;                 /* table pages, in the running call */
static bool dry;                        /* the pool refused one */

u64 *__real_pg_pool_alloc(struct pg_pool *p);
void __real_pg_pool_free(struct pg_pool *p, u64 *page);
u64 *__wrap_pg_pool_alloc(struct pg_pool *p);
void __wrap_pg_pool_free(struct pg_pool *p, u64 *page);

static u32 page_of(const u64 *t)        /* NP: none of the pool's */
{
    u64 off = (u64)(uintptr_t)t - (u64)(uintptr_t)mem;

    return off < sizeof(mem) && off % PG == 0U ? (u32)(off / PG) : NP;
}

u64 *__wrap_pg_pool_alloc(struct pg_pool *p)
{
    u64 *t = __real_pg_pool_alloc(p);
    u32 i = page_of(t);

    if (t == NULL) {
        dry = true;
        return NULL;
    }
    CHECK(i < NP && !live[i], "I4", "page %u given out twice", i);
    for (u32 k = 0; k < ENTS; k++)
        if (t[k] != 0U) {
            CHECK(false, "I4", "page %u given out with 0x%llx in it", i, ULL(t[k]));
            break;
        }
    live[i] = true;
    made++;
    return t;
}

void __wrap_pg_pool_free(struct pg_pool *p, u64 *t)
{
    u32 i = page_of(t);

    CHECK(i < NP && live[i], "I4", "page %u freed, not in use", i);
    if (i < NP)
        live[i] = false;
    freed++;
    __real_pg_pool_free(p, t);
}

/* ---- the reference --------------------------------------------------------- */
struct run { u64 ia, len, pa, at; };    /* no padding: compared by memcmp */
#define NREF 4096U
static struct run ref[NREF], obs[NP * ENTS];
static u32 nref, nobs;

/* append r, merged with the run before it where they are one */
static void push(struct run *a, u32 *n, struct run r)
{
    struct run *l = *n != 0U ? &a[*n - 1U] : NULL;

    if (r.len == 0U)
        return;
    if (l != NULL && l->ia + l->len == r.ia && l->pa + l->len == r.pa && l->at == r.at)
        l->len += r.len;
    else
        a[(*n)++] = r;
}

enum op { MAP, UNMAP, PROTECT, LOOK, WALK, TEARDOWN, NOPS };
static const char *const op_name[NOPS] = { "map", "unmap", "protect", "lookup", "walk", "teardown" };

static void ref_do(enum op op, u64 ia, u64 len, u64 pa, u32 at)
{
    static struct run o[NREF];
    u32 n = 0;
    bool todo = op == MAP;
    struct run new = { ia, len, pa, at };

    for (u32 i = 0; i < nref; i++) {
        struct run r = ref[i];
        u64 lo = r.ia > ia ? r.ia : ia, hi = r.ia + r.len < ia + len ? r.ia + r.len : ia + len;

        if (todo && r.ia > ia) {
            push(o, &n, new);
            todo = false;
        }
        if (lo >= hi) {                 /* no byte of it */
            push(o, &n, r);
            continue;
        }
        push(o, &n, (struct run){ r.ia, lo - r.ia, r.pa, r.at });
        if (op == PROTECT)
            push(o, &n, (struct run){ lo, hi - lo, r.pa + (lo - r.ia), at });
        push(o, &n, (struct run){ hi, r.ia + r.len - hi, r.pa + (hi - r.ia), r.at });
    }
    if (todo)
        push(o, &n, new);
    memcpy(ref, o, n * sizeof(*o));
    nref = n;
}

static u64 mapped(u64 ia, u64 len)      /* bytes of [ia, ia + len) */
{
    u64 sum = 0;

    for (u32 i = 0; i < nref; i++) {
        u64 lo = ref[i].ia > ia ? ref[i].ia : ia;
        u64 hi = ref[i].ia + ref[i].len < ia + len ? ref[i].ia + ref[i].len : ia + len;

        sum += hi > lo ? hi - lo : 0U;
    }
    return sum;
}

/* ---- the tables, decoded --------------------------------------------------- */
#define ADDR(d) ((d) & (IS_ARM ? 0x0000FFFFFFFFF000ULL : 0x000FFFFFFFFFF000ULL))
static bool seen[NP];
static u32 nseen;

static bool at_ok(u32 at)               /* a device is never executable */
{
    return (at & A_TYPE) != A_TYPE && ((at & A_TYPE) != A_DEV || (at & A_X) == 0U) &&
           (!f->rw_only || at == A_W);
}

/* d as a table entry of level lvl */
static bool is_table(u64 d, u32 lvl)
{
    u64 bits = f->table_bits | (f == AMD ? (u64)lvl << 9 : 0U);

    return lvl != 0U && (d & ~ADDR(~0ULL) & ~f->table_ignored) == bits;
}

static bool is_leaf(u64 d, u32 lvl, u32 *at)
{
    static u32 last;                    /* most often its neighbour's */

    if (lvl > f->max_leaf || (ADDR(d) & ((PG << 9U * lvl) - 1U)) != 0U)
        return false;
    for (u32 i = 0; i < 16U; i++) {
        *at = (last + i) % 16U;
        if (at_ok(*at) && (d & ~ADDR(~0ULL)) == f->leaf(lvl, *at)) {
            last = *at;
            return true;
        }
    }
    return false;
}

static void walk(const u64 *t, u32 lvl, u64 base)
{
    u32 p = page_of(t), used = 0, at;

    if (p >= NP || !live[p] || seen[p]) {
        CHECK(false, "I4", "the table for 0x%llx, level %u, is %s", ULL(base), lvl,
              p >= NP ? "no page of the pool" : live[p] ? "linked twice" : "a freed page");
        return;
    }
    seen[p] = true;
    nseen++;
    for (u32 i = 0; i < ENTS; i++) {
        u64 d = t[i], ia = base + ((u64)i << (12U + 9U * lvl));

        if (d == 0U)
            continue;
        used++;
        if (is_table(d, lvl))
            walk((const u64 *)(uintptr_t)ADDR(d), lvl - 1U, ia);
        else if (is_leaf(d, lvl, &at))
            push(obs, &nobs, (struct run){ ia, PG << 9U * lvl, ADDR(d), at });
        else
            CHECK(false, "I1", "0x%llx, level %u: 0x%llx is neither leaf nor table", ULL(ia), lvl, ULL(d));
    }
    CHECK(used != 0U || t == root, "I4", "the table for 0x%llx, level %u, is left empty", ULL(base), lvl);
}

static void check_tables(void)
{
    u32 i = 0;

    memset(seen, 0, sizeof(seen));
    nseen = nobs = 0;
    walk(root, f->top, 0);
    CHECK(nseen == pg_pool_used(&pool), "I4", "%u table pages in use, %u reached",
          pg_pool_used(&pool), nseen);
    while (i < nref && i < nobs && memcmp(&ref[i], &obs[i], sizeof(ref[i])) == 0)
        i++;
    if (i < nref || i < nobs) {
        struct run none = { 0, 0, 0, 0 }, r = i < nref ? ref[i] : none, o = i < nobs ? obs[i] : none;

        CHECK(false, "I1", "run %u: 0x%llx+0x%llx -> 0x%llx attr %llu, "
              "reference 0x%llx+0x%llx -> 0x%llx attr %llu",
              i, ULL(o.ia), ULL(o.len), ULL(o.pa), ULL(o.at), ULL(r.ia), ULL(r.len), ULL(r.pa), ULL(r.at));
    }
}

/* the size of the leaf that maps ia, 0: none */
static u64 leaf_size(u64 ia)
{
    const u64 *t = root;

    for (u32 lvl = f->top;; lvl--) {
        u64 d = t[(ia >> (12U + 9U * lvl)) & (ENTS - 1U)];

        if (d == 0U || !is_table(d, lvl))
            return d == 0U ? 0U : PG << 9U * lvl;
        t = (const u64 *)(uintptr_t)ADDR(d);
    }
}

/* ia is inside a leaf, not at its start */
static bool cuts(u64 ia)
{
    return ia < f->ia_limit && (ia & (leaf_size(ia) - 1U)) != 0U && leaf_size(ia) != 0U;
}

/* an entry that was there, in a table then in use, is not now */
static bool changed(void)
{
    for (u32 p = 0; p < NP; p++)
        for (u32 i = 0; was_live[p] && (!live[p] || memcmp(was[p], mem[p], PG) != 0) && i < ENTS; i++)
            if (was[p][i] != 0U && (!live[p] || was[p][i] != mem[p][i]))
                return true;
    return false;
}

/* ---- the calls ------------------------------------------------------------- */
static u64 cnt[NOPS][3], splits1g, whole1g, cut_amd;    /* cnt: done, refused, no page */

static bool range_ok(u64 ia, u64 len)
{
    return ((ia | len) & (PG - 1U)) == 0U && len != 0U && ia < f->ia_limit && len <= f->ia_limit - ia;
}

static void empty(void)
{
    f->teardown();
    nref = 0;
    check_tables();
}

/* one edit, with everything there is to check about it */
static int edit(enum op op, u64 ia, u64 pa, u64 len, u32 at)
{
    bool ok = range_ok(ia, len), valid, flush = false, cut = false, big = false;
    u32 used = pg_pool_used(&pool);
    int want, rc;

    (void)snprintf(doing, sizeof(doing), "%s 0x%llx+0x%llx pa 0x%llx attr %u, %u of %u pages",
                   op_name[op], ULL(ia), ULL(len), ULL(pa), at, used, pool.npages);
    if (op != UNMAP)
        ok = ok && at != A_BAD;
    if (op == MAP)
        ok = ok && (pa & (PG - 1U)) == 0U && pa < f->pa_limit && len <= f->pa_limit - pa;
    valid = ok;
    if (op == MAP)
        ok = ok && mapped(ia, len) == 0U;
    else if (f != AMD)
        ok = ok && mapped(ia, len) == len;
    if (ok && op != MAP) {
        cut = cuts(ia) || cuts(ia + len);
        big = (cuts(ia) && leaf_size(ia) == GB1) || (cuts(ia + len) && leaf_size(ia + len) == GB1);
    }
    /* amdvi_tbl.h: absent pages are fine, a part of a 2 MB leaf is refused */
    want = ok && !(f == AMD && cut) ? 0 : EINV;

    memcpy(was_live, live, sizeof(live));
    for (u32 p = 0; p < NP; p++)
        if (live[p])
            memcpy(was[p], mem[p], PG);
    made = freed = 0;
    dry = false;
    rc = op == MAP ? f->map(ia, pa, len, at, &flush) :
         op == UNMAP ? f->unmap(ia, len, &flush) : f->protect(ia, len, at, &flush);
    cnt[op][rc == 0 ? 0 : rc == EINV ? 1 : 2]++;

    if (rc == ENOM) {
        CHECK(dry, "I2", "no page, and the pool never ran out");
        /* a MAP may run out before it reaches what is in its way */
        CHECK(want == 0 || (op == MAP && valid), "I2",
              "no page for arguments to refuse");
    } else {
        CHECK(rc == want, "I2", "answer %d at 0x%llx, reference %d", rc, ULL(ia), want);
    }
    if (f == AMD) {
        cut_amd += cut;
        if (rc != 0 && valid) {         /* part of it may be done */
            empty();
            return rc;
        }
    } else if (rc != 0 && op == MAP) {
        CHECK(pg_pool_used(&pool) == used, "I3", "a failed MAP: %u table pages, %u before",
              pg_pool_used(&pool), used);
    }
    if (rc == EINV && want == EINV && op != MAP)
        CHECK(!changed() && made == 0U && freed == 0U, "I3", "a refused call changed the tables");
    if (rc == 0)                        /* X asked for a device is not given */
        ref_do(op, ia, len, pa, (at & A_TYPE) == A_DEV ? at & ~A_X : at);
    CHECK(flush || !changed(), "I5", "an entry changed, *flush is clear (answer %d)", rc);
    CHECK(flush || freed == 0U, "I5", "a table page it had linked is freed (%u), *flush is clear (answer %d)",
          freed, rc);
    CHECK(!flush || op != PROTECT || changed(), "I5", "*flush set, nothing changed");
    check_tables();
    for (u64 a = ia; rc == 0 && op == MAP && a < ia + len && bad == 0U; ) {
        u64 pos = a | (pa + (a - ia)), left = ia + len - a, g = PG;

        for (u32 l = 1; l <= f->max_leaf; l++)
            if ((pos & ((PG << 9U * l) - 1U)) == 0U && left >= PG << 9U * l)
                g = PG << 9U * l;
        CHECK(leaf_size(a) == g, "I1", "0x%llx is mapped by a 0x%llx leaf, not 0x%llx", ULL(a),
              ULL(leaf_size(a)), ULL(g));
        whole1g += g == GB1;
        a += g;
    }
    splits1g += big && rc == 0;
    return rc;
}

/* addresses near 2 MB and 1 GB lines, and the end of the address space */
static u64 any_ia(void)
{
    static const u64 at[] = { 0, GB1 - 2U * MB2, GB1, 2U * GB1, 3U * GB1 - MB2 };
    u64 b = at[rnd(5)] + rnd(4) * MB2;

    if (rnd(12) == 0U)
        b = f->ia_limit - (1U + rnd(2)) * MB2;
    switch (rnd(4)) {
    case 0:  return b;
    case 1:  return b + rnd(ENTS) * PG;
    case 2:  return b + rnd(3) * PG;
    default: return b + MB2 - PG * (1U + rnd(3));
    }
}

static u64 any_len(void)
{
    switch (rnd(8)) {
    case 0:  return GB1;
    case 1:  return GB1 + rnd(3) * MB2 + rnd(3) * PG;
    case 2:  return MB2 * (1U + rnd(4));
    case 3:  return MB2 * (1U + rnd(2)) + PG * rnd(ENTS);
    case 4:
    case 5:  return PG * (1U + rnd(8));
    default: return PG * (1U + rnd(600));
    }
}

static void random_edit(void)
{
    u64 r = rnd(9), ia = any_ia(), len = any_len(), pa;
    enum op op = r < 5U ? MAP : r < 8U || f->protect == NULL ? UNMAP : PROTECT;
    u32 at = f->rw_only ? A_W : (u32)rnd(12);

    if (op != MAP && nref != 0U && rnd(4) != 0U) {      /* something that is there */
        const struct run *m = &ref[rnd(nref)];
        u64 pages = m->len / PG;

        ia = m->ia + (rnd(2) != 0U ? PG * rnd(pages < 1024U ? pages : 1024U) : 0U);
        if (rnd(2) != 0U || len > m->ia + m->len - ia)
            len = m->ia + m->len - ia;
    }
    /* PAs from 4 GB, in step with the address or not */
    pa = GB1 * (4U + rnd(3)) + (ia & ((rnd(3) != 0U ? GB1 : MB2) - 1U)) + (rnd(4) == 0U ? PG * rnd(4) : 0U);
    if (op == MAP && rnd(6) == 0U) {
        ia = GB1 * rnd(4);
        pa = ia + 4U * GB1 + (rnd(3) == 0U ? MB2 : 0U);
        len = GB1 * (1U + rnd(2));
    }
    switch (rnd(100)) {                 /* and what must be refused */
    case 0:  ia |= 8U; break;
    case 1:  len += 1U; break;
    case 2:  len = 0; break;
    case 3:  len = 0U - ia + PG * rnd(2); break;
    case 4:  pa = f->pa_limit - PG * rnd(3); break;
    case 5:  pa |= 0x800U; break;
    case 6:  ia += f->ia_limit; break;
    case 7:  at = f == AMD ? at : A_BAD; break;
    case 8:  len = f->ia_limit - ia + PG; break;
    default: break;
    }
    (void)edit(op, ia, pa, len, at);
}

static void lookups(void)
{
    for (u32 k = 0; k < 8U; k++) {
        u64 ia = (k & 1U) != 0U && nref != 0U ? ref[rnd(nref)].ia + rnd(MB2) : any_ia() + rnd(PG);
        bool w = rnd(2) != 0U, ok = false;
        u64 want = 0, pa = 0;

        if (rnd(32) == 0U)
            ia += f->ia_limit;
        (void)snprintf(doing, sizeof(doing), "lookup 0x%llx%s", ULL(ia), w ? " to write" : "");
        for (u32 i = 0; i < nref; i++)
            if (ia - ref[i].ia < ref[i].len) {
                ok = !w || f->writes((u32)ref[i].at);
                want = ref[i].pa + (ia - ref[i].ia);
            }
        int rc = f->look(ia, w, &pa);
        cnt[LOOK][rc == 0 ? 0 : 1]++;
        CHECK((rc == 0) == ok && (rc != 0 || pa == want), "I2", "answer %d, 0x%llx; reference %s 0x%llx",
              rc, ULL(pa), ok ? "yes" : "no", ULL(want));
    }
}

/* s2_walk_wb: the write-back pages in address order, as runs of PAs */
static struct run got[NREF], exp_[NREF];
static u32 ngot, nexp;
static void add_pa(struct run *a, u32 *n, u64 pa, u64 len)
{
    if (*n != 0U && a[*n - 1U].pa + a[*n - 1U].len == pa)
        a[*n - 1U].len += len;
    else
        a[(*n)++] = (struct run){ 0, len, pa, 0 };
}
static void visit(u64 pa, u64 len, void *arg) { (void)arg; add_pa(got, &ngot, pa, len); }

static void set_way_walk(void)
{
    u64 ia = rnd(4U * GB1 / MB2) * MB2, len = MB2 * (1U + rnd(rnd(2) != 0U ? 4U : 1024U)), next, want;

    if (rnd(20) == 0U)
        ia = f->ia_limit - MB2;         /* its end, or past it */
    if (rnd(30) == 0U)
        len = rnd(2) * PG;
    (void)snprintf(doing, sizeof(doing), "walk 0x%llx+0x%llx", ULL(ia), ULL(len));
    ngot = nexp = 0;
    next = s2_walk_wb(root, ia, len, visit, NULL);
    want = ia + len;
    if (len == 0U || (len & (MB2 - 1U)) != 0U || want > f->ia_limit) {
        want = f->ia_limit;             /* refused */
        cnt[WALK][1]++;
    } else {
        u64 slot = (want - 1U) & ~(GB1 - 1U);

        for (u32 i = 0; i < nref; i++) {
            u64 lo = ref[i].ia > ia ? ref[i].ia : ia;
            u64 hi = ref[i].ia + ref[i].len < ia + len ? ref[i].ia + ref[i].len : ia + len;

            /* with FWB write-back RAM needs no cleaning, and is not visited */
            if (lo < hi && (ref[i].at & A_TYPE) == 0U && f == &fmts[0])
                add_pa(exp_, &nexp, ref[i].pa + (lo - ref[i].ia), hi - lo);
        }
        if (mapped(slot, GB1) == 0U)
            want = slot + GB1;
        cnt[WALK][nexp == 0U ? 1 : 0]++;
    }
    CHECK(next == want, "I2", "goes on at 0x%llx, reference 0x%llx", ULL(next), ULL(want));
    CHECK(ngot == nexp && memcmp(got, exp_, nexp * sizeof(*exp_)) == 0, "I2",
          "%u runs, first 0x%llx; reference %u, 0x%llx", ngot, ngot != 0U ? ULL(got[0].pa) : 0U, nexp,
          nexp != 0U ? ULL(exp_[0].pa) : 0U);
}

/* ---- directed -------------------------------------------------------------- */
static void start(u32 npages)
{
    memset(mem, 0xA5, sizeof(mem));
    memset(live, 0, sizeof(live));
    nref = 0;
    bad = 0;
    stepno = 0;
    (void)snprintf(doing, sizeof(doing), "start");
    CHECK(pg_pool_init(&pool, mem, npages) == 0, "I4", "no pool of %u pages", npages);
    root = pg_pool_alloc(&pool);
}

/* A page is mapped and unmapped again; then 2 MB go to the same place. */
static bool page_then_block(void)
{
    const u64 ia = GB1 + 4U * MB2, pa = 5U * GB1;

    start(16);
    CHECK(edit(MAP, ia + PG, pa + PG, PG, A_W) == 0 && pg_pool_used(&pool) == f->top + 1U, "setup",
          "a page needs a table at each level, %u pages in use", pg_pool_used(&pool));
    CHECK(edit(UNMAP, ia + PG, 0, PG, A_W) == 0, "setup", "the page does not go");
    CHECK(pg_pool_used(&pool) == 1U, "D1", "%u table pages kept for 0x%llx, where nothing is mapped",
          pg_pool_used(&pool) - 1U, ULL(ia));
    int rc = edit(MAP, ia, pa, MB2, A_W);
    CHECK(rc == 0 && leaf_size(ia) == MB2, "D1",
          "a 2 MB MAP at 0x%llx, where nothing is mapped: answer %d", ULL(ia), rc);
    return bad == 0U;
}

/* A MAP finds one table page, links it and then runs out: the page goes back
 * to the pool, but a walk may have cached the link. */
static bool link_then_dry(void)
{
    const u64 ia = GB1 + 4U * MB2 + PG;

    if (f == AMD)
        return true;                    /* no *flush, and it keeps the page: teardown follows */
    start(2);
    int rc = edit(MAP, ia, 5U * GB1 + PG, PG, A_W);
    CHECK(rc == ENOM && made == 1U && freed == 1U && pg_pool_used(&pool) == 1U, "setup",
          "MAP at 0x%llx: answer %d, %u table pages made, %u freed", ULL(ia), rc, made, freed);
    return bad == 0U;
}

/* ---- main ------------------------------------------------------------------ */
static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

/* a run that never got there proves nothing */
static void reached(void)
{
    static const char *const how[3] = { "done", "refused", "no page" };

    printf("s2_model %s:", f->name);
    for (u32 op = 0; op < NOPS; op++) {
        if ((op == PROTECT && f->protect == NULL) || (op == WALK && !IS_ARM))
            continue;
        printf(" %s %llu/%llu/%llu", op_name[op], ULL(cnt[op][0]), ULL(cnt[op][1]), ULL(cnt[op][2]));
        for (u32 k = 0; k < 3U; k++)
            /* lookups and walks need no page, AMD-Vi has no split */
            if (cnt[op][k] == 0U && !(k == 2U && (op >= LOOK || (op == UNMAP && f == AMD))) &&
                !(k == 1U && op == TEARDOWN) && !(k == 0U && op == WALK && f == &fmts[1]))
                fail("coverage", "no %s: %s", op_name[op], how[k]);
    }
    if (IS_ARM)
        printf(" 1 GB leaves %llu, split %llu", ULL(whole1g), ULL(splits1g));
    if (f == AMD)
        printf(" 2 MB leaves cut %llu", ULL(cut_amd));
    printf("\n");
    CHECK(!IS_ARM || (whole1g != 0U && splits1g != 0U), "coverage", "no 1 GB leaf made and split");
    CHECK(f != AMD || cut_amd != 0U, "coverage", "no 2 MB leaf cut");
}

int main(void)
{
    u64 seed0 = env("S2MODEL_SEED", 1), seeds = env("S2MODEL_SEEDS", 3), steps = env("S2MODEL_STEPS", 1000);
    const char *only = getenv("S2MODEL_FMT");
    u32 ran = 0, failed = 0;

    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    for (f = fmts; f < fmts + sizeof(fmts) / sizeof(fmts[0]); f++) {
        bool ok;

        if (only != NULL && strcmp(only, f->name) != 0)
            continue;
        ran++;
        memset(cnt, 0, sizeof(cnt));
        whole1g = splits1g = cut_amd = 0;
        ok = page_then_block();
        ok = link_then_dry() && ok;
        bad = 0;
        for (seed = seed0; seed < seed0 + seeds && bad == 0U; seed++) {
            rng = seed * 0x9E3779B97F4A7C15ULL + (u64)(f - fmts) + 1U;
            start(5U + (u32)rnd((seed & 1U) != 0U ? 12U : NP - 5U));
            for (stepno = 1; stepno <= steps && bad == 0U; stepno++) {
                u64 r = rnd(60);

                if (r == 0U) {
                    (void)snprintf(doing, sizeof(doing), "teardown");
                    cnt[TEARDOWN][0]++;
                    empty();
                } else if (r < 6U) {
                    lookups();
                } else if (r < 9U && IS_ARM) {
                    set_way_walk();
                } else {
                    random_edit();
                }
            }
            if (bad != 0U)
                break;
            (void)snprintf(doing, sizeof(doing), "the last teardown");
            empty();
            pg_pool_free(&pool, root);
            CHECK(pg_pool_used(&pool) == 0U, "I4", "%u pages lost", pg_pool_used(&pool));
        }
        /* the default run, or one long enough for any seed */
        if (bad == 0U && seeds * steps >= (seed0 == 1U ? 3000U : 30000U))
            reached();
        failed += !ok || bad != 0U;
    }
    printf("%s s2_model: seeds %llu to %llu, %llu steps, %u of %u formats failed\n",
           ran != 0U && failed == 0U ? "PASS" : "FAIL", ULL(seed0), ULL(seed0 + seeds - 1U), ULL(steps),
           failed, ran);
    return ran != 0U && failed == 0U ? 0 : 1;
}

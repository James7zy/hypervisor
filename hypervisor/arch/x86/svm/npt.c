/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * NPT editing: arm64's s2_table.c algorithm -- all-or-nothing
 * map, split-then-edit unmap / protect, empty-table reclaim -- over the x86
 * four-level format. Levels: 3 = PML4, 2 = PDPT, 1 = PD, 0 = PT. Only 2 MB
 * (PD) and 4 KB (PT) leaves; a 1 GB leaf is never made and never followed.
 * the EPT is walked here too; a struct npt_fmt (npt.h) says
 * what a leaf looks like, everything else is shared.
 * The twin of arm64's s2_table.c, kept function for function (map_leaf,
 * reclaim_path, split_at, prepare, leaf_cover ...), and deliberately not
 * merged with it: descriptor formats are ISA encodings that stay in arch/
 * (ADR-0015), and the level count, leaf sizes and leaf encoding differ, so
 * a shared walker would need a hook per format step, npt_fmt has one. A fix
 * to the shared algorithm goes into both files.
 */
#include <vm_mem.h>
#include "npt.h"

#define E_P       (1ULL << 0)                   /* EPT: R, in every entry made here */
#define E_U       (1ULL << 2)
#define E_PS      (1ULL << 7)
/* NPT: nested walks are user accesses. EPT: the same bits are R W X. */
#define E_TBL     (E_P | NPT_RW | E_U)
#define E_ADDR    0x000FFFFFFFFFF000ULL
#define GPA_LIMIT (1ULL << 48)
#define HPA_LIMIT (1ULL << 52)

static u32  idx(u64 a, u32 lvl) { return (u32)(a >> (12U + 9U * lvl)) & 511U; }
static u64 *tbl(u64 e)          { return (u64 *)(uintptr_t)(e & E_ADDR); }
/* A present entry that points to a table: PS marks a leaf at PDPT and PD. */
static bool is_table(u64 e, u32 lvl)
{
    return (e & E_P) != 0U && (lvl == 3U || (e & E_PS) == 0U);
}

/* WB UC WC: the host PAT index in PWT / PCD (0, 3, 1). */
const struct npt_fmt npt_fmt_svm = {
    .leaf = E_P | E_U, .attrs = NPT_RW | NPT_PWT | NPT_PCD | NPT_NX,
    .w = NPT_RW, .x = 0, .nx = NPT_NX, .type_mask = NPT_PWT | NPT_PCD,
    .type = { 0, NPT_PCD | NPT_PWT, NPT_PWT },
};

u64 npt_attr_from_prot(const struct npt_fmt *f, u32 prot)
{
    u32 t = (prot & VM_MEM_TYPE_MASK) >> VM_MEM_TYPE_SHIFT;

    if ((prot & ~VM_MEM_PROT_MASK) != 0U || (prot & VM_MEM_R) == 0U || t > 2U)
        return NPT_ATTR_INVALID;
    /* Device memory is never executable (as on arm64). */
    return f->type[t] | ((prot & VM_MEM_W) != 0U ? f->w : 0U) |
           ((prot & VM_MEM_X) == 0U || t == 1U ? f->nx : f->x);
}

/* Known bits only, and a memory type this code programs. */
static bool attr_ok(const struct npt_fmt *f, u64 attr)
{
    u64 t = attr & f->type_mask;

    return (attr & ~f->attrs) == 0U &&
           (t == f->type[0] || t == f->type[1] || t == f->type[2]);
}

static bool range_ok(u64 gpa, u64 len)
{
    return ((gpa | len) & (NPT_PAGE - 1U)) == 0U && len != 0U &&
           gpa < GPA_LIMIT && len <= GPA_LIMIT - gpa;
}

/* The table under entry *e (level lvl), made if absent; NULL with *rc set
 * when *e is a leaf or the pool is empty. */
static u64 *child(const struct npt_fmt *f, u64 *e, u32 lvl, struct pg_pool *pool, int *rc)
{
    if ((*e & E_P) != 0U) {
        if (!is_table(*e, lvl)) {
            *rc = NPT_EINVAL;
            return NULL;
        }
        return tbl(*e);
    }
    u64 *t = pg_pool_alloc(pool);

    if (t == NULL) {
        *rc = NPT_ENOMEM;
        return NULL;
    }
    if (f->publish != NULL)
        f->publish(t);
    *e = (u64)(uintptr_t)t | E_TBL;
    return t;
}

static int map_leaf(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa,
                    u64 hpa, u64 size, u64 attr, bool *flush)
{
    u32 leaf = size == NPT_2M ? 1U : 0U;
    u64 *e = &root[idx(gpa, 3)];
    int rc = 0;

    for (u32 lvl = 3; lvl > leaf; lvl--) {
        u64 *t = child(f, e, lvl, pool, &rc);

        if (t == NULL)
            return rc;
        e = &t[idx(gpa, lvl - 1U)];
    }
    if ((*e & E_P) != 0U)
        return NPT_EINVAL;                      /* already mapped */
    *e = hpa | f->leaf | attr | (leaf == 1U ? E_PS : 0U);
    *flush = true;
    return 0;
}

static bool table_empty(const u64 *t)
{
    for (u32 i = 0; i < 512U; i++)
        if (t[i] != 0U)
            return false;
    return true;
}

/* Free the table at parent[i] (level lvl) if it is empty. */
static void reclaim(struct pg_pool *pool, u64 *parent, u32 i, u32 lvl)
{
    if (!is_table(parent[i], lvl) || !table_empty(tbl(parent[i])))
        return;
    pg_pool_free(pool, tbl(parent[i]));
    parent[i] = 0;
}

/* Empty tables on the walk to gpa back to the pool, bottom up. */
static void reclaim_path(struct pg_pool *pool, u64 *root, u64 gpa)
{
    u64 e3 = root[idx(gpa, 3)];

    if (is_table(e3, 3)) {
        u64 *pdpt = tbl(e3);

        if (is_table(pdpt[idx(gpa, 2)], 2))
            reclaim(pool, tbl(pdpt[idx(gpa, 2)]), idx(gpa, 1), 1);
        reclaim(pool, pdpt, idx(gpa, 2), 2);
    }
    reclaim(pool, root, idx(gpa, 3), 3);
}

int npt_map(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa,
            u64 hpa, u64 len, u64 attr, bool *flush)
{
    if (!range_ok(gpa, len) || (hpa & (NPT_PAGE - 1U)) != 0U ||
        hpa >= HPA_LIMIT || len > HPA_LIMIT - hpa || !attr_ok(f, attr))
        return NPT_EINVAL;

    u64 start = gpa;

    while (len != 0U) {
        u64 size = ((gpa | hpa) & (NPT_2M - 1U)) == 0U && len >= NPT_2M ? NPT_2M : NPT_PAGE;
        int rc = map_leaf(f, pool, root, gpa, hpa, size, attr, flush);

        if (rc != 0) {
            u32 used = pg_pool_used(pool);

            /* All or nothing: this call's leaves are whole, so no split. */
            if (gpa != start)
                (void)npt_unmap(f, pool, root, start, gpa - start, flush);
            reclaim_path(pool, root, gpa);
            /* A walk may have cached the link to a page just freed. */
            if (pg_pool_used(pool) != used)
                *flush = true;
            return rc;
        }
        gpa += size;
        hpa += size;
        len -= size;
    }
    return 0;
}

/* The leaf mapping gpa and its size; NULL if unmapped (or a 1 GB leaf). */
static u64 *leaf_at(u64 *root, u64 gpa, u64 *size)
{
    u64 *e = &root[idx(gpa, 3)];

    for (u32 lvl = 3; lvl > 0U; lvl--) {
        if ((*e & E_P) == 0U || (lvl == 2U && !is_table(*e, 2)))
            return NULL;
        if (lvl == 1U && (*e & E_PS) != 0U) {
            *size = NPT_2M;
            return e;
        }
        e = &tbl(*e)[idx(gpa, lvl - 1U)];
    }
    if ((*e & E_P) == 0U)
        return NULL;
    *size = NPT_PAGE;
    return e;
}

static bool range_mapped(u64 *root, u64 gpa, u64 len)
{
    for (u64 pos = gpa, size; pos < gpa + len; pos = (pos & ~(size - 1U)) + size)
        if (leaf_at(root, pos, &size) == NULL)
            return false;
    return true;
}

/* Make addr a leaf boundary: split the 2 MB leaf it falls inside into 512
 * 4 KB leaves with the same translation and attributes. */
static int split_at(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 addr,
                    bool *flush)
{
    u64 size;
    u64 *e = addr < GPA_LIMIT ? leaf_at(root, addr, &size) : NULL;

    if (e == NULL || size != NPT_2M || (addr & (NPT_2M - 1U)) == 0U)
        return 0;
    u64 *t = pg_pool_alloc(pool);

    if (t == NULL)
        return NPT_ENOMEM;
    u64 base = *e & E_ADDR & ~(NPT_2M - 1U);
    u64 keep = *e & (f->leaf | f->attrs);       /* PS goes: bit 7 is PAT in a PTE */

    for (u32 i = 0; i < 512U; i++)
        t[i] = keep | (base + i * NPT_PAGE);
    if (f->publish != NULL)
        f->publish(t);
    *e = (u64)(uintptr_t)t | E_TBL;
    *flush = true;
    return 0;
}

/* Common front of unmap / protect: wholly mapped, then cut at both ends. */
static int prepare(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa,
                   u64 len, bool *flush)
{
    int rc;

    if (!range_mapped(root, gpa, len))
        return NPT_EINVAL;
    rc = split_at(f, pool, root, gpa, flush);
    return rc != 0 ? rc : split_at(f, pool, root, gpa + len, flush);
}

/* The leaf at gpa, lying wholly inside [gpa, gpa + len). */
static u64 *leaf_cover(u64 *root, u64 gpa, u64 len, u64 *size)
{
    u64 *e = leaf_at(root, gpa, size);

    return e == NULL || (gpa & (*size - 1U)) != 0U || len < *size ? NULL : e;
}

int npt_unmap(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa, u64 len,
              bool *flush)
{
    int rc;

    if (!range_ok(gpa, len))
        return NPT_EINVAL;
    rc = prepare(f, pool, root, gpa, len, flush);
    if (rc != 0)
        return rc;
    while (len != 0U) {
        u64 size;
        u64 *e = leaf_cover(root, gpa, len, &size);

        if (e == NULL)
            return NPT_EINVAL;
        *e = 0;
        *flush = true;
        reclaim_path(pool, root, gpa);
        gpa += size;
        len -= size;
    }
    return 0;
}

int npt_protect(const struct npt_fmt *f, struct pg_pool *pool, u64 *root, u64 gpa, u64 len,
                u64 attr, bool *flush)
{
    int rc;

    if (!range_ok(gpa, len) || !attr_ok(f, attr))
        return NPT_EINVAL;
    rc = prepare(f, pool, root, gpa, len, flush);
    if (rc != 0)
        return rc;
    while (len != 0U) {
        u64 size;
        u64 *e = leaf_cover(root, gpa, len, &size);

        if (e == NULL)
            return NPT_EINVAL;
        u64 want = (*e & ~f->attrs) | attr;

        if (want != *e) {
            *e = want;
            *flush = true;
        }
        gpa += size;
        len -= size;
    }
    return 0;
}

int npt_lookup(const u64 *root, u64 gpa, u64 *hpa)
{
    return npt_lookup_access(NULL, root, gpa, false, hpa);
}

int npt_lookup_access(const struct npt_fmt *f, const u64 *root, u64 gpa, bool write, u64 *hpa)
{
    u64 size;
    const u64 *e;

    if (root == NULL || hpa == NULL || gpa >= GPA_LIMIT)
        return NPT_EINVAL;
    e = leaf_at((u64 *)(uintptr_t)root, gpa, &size);
    if (e == NULL || (write && (*e & f->w) == 0U))
        return NPT_EINVAL;
    *hpa = (*e & E_ADDR & ~(size - 1U)) | (gpa & (size - 1U));
    return 0;
}

void npt_teardown(struct pg_pool *pool, u64 *root)
{
    for (u32 i = 0; i < 512U; i++) {
        if (!is_table(root[i], 3))
            continue;
        u64 *pdpt = tbl(root[i]);

        for (u32 j = 0; j < 512U; j++) {
            if (!is_table(pdpt[j], 2))
                continue;
            u64 *pd = tbl(pdpt[j]);

            for (u32 k = 0; k < 512U; k++)
                if (is_table(pd[k], 1))
                    pg_pool_free(pool, tbl(pd[k]));
            pg_pool_free(pool, pd);
        }
        pg_pool_free(pool, pdpt);
        root[i] = 0;
    }
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-046/common: per-VM map registry (see vm_memmap.h). */
#include <vm_memmap.h>

#define PG_MASK 0xFFFULL

static bool range_ok(u64 gpa, u64 len)
{
    return len != 0 && ((gpa | len) & PG_MASK) == 0 && gpa + len > gpa;
}

static bool joins(const struct vm_memrange *a, const struct vm_memrange *b)
{
    return a->gpa + a->len == b->gpa && a->pa + a->len == b->pa &&
           a->attr == b->attr;
}

/* Merge every adjacent pair that joins. */
static void coalesce(struct vm_memmap *m)
{
    u32 i = 0;

    while (i + 1 < m->n) {
        if (joins(&m->r[i], &m->r[i + 1])) {
            m->r[i].len += m->r[i + 1].len;
            for (u32 j = i + 1; j + 1 < m->n; j++)
                m->r[j] = m->r[j + 1];
            m->n--;
        } else {
            i++;
        }
    }
}

static void insert_at(struct vm_memmap *m, u32 at, struct vm_memrange r)
{
    for (u32 j = m->n; j > at; j--)
        m->r[j] = m->r[j - 1];
    m->r[at] = r;
    m->n++;
}

int vm_memmap_add(struct vm_memmap *m, u64 gpa, u64 pa, u64 len, u32 attr)
{
    struct vm_memrange r = { gpa, pa, len, attr };
    u32 at = 0;

    if (!range_ok(gpa, len) || (pa & PG_MASK) != 0 || pa + len < pa)
        return -1;
    for (u32 i = 0; i < m->n; i++) {
        if (gpa < m->r[i].gpa + m->r[i].len && m->r[i].gpa < gpa + len)
            return -1;
        if (m->r[i].gpa < gpa)
            at = i + 1;
    }
    /* Merging with a neighbour needs no slot. */
    if (m->n == VM_MEMMAP_MAX &&
        !(at > 0 && joins(&m->r[at - 1], &r)) &&
        !(at < m->n && joins(&r, &m->r[at])))
        return -2;
    if (m->n == VM_MEMMAP_MAX) {
        /* Grow the neighbour in place, then let coalesce join both sides. */
        if (at > 0 && joins(&m->r[at - 1], &r))
            m->r[at - 1].len += len;
        else {
            m->r[at].gpa = gpa;
            m->r[at].pa = pa;
            m->r[at].len += len;
        }
    } else {
        insert_at(m, at, r);
    }
    coalesce(m);
    return 0;
}

/* Is [gpa, gpa+len) wholly recorded (ranges are sorted and disjoint)? */
static bool covered(const struct vm_memmap *m, u64 gpa, u64 len)
{
    u64 pos = gpa, end = gpa + len;

    for (u32 i = 0; i < m->n && pos < end; i++) {
        const struct vm_memrange *r = &m->r[i];
        if (r->gpa + r->len <= pos)
            continue;
        if (r->gpa > pos)
            return false;               /* a hole */
        pos = r->gpa + r->len;
    }
    return pos >= end;
}

/* Split range i at `cut` (strictly inside it); the caller checked room. */
static void split(struct vm_memmap *m, u32 i, u64 cut)
{
    struct vm_memrange *r = &m->r[i];
    u64 head = cut - r->gpa;
    struct vm_memrange tail = { cut, r->pa + head, r->len - head, r->attr };

    r->len = head;
    insert_at(m, i + 1, tail);
}

/* Slots that cutting at gpa and gpa+len would add. */
static u32 cuts_needed(const struct vm_memmap *m, u64 gpa, u64 len)
{
    u32 k = 0;
    for (u32 i = 0; i < m->n; i++) {
        const struct vm_memrange *r = &m->r[i];
        if (gpa > r->gpa && gpa < r->gpa + r->len)
            k++;
        if (gpa + len > r->gpa && gpa + len < r->gpa + r->len)
            k++;
    }
    return k;
}

int vm_memmap_remove(struct vm_memmap *m, u64 gpa, u64 len)
{
    u64 end = gpa + len;
    u32 w = 0;

    if (!range_ok(gpa, len) || !covered(m, gpa, len))
        return -1;
    /* Only a hole punched strictly inside one range needs a new slot;
     * anything else trims or drops ranges. */
    for (u32 i = 0; i < m->n; i++) {
        struct vm_memrange *r = &m->r[i];
        if (gpa > r->gpa && end < r->gpa + r->len) {
            if (m->n == VM_MEMMAP_MAX)
                return -2;
            split(m, i, end);           /* [r.gpa, end) + tail */
            r->len = gpa - r->gpa;      /* keep the head */
            return 0;
        }
    }
    for (u32 i = 0; i < m->n; i++) {
        struct vm_memrange r = m->r[i];
        u64 rend = r.gpa + r.len;
        if (rend <= gpa || r.gpa >= end) {
            m->r[w++] = r;              /* untouched */
            continue;
        }
        if (r.gpa < gpa) {              /* keep the part before gpa */
            r.len = gpa - r.gpa;
            m->r[w++] = r;
        } else if (rend > end) {        /* keep the part after end */
            r.pa += end - r.gpa;
            r.len = rend - end;
            r.gpa = end;
            m->r[w++] = r;
        }                               /* else: wholly inside, dropped */
    }
    m->n = w;
    return 0;
}

int vm_memmap_protect(struct vm_memmap *m, u64 gpa, u64 len, u32 attr)
{
    if (!range_ok(gpa, len) || !covered(m, gpa, len))
        return -1;
    if (m->n + cuts_needed(m, gpa, len) > VM_MEMMAP_MAX)
        return -2;
    for (u32 i = 0; i < m->n; i++) {
        struct vm_memrange *r = &m->r[i];
        if (gpa > r->gpa && gpa < r->gpa + r->len)
            split(m, i, gpa);
    }
    for (u32 i = 0; i < m->n; i++) {
        struct vm_memrange *r = &m->r[i];
        if (gpa + len > r->gpa && gpa + len < r->gpa + r->len)
            split(m, i, gpa + len);
    }
    for (u32 i = 0; i < m->n; i++)
        if (m->r[i].gpa >= gpa && m->r[i].gpa + m->r[i].len <= gpa + len)
            m->r[i].attr = attr;
    coalesce(m);
    return 0;
}

int vm_memmap_lookup(const struct vm_memmap *m, u64 gpa, u64 *pa, u32 *attr)
{
    for (u32 i = 0; i < m->n; i++) {
        const struct vm_memrange *r = &m->r[i];
        if (gpa >= r->gpa && gpa - r->gpa < r->len) {
            if (pa != NULL)
                *pa = r->pa + (gpa - r->gpa);
            if (attr != NULL)
                *attr = r->attr;
            return 0;
        }
    }
    return -1;
}

u64 vm_memmap_bytes(const struct vm_memmap *m)
{
    u64 n = 0;
    for (u32 i = 0; i < m->n; i++)
        n += m->r[i].len;
    return n;
}

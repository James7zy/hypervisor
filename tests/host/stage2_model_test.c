/* SPDX-License-Identifier: BSD-3-Clause */
/* The Service VM's hypercalls that build a VM's Stage-2 and its devices'
 * SMMU domain, against one reference: for each VM and page the PA and the
 * attributes it was given. Real code: hypercall.c, vm_lifecycle.c, stage2.c,
 * s2_table.c, iommu.c, smmuv3.c; the TLBs that cache their tables are the
 * model of stage2_hw_model.h, fed by the product's own instructions. One
 * thread, so a seed always runs the same steps: a memory region call (often
 * a bad one), a create, destroy, start, pause, resume, reset, a reboot of
 * VM1, or a device assigned or taken back; then guests, devices and EL2 use the maps. Before each
 * instruction, allocation and free of the product any pCPU or device may
 * walk the tables as they are. Checked:
 *   I1 a VM's tables hold what it was given, not a page more or less;
 *   I2 the answer is the reference's; EBUSY for want of a page only if a
 *      pool ran out;
 *   I3 a call that failed changed nothing;
 *   I4 the pages of both pools in use are those the roots reach, none empty;
 *   I6 after a call no TLB entry differs from the reference or points to a
 *      freed table, no STE is cached that is not the device's now, and the
 *      caller runs in its own VTTBR;
 *   I7 a device's domain is what the RAM window holds (dom_want: all of it
 *      write-back), and a device is blocked only when the SMMU's pool ran
 *      out;
 *   I8 every guest, device and EL2 access ends as the reference says;
 *   I9 a VM with a read-only page in its RAM window has no device: whichever
 *      comes second, page or device, gets EBUSY. A blocked device counts,
 *      and so does a page since taken back or made writable, until the VM
 *      is destroyed;
 *   I10 a reset leaves a CREATED, unpaused VM, every vCPU off, and all of
 *      the above as it was: pages, windows, devices, I9's record. It wins
 *      over a reboot VM1 asked for, which leaves only VM1's own RAM.
 * Not modelled: weak memory order; execution (the TLB model has no X, I1
 * checks it in the tables); the static VMs' domains; BARs; FWB; 1 GB blocks;
 * VTCR_EL2, so a wrong PA size or start level is not seen here.
 * Not run under ASan: the pools' PAs are fixed, in its shadow.
 * S2MODEL_SEED, S2MODEL_SEEDS, S2MODEL_STEPS. */
#define RAM0     0x10000000ULL
/* VM1's RAM, not VM0's to give, right above VM0's own */
#define VM0_MORE .peer_ram_vm = 1, .peer_ram_ipa = GPA0 + RAM0,
#include "stage2_hw_model.h"

#define ULL(x)   ((unsigned long long)(x))
#define GB1      0x40000000ULL
#define NRAM     2048U                  /* pages of VM2's and VM3's RAM window */
#define NMMIO    1024U                  /* at most, of their MMIO window */
#define NSLOT    (NRAM + NMMIO)         /* places for a page in a VM */
#define MMIO     0x90000000ULL
#define FREE1    0x60000000ULL          /* VM1 has no windows: its places are here */
_Static_assert(NRAM * PG == 4U * MB2, "the RAM window of vm_configs");

/* attributes, as decoded from a leaf: VM_MEM_* */
#define A_RW     (VM_MEM_R | VM_MEM_W)
#define A_RWX    (A_RW | VM_MEM_X)

struct page { u64 pa; u32 at; };        /* pa 0: nothing there */
static struct page ref[NR_VMS][NSLOT];
static u32 held[NR_VMS][RAM0 / PG];     /* how often a VM has a page of VM0's RAM */
static u64 mmio_len[NR_VMS];
static bool ram_ro[NR_VMS];             /* had read-only RAM since its create */
static bool was_ro[NR_VMS];             /* ... in a life before this one */
static bool reset_ro[NR_VMS];           /* ... and was reset since */
static struct { u32 vm; bool blocked; } dev[2];

static u64 seed, stepno;
static u32 taken;                       /* Stage-2 pool pages kept from everyone */
static char doing[160];

/* what the seeds together did, in memory they share */
enum { C_MAP, C_UNMAP, C_PROTECT, C_BADOP, C_CREATE, C_DESTROY, C_ASSIGN, C_DEASSIGN, C_ACCESS, C_DMA,
       C_LOOKUP, C_CLEAN, C_BLOCK, C_BIG, C_RO_MAP, C_RO_PROTECT, C_RO_BLOCKED, C_RO_ASSIGN, C_RO_AGAIN,
       C_RESET, C_RESET_DEV, C_RESET_RO, C_RESET_VM1, C_REBOOT, C_OVERRULED,
       C_GAP_TYPE, C_NR };
enum { OK_, NOPAGE, BUSY, REFUSED, HOWS };
static u64 (*cov)[HOWS];

/* ---- the reference --------------------------------------------------------- */
static u64 slot_ipa(u32 t, u32 s)
{
    return t == 1U ? FREE1 + s * PG : s < NRAM ? WIN + s * PG : MMIO + (s - NRAM) * PG;
}

static u32 slot_of(u32 t, u64 ipa)      /* NSLOT: none */
{
    if (t == 1U)
        return ipa - FREE1 < NSLOT * PG ? (u32)((ipa - FREE1) / PG) : NSLOT;
    if (ipa - WIN < NRAM * PG)
        return (u32)((ipa - WIN) / PG);
    return ipa - MMIO < NMMIO * PG ? NRAM + (u32)((ipa - MMIO) / PG) : NSLOT;
}

/* what VM t has at ipa */
static struct page want(u32 t, u64 ipa)
{
    u32 s = slot_of(t, ipa);

    if (t == 1U && ipa - GPA0 < RAM1 && vm[1].lc != VM_LC_EMPTY)
        return (struct page){ PA1 + ((ipa - GPA0) & ~(PG - 1U)), A_RWX };
    return s < NSLOT ? ref[t][s] : (struct page){ 0, 0 };
}

/* What a device of VM t may reach at ipa: the RAM window only (ADR-0043),
 * read/write, so never a page its VM may only read (I9). A Device or
 * Non-cacheable page is write-back here: a memory type is one of the CPU's
 * mapping, the domain has none. */
static struct page dom_want(u32 t, u64 ipa)
{
    struct page p = ipa - WIN < NRAM * PG ? want(t, ipa) : (struct page){ 0, 0 };

    if (p.pa == 0U || (p.at & VM_MEM_W) == 0U)
        return (struct page){ 0, 0 };
    p.at = A_RW | VM_MEM_WB;
    return p;
}

/* during a call: what the VM had before it and what it has after */
static bool own_ok(u64 pa, u32 vmid)
{
    if (vmid == 0U || (vmid == 1U && pa - PA1 < RAM1))
        return true;
    return vmid < (u32)NR_VMS && pa - PA0 < RAM0 && held[vmid][(pa - PA0) / PG] != 0U;
}

static void set(u32 t, u32 s, struct page p)
{
    if (ref[t][s].pa != 0U)
        held[t][(ref[t][s].pa - PA0) / PG]--;
    if (p.pa != 0U)
        held[t][(p.pa - PA0) / PG]++;
    ref[t][s] = p;
}

/* ---- walks at any time ----------------------------------------------------- */
/* places the calls prefer: near 2 MB lines */
static u32 any_slot(void)
{
    u32 at = (u32)rnd(6) * 512U;

    switch (rnd(4)) {
    case 0:  return (u32)rnd(NSLOT);
    case 1:  return at + (u32)rnd(512);
    case 2:  return at + 505U + (u32)rnd(7);
    default: return at + (u32)rnd(6);
    }
}

/* of VM t; every other time one with a page, if there is one near */
static u32 used_slot(u32 t)
{
    u32 s = any_slot() % NSLOT, k = rnd(2) != 0U ? 64U : 0U;

    while (k-- != 0U && ref[t][s].pa == 0U)
        s = (s + 1U) % NSLOT;
    return s;
}

static u64 any_ipa(void) { return slot_ipa(2, any_slot()); }

static void speculate(const char *ev)
{
    (void)ev;
    at_step = NULL;                     /* the walk is no step */
    if (rnd(3) == 0U) {
        u32 p = (u32)rnd(NR_CPUS), v = (u32)(pc[p].eff >> 48);

        (void)spec(p, v == 1U ? GPA0 + rnd(4096) * PG : v == 2U ? slot_ipa(1, any_slot()) : any_ipa());
    }
    if (rnd(4) == 0U)
        (void)dma_of(SID + (u32)rnd(2), any_ipa());
    at_step = speculate;
}

static s64 call(u32 id, u64 t, u64 a1, u64 a2, u64 a3, u64 a4)
{
    u64 ret;

    at_step = speculate;
    s64 rc = hc5(id, t, a1, a2, a3, a4, &ret);
    at_step = NULL;
    return rc;
}

/* ---- the tables ------------------------------------------------------------ */
/* The table at pa, level 1 to 3, for [base, ...): every leaf page is want's.
 * Counts pages into *n, tables into *tables. */
static void walk_all(u32 t, u64 pa, u32 lvl, u64 base, struct page (*w)(u32, u64), u32 *n, u32 *tables)
{
    const u64 *tb = (const u64 *)(uintptr_t)pa;
    u64 span = 1ULL << (39U - 9U * lvl);
    bool any = false;

    CHECK(in_pool(pa) && is_live(pa), "I4: VM%u's table for 0x%llx is 0x%llx, a freed page", t, ULL(base),
          ULL(pa));
    if (!in_pool(pa))
        return;
    (*tables)++;
    for (u32 i = 0; i < 512U && bad == 0U; i++) {
        u64 d = tb[i], ipa = base + i * span;

        any = any || d != 0U;
        if (d == 0U)
            continue;
        if (lvl < 3U && (d & 3U) == 3U) {
            walk_all(t, d & OA, lvl + 1U, ipa, w, n, tables);
            continue;
        }
        if (w == NULL)                  /* VM0's: only its tables count */
            continue;
        cov[C_BIG][OK_] += lvl == 2U;
        /* DDI0487 D8.3: MemAttr [5:2] and SH [9:8], S2AP [7:6], AF, XN */
        u64 type = d & 0x33CU;
        u32 at = VM_MEM_R | ((d & 0x80U) != 0U ? VM_MEM_W : 0U) | ((d >> 54) == 0U ? VM_MEM_X : 0U) |
                 (type == 0x33CU ? VM_MEM_WB : type == 0x204U ? VM_MEM_DEVICE : VM_MEM_WC);
        CHECK((d & 0x443U) == (lvl == 3U ? 0x443U : 0x441U) && (d & 0xFFBF000000000800ULL) == 0U &&
              (type == 0x33CU || type == 0x204U || type == 0x314U),
              "I1: VM%u 0x%llx: descriptor 0x%llx", t, ULL(ipa), ULL(d));
        for (u64 o = 0; o < span && bad == 0U; o += PG, (*n)++) {
            struct page p = w(t, ipa + o);

            CHECK(p.pa == (d & OA) + o && p.at == at,
                  "%s: VM%u 0x%llx -> 0x%llx attr 0x%x, reference 0x%llx attr 0x%x",
                  w == want ? "I1" : "I7: the domain", t, ULL(ipa + o), ULL((d & OA) + o), at,
                  ULL(p.pa), p.at);
        }
    }
    CHECK(any || lvl == 1U, "I4: VM%u's table for 0x%llx, level %u, is left empty", t, ULL(base), lvl);
}

/* the root in device i's STE, 0: it aborts */
static u64 ste_root(u32 i)
{
    u64 l2 = ((const u64 *)BOARD_SMMU_MEM_PA)[(SID + i) >> SMMU_SPLIT] & 0x000FFFFFFFFFFFC0ULL;
    const u64 *e = (const u64 *)(uintptr_t)l2 + ((SID + i) & ((1U << SMMU_SPLIT) - 1U)) * 8U;

    return l2 != 0U && ((e[0] >> 1) & 7U) == 6U ? e[3] & OA : 0U;
}

static void check_tables(void)
{
    u32 tables = 0, dom_tables = *(const u64 *)BOARD_SMMU_MEM_PA != 0U ? 1U : 0U;

    for (u32 t = 0; t < (u32)NR_VMS && bad == 0U; t++) {
        u32 have = 0, given = t == 1U ? (u32)(RAM1 / PG) : 0U;

        if (vm[t].arch.s2_root == NULL)
            continue;
        walk_all(t, (u64)(uintptr_t)vm[t].arch.s2_root, 1, 0, t == 0U ? NULL : want, &have, &tables);
        for (u32 s = 0; s < NSLOT; s++)
            given += ref[t][s].pa != 0U;
        CHECK(have == given || t == 0U, "I1: VM%u has %u pages mapped, reference %u", t, have, given);
    }
    CHECK(tables + taken == pages() || bad != 0U, "I4: %u Stage-2 table pages in use, %u reached",
          pages() - taken, tables);
    for (u32 i = 0; i < 2U && bad == 0U; i++) {
        u32 have = 0, given = 0, t = dev[i].vm;
        u64 r = ste_root(i);

        CHECK((r != 0U) == (t != 0U && !dev[i].blocked), "I7: device %u of VM%u %s", i, t,
              r != 0U ? "translates" : "is blocked, and the SMMU's pool had pages");
        if (r == 0U)
            continue;
        CHECK(i == 0U || dev[0].vm != t || dev[0].blocked || ste_root(0) == r, "I7: VM%u has two domains", t);
        if (i == 0U || ste_root(0) != r) {
            walk_all(t, r, 1, 0, dom_want, &have, &dom_tables);
            for (u32 s = 0; s < NRAM; s++)
                given += ref[t][s].pa != 0U;
            CHECK(have == given, "I7: VM%u's domain has %u pages, reference %u", t, have, given);
        }
    }
    CHECK(dom_tables == smmu_pages() || bad != 0U, "I4: %u SMMU table pages in use, %u reached", smmu_pages(),
          dom_tables);
}

/* I6; an entry marked stale is that of a pCPU idle in a destroyed VM */
static void check_tlbs(void)
{
    for (u32 q = 0; q <= NR_CPUS; q++) {
        const struct tlb *c = q < NR_CPUS ? &pc[q].t : &smmu.t;
        const char *who = q < NR_CPUS ? "pCPU" : "SMMU";

        for (const struct ent *e = c->e; e < c->e + NE; e++) {
            u32 t = e->vmid - 1U;

            if (e->kind == FREE || e->stale != 0U)
                continue;
            if (e->kind != LEAF) {
                CHECK(is_live(e->pa), "I6: %s%u keeps a freed table for VM%u 0x%llx", who, q, t, ULL(e->ipa));
                continue;
            }
            for (u64 o = 0; t != 0U && o < e->size && bad == 0U; o += PG) {
                struct page p = (q < NR_CPUS ? want : dom_want)(t, e->ipa + o);

                CHECK(p.pa == e->pa + o && ((p.at & VM_MEM_W) != 0U) == (e->w != 0U),
                      "I6: %s%u keeps VM%u 0x%llx -> 0x%llx %s, reference 0x%llx attr 0x%x", who, q, t,
                      ULL(e->ipa + o), ULL(e->pa + o), e->w != 0U ? "rw" : "ro", ULL(p.pa), p.at);
            }
        }
    }
    for (u32 i = 0; i < 2U; i++)
        CHECK(!smmu.ste[i].cached || (smmu.ste[i].s2 ? smmu.ste[i].root : 0U) == ste_root(i),
              "I6: the SMMU keeps an old STE of device %u", i);
}

/* ---- the calls ------------------------------------------------------------- */
static bool quiet(u32 t)
{
    bool paused, quiesced;

    vm_pause_query(&vm[t], &paused, &quiesced);
    return paused && quiesced;
}

static void park(u32 t, bool all)       /* its pCPUs confirm, or one does not yet */
{
    (void)hc(HC_VM_PAUSE, t, 0);        /* EBUSY: it was */
    CHECK((vm[t].pause_state & 1U) != 0U, "VM%u not paused", t);
    for (u32 p = NG; p < (all ? 2U * NG : 2U * NG - 1U); p++)
        vm[t].pause_ack[p] = vm[t].pause_state;
}

/* A pool ran out under a call for VM t that the reference allows: its domain
 * could not follow, and iommu.c blocks every device it had attached. */
static void maybe_blocked(u32 t, u64 nopage)
{
    if (n[N_ENOMEM] == nopage)
        return;
    for (u32 i = 0; i < 2U; i++)
        if (dev[i].vm == t && !dev[i].blocked) {
            dev[i].blocked = true;
            cov[C_BLOCK][OK_]++;
        }
}

static bool owns(u32 t, bool usable)    /* a device, or one that is not blocked */
{
    return (dev[0].vm == t && !(usable && dev[0].blocked)) || (dev[1].vm == t && !(usable && dev[1].blocked));
}

static void region(u32 t)
{
    static const char *const name[4] = { "map", "unmap", "protect", "op3" };
    u32 r = (u32)rnd(10), op = r < 5U ? 0U : r < 8U ? 1U : 2U, s = any_slot() % NSLOT, np;
    u32 at = VM_MEM_R | (u32)rnd(4) << 1 | (u32)rnd(3) << VM_MEM_TYPE_SHIFT;
    u64 src = GPA0 + PG * (rnd(3) != 0U ? (s & 511U) + 512U * rnd(6) : rnd(4096)), ipa, len, a1;
    u64 nopage = n[N_ENOMEM];
    bool inside, ro, excl, overlap = false;
    s64 ans = HC_OK, rc;

    switch (rnd(4)) {
    case 0:  np = 512U * (1U + (u32)rnd(3)); s &= ~511U; break;
    case 1:  np = 1U + (u32)rnd(700); break;
    default: np = 1U + (u32)rnd(8); break;
    }
    if (op != 0U) {
        at = op == 1U ? 0U : at;
        if (rnd(4) != 0U) {             /* some of what is there */
            u32 e = s, max = rnd(2) != 0U ? 512U : 1U + (u32)rnd(600);

            for (u32 k = 0; k < NSLOT && ref[t][s].pa == 0U; k++)
                s = (s + 1U) % NSLOT;
            for (e = s; e < NSLOT && e - s < max && ref[t][e].pa != 0U; e++)
                ;
            np = e > s ? e - s : np;
        }
    }
    ipa = slot_ipa(t, s);
    len = np * PG;
    switch (rnd(160)) {                 /* and what must be refused */
    case 0:  ipa += 1U + rnd(PG - 1U); break;
    case 1:  src += 8U; break;
    case 2:  len += 1U; break;
    case 3:  len = 0; break;
    case 4:  len = 0U - ipa; break;
    case 5:  len = ~(PG - 1U); break;
    case 6:  src = GPA0 + RAM0 - PG * rnd(np + 1U); break;      /* its end, and VM1's RAM above */
    case 7:  src = GPA0 + RAM0; break;
    case 8:  src = GPA0 - PG; break;
    case 9:  src = BOARD_IO_REQ_IPA; break;
    case 10: at &= ~VM_MEM_R; break;
    case 11: at |= VM_MEM_TYPE_MASK; break;
    case 12: at |= op == 1U ? VM_MEM_R : 0U; break;
    case 13: op = 3; break;
    case 14: ipa |= 1ULL << 39; break;
    case 15: src = 0U - PG; break;
    case 16: ipa = t == 1U ? ipa : WIN - PG; break;
    default: break;
    }
    a1 = op | (u64)at << 2;
    if (rnd(100) == 0U)
        a1 |= 1ULL << (7U + rnd(57));

    /* the reference's answer. Static VM1 may be given pages anywhere, so a
     * range that leaves its places is not asked for; it has no windows. */
    s = slot_of(t, ipa);
    np = (u32)(len / PG);
    inside = s < NSLOT && len != 0U && ((ipa | len) & (PG - 1U)) == 0U && len <= NSLOT * PG &&
             (t == 1U ? s + np <= NSLOT : s < NRAM ? s + np <= NRAM : (s - NRAM + np) * PG <= mmio_len[t]);
    if (t == 1U && !inside && ((ipa | len) & (PG - 1U)) == 0U && len != 0U && ipa + len > ipa &&
        ipa + len <= 1ULL << 39)
        return;
    if ((a1 & ~0x7FULL) != 0U || vm[t].lc == VM_LC_EMPTY) {
        ans = HC_EINVAL;
    } else if (vm[t].lc == VM_LC_STARTED && !quiet(t)) {
        ans = HC_EBUSY;
    } else if (op == 3U || !inside ||
               (op == 1U ? at != 0U : (at & VM_MEM_R) == 0U || (at & VM_MEM_TYPE_MASK) > VM_MEM_WC) ||
               (op == 0U && ((src & (PG - 1U)) != 0U || src < GPA0 || src - GPA0 > RAM0 ||
                             len > RAM0 - (src - GPA0)))) {
        ans = HC_EINVAL;
    } else {
        for (u32 k = 0; k < np; k++)
            overlap = overlap || (ref[t][s + k].pa != 0U) == (op == 0U);
        ans = overlap ? HC_EINVAL : HC_OK;
    }
    /* I9. The static VM has no device here; hypercall_test has that case. */
    ro = (op == 0U || op == 2U) && (at & VM_MEM_W) == 0U && t != 1U &&
         (ipa - WIN < NRAM * PG || WIN - ipa < len);
    excl = ro && owns(t, false);
    if (excl && ans == HC_OK) {
        ans = HC_EBUSY;
        cov[op == 0U ? C_RO_MAP : C_RO_PROTECT][REFUSED]++;
        cov[C_RO_BLOCKED][REFUSED] += !owns(t, true);
    }
    /* a device is never executable (vm_mem.h, s2_table.h) */
    if ((at & VM_MEM_TYPE_MASK) == VM_MEM_DEVICE)
        at &= ~VM_MEM_X;

    (void)snprintf(doing, sizeof(doing), "VM%u %s 0x%llx+0x%llx from 0x%llx, a1 0x%llx", t, name[op],
                   ULL(ipa),
                   ULL(len), ULL(src), ULL(a1));
    /* it may reach the pages of a MAP before the call returns, those of an UNMAP until then */
    for (u32 k = 0; k < np && ans == HC_OK && op == 0U; k++)
        held[t][(src - GPA0) / PG + k]++;
    rc = call(HC_VM_MEM_REGION, t, a1, ipa, src, len);
    for (u32 k = 0; k < np && ans == HC_OK && op == 0U; k++)
        held[t][(src - GPA0) / PG + k]--;

    if (excl) {
        /* wrong in another way too: either refusal will do */
        CHECK(rc == HC_EBUSY || (rc == HC_EINVAL && ans == HC_EINVAL),
              "I9: read-only RAM for VM%u, which has a %sdevice: answer %lld", t,
              owns(t, true) ? "" : "blocked ", rc);
        return;
    }
    if (rc == HC_EBUSY && ans != HC_EBUSY) {
        /* a MAP may run out before it reaches what is in its way */
        CHECK(n[N_ENOMEM] != nopage && (ans == HC_OK || (op == 0U && overlap)),
              "I2: EBUSY, reference %lld, %llu allocations failed", ans, ULL(n[N_ENOMEM] - nopage));
        cov[C_MAP + op][NOPAGE]++;
        return;
    }
    CHECK(rc == ans, "I2: answer %lld, reference %lld", rc, ans);
    cov[C_MAP + op][ans == HC_OK ? OK_ : ans == HC_EBUSY ? BUSY : REFUSED]++;
    if (rc != HC_OK || ans != HC_OK)
        return;
    ram_ro[t] = ram_ro[t] || ro;
    for (u32 k = 0; k < np; k++)
        set(t, s + k, op == 0U ? (struct page){ PA0 + (src - GPA0) + k * PG, at } :
                      op == 1U ? (struct page){ 0, 0 } : (struct page){ ref[t][s + k].pa, at });
    maybe_blocked(t, nopage);
}

/* EMPTY now, with nothing of its last life */
static void emptied(u32 t)
{
    for (u32 s = 0; s < NSLOT; s++)
        set(t, s, (struct page){ 0, 0 });
    for (u32 d = 0; d < 2U; d++)
        if (dev[d].vm == t)
            dev[d].vm = 0;
    was_ro[t] = was_ro[t] || ram_ro[t];
    ram_ro[t] = reset_ro[t] = false;
}

static void check_reset(u32 t)
{
    CHECK(vm[t].lc == VM_LC_CREATED && (vm[t].pause_state & 1U) == 0U, "I10: VM%u in state %u, %spaused", t,
          (u32)vm[t].lc, (vm[t].pause_state & 1U) != 0U ? "" : "not ");
    CHECK(vm[t].restart == 0U, "I10: VM%u's own reboot is still asked for", t);
    for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
        CHECK(vm[t].vcpu[j].state == VCPU_OFF && !vm[t].vcpu[j].launched, "I10: VM%u's vCPU%u goes on", t, j);
}

/* VM1's guest asks for a reset: the hypervisor takes it down, restores its
 * RAM in steps and starts it, with no hypercall. */
static void reboot(void)
{
    u64 nopage = n[N_ENOMEM];
    int rc;

    (void)hc(HC_VM_RESUME, 1, 0);       /* a paused one does not run */
    vm_guest_stop(&vm[1], VM_LIFELINE_GUEST_RESET);
    park(1, true);
    if (rnd(4) == 0U) {                 /* the Service VM's reset wins */
        CHECK(call(HC_VM_RESET, 1, 0, 0, 0, 0) == HC_OK, "I2: no reset of VM1, which asked for one");
        check_reset(1);
        cov[C_OVERRULED][OK_]++;
        return;
    }
    at_step = speculate;
    rc = vm_restart(&vm[1]);
    at_step = NULL;
    CHECK(rc == VM_LC_EBUSY && vm[1].lc == VM_LC_EMPTY, "I10: VM1's reboot: %d, state %u", rc, (u32)vm[1].lc);
    emptied(1);
    CHECK(hc(HC_VM_RESET, 1, 0) == HC_EBUSY, "I2: reset while its RAM is restored");
    at_step = speculate;
    while (bad == 0U && (rc = vm_restart(&vm[1])) == VM_LC_EBUSY)
        ;
    at_step = NULL;
    CHECK(rc == VM_LC_OK ? vm[1].lc == VM_LC_STARTED : n[N_ENOMEM] != nopage, "I10: VM1's reboot: %d, state %u",
          rc, (u32)vm[1].lc);
    cov[C_REBOOT][rc == VM_LC_OK ? OK_ : NOPAGE]++;
}

static void lifecycle(u32 t)
{
    u64 nopage = n[N_ENOMEM];
    u32 i = (u32)rnd(2), k = (u32)rnd(13);
    u8 lc = (u8)vm[t].lc;
    s64 rc;

    (void)snprintf(doing, sizeof(doing), "VM%u, state %u: lifecycle step %u", t, lc, k);
    if (k == 0U && rnd(3) == 0U) {
        rc = call(HC_VM_DESTROY, t, 0, 0, 0, 0);
        if (rc != HC_OK) {
            CHECK(lc == VM_LC_EMPTY || (lc == VM_LC_STARTED && !quiet(t)), "I2: destroy: %lld", rc);
            return;
        }
        emptied(t);
        cov[C_DESTROY][OK_]++;
    } else if (k == 1U || (k < 6U && lc == VM_LC_EMPTY)) {
        u64 len = PG * 512U * rnd(3);

        rc = call(HC_VM_CREATE, t, 0, 0, 0, 0);
        CHECK((rc == HC_OK) == (lc == VM_LC_EMPTY) || n[N_ENOMEM] != nopage, "I2: create: %lld", rc);
        cov[C_CREATE][rc == HC_OK ? OK_ : REFUSED]++;
        if (rc != HC_OK)
            return;
        mmio_len[t] = 0;
        if (t != 1U && len != 0U) {
            CHECK(call(HC_VM_SET_MMIO_WINDOW, t, MMIO, len, 0, 0) == HC_OK, "I2: no MMIO window");
            mmio_len[t] = len;
        }
    } else if (k == 2U || k == 3U) {
        (void)hc(lc == VM_LC_CREATED ? HC_VM_START : HC_VM_RESUME, t, 0);
    } else if (k < 6U) {
        if (lc == VM_LC_STARTED)
            park(t, rnd(6) != 0U);
    } else if (k == 12U && t == 1U && lc == VM_LC_STARTED && rnd(3) != 0U) {
        reboot();
    } else if (k == 12U) {
        if (rnd(3) != 0U)
            return;
        s64 ans = lc != VM_LC_STARTED ? HC_EINVAL : quiet(t) ? HC_OK : HC_EBUSY;

        rc = call(HC_VM_RESET, t, 0, 0, 0, 0);
        CHECK(rc == ans, "I2: reset: %lld, reference %lld", rc, ans);
        cov[C_RESET][rc == HC_OK ? OK_ : rc == HC_EBUSY ? BUSY : REFUSED]++;
        if (rc != HC_OK)
            return;
        check_reset(t);
        reset_ro[t] = ram_ro[t];
        cov[C_RESET_DEV][OK_] += owns(t, true);
        cov[C_RESET_VM1][OK_] += t == 1U;
    } else if (k == 6U) {
        if (dev[i].vm == 0U)
            return;
        (void)snprintf(doing, sizeof(doing), "VM%u: device %u taken back", dev[i].vm, i);
        rc = call(HC_DEV_DEASSIGN, dev[i].vm, SID + i, 0, 0, 0);
        cov[C_DEASSIGN][rc == HC_OK ? OK_ : REFUSED]++;
        dev[i].vm = rc == HC_OK ? 0U : dev[i].vm;
    } else if (t != 1U && dev[i].vm == 0U) {
        (void)snprintf(doing, sizeof(doing), "VM%u, state %u: device %u assigned", t, lc, i);
        rc = call(HC_DEV_ASSIGN, t, SID + i, 0, 0, 0);
        if (lc == VM_LC_CREATED && ram_ro[t]) {
            CHECK(rc == HC_EBUSY, "I9: device %u for VM%u, which has read-only RAM: answer %lld", i, t, rc);
            cov[C_RO_ASSIGN][REFUSED]++;
            cov[C_RESET_RO][REFUSED] += reset_ro[t];
            return;
        }
        CHECK(rc == HC_OK ? lc == VM_LC_CREATED : lc != VM_LC_CREATED || n[N_ENOMEM] != nopage,
              "I2: assign: %lld, %llu allocations failed", rc, ULL(n[N_ENOMEM] - nopage));
        cov[C_ASSIGN][rc == HC_OK ? OK_ : lc == VM_LC_CREATED ? NOPAGE : REFUSED]++;
        if (rc == HC_OK) {
            dev[i].vm = t;
            dev[i].blocked = false;
            cov[C_RO_AGAIN][OK_] += was_ro[t];
        }
    }
}

/* ---- the maps in use ------------------------------------------------------- */
static void guests(void)
{
    for (u32 p = NG; p < 2U * NG; p++) {
        u32 t = 1U + (u32)rnd(NR_VMS - 1U);

        if (vm[t].lc != VM_LC_STARTED || (vm[t].pause_state & 1U) != 0U)
            continue;
        on(p);
        enter(&vm[t]);
        for (u32 k = 0; k < 6U; k++) {
            u64 ipa = t == 1U && rnd(4) == 0U ? GPA0 + rnd(RAM1) : slot_ipa(t, used_slot(t)) + rnd(PG);
            bool wr = rnd(2) != 0U;
            struct page e = want(t, ipa);
            int model = e.pa == 0U ? FAULT : wr && (e.at & VM_MEM_W) == 0U ? DENIED : DONE;
            int rc = acc(p, ipa, wr);

            CHECK(rc == model, "I8: VM%u's %s at 0x%llx: %d, reference %d", t, wr ? "store" : "load",
                  ULL(ipa),
                  rc, model);
            cov[C_ACCESS][rc == DONE ? OK_ : rc == DENIED ? BUSY : REFUSED]++;
        }
        on(0);
        if (rnd(2) == 0U)
            park(t, true);
    }
    for (u32 i = 0; i < 2U; i++) {
        u64 ipa = slot_ipa(2, used_slot(dev[i].vm));
        int model = dev[i].vm != 0U && !dev[i].blocked && dom_want(dev[i].vm, ipa).pa != 0U ? DONE : FAULT;
        int rc = dma_of(SID + i, ipa);

        CHECK(rc == model, "I8: DMA of VM%u at 0x%llx: %d, reference %d", dev[i].vm, ULL(ipa), rc, model);
        cov[C_DMA][rc == DONE ? OK_ : REFUSED]++;
        if (rc == DONE)                 /* dom_want's difference, reached */
            cov[C_GAP_TYPE][OK_] += (want(dev[i].vm, ipa).at & VM_MEM_TYPE_MASK) != VM_MEM_WB;
    }
}

static void el2(void)
{
    u32 t = 1U + (u32)rnd(NR_VMS - 1U);
    u64 total = 0, before = n[N_CLEAN], given = t == 1U && vm[1].lc != VM_LC_EMPTY ? RAM1 / PG : 0U;

    for (u32 k = 0; k < 4U; k++) {
        u64 ipa = slot_ipa(t, used_slot(t)) + rnd(PG), pa = 0;
        struct page e = want(t, ipa);
        bool ram = rnd(2) != 0U;        /* only the VM's own RAM: read/write, write-back */
        bool model = e.pa != 0U && (!ram || (e.at & (VM_MEM_W | VM_MEM_TYPE_MASK)) == VM_MEM_W);
        int rc = (ram ? stage2_ram_gpa2hpa : stage2_gpa2hpa)(&vm[t], ipa, &pa);

        CHECK((rc == 0) == model && (rc != 0 || pa == e.pa + (ipa & (PG - 1U))),
              "I8: EL2's %slookup of VM%u 0x%llx: %d, 0x%llx; reference 0x%llx attr 0x%x", ram ? "RAM " : "",
              t,
              ULL(ipa), rc, ULL(pa), ULL(e.pa), e.at);
        cov[C_LOOKUP][rc == 0 ? OK_ : REFUSED]++;
    }
    if (rnd(4) != 0U)
        return;
    /* the guest's set/way sweep: each write-back page once, 2 MB a call */
    cleaning = &vm[t];
    for (u64 ipa = 0, last = 0, calls = 0; calls == 0U || ipa != 0U; calls++, last = total) {
        ipa = stage2_clean_ram(&vm[t], ipa, &total);
        CHECK(total - last <= MB2 && calls < 4096U, "I8: a clean of 0x%llx bytes, call %llu",
              ULL(total - last), ULL(calls));
        if (calls >= 4096U)
            break;
    }
    cleaning = NULL;
    for (u32 s = 0; s < NSLOT; s++)
        given += ref[t][s].pa != 0U && (ref[t][s].at & VM_MEM_TYPE_MASK) == VM_MEM_WB;
    CHECK(total == given * PG && n[N_CLEAN] - before == given, "I8: VM%u: %llu pages cleaned, reference %llu",
          t,
          ULL(n[N_CLEAN] - before), ULL(given));
    cov[C_CLEAN][given != 0U ? OK_ : REFUSED]++;
}

/* ---- main ------------------------------------------------------------------ */
int __real_pg_pool_init(struct pg_pool *p, void *mem, u32 npages);
int __wrap_pg_pool_init(struct pg_pool *p, void *mem, u32 npages);
/* A page for the STEs and up to 9 for two domains: 4 to 10, so that some
 * seeds often lack one for a domain, at the assign or later (the device is
 * blocked then), and others hardly ever. */
int __wrap_pg_pool_init(struct pg_pool *p, void *mem, u32 npages)
{
    if ((u64)(uintptr_t)mem < BOARD_S2_POOL_PA)
        npages = 4U + (u32)(seed % 7U);
    return __real_pg_pool_init(p, mem, npages);
}

static int run(u64 steps)
{
    (void)snprintf(doing, sizeof(doing), "setup");
    setup();
    rng = seed * 0x9E3779B97F4A7C15ULL + 7U;
    taken = (u32)rnd(CONFIG_PGTABLE_POOL_PAGES - 12U);
    for (u32 i = 0; i < taken; i++)     /* so that calls run out now and then */
        CHECK(stage2_page_take() != NULL, "no page to take");
    for (stepno = 1; stepno <= steps && bad == 0U; stepno++) {
        u32 t = 1U + (u32)rnd(NR_VMS - 1U);

        if (rnd(3) == 0U)
            lifecycle(t);
        else
            region(t);
        if (bad == 0U)
            check_tables();
        if (bad == 0U)
            check_tlbs();
        if (bad == 0U)
            guests();
        if (bad == 0U)
            el2();
        if (bad != 0U)
            break;
    }
    if (bad != 0U)
        printf("FAIL stage2_model seed %llu step %llu [%s]\n", ULL(seed), ULL(stepno), doing);
    return bad != 0U ? 1 : 0;
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

/* A run that never got there proves nothing: which counts must not be 0, in
 * the default run or one long enough for any seed. */
static bool reached(bool need)
{
    static const struct { const char *name; u8 must; } c[C_NR] = {
        [C_MAP] = { "map", 0xF }, [C_UNMAP] = { "unmap", 0xF }, [C_PROTECT] = { "protect", 0xF },
        [C_BADOP] = { "op3", 0 }, [C_CREATE] = { "create", 1 }, [C_DESTROY] = { "destroy", 1 },
        [C_ASSIGN] = { "assign", 0xB }, [C_DEASSIGN] = { "deassign", 1 },
        [C_ACCESS] = { "access", 0xD }, [C_DMA] = { "dma", 9 }, [C_LOOKUP] = { "lookup", 9 },
        [C_CLEAN] = { "clean", 1 }, [C_BLOCK] = { "device-blocked", 1 }, [C_BIG] = { "2mb-block", 1 },
        [C_RO_MAP] = { "ro-map-with-device", 8 }, [C_RO_PROTECT] = { "ro-protect-with-device", 8 },
        [C_RO_BLOCKED] = { "ro-with-blocked-device", 8 }, [C_RO_ASSIGN] = { "assign-with-ro", 8 },
        [C_RO_AGAIN] = { "assign-after-ro-vm", 1 }, [C_RESET] = { "reset", 0xD },
        [C_RESET_DEV] = { "reset-with-device", 1 }, [C_RESET_RO] = { "assign-with-ro-after-reset", 8 },
        [C_RESET_VM1] = { "reset-static", 1 }, [C_REBOOT] = { "reboot", 1 },
        [C_OVERRULED] = { "reboot-overruled", 1 },
        [C_GAP_TYPE] = { "gap:dma-wb-to-nc", 1 },
    };
    bool ok = true;

    printf("stage2_model, done/no page/busy or denied/refused:");
    for (u32 k = 0; k < C_NR; k++) {
        printf(" %s %llu/%llu/%llu/%llu", c[k].name, ULL(cov[k][0]), ULL(cov[k][1]), ULL(cov[k][2]),
               ULL(cov[k][3]));
        for (u32 h = 0; h < HOWS; h++)
            ok = ok && (cov[k][h] != 0U || ((c[k].must >> h) & 1U) == 0U);
    }
    printf("\n");
    if (need && !ok)
        printf("FAIL stage2_model: a count that must not be 0 is\n");
    return ok || !need;
}

int main(void)
{
    u64 seed0 = env("S2MODEL_SEED", 1), seeds = env("S2MODEL_SEEDS", 25), steps = env("S2MODEL_STEPS", 1000);
    bool ok = true;

    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    cov = mmap(NULL, sizeof(*cov) * C_NR, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (cov == MAP_FAILED) {
        perror("FAIL stage2_model: mmap");
        return 1;
    }
    for (seed = seed0; seed < seed0 + seeds && ok; seed++) {    /* each on a hypervisor just booted */
        int st = 0;
        pid_t pid = fork();

        if (pid == 0)
            exit(run(steps));
        ok = pid > 0 && waitpid(pid, &st, 0) == pid && st == 0;
        if (!ok)
            printf("FAIL stage2_model: seed %llu, status 0x%x\n", ULL(seed), (unsigned)st);
    }
    ok = ok && reached(seeds * steps >= (seed0 == 1U ? 25000U : 250000U));
    printf("%s stage2_model: seeds %llu to %llu, %llu steps\n", ok ? "PASS" : "FAIL", ULL(seed0),
           ULL(seed0 + seeds - 1U), ULL(steps));
    return ok ? 0 : 1;
}

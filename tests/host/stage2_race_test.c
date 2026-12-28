/* SPDX-License-Identifier: BSD-3-Clause */
/* The real Stage-2 code (stage2.c, s2_table.c, smmuv3.c, iommu.c under the
 * real hypercalls and lifecycle) on a model of the TLBs that cache it:
 * per pCPU and for the SMMU, leaves and table pointers a walk may keep
 * until the right invalidation completes. First directed cases, each in a
 * process of its own with a fixed interleaving; then random rounds under
 * ThreadSanitizer: two Service VM pCPUs editing, two guest pCPUs, a DMA
 * device and an EL2 reader. Checked:
 *   I1 an access reaches only a page its VM owns, as far as it may;
 *   I2 no table page is handed out while a cached entry still points at it;
 *   I3 no data race (a walk loads each descriptor with acquire);
 *   I4 a hypercall returns with its pCPU's own VTTBR in effect;
 *   I5 a set/way clean touches only pages the VM still maps;
 *   I6 nothing reaches a VM's RAM while a reboot restores it;
 *   I7 at the end every VM can go and come back, no table page lost.
 * Not modelled: weak memory order (TSan checks happens-before only), cache
 * contents, guest/vm.c (its Stage-2 glue is copied in stage2_hw_model.h).
 * S2RACE_CASE=<name> runs one directed case, =random only the rounds;
 * S2RACE_OPS (per Service VM pCPU), S2RACE_ROUNDS, S2RACE_SEED. */
#include "stage2_hw_model.h"

static const char *what = "setup";      /* the running case, for a failure */

static u8 own[ND];                      /* the VM a page was given to */
static bool own_ok(u64 pa, u32 vm)
{
    if (pa - PA1 < RAM1)
        return vm == 1U && __atomic_load_n(&ram1_up, RLX);
    return pa - PA0 < ND * PG && __atomic_load_n(&own[(pa - PA0) / PG], RLX) == vm;
}

static int dma(u64 ipa) { return dma_of(SID, ipa); }

/* pages [j, j + k) of VM0's to VM t at ipa: t's from before the call */
static s64 give(u32 t, u64 ipa, u32 j, u32 k)
{
    u64 ret;

    for (u32 i = j; i < j + k; i++) {
        __atomic_store_n(&ro[i], 0U, RLX);
        __atomic_store_n(&own[i], (u8)t, RLX);
    }
    s64 rc = hc5(HC_VM_MEM_REGION, t, HC_MEM_OP_MAP | (u64)RW << 2, ipa, GPA0 + j * PG, k * PG, &ret);
    for (u32 i = j; i < j + k && rc != HC_OK; i++)
        __atomic_store_n(&own[i], 0U, RLX);
    if (rc == HC_OK)
        count(N_MAP);
    return rc;
}

/* and back: VM0's once the call says it is not mapped (EINVAL: the VM went) */
static s64 take(u32 t, u64 ipa, u32 j, u32 k)
{
    u64 ret;
    s64 rc = hc5(HC_VM_MEM_REGION, t, HC_MEM_OP_UNMAP, ipa, 0, k * PG, &ret);

    for (u32 i = j; i < j + k && (rc == HC_OK || rc == HC_EINVAL); i++)
        __atomic_store_n(&own[i], 0U, RLX);
    for (u32 p = 0; p < NR_CPUS; p++) {     /* no store still on its way there */
        tlb_lock(&pc[p].t);
        in_flight(&pc[p].t);
        tlb_unlock(&pc[p].t);
    }
    if (rc == HC_OK)
        count(N_UNMAP);
    return rc;
}

static s64 protect(u32 t, u64 ipa, u32 j, bool rdonly)
{
    u64 ret;

    if (!rdonly)
        __atomic_store_n(&ro[j], 0U, RLX);
    s64 rc = hc5(HC_VM_MEM_REGION, t, HC_MEM_OP_PROTECT | (u64)(rdonly ? VM_MEM_R : RW) << 2, ipa, 0,
                 PG, &ret);
    if (rdonly && rc == HC_OK)
        __atomic_store_n(&ro[j], 1U, RLX);
    if (rc == HC_OK)
        count(N_PROTECT);
    return rc;
}

/* ---- directed cases -------------------------------------------------------- */
#define X      (WIN + 0x5000ULL)        /* a page in VM2 and VM3 */
#define JX     1024U                    /* the page behind it (blocks: 0, 512) */
#define OK(e)  CHECK((e) == 0, "%s", #e)

static void ack(u32 t)
{
    for (u32 p = NG; p < 2U * NG; p++)
        __atomic_store_n(&vm[t].pause_ack[p], vm[t].pause_state, __ATOMIC_RELEASE);
}
static void park(u32 t) { OK(hc(HC_VM_PAUSE, t, 0)); ack(t); }
static void enter_on(u32 p, u32 t) { on(p); enter(&vm[t]); on(0); }
/* VM t runs on both guest pCPUs */
static void go(u32 t)
{
    OK(vm[t].lc == VM_LC_CREATED ? hc(HC_VM_START, t, 0) : hc(HC_VM_RESUME, t, 0));
    enter_on(2, t);
    enter_on(3, t);
}
/* all but `left` pages of the Stage-2 pool gone */
static void drain(u32 left)
{
    u32 total;

    while (stage2_pool_pages(&total) + left < total)
        CHECK(stage2_page_take() != NULL, "no page to take");
}
/* what pCPUs cache of VM t */
static u32 cached(u32 t)
{
    u32 k = 0;

    for (u32 p = 0; p < NR_CPUS; p++)
        for (u32 i = 0; i < NE; i++)
            k += pc[p].t.e[i].kind != FREE && pc[p].t.e[i].vmid == t + 1U;
    return k;
}
static u32 hits;

/* A MAP that finds one table page: the L2 table it linked goes back to the
 * pool, and the parked VM's pCPU has walked through it meanwhile. */
static void walk_at_free(const char *ev)
{
    if (strcmp(ev, "free") == 0) {
        hits++;
        (void)spec(2, X);
    }
}
static void enomem_walk(void)
{
    go(2);
    park(2);
    drain(1);
    at_step = walk_at_free;
    CHECK(give(2, X, JX, 1) == HC_EBUSY, "the MAP found pages");
    at_step = NULL;
    CHECK(hits != 0U, "nothing was undone");
    OK(give(3, WIN, 0, 512));           /* takes that page */
    go(2);
    CHECK(acc(2, X, true) == FAULT, "VM2 still translates 0x%llx, through VM3's table", X);
}

/* D1's walker: at each stop of the edit it walks the tables as they are,
 * told by relaxed flags only, so nothing but the entry's own store orders
 * the new page's contents before it. */
static u32 told, answered, reached;
static u64 link_ipa;
static bool link_dma;
static void *link_main(void *arg)
{
    (void)arg;
    on(2);
    for (u32 k = 1;; k++) {
        u32 now;

        while ((now = __atomic_load_n(&told, RLX)) < k)
            (void)sched_yield();
        if (now == ~0U)
            return NULL;
        struct tlb *t = link_dma ? &smmu.t : &pc[2].t;
        tlb_lock(t);
        for (u32 i = 0; i < NE; i++)
            t->e[i].kind = FREE;
        tlb_unlock(t);
        u64 ipa = __atomic_load_n(&link_ipa, RLX);
        if (link_dma ? dma(ipa) == DONE : spec(2, ipa))
            reached++;
        __atomic_store_n(&answered, k, RLX);
    }
}
static void link_step(const char *ev)
{
    if (strcmp(ev, "alloc") != 0 && strcmp(ev, link_dma ? "dsb st" : "mrs vttbr_el2") != 0)
        return;
    u32 k = __atomic_add_fetch(&told, 1, RLX);
    while (__atomic_load_n(&answered, RLX) != k)
        (void)sched_yield();
}
static void link_order(void)
{
    pthread_t th;

    CHECK(pthread_create(&th, NULL, link_main, NULL) == 0, "no thread");
    at_step = link_step;
    for (u32 i = 0; i < 20U; i++) {
        __atomic_store_n(&link_ipa, X, RLX);        /* new L2 and L3 tables */
        OK(give(2, X, JX, 1));
        OK(take(2, X, JX, 1));
        __atomic_store_n(&link_ipa, WIN + 5U * PG, RLX);    /* a block becomes a table */
        OK(give(2, WIN, 0, 512));
        OK(take(2, WIN + PG, 1, 1));
        OK(take(2, WIN, 0, 1));
        OK(take(2, WIN + 2U * PG, 2, 510));
    }
    at_step = NULL;
    __atomic_store_n(&told, ~0U, RLX);
    (void)pthread_join(th, NULL);
    CHECK(reached >= 40U, "the walker reached a leaf %u times only", reached);
}
static void link_order_cpu(void)
{
    go(2);
    park(2);
    link_order();
}
static void link_order_smmu(void)
{
    link_dma = true;
    OK(hc(HC_DEV_ASSIGN, 2, SID));
    link_order();
}

/* a page leaves VM2 for VM3 with VM2's pCPUs' TLBs full of it */
static void unmap_reuse(void)
{
    OK(give(2, X, JX, 1));
    go(2);
    OK(acc(2, X, true));
    OK(acc(3, X, true));
    park(2);
    OK(take(2, X, JX, 1));
    OK(give(3, X, JX, 1));
    go(2);
    CHECK(acc(2, X, true) == FAULT, "pCPU2 still translates 0x%llx", X);
    CHECK(acc(3, X, false) == FAULT, "pCPU3 still translates 0x%llx", X);
}

/* an UNMAP that has to split two blocks and has the page for one */
static void split_enomem(void)
{
    u64 pa;

    OK(give(2, WIN, 0, 1024));
    go(2);
    for (u32 i = 0; i < 1024U; i += 256U)
        OK(acc(2, WIN + i * PG, true));
    park(2);
    drain(1);
    u32 used = pages();
    u64 flushes = n_tlbi, ret;
    CHECK(hc5(HC_VM_MEM_REGION, 2, HC_MEM_OP_UNMAP, WIN + PG, 0, MB2, &ret) == HC_EBUSY,
          "the UNMAP found pages");
    CHECK(pages() == used + 1U, "not one split");
    CHECK(n_tlbi == flushes + 1U && cached(2) == 0U, "the split block is still cached: no TLBI");
    for (u32 i = 0; i < 1024U; i++)
        CHECK(stage2_gpa2hpa(&vm[2], WIN + i * PG, &pa) == 0 && pa == PA0 + i * PG,
              "page %u's translation changed", i);
}

/* a MAP that runs out of table pages half way leaves nothing behind */
static void map_rollback(void)
{
    u64 pa;

    drain(2);
    u32 used = pages();
    /* the hypercall's own undo: a run ends at each 2 MB */
    CHECK(give(2, WIN + MB2 - PG, JX, 2) == HC_EBUSY, "the MAP found pages");
    CHECK(pages() == used, "%u table pages, not %u", pages(), used);
    /* and s2_map's */
    CHECK(stage2_region_op(&vm[2], STAGE2_OP_MAP, WIN + MB2 - PG, PA0 + JX * PG, 2U * PG,
                           S2_ATTR_NORMAL_WB | S2_PROT_RW) == S2_ENOMEM, "the map found pages");
    CHECK(pages() == used, "%u table pages, not %u", pages(), used);
    CHECK(stage2_gpa2hpa(&vm[2], WIN + MB2 - PG, &pa) != 0, "the prefix is still mapped");
    CHECK(cached(2) == 0U, "the prefix is still cached");
}

static void protect_ro(void)
{
    u64 pa;

    OK(give(2, X, JX, 1));
    OK(stage2_ram_gpa2hpa(&vm[2], X, &pa));
    go(2);
    OK(acc(2, X, true));
    park(2);
    OK(protect(2, X, JX, true));
    go(2);
    CHECK(acc(2, X, true) == DENIED, "a store to a read-only page");
    OK(acc(2, X, false));
    CHECK(stage2_ram_gpa2hpa(&vm[2], X, &pa) != 0, "a read-only page taken for RAM");
    OK(stage2_gpa2hpa(&vm[2], X, &pa));
}

/* every other pCPU, and the flushing one, walk before each instruction of
 * the flush */
static void walk_always(const char *ev)
{
    (void)ev;
    hits++;
    for (u32 p = 0; p < NR_CPUS; p++)
        (void)spec(p, X);
}
static void flush_steps(void)
{
    OK(give(2, X, JX, 1));
    go(2);
    park(2);
    u64 flushes = n_tlbi;
    at_step = walk_always;
    OK(take(2, X, JX, 1));
    at_step = NULL;
    CHECK(n_tlbi == flushes + 1U, "%llu VMID-wide TLBIs for one UNMAP",
          (unsigned long long)(n_tlbi - flushes));
    CHECK(hits > 10U, "%u stops: the asm does not reach the model", hits);
    for (u32 p = 0; p < NR_CPUS; p++)
        CHECK(find(&pc[p].t, 3, X, LEAF) == NULL, "pCPU%u still caches the unmapped page", p);
    CHECK(spec(0, GPA0) && find(&pc[0].t, 1, GPA0, LEAF) != NULL, "pCPU0 is not in VM0's Stage-2");
}

/* the VM goes just before a lookup takes the table lock */
static void destroy_at_lock(const char *ev)
{
    if (strcmp(ev, "lock") == 0) {
        at_step = NULL;
        hits++;
        OK(hc(HC_VM_DESTROY, 2, 0));
    }
}
static void destroy_lookup(void)
{
    u64 pa;

    for (u32 k = 0; k < 2U; k++) {
        OK(give(2, X, JX, 1));
        at_step = destroy_at_lock;
        CHECK((k == 0U ? stage2_gpa2hpa : stage2_ram_gpa2hpa)(&vm[2], X, &pa) == S2_EINVAL,
              "a lookup in a destroyed VM");
        at_step = NULL;
        CHECK(hits == k + 1U, "the lookup took no lock");
        OK(hc(HC_VM_CREATE, 2, 0));
    }
    /* the same on the destroy's side */
    hits = 0;
    at_step = walk_always;
    stage2_destroy(&vm[3]);
    at_step = NULL;
    CHECK(vm[3].arch.s2_root == NULL, "a root left");
}

/* An idle pCPU keeps walking from a destroyed VM's root, which by now is
 * another VM's table; then the VMID comes back there. */
static void vmid_reuse(void)
{
    OK(give(2, X, JX, 1));
    go(2);
    OK(acc(2, X, true));
    park(2);
    OK(hc(HC_VM_DESTROY, 2, 0));
    (void)take(2, X, JX, 1);
    OK(give(3, WIN, 0, 512));           /* the lowest free pages: its old ones */
    OK(give(3, MID + 0x5000U, JX, 1));
    for (u32 i = 0; i < 4U; i++) {
        (void)spec(2, X);
        (void)spec(2, i << 30);
    }
    CHECK(n[N_STALE] != 0U, "pCPU2 has no dead root");
    OK(hc(HC_VM_CREATE, 2, 0));
    (void)spec(2, X);
    go(2);
    CHECK(acc(2, X, true) == FAULT, "0x%llx is mapped from the last life", X);
}

/* a page unmapped just before a set/way clean takes the table lock */
static void unmap_at_lock(const char *ev)
{
    if (strcmp(ev, "lock") == 0) {
        at_step = NULL;
        hits++;
        OK(take(2, X + MB2, JX + 1U, 1));
        OK(give(3, X, JX + 1U, 1));
    }
}
static void clean_unmap(void)
{
    u64 done = 0, ipa;

    OK(give(2, X, JX, 1));
    OK(give(2, X + MB2, JX + 1U, 1));
    cleaning = &vm[2];
    ipa = stage2_clean_ram(&vm[2], 0, &done);
    CHECK(ipa == WIN + MB2 && done == PG && n[N_CLEAN] == 1U, "the first call: 0x%llx, %llu bytes",
          (unsigned long long)ipa, (unsigned long long)done);
    at_step = unmap_at_lock;
    ipa = stage2_clean_ram(&vm[2], ipa, &done);
    at_step = NULL;
    CHECK(hits == 1U, "the clean took no lock");
    CHECK(ipa == 0U && done == PG, "cleaned a page unmapped meanwhile");
    cleaning = NULL;
}

/* the device's mappings go with the vCPUs', before the call returns */
static void dma_unmap(void)
{
    u32 idle = smmu_pages();

    OK(give(2, WIN, 0, 512));
    CHECK(dma(WIN) == FAULT, "DMA of a device no VM has");
    OK(hc(HC_DEV_ASSIGN, 2, SID));
    go(2);
    OK(dma(X));
    OK(dma(X + PG));
    park(2);
    OK(take(2, X, 5, 1));
    OK(give(3, X, 5, 1));
    CHECK(dma(X) == FAULT, "the device still translates 0x%llx", X);
    OK(dma(X + PG));
    /* the domain's tables go, to the next one's */
    OK(hc(HC_VM_DESTROY, 2, 0));
    CHECK(dma(X + PG) == FAULT, "DMA into a destroyed VM");
    CHECK(smmu_pages() == idle + 1U, "%u SMMU table pages left, not the stream table's",
          smmu_pages() - idle);
    (void)take(2, WIN, 0, 512);
    OK(hc(HC_VM_CREATE, 2, 0));
    OK(give(2, X, JX, 1));
    OK(give(2, X + MB2, JX + 1U, 1));
    OK(hc(HC_DEV_ASSIGN, 2, SID));
    OK(dma(X));
}

/* one of a VM's two devices goes: no TLBI follows that would also complete
 * its CFGI_STE, and the other goes on */
static void dma_detach(void)
{
    OK(give(2, X, JX, 1));
    OK(hc(HC_DEV_ASSIGN, 2, SID));
    OK(hc(HC_DEV_ASSIGN, 2, SID + 1U));
    OK(dma(X));
    OK(dma_of(SID + 1U, X));
    OK(hc(HC_DEV_DEASSIGN, 2, SID));
    CHECK(dma(X) == FAULT, "a released device still reaches the VM");
    OK(dma_of(SID + 1U, X));
}

/* the SMMU's pool runs out: the VM keeps the page, its device is blocked */
static void dma_block(void)
{
    OK(hc(HC_DEV_ASSIGN, 2, SID));
    for (u32 i = 0; i < 2U; i++)
        OK(give(2, X + i * MB2, JX + i, 1));
    OK(dma(X));
    u32 used = smmu_pages();
    OK(give(2, X + 2U * MB2, JX + 2U, 1));      /* past the 1 GB line: two more */
    CHECK(smmu_pages() < used, "the domain had pages left (%u)", used);
    for (u32 i = 0; i < 3U; i++)
        CHECK(dma(X + i * MB2) == FAULT, "DMA through a domain that lags behind");
    go(2);
    for (u32 i = 0; i < 3U; i++)
        OK(acc(2, X + i * MB2, true));
}

/* VM1's guest asks for a reset: its RAM is restored in steps, out of reach */
static void scrub(void)
{
    int rc;

    enter_on(2, 1);
    enter_on(3, 1);
    OK(acc(2, GPA0, true));
    OK(acc(3, GPA0 + PG, true));
    memset(ram1, 0xEE, sizeof(ram1));
    on(2);
    vm_guest_stop(&vm[1], VM_LIFELINE_GUEST_RESET);
    CHECK(vm_restart(&vm[1]) == VM_LC_EBUSY && vm[1].scrub_left == 0U, "restored under running vCPUs");
    ack(1);
    while ((rc = vm_restart(&vm[1])) == VM_LC_EBUSY) {
        hits++;
        CHECK(acc(2, GPA0, true) == FAULT && acc(3, GPA0 + PG, true) == FAULT,
              "I6: VM1's RAM reached while it is restored");
        CHECK(hc(HC_VM_CREATE, 1, 0) == HC_EBUSY, "created half restored");
    }
    CHECK(rc == VM_LC_OK && hits > 1U, "restart: %d after %u steps", rc, hits);
    CHECK(ram1[0] == 0xB1U && ram1[PG] == 0U && ram1[RAM1 - 1U] == 0U, "not as it booted");
    enter_on(2, 1);
    enter_on(3, 1);
    OK(acc(2, GPA0, true));
    OK(acc(3, GPA0 + PG, true));
}

static const struct { const char *name; void (*fn)(void); const char *what; } cases[] = {
#define C(f, w) { #f, f, w }
    C(enomem_walk, "a table page freed by a failed MAP, reused without a TLBI"),
    C(link_order_cpu, "a table entry stored before its table page is written"),
    C(link_order_smmu, "a table entry the SMMU can follow before its table page is written"),
    C(unmap_reuse, "an unmapped page still reached through a TLB"),
    C(split_enomem, "a block split that ran out of pages"),
    C(map_rollback, "a MAP that ran out of pages half way"),
    C(protect_ro, "a write-protected page still written"),
    C(flush_steps, "walks inside the VMID flush"),
    C(destroy_lookup, "a lookup against a destroy"),
    C(vmid_reuse, "a VMID that comes back on an idle pCPU"),
    C(clean_unmap, "a set/way clean against an UNMAP"),
    C(dma_unmap, "a passed-through device against an UNMAP"),
    C(dma_detach, "a released device still reaching its old VM"),
    C(dma_block, "a device whose domain cannot follow"),
    C(scrub, "a reboot's RAM restore"),
};

/* TSan stops the process at its first report: say which case it was */
void __sanitizer_set_death_callback(void (*fn)(void));
static void on_death(void)
{
    fprintf(stderr, "FAIL data race: %s\n", what);
}

static bool directed(const char *only)
{
    u32 ran = 0, failed = 0;

    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int st = 0;

        if (only != NULL && strcmp(only, cases[i].name) != 0)
            continue;
        ran++;
        (void)fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            what = cases[i].what;
            setup();
            cases[i].fn();
            exit(bad != 0U ? 1 : 0);
        }
        if (pid < 0 || waitpid(pid, &st, 0) != pid || st != 0) {
            failed++;
            printf("FAIL stage2_race %s: %s\n", cases[i].name, cases[i].what);
        }
    }
    printf("stage2_race: %u directed cases, %u failed\n", ran, failed);
    return ran != 0U && failed == 0U;
}

/* ---- random rounds --------------------------------------------------------- */
static u32 ops, done_svc;
static u64 seed;

/* Each Service VM pCPU has a 2 MB block and NP pages of its own to give,
 * and its own places for them in either VM: only it maps and unmaps there. */
#define NP 12U
#define NS 8U                           /* places for pages, across the 1 GB line */
static u64 block_ipa(u32 s) { return s == 0U ? WIN : MID + MB2; }
static u64 slot_ipa(u32 s, u32 k)
{
    return k < 4U ? MID - (s + 1U) * 0x4000U + k * PG : MID + s * 0x4000U + (k - 4U) * PG;
}
static u64 any_ipa(void)
{
    u32 s = (u32)rnd(2);

    switch (rnd(4)) {
    case 0:  return block_ipa(s) + rnd(512) * PG;
    case 1:  return GPA0 + rnd(RAM1 / PG) * PG;     /* VM1's; VM0's too */
    default: return slot_ipa(s, (u32)rnd(NS));
    }
}

static struct mine {
    struct { u32 vm, k; } pg[NP];       /* vm 0: not given */
    bool used[NR_VMS][NS];
    u32 bvm, hole;                      /* the block; the page taken out of it, 0: none */
    bool lo, hi;                        /* its halves around the hole, still given */
} mine[2];

static void edit_block(u32 t)
{
    struct mine *w = &mine[me];
    u32 j = me * 512U;
    u64 ipa = block_ipa(me);

    if (w->bvm == 0U) {
        if (give(t, ipa, j, 512) == HC_OK) {
            w->bvm = t;
            w->hole = 0;
        }
    } else if (w->hole == 0U && rnd(3) != 0U) {
        u32 q = 1U + (u32)rnd(510);
        s64 rc = take(w->bvm, ipa + q * PG, j + q, 1);

        if (rc == HC_OK)
            count(N_SPLIT);
        if (rc == HC_OK || rc == HC_EINVAL) {
            w->hole = q;
            w->lo = w->hi = true;
        }
    } else if (w->hole == 0U) {
        if (take(w->bvm, ipa, j, 512) != HC_EBUSY)
            w->bvm = 0;
    } else {
        u32 q = w->hole;

        w->lo = w->lo && take(w->bvm, ipa, j, q) == HC_EBUSY;
        w->hi = w->hi && take(w->bvm, ipa + (q + 1U) * PG, j + q + 1U, 511U - q) == HC_EBUSY;
        if (!w->lo && !w->hi)
            w->bvm = 0;
    }
}

static void edit(u32 t)
{
    struct mine *w = &mine[me];
    u32 j = (u32)rnd(NP), page = JX + me * 64U + j, k = (u32)rnd(NS), run = 0;

    if (rnd(20) == 0U) {
        edit_block(t);
    } else if (w->pg[j].vm == 0U) {
        /* a run of free pages to a run of free places */
        while (run < 3U && j + run < NP && k + run < NS && w->pg[j + run].vm == 0U &&
               !w->used[t][k + run] && slot_ipa(me, k + run) == slot_ipa(me, k) + run * PG)
            run++;
        if (run != 0U && give(t, slot_ipa(me, k), page, run) == HC_OK)
            for (u32 i = 0; i < run; i++) {
                w->pg[j + i].vm = t;
                w->pg[j + i].k = k + i;
                w->used[t][k + i] = true;
            }
    } else if (rnd(3) == 0U) {
        (void)protect(w->pg[j].vm, slot_ipa(me, w->pg[j].k), page, rnd(2) != 0U);
    } else if (take(w->pg[j].vm, slot_ipa(me, w->pg[j].k), page, 1) != HC_EBUSY) {
        w->used[w->pg[j].vm][w->pg[j].k] = false;
        w->pg[j].vm = 0;
    }
}

static void *svc_main(void *arg)
{
    on((u32)(uintptr_t)arg);
    rng = seed * 0x9E3779B97F4A7C15ULL + me + 1U;
    for (u32 i = 0; i < ops; i++) {
        u32 t = rnd(20) == 0U ? 1U : 2U + (u32)rnd(2);
        u64 q;

        if (hc(HC_VM_CREATE, t, 0) == HC_OK && t != 1U) {
            if (rnd(2) == 0U)
                (void)hc(HC_DEV_ASSIGN, t, SID);
            edit(t);
        }
        (void)hc(HC_VM_START, t, 0);
        (void)hc(HC_VM_PAUSE, t, 0);
        do {
            (void)sched_yield();
            (void)hc5(HC_VM_QUERY, t, 0, 0, 0, 0, &q);
        } while (HC_VM_QUERY_LC(q) == VM_LC_STARTED && (q & HC_VM_QUERY_PAUSED) != 0U &&
                 (q & HC_VM_QUERY_EXEC_QUIESCED) == 0U);
        for (u32 k = t == 1U ? 0U : (u32)rnd(8); k != 0U && i < ops; k--, i++)
            edit(t);
        (void)hc(rnd(t == 1U ? 2U : 6U) == 0U ? HC_VM_DESTROY : HC_VM_RESUME, t, 0);
    }
    __atomic_fetch_add(&done_svc, 1, __ATOMIC_RELEASE);
    return NULL;
}
static bool running(void) { return __atomic_load_n(&done_svc, __ATOMIC_ACQUIRE) < 2U; }

/* the boot pCPU of VM1 runs its restart, as the scheduler loop does */
static void restart1(void)
{
    u64 vttbr = pc[me].vttbr;

    if (__atomic_load_n(&vm[1].restart, __ATOMIC_ACQUIRE) == 0U &&
        __atomic_load_n(&vm[1].scrub_left, __ATOMIC_ACQUIRE) == 0U)
        return;
    if (vm_restart(&vm[1]) == VM_LC_OK)
        count(N_RESTART);
    CHECK(pc[me].vttbr == vttbr && pc[me].eff == vttbr, "I4: a restart leaves another VTTBR");
}

/* A guest pCPU: at the top of the loop it is in no guest and confirms the
 * pauses; then it runs one, or idles in the last one's Stage-2. */
static void *guest_main(void *arg)
{
    on((u32)(uintptr_t)arg);
    rng = seed * 0x9E3779B97F4A7C15ULL + me + 1U;
    while (running()) {
        struct vm *m = &vm[1U + rnd(NR_VMS - 1U)];
        u64 word = 0;

        for (u32 i = 1; i < (u32)NR_VMS; i++) {
            u64 w = __atomic_load_n(&vm[i].pause_state, __ATOMIC_ACQUIRE);

            __atomic_store_n(&vm[i].pause_ack[me], w, __ATOMIC_RELEASE);
            word = &vm[i] == m ? w : word;
        }
        if (me == NG)
            restart1();
        if ((word & 1U) != 0U || __atomic_load_n(&m->vcpu[0].state, __ATOMIC_ACQUIRE) == VCPU_OFF) {
            for (u32 i = 0; i < 4U; i++)
                (void)spec(me, any_ipa());
            (void)sched_yield();
            continue;
        }
        enter(m);
        for (u32 i = 1U + (u32)rnd(8); i != 0U; i--)
            (void)acc(me, any_ipa(), rnd(2) != 0U);
        if (m == &vm[1] && me == NG && rnd(16) == 0U)
            vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    }
    return NULL;
}

static void *dma_main(void *arg)
{
    (void)arg;
    rng = seed * 0x9E3779B97F4A7C15ULL + 77U;
    while (running()) {
        if (dma(any_ipa()) != DONE || rnd(8) == 0U)
            (void)sched_yield();
    }
    return NULL;
}

/* EL2's own walks: GPA2HPA, a TEE call's buffer, set/way */
static void *reader_main(void *arg)
{
    on((u32)(uintptr_t)arg);
    rng = seed * 0x9E3779B97F4A7C15ULL + me + 1U;
    while (running()) {
        struct vm *m = &vm[1U + rnd(NR_VMS - 1U)];
        u64 pa, done = 0;
        int rc = -1;

        switch (rnd(4)) {
        case 0:
            cleaning = m;
            for (u64 ipa = stage2_clean_ram(m, 0, &done); ipa != 0U;)
                ipa = stage2_clean_ram(m, ipa, &done);
            cleaning = NULL;
            break;
        case 1:  rc = stage2_ram_gpa2hpa(m, any_ipa(), &pa); break;
        default: rc = stage2_gpa2hpa(m, any_ipa(), &pa); break;
        }
        if (rc == 0) {
            count(N_LOOKUP);
            CHECK(m->id == 1U ? pa - PA1 < RAM1 : pa - PA0 < ND * PG, "VM%u's lookup: 0x%llx", m->id,
                  (unsigned long long)pa);
        }
        (void)sched_yield();
    }
    return NULL;
}

/* I7, every thread gone: each VM destroyed and created again */
static void all_back(u32 used)
{
    threads = false;
    on(NG);
    while (vm[1].restart != 0U || vm[1].scrub_left != 0U) {
        ack(1);
        restart1();
    }
    on(0);
    for (u32 t = 1; t < (u32)NR_VMS; t++) {
        if (vm[t].lc == VM_LC_STARTED) {
            (void)hc(HC_VM_PAUSE, t, 0);
            ack(t);
        }
        if (vm[t].lc != VM_LC_EMPTY)
            OK(hc(HC_VM_DESTROY, t, 0));
    }
    for (u32 t = 1; t < (u32)NR_VMS; t++)
        OK(hc(HC_VM_CREATE, t, 0));
    CHECK(pages() == used, "I7: %u Stage-2 table pages, %u at the start", pages(), used);
    CHECK(smmu_pages() == (*(u64 *)BOARD_SMMU_MEM_PA != 0U ? 1U : 0U), "I7: %u SMMU table pages left",
          smmu_pages());
    OK(hc(HC_VM_START, 1, 0));
    memset(mine, 0, sizeof(mine));
    memset(own, 0, sizeof(own));
}

static void round_(u32 used)
{
    static void *(*const fn[])(void *) = { svc_main, svc_main, guest_main, guest_main, reader_main,
                                           dma_main };
    pthread_t th[6];

    done_svc = 0;
    threads = true;
    for (u32 i = 0; i < 6U; i++)
        if (pthread_create(&th[i], NULL, fn[i], (void *)(uintptr_t)i) != 0) {
            printf("FAIL stage2_race: no thread\n");
            exit(1);
        }
    for (u32 i = 0; i < 6U; i++)
        (void)pthread_join(th[i], NULL);
    all_back(used);
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

int main(void)
{
    const char *only = getenv("S2RACE_CASE");
    u32 rounds = (u32)env("S2RACE_ROUNDS", 4);

    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    __sanitizer_set_death_callback(on_death);
    seed = env("S2RACE_SEED", (u64)time(NULL));
    ops = (u32)env("S2RACE_OPS", 1500);
    if (only == NULL || strcmp(only, "random") != 0) {
        bool ok = directed(only);

        if (!ok || only != NULL) {
            printf("%s stage2_race\n", ok ? "PASS" : "FAIL");
            return ok ? 0 : 1;
        }
    }
    what = "random rounds";
    printf("stage2_race: seed %llu, %u rounds x %u\n", (unsigned long long)seed, rounds, ops);
    setup();
    u32 used = pages();
    for (u32 i = 0; i < 8U; i++)        /* so that maps run out now and then */
        CHECK(stage2_page_take() != NULL, "no page to take");
    for (u32 i = 0; i < rounds && bad == 0U; i++, seed++)
        round_(used + 8U);
    for (u32 k = 0; k < N_NR; k++) {
        printf(" %s %llu", n_name[k], (unsigned long long)n[k]);
        /* a run that never got there proves nothing */
        CHECK(n[k] != 0U || (u64)ops * rounds < 6000U, "no %s at all", n_name[k]);
    }
    printf("\n");
    if (bad != 0U) {
        printf("FAIL stage2_race: %llu failures, seed %llu\n", (unsigned long long)bad,
               (unsigned long long)(seed - 1U));
        return 1;
    }
    printf("PASS stage2_race\n");
    return 0;
}

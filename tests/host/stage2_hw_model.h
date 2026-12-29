/* SPDX-License-Identifier: BSD-3-Clause */
/* What stage2_race_test and stage2_model_test share: the VMs, a model of the
 * TLBs of each pCPU and of the SMMU (leaves and table pointers a walk may
 * keep until the right invalidation completes), the instructions that drive
 * it (stage2_race_asm.h), the table pools, and stubs for the rest of the
 * hypervisor. The includer defines own_ok() and any_ipa(), and may add to
 * VM0's config with VM0_MORE. */
#ifndef STAGE2_HW_MODEL_H
#define STAGE2_HW_MODEL_H

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <types.h>
#include <board.h>
#include <hypercall.h>
#include <hv_timer.h>
#include <io_req.h>
#include <iommu.h>
#include <percpu.h>
#include <pgpool.h>
#include <vm.h>
#include <vm_config.h>
#include "s2_table.h"
#include "stage2.h"
#include "smmuv3_tbl.h"

#define RLX    __ATOMIC_RELAXED
#define PG     0x1000ULL
#define MB2    0x200000ULL
#define OA     0x0000FFFFFFFFF000ULL
#define RW     (VM_MEM_R | VM_MEM_W)
#define SID    8U                       /* and SID + 1: two devices */
#define NG     2U                       /* guest pCPUs: 2 and 3 */
#define READER 4U

/* VM0's RAM; its first 8 MB are what it gives VM2 and VM3 */
#define GPA0   0x40000000ULL
#define PA0    0x880000000ULL
#define ND     2048U
/* VM1, static, rebooted by the hypervisor from its boot image */
#define PA1    0x8A0000000ULL
#define RAM1   0x40000ULL
/* VM2's and VM3's RAM window, across a 1 GB line */
#define WIN    0x7FC00000ULL
#define MID    0x80000000ULL

static u8 ram1[RAM1] __attribute__((aligned(4096)));
static u8 boot1[PG];
#ifndef VM0_MORE
#define VM0_MORE
#endif
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .mem_base = GPA0, .mem_size = 0x10000000ULL, .ram_pa = PA0, .arch.vmid = 1,
            .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2, VM0_MORE },
    [1] = { .mem_base = GPA0, .mem_size = RAM1, .ram_pa = PA1, .arch.vmid = 2,
            .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 2, .boot_len = PG, .boot_copy_pa = (uintptr_t)boot1 },
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .mem_base = WIN, .mem_size = 4U * MB2,
            .arch.vmid = 3, .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 2 },
    [3] = { .load_order = VM_LOAD_POST_LAUNCHED, .mem_base = WIN, .mem_size = 4U * MB2,
            .arch.vmid = 4, .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
_Thread_local struct percpu *host_this_percpu;
static _Thread_local u32 me;
static _Thread_local u64 rng = 1U;

static u64 bad;
#define CHECK(c, ...) do { if (!(c) && __atomic_fetch_add(&bad, 1, RLX) < 6U) { \
        printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static u64 rnd(u64 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng % n;
}

static void on(u32 p)
{
    me = p;
    host_this_percpu = &percpu[p];
}

enum { N_MAP, N_UNMAP, N_PROTECT, N_SPLIT, N_ENOMEM, N_CREATE, N_DESTROY, N_RESTART, N_HIT,
       N_WALKHIT, N_FAULT, N_OK, N_DMA, N_ABORT, N_STALE, N_CLEAN, N_LOOKUP, N_NR };
static const char *const n_name[N_NR] = {
    "map", "unmap", "protect", "split", "enomem", "create", "destroy", "restart", "tlb-hit",
    "walk-hit", "fault", "access", "dma", "dma-abort", "stale-walk", "clean", "lookup" };
static u64 n[N_NR], n_tlbi;
static void count(u32 k) { __atomic_fetch_add(&n[k], 1, RLX); }

/* ---- who owns what --------------------------------------------------------- */
static u8 ro[ND];                       /* a page given read-only */
static bool ram1_up;                    /* VM1's RAM is a running VM's (I6) */

static bool own_ok(u64 pa, u32 vm);     /* the includer's: may VM `vm` reach this page? */

/* ---- the TLBs -------------------------------------------------------------- */
enum { FREE, LEAF, TABLE2, TABLE3 };    /* TABLEn: the level-n table for [ipa, + size) */
#define NE 16U
struct ent {
    u8 kind, w;
    u8 zombie;      /* pCPU + 1 whose TLBI dropped it, a store still in flight (A55 2441007) */
    u8 stale;       /* walked from a dead root: harmless till the VMID runs here again */
    u16 vmid;
    u64 ipa, size, pa;
};
struct tlb {
    u32 next, owner;                    /* ticket lock: a walk, or one entry's removal */
    u32 at;
    struct ent e[NE], uncached;
};
static struct pcpu {
    struct tlb t;
    u64 vttbr, eff;                     /* written; in effect, from the next isb */
    bool wrote, stale;                  /* eff's root is freed, and a TLBI told us */
    u64 home;                           /* loaded or resumed here: idle, it stays */
    bool dead;                          /* home's root is freed, and told: stale if in effect */
    bool ish;                           /* a dsb ish since the last lock taken */
    bool all, here, zmade, zkill;       /* TLBIs issued: broadcast, local; second round */
    u64 vm_all, vm_here;                /* the VMIDs (bits) they drop */
} pc[NR_CPUS];

/* the SMMU: two devices, their cached STEs, commands not yet synced */
static struct {
    struct tlb t;
    struct ste {
        bool cached, s2;
        u16 vmid;
        u64 root;
    } ste[2];
    u32 cons;
    u64 p_ste, p_vm;                    /* what a CMD_SYNC will drop: StreamIDs, VMIDs (bits) */
} smmu;

/* own ticket lock: the product's is a step of the model */
static void tlb_lock(struct tlb *t)
{
    u32 my = __atomic_fetch_add(&t->next, 1, RLX);

    while (__atomic_load_n(&t->owner, __ATOMIC_ACQUIRE) != my)
        (void)sched_yield();
}
static void tlb_unlock(struct tlb *t) { __atomic_store_n(&t->owner, t->owner + 1U, __ATOMIC_RELEASE); }

/* A walk no invalidation has to wait for (a dead root), or a load whose
 * order the driver's dsb st gives (an STE): not TSan's business. */
static __attribute__((noinline, no_sanitize_thread)) u64 rd_raw(const u64 *p)
{
    return *(const volatile u64 *)p;
}

/* both table pools, one 4 MB range: which pages are allocated */
#define POOLS  BOARD_SMMU_MEM_PA
_Static_assert(BOARD_S2_POOL_PA == BOARD_SMMU_MEM_PA + MB2, "the two pools adjoin");
static u8 live[1024];
static bool in_pool(u64 pa) { return pa - POOLS < sizeof(live) * PG; }
static bool is_live(u64 pa) { return __atomic_load_n(&live[(pa - POOLS) / PG], RLX) != 0U; }

static struct ent *find(struct tlb *t, u16 vmid, u64 ipa, u8 kind)
{
    for (u32 i = 0; i < NE; i++)
        if (t->e[i].kind == kind && t->e[i].zombie == 0U && t->e[i].vmid == vmid &&
            ipa - t->e[i].ipa < t->e[i].size)
            return &t->e[i];
    return NULL;
}

static struct ent *put(struct tlb *t, struct ent e)
{
    struct ent *x = &t->uncached;       /* every entry a store in flight: keep those */

    for (u32 i = 0; i < NE && x == &t->uncached; i++) {
        t->at = (t->at + 1U) % NE;
        if (t->e[t->at].zombie == 0U)
            x = &t->e[t->at];
    }
    *x = e;
    return x;
}

/* The leaf for `ipa`, cached or walked for and then cached; NULL: a
 * translation fault. Under t's lock. */
static struct ent *walk(struct tlb *t, u16 vmid, u64 root, bool stale, u64 ipa)
{
    struct ent *e = find(t, vmid, ipa, LEAF);
    u64 table = root;
    u32 lvl = 1U;

    if (e != NULL) {
        count(N_HIT);
        return e;
    }
    for (u8 k = TABLE3; k >= TABLE2 && lvl == 1U; k--)
        if ((e = find(t, vmid, ipa, k)) != NULL) {
            count(N_WALKHIT);
            table = e->pa;
            stale = stale || e->stale != 0U;    /* before a load's TLBI: still from there */
            lvl = k == TABLE3 ? 3U : 2U;
        }
    for (;; lvl++) {
        u32 sh = 39U - 9U * lvl;
        u64 size = 1ULL << sh, d;

        if (!in_pool(table)) {
            CHECK(stale, "I2: VMID %u's walk of 0x%llx follows 0x%llx, no table", vmid,
                  (unsigned long long)ipa, (unsigned long long)table);
            return NULL;
        }
        const u64 *at = (const u64 *)(uintptr_t)table + ((ipa >> sh) & 511U);
        d = stale ? rd_raw(at) : __atomic_load_n(at, __ATOMIC_ACQUIRE);
        if ((d & 1U) == 0U || (lvl == 3U && (d & 3U) != 3U))
            return NULL;
        struct ent x = { .kind = LEAF, .w = (u8)((d >> 7) & 1U), .stale = stale, .vmid = vmid,
                         .ipa = ipa & ~(size - 1U), .size = size, .pa = d & OA };
        if (lvl == 3U || (d & 3U) == 1U)
            return put(t, x);
        x.kind = lvl == 1U ? TABLE2 : TABLE3;
        (void)put(t, x);
        table = d & OA;
    }
}

/* I1 for the stores a TLBI has overtaken: they land some time before the
 * second broadcast round completes. Under t's lock. */
static void in_flight(const struct tlb *t)
{
    for (u32 i = 0; i < NE; i++)
        for (u64 at = 0; t->e[i].zombie != 0U && at < t->e[i].size; at += PG)
            CHECK(own_ok(t->e[i].pa + at, t->e[i].vmid - 1U),
                  "I1: VM%u's store in flight lands in page 0x%llx, no more its own (second TLBI round)",
                  t->e[i].vmid - 1U, (unsigned long long)(t->e[i].pa + at));
}

/* pCPU p's MMU at `ipa` in its current Stage-2, speculatively: only caches */
static bool spec(u32 p, u64 ipa)
{
    struct pcpu *c = &pc[p];
    bool ok = false;

    tlb_lock(&c->t);
    if ((c->eff & OA) != 0U) {
        ok = walk(&c->t, (u16)(c->eff >> 48), c->eff & OA, c->stale, ipa) != NULL;
        if (c->stale)
            count(N_STALE);
    }
    tlb_unlock(&c->t);
    return ok;
}

enum { DONE, FAULT, DENIED };
/* the guest on pCPU p loads or stores at `ipa` */
static int acc(u32 p, u64 ipa, bool wr)
{
    struct pcpu *c = &pc[p];
    u16 vmid = (u16)(c->eff >> 48);
    int rc = DONE;

    tlb_lock(&c->t);
    in_flight(&c->t);
    const struct ent *e = walk(&c->t, vmid, c->eff & OA, c->stale, ipa);
    if (e == NULL) {
        rc = FAULT;
    } else if (wr && e->w == 0U) {
        rc = DENIED;
    } else {
        u64 pa = e->pa + (ipa - e->ipa);

        CHECK(own_ok(pa, vmid - 1U), "I1: VM%u on pCPU%u reaches 0x%llx through 0x%llx, not its page",
              vmid - 1U, p, (unsigned long long)pa, (unsigned long long)ipa);
        CHECK(!wr || pa - PA0 >= ND * PG || !__atomic_load_n(&ro[(pa - PA0) / PG], RLX),
              "I1: VM%u writes read-only page 0x%llx", vmid - 1U, (unsigned long long)pa);
    }
    tlb_unlock(&c->t);
    count(rc == DONE ? N_OK : N_FAULT);
    return rc;
}

/* device `sid` reads or writes at `ipa` */
static int dma_of(u32 sid, u64 ipa)
{
    struct ste *d = &smmu.ste[sid - SID];
    int rc = FAULT;

    tlb_lock(&smmu.t);
    if (!d->cached) {
        u64 l2 = rd_raw((const u64 *)BOARD_SMMU_MEM_PA + (sid >> SMMU_SPLIT)) & 0x000FFFFFFFFFFFC0ULL;
        const u64 *ste = (const u64 *)(uintptr_t)l2 + (sid & ((1U << SMMU_SPLIT) - 1U)) * 8U;

        d->s2 = l2 != 0U && ((rd_raw(ste) >> 1) & 7U) == 6U;
        if (d->s2) {
            d->vmid = (u16)rd_raw(ste + 2);
            d->root = rd_raw(ste + 3) & OA;
        }
        d->cached = true;
    }
    if (d->s2) {
        const struct ent *e = walk(&smmu.t, d->vmid, d->root, false, ipa);

        if (e != NULL) {
            rc = DONE;
            CHECK(own_ok(e->pa + (ipa - e->ipa), d->vmid - 1U),
                  "I1: VM%u's device reaches 0x%llx through 0x%llx, not its page", d->vmid - 1U,
                  (unsigned long long)(e->pa + (ipa - e->ipa)), (unsigned long long)ipa);
        }
    }
    tlb_unlock(&smmu.t);
    count(rc == DONE ? N_DMA : N_ABORT);
    return rc;
}

/* ---- the instructions ------------------------------------------------------ */
/* a directed case's stop: before each instruction ("msr vttbr_el2", ...),
 * "lock", "alloc" and "free" */
static void (*at_step)(const char *ev);
static bool threads;                    /* the random rounds: pCPUs speculate */
static u64 any_ipa(void);

static void step(const char *ev)
{
    if (at_step != NULL)
        at_step(ev);
    else if (threads && me < READER && rnd(4) == 0U)
        (void)spec(me, any_ipa());
}

/* dsb: the TLBIs it covers have reached every pCPU they name, and each of
 * those has ended the walk it was in (its lock). */
static void tlbi_done(bool ish)
{
    struct pcpu *c = &pc[me];
    bool all = ish && c->all, zmade = false;

    if (!all && !c->here)
        return;
    for (u32 p = all ? 0U : me; p < (all ? (u32)NR_CPUS : me + 1U); p++) {
        struct pcpu *q = &pc[p];
        u64 vms = (all ? c->vm_all : 0U) | (p == me ? c->vm_here : 0U);

        tlb_lock(&q->t);
        for (u32 i = 0; i < NE; i++) {
            struct ent *e = &q->t.e[i];

            if (e->kind == FREE)
                continue;
            if (e->zombie != 0U) {
                if (all && c->zkill && e->zombie == me + 1U)
                    *e = (struct ent){ .kind = FREE };
            } else if (((vms >> e->vmid) & 1U) != 0U) {
                if (all && e->kind == LEAF && e->w != 0U && e->stale == 0U) {
                    e->zombie = (u8)(me + 1U);
                    zmade = true;
                } else {
                    *e = (struct ent){ .kind = FREE };
                }
            }
        }
        /* its root is gone and this told it so: what it still walks from
         * there is this pCPU's own problem, until the next load */
        q->stale = q->stale || (in_pool(q->eff & OA) && !is_live(q->eff & OA));
        q->dead = q->dead || (in_pool(q->home & OA) && !is_live(q->home & OA));
        tlb_unlock(&q->t);
    }
    c->here = false;
    c->vm_here = 0;
    if (all) {
        c->all = c->zkill = false;
        c->vm_all = 0;
        c->zmade = zmade;
    }
}

static void tlbi(const char *op)
{
    struct pcpu *c = &pc[me];
    u64 vm = 1ULL << ((c->eff >> 48) & 63U);

    if (strcmp(op, "vmalls12e1") == 0) {
        c->here = true;
        c->vm_here |= vm;
    } else if (strcmp(op, "vmalle1") == 0) {
        c->here = true;                     /* stage 1 only */
    } else if (strcmp(op, "vmalls12e1is") == 0 || strcmp(op, "vmalle1is") == 0 ||
               strcmp(op, "vale2is") == 0) {
        if (strcmp(op, "vmalls12e1is") == 0) {
            __atomic_fetch_add(&n_tlbi, 1, RLX);
            if (!c->ish)
                return;                     /* may precede the table's stores: no use */
            c->vm_all |= vm;
        }
        c->all = true;
        c->zkill = c->zmade;                /* only after the first round's dsb */
    } else {
        printf("FAIL: tlbi %s: not modelled\n", op);
        exit(1);
    }
}

/* The command written since. The SMMU takes it at the PROD write, which is
 * no instruction the model sees: taken here, at the dsb before it, and the PROD
 * write is checked at the next command. An invalidation takes effect at the
 * CMD_SYNC. */
static void smmu_take(void)
{
    u64 *q = (u64 *)(BOARD_SMMU_MEM_PA + 0x2000U), *c;

    tlb_lock(&smmu.t);
    while ((c = &q[(smmu.cons & ((1U << SMMU_CMDQ_LOG2) - 1U)) * 2U])[0] != 0U) {
        u32 prod = *(volatile u32 *)(BOARD_SMMUV3_BASE + 0x98U);

        CHECK(prod == smmu.cons, "SMMU command %u written with PROD at %u", smmu.cons, prod);
        switch (c[0] & 0xFFU) {
        case 0x03: smmu.p_ste |= 1ULL << ((c[0] >> 32) & 63U); break; /* CFGI_STE */
        case 0x04: smmu.p_ste = ~0ULL; break;                       /* CFGI_ALL */
        case 0x28: smmu.p_vm |= 1ULL << ((c[0] >> 32) & 63U); break; /* TLBI_S12_VMALL */
        case 0x30: smmu.p_vm = ~0ULL; break;                        /* TLBI_NSNH_ALL */
        case 0x46:
            for (u32 i = 0; i < 2U; i++)
                if (((smmu.p_ste >> (SID + i)) & 1U) != 0U)
                    smmu.ste[i].cached = false;
            for (u32 i = 0; i < NE; i++)
                if (((smmu.p_vm >> smmu.t.e[i].vmid) & 1U) != 0U)
                    smmu.t.e[i].kind = FREE;
            smmu.p_ste = 0;
            smmu.p_vm = 0;
            break;
        default: CHECK(false, "SMMU command 0x%llx: not modelled", (unsigned long long)c[0]); break;
        }
        c[0] = 0;
        smmu.cons = smmu_q_inc(smmu.cons, SMMU_CMDQ_LOG2);
        *(volatile u32 *)(BOARD_SMMUV3_BASE + 0x9CU) = smmu.cons;
    }
    tlb_unlock(&smmu.t);
}

void s2hw(const char *t, u64 *v);
void s2hw(const char *t, u64 *v)
{
    struct pcpu *c = &pc[me];

    step(t);
    if (strcmp(t, "mrs vttbr_el2") == 0) {
        *v = c->vttbr;
    } else if (strcmp(t, "mrs S3_0_C0_C7_2") == 0) {
        *v = 0;                             /* no FEAT_S2FWB */
    } else if (strcmp(t, "msr vttbr_el2") == 0) {
        c->vttbr = *v;
        c->wrote = true;
    } else if (strcmp(t, "isb") == 0) {
        if (c->wrote) {
            tlb_lock(&c->t);
            c->eff = c->vttbr;
            c->stale = c->dead && c->eff == c->home;
            tlb_unlock(&c->t);
            c->wrote = false;
        }
    } else if (strcmp(t, "dsb ish") == 0) {
        tlbi_done(true);
        c->ish = true;
    } else if (strcmp(t, "dsb nsh") == 0) {
        tlbi_done(false);
    } else if (strcmp(t, "dsb st") == 0) {
        smmu_take();
    } else if (strncmp(t, "tlbi ", 5) == 0) {
        tlbi(t + 5);
    } else if (strcmp(t, "msr mair_el2") != 0 && strcmp(t, "msr vtcr_el2") != 0 &&
               strcmp(t, "dsb ld") != 0) {
        printf("FAIL: \"%s\": not modelled\n", t);
        exit(1);
    }
}

/* from the asm macros (stage2_race_asm.h): s2hw(text, &value), every
 * register kept */
__asm__(".text\n.globl s2hw_entry\n.type s2hw_entry,@function\ns2hw_entry:\n"
"push %rbp\nmov %rsp,%rbp\n"
"push %rax\npush %rcx\npush %rdx\npush %rsi\npush %rdi\npush %r8\npush %r9\npush %r10\npush %r11\n"
"sub $520,%rsp\nand $-16,%rsp\nfxsave (%rsp)\n"
"mov 16(%rbp),%rdi\nlea 24(%rbp),%rsi\ncld\ncall s2hw\n"
"fxrstor (%rsp)\nlea -72(%rbp),%rsp\n"
"pop %r11\npop %r10\npop %r9\npop %r8\npop %rdi\npop %rsi\npop %rdx\npop %rcx\npop %rax\n"
"pop %rbp\nret\n");

void s2_lock_step(void)
{
    pc[me].ish = false;                     /* what it protects may change now */
    step("lock");
}

/* ---- the table pools ------------------------------------------------------- */
u64 *__real_pg_pool_alloc(struct pg_pool *p);
void __real_pg_pool_free(struct pg_pool *p, u64 *page);
u64 *__wrap_pg_pool_alloc(struct pg_pool *p);
void __wrap_pg_pool_free(struct pg_pool *p, u64 *page);

/* I2 for one TLB, under its lock */
static void unused_by(const struct tlb *t, u64 pa, const char *who, u32 id)
{
    for (u32 i = 0; i < NE; i++)
        CHECK(t->e[i].kind < TABLE2 || t->e[i].pa != pa || t->e[i].stale != 0U,
              "I2: table page 0x%llx handed out while %s%u still walks VMID %u's 0x%llx through it"
              " (freed without a TLBI)", (unsigned long long)pa, who, id, t->e[i].vmid,
              (unsigned long long)t->e[i].ipa);
}

u64 *__wrap_pg_pool_alloc(struct pg_pool *p)
{
    u32 i = 0;

    step("alloc");
    /* the page it will give, checked before it is zeroed: a lock taken here
     * afterwards would order that for a walker, whatever the entry's store */
    while (i < p->npages && ((p->bitmap[i / 64U] >> (i % 64U)) & 1U) != 0U)
        i++;
    u64 pa = (u64)(uintptr_t)&p->pages[i * 512UL];

    if (i == p->npages) {
        count(N_ENOMEM);
    } else if (pa >= BOARD_S2_POOL_PA) {
        for (u32 q = 0; q < NR_CPUS; q++) {
            tlb_lock(&pc[q].t);
            unused_by(&pc[q].t, pa, "pCPU", q);
            CHECK((pc[q].eff & OA) != pa || pc[q].stale, "I2: root 0x%llx handed out, live on pCPU%u",
                  (unsigned long long)pa, q);
            tlb_unlock(&pc[q].t);
        }
    } else {
        tlb_lock(&smmu.t);
        unused_by(&smmu.t, pa, "SMMU", 0);
        for (const struct ste *d = smmu.ste; d < smmu.ste + 2; d++)
            CHECK(!d->cached || !d->s2 || d->root != pa, "I2: the STE's root 0x%llx handed out",
                  (unsigned long long)pa);
        tlb_unlock(&smmu.t);
    }
    u64 *page = __real_pg_pool_alloc(p);
    CHECK(page == (i == p->npages ? NULL : &p->pages[i * 512UL]), "not the lowest free page");
    if (page != NULL)
        __atomic_store_n(&live[(pa - POOLS) / PG], 1U, RLX);
    return page;
}

void __wrap_pg_pool_free(struct pg_pool *p, u64 *page)
{
    step("free");
    __atomic_store_n(&live[((u64)(uintptr_t)page - POOLS) / PG], 0U, RLX);
    __real_pg_pool_free(p, page);
}

static u32 smmu_pages(void)
{
    u32 k = 0;

    for (u32 i = 0; i < MB2 / PG; i++)
        k += live[i];
    return k;
}

static u32 pages(void)
{
    u32 total;

    return stage2_pool_pages(&total);
}

/* ---- arm64's Stage-2 glue (guest/vm.c) ------------------------------------- */
int vm_arch_create(struct vm *m)
{
    if (m->id == 1U)
        __atomic_store_n(&ram1_up, true, RLX);
    int rc = stage2_init(m);
    if (rc == 0)
        count(N_CREATE);
    return rc;
}
int vm_arch_destroy(struct vm *m)
{
    stage2_destroy(m);
    count(N_DESTROY);
    return 0;
}
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    int rc = stage2_region_op(m, op, ipa, pa, len, op == STAGE2_OP_UNMAP ? 0U : s2_attr_from_prot(prot));

    return rc == 0 ? 0 : rc == S2_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
}
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    return stage2_gpa2hpa(m, gpa, pa) == 0 ? 0 : VM_MEM_EINVAL;
}
int vm_arch_dev_assign(struct vm *m, u64 dev)
{
    return iommu_assign(m, (u32)dev) == 0 ? 0 : VM_DEV_EBUSY;
}
int vm_arch_dev_deassign(struct vm *m, u64 dev)
{
    return iommu_release(m, (u32)dev) == 0 ? 0 : VM_DEV_ENODEV;
}
bool iommu_arch_msi_window(u64 *iova, u64 *pa) { (void)iova; (void)pa; return false; }

/* vcpu_arch_load / vcpu_arch_resume on this pCPU */
static void enter(struct vm *m)
{
    struct vcpu *v = &m->vcpu[me - NG];
    struct pcpu *c = &pc[me];

    tlb_lock(&c->t);
    c->home = v->arch.vttbr_el2;
    c->dead = false;
    tlb_unlock(&c->t);
    stage2_activate(v);
    if (v->launched) {
        __asm__ volatile("tlbi vmalle1\n\tdsb nsh\n\tisb" ::: "memory");
    } else {
        __asm__ volatile("tlbi vmalls12e1\n\tdsb nsh\n\tisb" ::: "memory");
        v->launched = true;
    }
    tlb_lock(&c->t);
    for (u32 i = 0; i < NE; i++)
        CHECK(c->t.e[i].kind == FREE || c->t.e[i].stale == 0U || c->t.e[i].vmid != m->config->arch.vmid,
              "I1: VM%u runs on pCPU%u with an entry walked from its last life's tables", m->id, me);
    tlb_unlock(&c->t);
}

/* ---- the rest of the hypervisor -------------------------------------------- */
static _Thread_local struct vm *cleaning;   /* stage2_clean_ram of this VM */

void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    if (cleaning != NULL)
        return (void *)pa;
    __atomic_store_n(&ram1_up, false, RLX);     /* vm_restart's: I6 from here */
    return pa >= PA1 && pa + len <= PA1 + RAM1 ? ram1 + (pa - PA1) : NULL;
}
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }
void cpu_arch_dcache_clean(const void *va, size_t len)
{
    for (u64 pa = (u64)(uintptr_t)va; cleaning != NULL && pa < (u64)(uintptr_t)va + len; pa += PG) {
        count(N_CLEAN);
        CHECK(own_ok(pa, cleaning->id), "I5: VM%u's clean touches 0x%llx, not its page",
              cleaning->id, (unsigned long long)pa);
    }
}
void vm_arch_reset(struct vm *m) { (void)m; }
void vcpu_arch_destroy(struct vcpu *v) { (void)v; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg) { (void)v; (void)cfg; }
void vm_arch_dev_quiesce(struct vm *m) { (void)m; }
bool vm_arch_pmu_ok(void) { return false; }
int vm_arch_tee(struct vm *m, bool y) { (void)m; (void)y; return VM_LC_OK; }
bool vm_tee_client(const struct vm *m) { return vm_is_service(m); }
int vm_arch_dev_intx(struct vm *m, u64 dev) { (void)m; (void)dev; return VM_DEV_ENODEV; }
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_reset(struct vm *m) { (void)m; }
int sched_vm_start(struct vm *v) { return vm_start(v); }
int sched_vm_pause(struct vm *v) { return vm_pause(v); }
int sched_vm_resume(struct vm *v) { return vm_resume(v); }
void sched_wake_io(struct vcpu *v) { (void)v; }
void vcpu_arch_io_complete(struct vcpu *v, u64 value) { (void)v; (void)value; }
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq) { (void)m; (void)virq; return NULL; }
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags) { (void)v; (void)virq; (void)flags; }
int vm_arch_inject_msi(struct vm *m, u64 a, u64 d, u64 id) { (void)m; (void)a; (void)d; (void)id; return -1; }
int vm_arch_ptdev_bind(struct vm *m, u32 p, u32 v, bool l) { (void)m; (void)p; (void)v; (void)l; return -1; }
bool vm_arch_ptdev_unbind(struct vm *m, u32 p, u32 v) { (void)m; (void)p; (void)v; return false; }
void vm_arch_ptdev_eoi(struct vm *m, u32 p) { (void)m; (void)p; }
void vm_arch_ptdev_settle(struct vm *m, u32 g) { (void)m; (void)g; }
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data, u64 *pa, u32 *pd)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)pa; (void)pd;
    return -1;
}
void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k) { (void)bdf; (void)idx; (void)k; }
void sched_wake(struct vcpu *v) { (void)v; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }
int printk(const char *fmt, ...) { (void)fmt; return 0; }
u64 cpu_arch_timer_freq(void) { return 0; }     /* vm_restart: one step a call */
u64 cpu_arch_now(void) { return 0; }
void cpu_arch_kick(u32 pcpu) { (void)pcpu; }
void cpu_arch_system_off(void) { printf("FAIL: system off\n"); exit(1); }
void cpu_arch_halt(void) { printf("FAIL: the hypervisor halted\n"); exit(1); }
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline) { (void)t; (void)pcpu; (void)deadline; }
void hv_timer_del(struct hv_timer *t) { (void)t; }

/* ---- the Service VM -------------------------------------------------------- */
static s64 hc5(u32 id, u64 t, u64 a1, u64 a2, u64 a3, u64 a4, u64 *ret)
{
    u64 a[5] = { t, a1, a2, a3, a4 };
    const struct pcpu *c = &pc[me];
    u64 vttbr = c->vttbr;
    s64 rc = hypercall_dispatch(&vm[0], id, a, ret);

    CHECK(c->vttbr == vttbr && c->eff == vttbr,
          "I4: hypercall 0x%x leaves pCPU%u in VTTBR 0x%llx (in effect 0x%llx), not its 0x%llx", id, me,
          (unsigned long long)c->vttbr, (unsigned long long)c->eff, (unsigned long long)vttbr);
    return rc;
}
static s64 hc(u32 id, u64 t, u64 a1)
{
    u64 ret;

    return hc5(id, t, a1, 0, 0, 0, &ret);
}

/* ---- set up ---------------------------------------------------------------- */
#define SREG(o) (*(volatile u32 *)(BOARD_SMMUV3_BASE + (o)))

/* The SMMU acknowledges CR0 and GBPA, which only the init waits for: its
 * register page is read-only then, so a write faults, runs alone (EFLAGS.TF)
 * and is answered before the driver's next instruction. */
static __attribute__((no_sanitize_thread)) void smmu_answer(int sig, siginfo_t *si, void *ctx)
{
    greg_t *fl = &((ucontext_t *)ctx)->uc_mcontext.gregs[17];    /* REG_EFL */

    if (sig == SIGSEGV) {
        if ((uintptr_t)si->si_addr - BOARD_SMMUV3_BASE >= PG)
            (void)signal(SIGSEGV, SIG_DFL);     /* not ours: fault again, for real */
        (void)mprotect((void *)BOARD_SMMUV3_BASE, PG, PROT_READ | PROT_WRITE);
        *fl |= 0x100;
        return;
    }
    SREG(0x24) = SREG(0x20);
    SREG(0x44) &= ~(1U << 31);
    (void)mprotect((void *)BOARD_SMMUV3_BASE, PG, PROT_READ);
    *fl &= ~0x100;
}

static void map_at(u64 pa, size_t len)
{
    if (mmap((void *)pa, len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)pa) {
        perror("FAIL: mmap of the pools");
        exit(1);
    }
}

static void setup(void)
{
    struct sigaction sa = { .sa_sigaction = smmu_answer, .sa_flags = SA_SIGINFO }, segv, trap;

    map_at(POOLS, 2U * MB2);
    map_at(BOARD_SMMUV3_BASE, 0x20000U);
    SREG(0x00) = (1U << 27) | (2U << 2) | 1U;       /* two-level, AArch64, stage 2 */
    SREG(0x04) = (SMMU_CMDQ_LOG2 << 21) | (SMMU_EVTQ_LOG2 << 16) | 16U;
    SREG(0x14) = (1U << 4) | 2U;                    /* 4 KB, 40-bit */
    memset(boot1, 0xB1, sizeof(boot1));
    on(0);
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
        }
    }
    io_req_pages_init(NR_VMS);
    CHECK(sigaction(SIGSEGV, &sa, &segv) == 0 && sigaction(SIGTRAP, &sa, &trap) == 0 &&
          mprotect((void *)BOARD_SMMUV3_BASE, PG, PROT_READ) == 0, "no answers from the SMMU");
    smmuv3_init();
    (void)mprotect((void *)BOARD_SMMUV3_BASE, PG, PROT_READ | PROT_WRITE);
    (void)sigaction(SIGSEGV, &segv, NULL);
    (void)sigaction(SIGTRAP, &trap, NULL);
    CHECK(iommu_arch_present(), "the SMMU did not come up");
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        CHECK(vm_create(&vm[i], &vm_configs[i]) == VM_LC_OK, "VM%u not created", i);
    (void)vm_start(&vm[0]);
    (void)vm_start(&vm[1]);
    for (u32 p = 0; p < NR_CPUS; p++)
        if (p < NG || p == READER) {
            on(p);
            stage2_activate(&vm[0].vcpu[0]);
        }
    on(0);
}

#endif /* STAGE2_HW_MODEL_H */

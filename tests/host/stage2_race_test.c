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
 * contents, guest/vm.c (its Stage-2 glue is copied below).
 * S2RACE_CASE=<name> runs one directed case, =random only the rounds;
 * S2RACE_OPS (per Service VM pCPU), S2RACE_ROUNDS, S2RACE_SEED. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .mem_base = GPA0, .mem_size = 0x10000000ULL, .ram_pa = PA0, .arch.vmid = 1,
            .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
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

static const char *what = "setup";      /* the running case, for a failure */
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
static u8 own[ND], ro[ND];              /* the VM a page was given to; read-only there */
static bool ram1_up;                    /* VM1's RAM is a running VM's (I6) */

static bool own_ok(u64 pa, u32 vm)
{
    if (pa - PA1 < RAM1)
        return vm == 1U && __atomic_load_n(&ram1_up, RLX);
    return pa - PA0 < ND * PG && __atomic_load_n(&own[(pa - PA0) / PG], RLX) == vm;
}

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
static bool answering;                  /* smmu_main runs, for the init */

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
static int dma(u64 ipa) { return dma_of(SID, ipa); }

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
 * write is checked at the next command. (Not in the init: a second try
 * starts PROD over.) An invalidation takes effect at the CMD_SYNC. */
static void smmu_take(void)
{
    u64 *q = (u64 *)(BOARD_SMMU_MEM_PA + 0x2000U), *c;

    tlb_lock(&smmu.t);
    while ((c = &q[(smmu.cons & ((1U << SMMU_CMDQ_LOG2) - 1U)) * 2U])[0] != 0U) {
        u32 prod = *(volatile u32 *)(BOARD_SMMUV3_BASE + 0x98U);

        CHECK(__atomic_load_n(&answering, RLX) || prod == smmu.cons,
              "SMMU command %u written with PROD at %u", smmu.cons, prod);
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

/* ---- set up ---------------------------------------------------------------- */
#define SREG(o) (*(volatile u32 *)(BOARD_SMMUV3_BASE + (o)))

/* the SMMU acknowledges CR0 and GBPA; only the init waits for that */
static __attribute__((no_sanitize_thread)) void *smmu_main(void *arg)
{
    (void)arg;
    while (__atomic_load_n(&answering, RLX)) {
        SREG(0x24) = SREG(0x20);
        SREG(0x44) &= ~(1U << 31);
    }
    return NULL;
}

static void map_at(u64 pa, size_t len)
{
    if (mmap((void *)pa, len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)pa) {
        perror("FAIL stage2_race: mmap");
        exit(1);
    }
}

static void setup(void)
{
    pthread_t th;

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
    answering = true;
    CHECK(pthread_create(&th, NULL, smmu_main, NULL) == 0, "no thread");
    /* again if a busy host ran that thread too late */
    for (u32 i = 0; i < 1000U && !iommu_arch_present(); i++)
        smmuv3_init();
    __atomic_store_n(&answering, false, RLX);
    (void)pthread_join(th, NULL);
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

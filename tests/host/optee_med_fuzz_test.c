/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host fuzz: the OP-TEE mediator (optee_med.c) between hostile guests and
 * a fake OP-TEE. xorshift, seed OPTEE_FUZZ_SEED, OPTEE_FUZZ_STEPS steps:
 * a failure prints the seed and the step that replay it.
 *
 * NV VMs, each OP-TEE client VM id + 1 with its own RAM (the host
 * addresses of ram[] play the PAs; page HOLE is not RAM). Each step one
 * guest makes a call: CALL_WITH_ARG with a random argument (param types,
 * NONCONTIG page lists, chained ones, NULL memrefs, hostile counts, types
 * and addresses), an answer to one of the RPCs it holds -- in any order,
 * sometimes for a thread it was never given --, a fast call or another ID;
 * or the VM is destroyed and created again, its calls suspended. Its
 * shared pages change under the mediator: after a read of a guest page the
 * guest may rewrite it (num_params of the argument above all).
 *
 * The fake OP-TEE has THREADS threads per client. A call finishes, or
 * suspends on an RPC: ALLOC (now and then over a page), CMD (SHM_ALLOC,
 * values, a TMEM carrying a PA, a cookie it never got), FREE, FOREIGN_INTR
 * or an RPC no one knows. What it is handed is checked as OP-TEE would
 * dereference it:
 *  - every address it gets is the calling VM's: a shadow page (argument,
 *    page list, RPC argument) no other client was ever handed, or a page
 *    of that VM's RAM; no guest address, no unchecked param;
 *  - a resume names a thread suspended in that client's partition, and
 *    carries nothing but what the RPC answers;
 *  - no more calls suspended per client than the mediator has slots; an
 *    RPC page is no two threads' at once;
 *  - a destroy leaves nothing of the client in a page it was handed, and
 *    no RPC page or cookie of it: the next client's RPC_ALLOC is refused
 *    only for a cookie its threads hold, its threads holding every slot,
 *    an allocation over a page, or a bad page or cookie 0 (one vCPU per
 *    VM).
 * And on the guest's side: nothing the mediator writes to a guest -- its
 * pages or x0..x3 -- holds a host address (a PA or a shadow page); a
 * resume of an RPC the guest was given is never refused.
 */
#ifdef OPTEE_FUZZ_THREADS
#define _POSIX_C_SOURCE 200809L         /* pthread_rwlock_t under -std=c11 */
#include <pthread.h>
#endif
#include "optee_med.h"
#include <stdio.h>
#include <stdlib.h>

/* -DOPTEE_FUZZ_THREADS: VCPUS threads per VM make the calls at once, under
 * ThreadSanitizer. The fake OP-TEE takes one lock, as OP-TEE's own entry;
 * the guests' memory is shared by their vCPUs and EL2 as on hardware, so
 * its accesses are not TSan's (GUEST_MEM). A destroy waits until no vCPU
 * of its VM is in a call (vm_rw), as ADR-0037 has it. */
#ifdef OPTEE_FUZZ_THREADS
#define TL          _Thread_local
#define GUEST_MEM   __attribute__((no_sanitize("thread"), noinline))
#define VCPUS       2U
static pthread_mutex_t fw_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_mu[3] = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                   PTHREAD_MUTEX_INITIALIZER };
static pthread_rwlock_t vm_rw[3] = { PTHREAD_RWLOCK_INITIALIZER, PTHREAD_RWLOCK_INITIALIZER,
                                     PTHREAD_RWLOCK_INITIALIZER };
#define LOCK(m)     pthread_mutex_lock(m)
#define UNLOCK(m)   pthread_mutex_unlock(m)
#define RD(v)       pthread_rwlock_rdlock(&vm_rw[v])
#define WR(v)       pthread_rwlock_wrlock(&vm_rw[v])
#define UNRW(v)     pthread_rwlock_unlock(&vm_rw[v])
#else
#define TL
#define GUEST_MEM
#define LOCK(m)     ((void)0)
#define UNLOCK(m)   ((void)0)
#define RD(v)       ((void)0)
#define WR(v)       ((void)0)
#define UNRW(v)     ((void)0)
#endif
#define CNT(v)      __atomic_fetch_add(&(v), 1U, __ATOMIC_RELAXED)
#ifdef OPTEE_FUZZ_THREADS
#define NAME        "optee_med_race"
#else
#define NAME        "optee_med_fuzz"
#endif

#define NV          3U                  /* CONFIG_NR_VMS */
#define RAM_PAGES   32U
#define HOLE        3U                  /* not RAM: unmapped, or not RW */
#define PG          4096U
#define G_BASE      0x40000000ULL
#define THREADS     3U                  /* more than OPTEE_CALLS */
#define POOL_PAGES  (NV * OPTEE_CALLS * (2U + OPTEE_LIST_PAGES) + 4U)
#define NCOOKIE     6U

#define OK          0U
#define ETHREAD     1U
#define ERESUME     3U
#define EBADADDR    4U
#define ENOTAVAIL   7U
#define CALL_ARG    0x32000004U
#define RET_RPC     0x32000003U
#define RPC_ALLOC   0xFFFF0000U
#define RPC_FREE    0xFFFF0002U
#define RPC_INTR    0xFFFF0004U
#define RPC_CMD     0xFFFF0005U
#define NONCONTIG   (1ULL << 9)
#define LIST_N      511U

static u8 ram[NV][RAM_PAGES][PG] __attribute__((aligned(4096)));
/* shadow pages, each its own heap block: ASan catches a read past one */
static u8 *pool[POOL_PAGES];
static u32 pool_used;
static u32 pool_owner[POOL_PAGES];      /* the client first handed it, 0: none */

/* the pool page v lies in, POOL_PAGES: none */
static u32 pool_index(u64 v)
{
    u32 i = 0;

    const u32 n = __atomic_load_n(&pool_used, __ATOMIC_ACQUIRE);

    while (i < n && (v < (u64)(uintptr_t)pool[i] || v >= (u64)(uintptr_t)pool[i] + PG))
        i++;
    return i < n ? i : POOL_PAGES;
}

static u64 seed0;
static TL u64 rs;
static TL u32 step;
static u32 checks, fails;

#define CHECK(c) do { \
    CNT(checks); \
    if (!(c) && CNT(fails) < 8U) \
        printf("FAIL %s:%d: %s (seed 0x%llx step %u)\n", __FILE__, __LINE__, #c, \
               (unsigned long long)seed0, step); \
} while (0)

static u64 rng(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

static u32 rn(u32 n) { return (u32)(rng() % n); }
static u64 pair(u64 hi, u64 lo) { return ((u64)(u32)hi << 32) | (u32)lo; }

/* counts: the fuzz must reach these states */
static u32 n_calls, n_alloc, n_cmd, n_shm, n_shm_list, n_free, n_intr, n_unknown, n_chain;
static u32 n_suspend_max, n_out_of_order, n_destroy_susp, n_scribble, n_finish, n_badaddr;

static bool host_addr(u64 v)
{
    const u64 r0 = (u64)(uintptr_t)ram;

    return (v >= r0 && v < r0 + sizeof(ram)) ||
           pool_index(v) < POOL_PAGES;
}

/* page-aligned pa is a page of vm's RAM */
static bool ram_of(u32 vm, u64 pa)
{
    const u64 b = (u64)(uintptr_t)ram[vm];

    return (pa & (PG - 1U)) == 0U && pa >= b && pa < b + sizeof(ram[vm]);
}

/* page-aligned pa is a shadow page, never handed to another client */
static bool shadow_of(u32 client, u64 pa)
{
    const u32 i = pool_index(pa);

    if ((pa & (PG - 1U)) != 0U || i == POOL_PAGES)
        return false;
    if (pool_owner[i] == 0U)
        pool_owner[i] = client;
    return pool_owner[i] == client;
}

/* --- the port ------------------------------------------------------- */

static u64 *fake_page(void)
{
    u8 *pg = pool_used < POOL_PAGES ? aligned_alloc(PG, PG) : NULL;

    if (pg == NULL)
        return NULL;
    for (u32 i = 0; i < PG; i++)
        pg[i] = 0;
    pool[pool_used] = pg;
    __atomic_store_n(&pool_used, pool_used + 1U, __ATOMIC_RELEASE);
    return (u64 *)(void *)pg;
}

static int fake_ram_pa(u32 vm, u64 ipa, u64 *pa)
{
    if (vm >= NV || ipa < G_BASE || ipa >= G_BASE + RAM_PAGES * PG || (ipa - G_BASE) / PG == HOLE)
        return -1;
    *pa = (u64)(uintptr_t)ram[vm][(ipa - G_BASE) / PG] + (ipa & (PG - 1U));
    return 0;
}

static TL u64 arg_ipa = ~0ULL;         /* the argument of the call being made */
#ifndef OPTEE_FUZZ_THREADS
static const u64 *rpc_answer;           /* the guest's RETURN_FROM_RPC being made */
#endif

static GUEST_MEM u8 g_get(const u8 *g) { return *g; }
static GUEST_MEM void g_put(u8 *g, u8 v) { *g = v; }
static GUEST_MEM void g_put32(u8 *g, u32 v) { *(u32 *)(void *)g = v; }

static int fake_copy(u32 vm, u64 ipa, void *buf, u32 len, bool to_vm)
{
    u8 *g;
    u64 pa;

    if (len == 0U || (ipa & (PG - 1U)) + len > PG || fake_ram_pa(vm, ipa, &pa) != 0)
        return -1;
    g = (u8 *)(uintptr_t)pa;
    if (to_vm) {
        /* the u64 fields: 8-aligned in the page */
        for (u32 i = (8U - (u32)(ipa & 7U)) & 7U; i + 8U <= len; i += 8U) {
            u64 v = 0;

            for (u32 k = 0; k < 8U; k++)
                v |= (u64)((u8 *)buf)[i + k] << (8U * k);
            CHECK(!host_addr(v));       /* no PA, no shadow page to a guest */
        }
        for (u32 i = 0; i < len; i++)
            g_put(g + i, ((u8 *)buf)[i]);
        return 0;
    }
    for (u32 i = 0; i < len; i++)
        ((u8 *)buf)[i] = g_get(g + i);
    /* another vCPU of the guest writes the page meanwhile */
    if (ipa == arg_ipa && len >= 32U && rn(3) == 0U) {
        static const u32 hostile[] = { 1, 2, 5, 127, 128, 200, 0x08000001U, 0xFFFFFFFFU };

        g_put32(g + 28, hostile[rn(8)]);
        CNT(n_scribble);
    } else if (rn(8) == 0U) {
        u32 at = rn(len) & ~3U;

        g_put32(g + at, rn(4) == 0U ? (u32)rng() : rn(16));
        CNT(n_scribble);
    }
    return 0;
}

static void fake_fw(u64 *x, u16 client);
static const struct optee_port port = { fake_fw, fake_ram_pa, fake_copy, fake_page };

/* --- the fake OP-TEE -------------------------------------------------- */

enum { T_IDLE, T_SUSP };
struct fthread {
    u32 state, rpc;
    u64 arg_pa;
    u32 n;                      /* the argument's params, as read at entry */
    u8 type[127];
    bool has_page;
    u64 page_pa, cookie;
    u32 cmd, cmd_n;             /* the RPC_CMD it issued */
    u64 alloc_sz;               /* the RPC_ALLOC's */
    u8 cmd_type[4];
};
struct part {
    bool on;
    struct fthread t[THREADS];
};
static struct part parts[NV + 1U];      /* by client id */

/* a NONCONTIG list at a (list page | offset), size bytes: client's shadow
 * pages naming pages of its RAM */
static void walk(u32 client, u64 a, u64 size)
{
    const u64 off = a & (PG - 1U);
    u64 lp = a - off, pages = (off + size + PG - 1U) / PG;

    for (u32 l = 0; pages != 0U; l++) {
        const u64 *list;
        u64 n = pages < LIST_N ? pages : LIST_N;

        CHECK(l < OPTEE_LIST_PAGES && shadow_of(client, lp));
        if (l >= OPTEE_LIST_PAGES || !shadow_of(client, lp))
            return;
        list = (const u64 *)(uintptr_t)lp;
        for (u64 i = 0; i < n; i++)
            CHECK(ram_of(client - 1U, list[i]));
        pages -= n;
        if (pages != 0U) {
            lp = list[LIST_N];
            CNT(n_chain);
        }
    }
}

/* CALL_WITH_ARG: the argument as OP-TEE reads it at entry */
static bool arg_ok(u32 client, struct fthread *t)
{
    const u8 *arg = (const u8 *)(uintptr_t)t->arg_pa;
    u32 n = ((const u32 *)(const void *)arg)[7], lists = 0;

    CHECK(n <= 127U);                   /* past its page otherwise */
    if (n > 127U)
        return false;
    t->n = n;
    for (u32 i = 0; i < n; i++) {
        const u64 *q = (const u64 *)(const void *)(arg + 32U + 32U * i);
        const u64 type = q[0] & 0xFFU;

        t->type[i] = (u8)type;
        CHECK((q[0] & ~(0xFFULL | (1ULL << 8) | NONCONTIG | (7ULL << 16))) == 0U);
        CHECK(type != 4U && type != 8U && type <= 0xBU);
        if (type >= 9U && type <= 0xBU) {
            if ((q[0] & NONCONTIG) != 0U) {
                lists++;
                walk(client, q[1], q[2]);
            } else {
                CHECK(q[1] == 0U);      /* a NULL memref, no guest address */
            }
        } else {
            CHECK((q[0] & NONCONTIG) == 0U);
        }
    }
    CHECK(lists <= 1U);
    return true;
}

static u32 suspended(const struct part *p)
{
    u32 k = 0;

    for (u32 i = 0; i < THREADS; i++)
        k += p->t[i].state == T_SUSP ? 1U : 0U;
    return k;
}

/* no two live threads, of any client, have one RPC page */
static bool page_free(u64 pa)
{
    for (u32 c = 1; c <= NV; c++)
        for (u32 i = 0; parts[c].on && i < THREADS; i++)
            if (parts[c].t[i].has_page && parts[c].t[i].page_pa == pa)
                return false;
    return true;
}

static void finish(u64 *x, struct fthread *t)
{
    u8 *arg = (u8 *)(uintptr_t)t->arg_pa;

    /* ret: a TEE error now and then (pad:ret would read as an address
     * with ret a small number, TSan's heap being at 0x7280'0000'0000) */
    ((u32 *)(void *)arg)[5] = rn(4) == 0U ? 0xFFFF0000U + rn(16) : 0U;
    for (u32 i = 0; i < t->n; i++) {
        u64 *q = (u64 *)(void *)(arg + 32U + 32U * i);

        if (t->type[i] == 2U || t->type[i] == 3U) {
            q[1] = rn(1000); q[2] = rn(1000); q[3] = rn(1000);
        } else if (t->type[i] >= 5U && t->type[i] <= 0xBU) {
            q[2] = rn(0x3000);          /* the size used */
        }
    }
    x[0] = rn(10) == 0U ? EBADADDR : OK;
    x[1] = 0; x[2] = 0; x[3] = 0;
    t->state = T_IDLE;
    CNT(n_finish);
}

static void rpc(u64 *x, struct fthread *t, u32 ti, u32 code, u64 a)
{
    x[0] = code; x[1] = a >> 32; x[2] = a & 0xFFFFFFFFU; x[3] = ti;
    t->state = T_SUSP;
    t->rpc = code;
}

/* an RPC_CMD as OP-TEE writes it in its RPC page */
static void cmd(u64 *x, struct fthread *t, u32 ti)
{
    u32 *h = (u32 *)(uintptr_t)t->page_pa;
    u64 *q = (u64 *)(void *)(h + 8);
    u64 cookie = t->cookie;
    u32 k = rn(4);

    for (u32 i = 0; i < 32U * 5U; i++)
        ((u8 *)h)[i] = 0;
    if (k == 0U) {                      /* SHM_ALLOC: type, size, alignment */
        t->cmd = 6; t->cmd_n = 1;
        q[0] = 0x1; q[1] = rn(3); q[2] = 1U + rn(3U * PG); q[3] = 8;
    } else if (k == 3U && rn(2) == 0U) { /* a TMEM with a PA: never a guest's */
        t->cmd = 0; t->cmd_n = 1;
        q[0] = 0x9 + rn(3); q[1] = (u64)(uintptr_t)ram[rn(NV)][rn(RAM_PAGES)]; q[2] = 0x10;
    } else {                            /* values and registered memrefs */
        t->cmd = rn(10); t->cmd_n = 1U + rn(4);
        for (u32 i = 0; i < t->cmd_n; i++) {
            static const u8 types[] = { 1, 2, 3, 5, 6, 7 };

            q[4U * i] = types[rn(6)];
            q[4U * i + 1U] = rn(64); q[4U * i + 2U] = rn(64); q[4U * i + 3U] = rn(64);
        }
    }
    for (u32 i = 0; i < t->cmd_n; i++)
        t->cmd_type[i] = (u8)q[4U * i];
    h[0] = t->cmd; h[5] = 0xFFFF0000U; h[7] = t->cmd_n;
    /* a cookie it was not given: sequential, a sibling thread's too; with
     * vCPUs at once only one no guest gives, OP-TEE (trusted) keeping
     * each thread's RPC page its own */
#ifdef OPTEE_FUZZ_THREADS
    if (rn(8) == 0U)
        cookie = NCOOKIE + 1U;
#else
    if (rn(8) == 0U)
        cookie = rn(NCOOKIE + 2U);
#endif
    rpc(x, t, ti, RPC_CMD, cookie);
    CNT(n_cmd);
}

/* the thread runs on: finishes, or suspends on an RPC */
static void act(u64 *x, struct fthread *t, u32 ti)
{
    u32 r = rn(100);

    if (r < 30U) {
        finish(x, t);
    } else if (!t->has_page && r < 55U) {
        rpc(x, t, ti, RPC_ALLOC, 0);
        x[1] = rn(8) == 0U ? PG + 1U + rn(PG) : 32U + rn(PG - 31U);   /* the size, a1 */
        t->alloc_sz = x[1];
        CNT(n_alloc);
    } else if (t->has_page && r < 72U) {
        cmd(x, t, ti);
    } else if (t->has_page && r < 78U) {
        rpc(x, t, ti, RPC_FREE, t->cookie);
        t->has_page = false;            /* OP-TEE lets it go */
        CNT(n_free);
    } else if (r < 90U) {
        rpc(x, t, ti, RPC_INTR, 0);
        CNT(n_intr);
    } else {
        static const u32 unknown[] = { 0xFFFF0001U, 0xFFFF0003U, 0xFFFF0006U, 0xFFFFFFFEU };

        rpc(x, t, ti, unknown[rn(4)], rng());
        CNT(n_unknown);
    }
}

/* RETURN_FROM_RPC: the guest's answer to t's RPC, as it reaches OP-TEE */
/* RPC_ALLOC t is refused for: over a page (the mediator answers that
 * itself); the guest's cookie one a thread of the client holds, or the
 * client's threads holding as many pages as the mediator has; else only a
 * bad page or cookie 0 (a destroy forgets the last client's: no page or
 * cookie of it may fill the new one's) */
static void refusal_ok(u32 client, const struct fthread *t)
{
#ifndef OPTEE_FUZZ_THREADS             /* a sibling's add may be under way */
    if (t->alloc_sz > PG)
        return;
    CHECK(rpc_answer != NULL);
    if (rpc_answer == NULL)
        return;
    const u64 ipa = pair(rpc_answer[1], rpc_answer[2]), cookie = pair(rpc_answer[4], rpc_answer[5]);
    u32 held = 0;
    bool in_use = false;
    u64 pa;

    for (u32 i = 0; i < THREADS; i++)
        if (parts[client].t[i].has_page) {
            held++;
            in_use |= parts[client].t[i].cookie == cookie;
        }
    CHECK(in_use || held >= OPTEE_CALLS || cookie == 0U || (ipa & (PG - 1U)) != 0U ||
          fake_ram_pa(client - 1U, ipa, &pa) != 0);
#else
    (void)client;
    (void)t;
#endif
}

static void answered(const u64 *x, u32 client, struct fthread *t)
{
    if (t->rpc == RPC_ALLOC) {
        const u64 pa = pair(x[1], x[2]);

        if (pa == 1U && x[1] == 0U) {
            refusal_ok(client, t);
            return;                     /* refused: no page */
        }
        CHECK(shadow_of(client, pa) && page_free(pa));
        CHECK(x[3] < THREADS && x[6] == 0U && x[7] == 0U);
        if (shadow_of(client, pa)) {
            t->has_page = true;
            t->page_pa = pa;
            t->cookie = pair(x[4], x[5]);
        }
        return;
    }
    for (u32 i = 1; i < 8U; i++)
        CHECK(i == 3U || x[i] == 0U);   /* nothing of the guest's but the page */
    if (t->rpc == RPC_CMD) {
        const u32 *h = (const u32 *)(uintptr_t)t->page_pa;
        const u64 *q = (const u64 *)(const void *)(h + 8);

        CHECK(h[0] == t->cmd && h[7] == t->cmd_n);
        for (u32 i = 0; i < t->cmd_n && h[7] == t->cmd_n; i++)
            CHECK((q[4U * i] & 0xFFU) == t->cmd_type[i] || (t->cmd == 6U && i == 0U));
        if (t->cmd == 6U && h[5] == 0U) {   /* the guest's buffer */
            CNT(n_shm);
            if ((q[0] & NONCONTIG) != 0U) {
                CHECK(q[0] == (0xAULL | NONCONTIG));
                walk(client, q[1], q[2]);
                CNT(n_shm_list);
            } else {
                CHECK(q[0] == 0xAU && ram_of(client - 1U, q[1]) && q[2] <= PG);
            }
        }
    }
}

static void fw(u64 *x, u16 client)
{
    const u32 fid = (u32)x[0];
    struct part *p;

    if (client == 0U) {                 /* the hypervisor's */
        CHECK(x[1] >= 1U && x[1] <= NV);
        if (x[1] < 1U || x[1] > NV)
            return;
        p = &parts[x[1]];
        CHECK(fid == 0xB200000DU ? !p->on : fid == 0xB200000EU && p->on);
        *p = (struct part){ .on = fid == 0xB200000DU };
        x[0] = OK;
        return;
    }
    CHECK(client <= NV && parts[client].on);
    if (client > NV || !parts[client].on) {
        x[0] = ENOTAVAIL;
        return;
    }
    p = &parts[client];
    if (fid == CALL_ARG) {
        u32 ti = 0;

        CNT(n_calls);
        CHECK(suspended(p) < OPTEE_CALLS);  /* the mediator has no slot more */
        while (ti < THREADS && p->t[ti].state != T_IDLE)
            ti++;
        if (ti == THREADS) {
            x[0] = ETHREAD;
            return;
        }
        p->t[ti].arg_pa = pair(x[1], x[2]);
        CHECK(shadow_of(client, p->t[ti].arg_pa));
        for (u32 i = 3; i < 8U; i++)
            CHECK(x[i] == 0U);
        if (!shadow_of(client, p->t[ti].arg_pa) || !arg_ok(client, &p->t[ti])) {
            x[0] = EBADADDR;
            return;
        }
        act(x, &p->t[ti], ti);
    } else if (fid == RET_RPC) {
        const u64 ti = x[3];

        CHECK(ti < THREADS && p->t[ti].state == T_SUSP);  /* this client's, suspended */
        if (ti >= THREADS || p->t[ti].state != T_SUSP) {
            x[0] = ERESUME;
            return;
        }
        answered(x, client, &p->t[ti]);
        act(x, &p->t[ti], (u32)ti);
    } else {                            /* fast calls: no guest junk */
        for (u32 i = 1; i < 8U; i++)
            CHECK(x[i] == 0U || (fid == 0xB2000009U && i == 1U && x[1] == 1U));
        x[0] = OK; x[1] = rn(100); x[2] = rn(100); x[3] = rn(100);
        if (fid == 0xB200000FU) {
            x[1] = THREADS + rn(4);
        } else if (fid == 0xB2000009U) {
            x[1] = rng() & 0x1FU;
        } else if (fid == 0xB200000AU) {    /* DISABLE_SHM_CACHE: one cached page */
            u32 i = 0;

            while (i < THREADS && !(p->t[i].state == T_IDLE && p->t[i].has_page))
                i++;
            if (i == THREADS || suspended(p) != 0U) {
                x[0] = ENOTAVAIL;
            } else {
                p->t[i].has_page = false;
                x[1] = p->t[i].cookie >> 32; x[2] = p->t[i].cookie & 0xFFFFFFFFU;
            }
        } else {
            CHECK(fid == 0xBF00FF01U || fid == 0xBF00FF03U || fid == 0xB2000000U ||
                  fid == 0xB2000001U || fid == 0xB200000BU);
        }
    }
}

static void fake_fw(u64 *x, u16 client)
{
    LOCK(&fw_mu);
    fw(x, client);
    UNLOCK(&fw_mu);
}

/* --- the guests -------------------------------------------------------- */

struct pend {
    bool on;
    u32 thread, code;
    u64 a;
    u32 born;                   /* the step it was given */
};
struct gvm {
    struct pend p[8];
    u32 stale[4];               /* threads of calls a destroy ended */
    u64 cookie_ipa[NCOOKIE + 2U];
};
static struct gvm gvms[NV];

static u64 page_ipa(u32 pg) { return G_BASE + (u64)pg * PG; }

static u32 ram_page(void)
{
    const u32 pg = rn(RAM_PAGES);

    return pg == HOLE ? pg + 1U : pg;
}
static u8 *gpage(u32 vm, u32 pg) { return ram[vm][pg]; }

/* a page the guest names: its RAM mostly, else not RAM or not a page */
static u64 any_page(void)
{
    switch (rn(16)) {
    case 0: return page_ipa(HOLE);
    case 1: return page_ipa(rn(RAM_PAGES)) + 8U;
    case 2: return G_BASE - PG;
    case 3: return page_ipa(RAM_PAGES);
    default: return page_ipa(ram_page());
    }
}

static void check_regs(const u64 *x)
{
    for (u32 i = 0; i < 4U; i++)
        CHECK(!host_addr(x[i]));
}

/* a NONCONTIG list at guest page lp for a buffer of `pages` pages; one
 * list in four names one page that is not RAM or not a page */
static GUEST_MEM void put_list(u32 vm, u32 lp, u32 pages)
{
    u32 pg = lp, bad = rn(4) == 0U ? rn(pages) : ~0U;

    while (pages != 0U) {
        u64 *list = (u64 *)(void *)gpage(vm, pg);
        u32 n = pages < LIST_N ? pages : LIST_N;

        for (u32 i = 0; i < n; i++, bad--)
            list[i] = bad == 0U ? any_page() : page_ipa(ram_page());
        pages -= n;
        pg = (pg + 1U) % RAM_PAGES;
        if (pg == HOLE)
            pg++;
        list[LIST_N] = pages != 0U ? (rn(4) == 0U ? any_page() : page_ipa(pg)) : 0U;
    }
}

static void add_pend(struct gvm *g, const u64 *x)
{
    const u32 code = (u32)x[0];

    if (code == 0xFFFFFFFFU || (code & 0xFFFF0000U) != 0xFFFF0000U)
        return;
    CHECK(code == RPC_ALLOC || code == RPC_FREE || code == RPC_INTR || code == RPC_CMD);
    for (u32 i = 0; i < 8U; i++)
        if (!g->p[i].on) {
            g->p[i] = (struct pend){ true, (u32)x[3], code, pair(x[1], x[2]), step };
            return;
        }
    CHECK(false);                       /* more RPCs held than calls */
}

static void drop_thread(struct gvm *g, u32 thread)
{
    for (u32 i = 0; i < 8U; i++)
        if (g->p[i].on && g->p[i].thread == thread)
            g->p[i].on = false;
}

static GUEST_MEM void new_call(u32 vm, struct gvm *g)
{
    static const u32 big_n[] = { 127, 128, 0x08000001U, 0x08000004U, 0xFFFFFFFFU };
    const u32 pg = rn(RAM_PAGES);
    const u32 off = rn(16) == 0U ? PG - 16U : rn(2) == 0U ? 0U : 32U * rn(64);
    u8 *a = gpage(vm, pg) + off;
    u32 n = rn(16) == 0U ? big_n[rn(5)] : rn(6), room = (PG - off) / 32U;
    bool list = false;
    u64 x[8];

    for (u32 i = 0; i < 32U && off + i < PG; i++)
        a[i] = 0;
    if (off + 32U <= PG) {
        ((u32 *)(void *)a)[0] = 1;
        ((u32 *)(void *)a)[5] = 0xFFFFFFFFU;
        ((u32 *)(void *)a)[7] = n;
    }
    /* every slot to the page's end: the params past n are hostile */
    for (u32 i = 0; i + 1U < room; i++) {
        u64 *q = (u64 *)(void *)(a + 32U + 32U * i);
        u32 k = i < n ? rn(16) : 15U;

        q[1] = rn(64); q[2] = rn(64); q[3] = rn(64);
        if (k < 4U) {
            q[0] = 1U + rn(3);                  /* VALUE */
        } else if (k < 7U) {
            q[0] = 5U + rn(3);                  /* RMEM */
        } else if (k < 9U) {
            q[0] = 9U + rn(3); q[1] = 0;        /* NULL TMEM */
        } else if (k < 12U && (!list || rn(8) == 0U)) {
            u32 lp = rn(RAM_PAGES), pages = rn(8) == 0U ? 520U + rn(600) : 1U + rn(3);

            list = true;
            put_list(vm, lp, pages);
            q[0] = (9U + rn(3)) | NONCONTIG | (rn(2) ? (1ULL << 8) : 0U);
            q[1] = page_ipa(lp) + rn(PG);
            q[2] = (u64)pages * PG - rn(PG);
            if (rn(32) == 0U)
                q[1] = any_page() + rn(PG);
            if (rn(16) == 0U) {         /* none, past what the lists hold */
                static const u64 sz[] = { 0, 4ULL * LIST_N * PG, 4ULL * LIST_N * PG + 1U, ~0ULL };

                q[2] = sz[rn(4)];
            }
        } else if (k < 14U) {
            static const u64 bad[] = { 4, 8, 0xC, 0x1 | NONCONTIG, 0x2 | (1ULL << 20) };

            q[0] = bad[rn(5)];
        } else {                                /* a raw guest address */
            q[0] = 9U + rn(3); q[1] = any_page();
        }
        q[0] |= rn(4) == 0U ? (u64)rn(8) << 16 : 0U;
    }
    arg_ipa = page_ipa(pg) + off;
    if (rn(32) == 0U)
        arg_ipa = any_page() + off;
    x[0] = CALL_ARG; x[1] = arg_ipa >> 32; x[2] = arg_ipa & 0xFFFFFFFFU;
    for (u32 i = 3; i < 8U; i++)
        x[i] = rng();
    CHECK(optee_mediate(x, vm, &port));
    arg_ipa = ~0ULL;
    check_regs(x);
    if ((u32)x[0] == EBADADDR)
        CNT(n_badaddr);
    LOCK(&g_mu[vm]);
    add_pend(g, x);
    UNLOCK(&g_mu[vm]);
}

/* the guest's answer in its RPC page, OP-TEE's CMD read from it */
static GUEST_MEM void answer_cmd(u32 vm, u64 ipa)
{
    u32 *h, n;
    u64 *q, pa;

    if (ipa == 0U || fake_ram_pa(vm, ipa, &pa) != 0)
        return;
    h = (u32 *)(uintptr_t)pa;
    q = (u64 *)(void *)(h + 8);
    n = h[7] < 4U ? h[7] : 0U;
    h[5] = rn(8) == 0U ? 0xFFFF000CU : 0U;
    h[6] = 0;
    for (u32 i = 0; i < n; i++)
        if ((q[4U * i] & 0xFFU) == 2U || (q[4U * i] & 0xFFU) == 3U) {
            q[4U * i + 1U] = rn(99); q[4U * i + 2U] = rn(99); q[4U * i + 3U] = rn(99);
        }
    if (h[0] == 6U && n == 1U) {        /* SHM_ALLOC: the buffer */
        if (rn(3) == 0U) {
            u32 lp = rn(RAM_PAGES), pages = rn(8) == 0U ? 520U + rn(600) : 1U + rn(3);

            put_list(vm, lp, pages);
            q[0] = 0xAU | NONCONTIG;
            q[1] = page_ipa(lp) + rn(PG);
            q[2] = (u64)pages * PG - rn(PG);
        } else {
            q[0] = rn(16) == 0U ? 0x9U : 0xAU;
            q[1] = any_page();
            q[2] = rn(16) == 0U ? PG + 1U : rn(PG + 1U);
        }
    }
}

static void keep(struct gvm *g, const struct pend *p)
{
    for (u32 i = 0; i < 8U; i++)
        if (!g->p[i].on) {
            g->p[i] = *p;
            return;
        }
}

/* p, taken out of g's: answered, or a thread it was never given (threaded:
 * none a sibling vCPU may hold) */
static void answer(u32 vm, struct gvm *g, const struct pend *p)
{
    const bool legit = rn(10) != 0U;
#ifdef OPTEE_FUZZ_THREADS
    const u32 h = legit ? p->thread : THREADS + rn(2);
#else
    const u32 h = legit ? p->thread : rn(2) == 0U ? rn(THREADS + 2U) : g->stale[rn(4)];
#endif
    u64 x[8], ipa = 0;

    for (u32 k = 1; k < 8U; k++)
        x[k] = rng();
    LOCK(&g_mu[vm]);
    if (p->code == RPC_ALLOC) {
        ipa = any_page();
        const u64 cookie = rn(NCOOKIE + 1U);

        if ((ipa & (PG - 1U)) == 0U)
            g->cookie_ipa[cookie] = ipa;
        x[1] = ipa >> 32; x[2] = ipa & 0xFFFFFFFFU;
        x[4] = cookie >> 32; x[5] = cookie & 0xFFFFFFFFU;
    } else if (p->code == RPC_CMD) {
        ipa = p->a < NCOOKIE + 2U ? g->cookie_ipa[p->a] : 0U;
    } else if (p->code == RPC_FREE && p->a < NCOOKIE + 2U) {
        g->cookie_ipa[p->a] = 0;
    }
    UNLOCK(&g_mu[vm]);
    if (p->code == RPC_CMD && ipa != 0U)
        answer_cmd(vm, ipa);
    x[0] = RET_RPC;
    x[3] = h;
#ifndef OPTEE_FUZZ_THREADS
    u64 gx[8];

    for (u32 k = 0; k < 8U; k++)
        gx[k] = x[k];
    rpc_answer = gx;
#endif
    CHECK(optee_mediate(x, vm, &port));
#ifndef OPTEE_FUZZ_THREADS
    rpc_answer = NULL;
#endif
    check_regs(x);
    if (legit)
        CHECK((u32)x[0] != ERESUME);    /* the call it was given is there */
    LOCK(&g_mu[vm]);
    if ((u32)x[0] != ERESUME) {
        drop_thread(g, h);              /* whichever call that thread was */
        if (h != p->thread)
            keep(g, p);                 /* this one still owed */
        add_pend(g, x);
    } else {
        keep(g, p);
    }
    UNLOCK(&g_mu[vm]);
}

static void fast(u32 vm)
{
    static const u32 ids[] = { 0xBF00FF01U, 0xBF00FF03U, 0xB2000000U, 0xB2000001U, 0xB2000007U,
                               0xB2000009U, 0xB200000AU, 0xB200000BU, 0xB200000DU, 0xB200000EU,
                               0xB200000FU, 0xB2000002U, 0xB2000004U, 0xF2000004U, 0x32000002U,
                               0xB2001234U };
    const u32 fid = ids[rn(16)];
    u64 x[8];
    bool ok;

    x[0] = fid | (rn(4) == 0U ? (u64)rng() << 32 : 0U);
    for (u32 i = 1; i < 8U; i++)
        x[i] = rng();
    ok = optee_mediate(x, vm, &port);
    CHECK(ok == (fid == 0xBF00FF01U || fid == 0xBF00FF03U || fid == 0xB2000000U ||
                 fid == 0xB2000001U || fid == 0xB2000007U || fid == 0xB2000009U ||
                 fid == 0xB200000AU || fid == 0xB200000BU || fid == 0xB200000FU));
    if (ok)
        check_regs(x);
    if (ok && fid == 0xB200000FU && (u32)x[0] == OK)
        CHECK(x[1] <= OPTEE_CALLS);
}

/* destroyed (its calls may be suspended) and created again */
static void renew(u32 vm, struct gvm *g)
{
    u32 k = 0;

    for (u32 i = 0; i < 8U; i++)
        if (g->p[i].on && k < 4U)
            g->stale[k++] = g->p[i].thread;
    LOCK(&fw_mu);
    if (suspended(&parts[vm + 1U]) != 0U)
        CNT(n_destroy_susp);
    UNLOCK(&fw_mu);
    optee_vm_destroyed(vm, fake_fw);
    LOCK(&fw_mu);
    CHECK(!parts[vm + 1U].on);
    /* nothing of this client's is left in a page the next one is handed */
    for (u32 i = 0; i < __atomic_load_n(&pool_used, __ATOMIC_ACQUIRE); i++)
        for (u32 b = 0; pool_owner[i] == vm + 1U && b < PG; b++)
            if (pool[i][b] != 0U) {
                CHECK(pool[i][b] == 0U);
                break;
            }
    UNLOCK(&fw_mu);
    CHECK(optee_vm_created(vm, fake_fw) == OK);
    *g = (struct gvm){ .stale = { g->stale[0], g->stale[1], g->stale[2], g->stale[3] } };
}

/* one guest step on vm */
static void one_step(u32 vm)
{
    struct gvm *g = &gvms[vm];
    const u32 r = rn(100);
    u32 held = 0, pick = 8, oldest = 8;
    struct pend p = { 0 };

    if (r >= 97U) {
        WR(vm);
        renew(vm, g);
        UNRW(vm);
        return;
    }
    RD(vm);
    LOCK(&g_mu[vm]);
    for (u32 i = 0; i < 8U; i++)
        if (g->p[i].on) {
            if (rn(++held) == 0U)
                pick = i;
            if (oldest == 8U || g->p[i].born < g->p[oldest].born)
                oldest = i;
        }
    if (pick < 8U && r < 55U) {
        p = g->p[pick];
        g->p[pick].on = false;
        if (oldest != pick)
            CNT(n_out_of_order);
    } else {
        pick = 8;
    }
    UNLOCK(&g_mu[vm]);
    if (pick < 8U)
        answer(vm, g, &p);
    else if (r < 80U)
        new_call(vm, g);
    else
        fast(vm);
    UNRW(vm);
    LOCK(&fw_mu);
    for (u32 c = 1; c <= NV; c++) {
        const u32 k = suspended(&parts[c]);

        CHECK(k <= OPTEE_CALLS);
        n_suspend_max = k > n_suspend_max ? k : n_suspend_max;
    }
    UNLOCK(&fw_mu);
}

static u32 steps;

#ifdef OPTEE_FUZZ_THREADS
/* vCPU `arg` of VM arg / VCPUS, its share of the steps */
static void *vcpu(void *arg)
{
    const u32 id = (u32)(uintptr_t)arg;

    rs = (seed0 ^ (0x9E3779B97F4A7C15ULL * (id + 1U))) | 1U;
    for (step = 0; step < steps / (NV * VCPUS) && __atomic_load_n(&fails, __ATOMIC_RELAXED) == 0U;
         step++)
        one_step(id / VCPUS);
    return NULL;
}
#endif

int main(void)
{
    const char *e = getenv("OPTEE_FUZZ_SEED"), *s = getenv("OPTEE_FUZZ_STEPS");
    u64 x[8] = { CALL_ARG };

    steps = s != NULL ? (u32)strtoul(s, NULL, 0) : 100000U;
    seed0 = e != NULL ? strtoull(e, NULL, 0) : 0x0EE5EEDULL;
    rs = seed0 != 0U ? seed0 : 1U;
    for (u32 v = 0; v < NV; v++)
        CHECK(optee_vm_created(v, fake_fw) == OK);
    CHECK(!optee_mediate(x, NV, &port));        /* no such client */
#ifdef OPTEE_FUZZ_THREADS
    {
        pthread_t t[NV * VCPUS];

        for (u32 i = 0; i < NV * VCPUS; i++)
            CHECK(pthread_create(&t[i], NULL, vcpu, (void *)(uintptr_t)i) == 0);
        for (u32 i = 0; i < NV * VCPUS; i++)
            pthread_join(t[i], NULL);
        step = steps;
    }
#else
    for (step = 0; step < steps && fails == 0U; step++)
        one_step(rn(NV));
#endif
    printf(NAME ": seed 0x%llx, %u steps, %u calls (%u refused), %u finished, "
           "rpc alloc %u cmd %u (shm %u, list %u) free %u intr %u unknown %u, chains %u, "
           "out of order %u, destroys with calls suspended %u, rewrites %u, max suspended %u\n",
           (unsigned long long)seed0, step, n_calls, n_badaddr, n_finish, n_alloc, n_cmd, n_shm,
           n_shm_list, n_free, n_intr, n_unknown, n_chain, n_out_of_order, n_destroy_susp,
           n_scribble, n_suspend_max);
    if (steps >= 10000U && fails == 0U)  /* the fuzz reached what it is for */
        CHECK(n_shm_list != 0U && n_chain != 0U && n_out_of_order != 0U && n_destroy_susp != 0U &&
              n_suspend_max == OPTEE_CALLS && n_unknown != 0U && n_free != 0U && n_intr != 0U);
    printf(NAME " %s (%u checks)\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0U;
}

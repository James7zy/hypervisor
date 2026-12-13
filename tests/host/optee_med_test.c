/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: the OP-TEE call filter. A fake firmware records what reaches
 * EL3 and answers with canned registers. Memory-free calls are forwarded
 * with their argument registers cleared; GET_SHM_CONFIG is answered here;
 * capabilities are filtered both ways; every other Trusted App / Trusted
 * OS ID -- swept exhaustively -- never reaches the firmware. A guest's
 * calls go out as client VM id + 1; VM_CREATED as the hypervisor, 0.
 * CALL_WITH_ARG runs against a fake guest RAM and a fake OP-TEE that reads
 * the shadow the way OP-TEE does: what it sees must be the hypervisor's
 * pages and the RAM's PAs, never a guest address. Its RPCs follow a plan:
 * the guest answers each, and OP-TEE must see only the shadow of the
 * guest's RPC page and the outputs OP-TEE asked for.
 */
#include "optee_med.h"
#include "host_test.h"

int tests_run;
int tests_failed;

static u32 fwd_calls;
static u64 fwd_seen[8];
static u16 fwd_client;
static u64 fw_answer[4];

/* --- fake guest RAM: 16 pages at IPA 0x40000000; their host addresses
 * play the PAs. Anything else (the UART page included) is not RAM. */
#define G_BASE   0x40000000ULL
#define G_PAGES  16U
#define PG       4096U
static u8 gram[G_PAGES][PG] __attribute__((aligned(4096)));

/* VM0 and VM2 both have it (VM1 none); `gone` is a page the guest unmapped.
 * Like Stage-2, an offset in the page is kept. */
static u32 gone = G_PAGES;

static int fake_ram_pa(u32 vm_id, u64 ipa, u64 *pa)
{
    if ((vm_id != 0U && vm_id != 2U) || ipa < G_BASE || ipa >= G_BASE + G_PAGES * PG ||
        (ipa - G_BASE) / PG == gone)
        return -1;
    *pa = (u64)(uintptr_t)gram[(ipa - G_BASE) / PG] + (ipa & (PG - 1U));
    return 0;
}

/* set: the guest rewrites num_params to this between the mediator's
 * header read and its whole-argument read */
static u32 race_n;

static int fake_copy(u32 vm_id, u64 ipa, void *buf, u32 len, bool to_vm)
{
    u64 pa;

    if (len == 0U || (ipa & (PG - 1U)) + len > PG ||
        fake_ram_pa(vm_id, ipa & ~(u64)(PG - 1U), &pa) != 0)
        return -1;
    u8 *ram = (u8 *)(uintptr_t)pa + (ipa & (PG - 1U));
    if (race_n != 0U && !to_vm && len > 32U)
        ((u32 *)ram)[7] = race_n;
    for (u32 i = 0; i < len; i++) {
        if (to_vm)
            ram[i] = ((u8 *)buf)[i];
        else
            ((u8 *)buf)[i] = ram[i];
    }
    return 0;
}

/* --- fake OP-TEE. Fast calls answer fw_answer. CALL_WITH_ARG: fw_mode
 * says how; on finishing it writes ret 0, session 0x55, param 0's
 * value.a = 0xAA and every memref's size = 0x123. */
enum { FW_OK, FW_PLAN, FW_INTR, FW_UNKNOWN };
static u32 fw_mode;
static u8 fw_arg_copy[PG];          /* the argument as OP-TEE read it */
static u64 fw_arg_pa;
static u32 fw_resumes;
static u64 fw_thread_arg[128];      /* each suspended thread's argument */

static void fw_finish(u64 *x)
{
    u8 *arg = (u8 *)(uintptr_t)fw_arg_pa;
    u32 n = ((u32 *)arg)[7];

    for (u32 i = 0; i < PG; i++)
        fw_arg_copy[i] = arg[i];
    ((u32 *)arg)[5] = 0;            /* ret */
    ((u32 *)arg)[2] = 0x55;         /* session */
    for (u32 i = 0; i < n; i++) {
        u64 *q = (u64 *)(arg + 32 + 32 * i);
        u64 type = q[0] & 0xFF;

        if (i == 0 && type >= 1 && type <= 3)
            q[1] = 0xAA;
        if (type >= 5 && type <= 0xB)
            q[2] = 0x123;
    }
    x[0] = 0; x[1] = 0; x[2] = 0; x[3] = 0;
}

/* FW_PLAN: OP-TEE's RPCs on thread 7, one step per entry. After an
 * RPC_ALLOC it takes the page and cookie it is given; before each step it
 * keeps what its RPC page holds (the guest's answer as it reaches OP-TEE). */
enum { P_ALLOC, P_ALLOC_BIG, P_LOAD_TA, P_SHM_ALLOC, P_VALUES, P_TMEM_PA, P_FREE, P_DONE };
static u32 fw_plan[8];
static u32 fw_step;
static u64 fw_rpc_pa, fw_rpc_cookie, fw_cmd_cookie;
static u8 fw_rpc_seen[PG];           /* the RPC page at the last step */

static u64 *fq(u32 k) { return (u64 *)(uintptr_t)(fw_rpc_pa + 32U + 32U * k); }

static void fw_rpc(u64 *x, u32 code, u64 a)
{
    x[0] = code; x[1] = a >> 32; x[2] = a & 0xFFFFFFFFU; x[3] = 7;
}

/* An RPC_CMD as get_rpc_arg writes it: zeroed, ret preset GENERIC. */
static u32 *fw_cmd(u64 *x, u32 cmd, u32 n)
{
    u32 *h = (u32 *)(uintptr_t)fw_rpc_pa;

    for (u32 i = 0; i < 32U + 32U * n; i++)
        ((u8 *)h)[i] = 0;
    h[0] = cmd; h[5] = 0xFFFF0000U; h[7] = n;
    fw_rpc(x, 0xFFFF0005U, fw_cmd_cookie ? fw_cmd_cookie : fw_rpc_cookie);
    return h;
}

static void fw_planned(u64 *x)
{
    const u32 prev = fw_step ? fw_plan[fw_step - 1U] : P_DONE;

    if ((u32)x[0] == 0x32000003U && prev == P_ALLOC) {
        fw_rpc_pa = (x[1] << 32) | (u32)x[2];
        fw_rpc_cookie = (x[4] << 32) | (u32)x[5];
    }
    if (fw_rpc_pa != 0U && (fw_rpc_pa & (PG - 1U)) == 0U)
        for (u32 i = 0; i < PG; i++)
            fw_rpc_seen[i] = ((u8 *)(uintptr_t)fw_rpc_pa)[i];
    switch (fw_plan[fw_step++]) {
    case P_ALLOC:
        x[0] = 0xFFFF0000U; x[1] = 160; x[2] = 0; x[3] = 7;
        break;
    case P_ALLOC_BIG:
        x[0] = 0xFFFF0000U; x[1] = PG + 1U; x[2] = 0; x[3] = 7;
        break;
    case P_LOAD_TA: {                   /* uuid in, TA size out */
        fw_cmd(x, 0, 2);
        fq(0)[0] = 0x1; fq(0)[1] = 0x1122; fq(0)[2] = 0x3344;
        fq(1)[0] = 0xA;
        break;
    }
    case P_SHM_ALLOC:                   /* type APPL, size, alignment in */
        fw_cmd(x, 6, 1);
        fq(0)[0] = 0x1; fq(0)[1] = 0; fq(0)[2] = 0x2000; fq(0)[3] = 8;
        break;
    case P_VALUES:                      /* a value out, a registered memref inout */
        fw_cmd(x, 9, 2);
        fq(0)[0] = 0x2;
        fq(1)[0] = 0x7; fq(1)[1] = 0x10; fq(1)[2] = 0x20; fq(1)[3] = 0x5;
        break;
    case P_TMEM_PA:                     /* a PA: never for a guest */
        fw_cmd(x, 0, 1);
        fq(0)[0] = 0xA; fq(0)[1] = 0x80000000ULL; fq(0)[2] = 0x10;
        break;
    case P_FREE:
        fw_rpc(x, 0xFFFF0002U, fw_rpc_cookie);
        break;
    default:
        fw_finish(x);
        break;
    }
}

static void fake_fw(u64 *x, u16 client)
{
    fwd_calls++;
    for (u32 i = 0; i < 8U; i++)
        fwd_seen[i] = x[i];
    fwd_client = client;
    if (fw_mode == FW_PLAN && ((u32)x[0] == 0x32000004U || (u32)x[0] == 0x32000003U)) {
        if ((u32)x[0] == 0x32000004U)
            fw_arg_pa = (x[1] << 32) | x[2];
        fw_planned(x);
        return;
    }
    if ((u32)x[0] == 0x32000004U) {
        fw_arg_pa = (x[1] << 32) | x[2];
        if (fw_mode == FW_UNKNOWN) {
            x[0] = 0xFFFFFFFFU;
        } else if (fw_mode == FW_INTR) {
            fw_thread_arg[fw_resumes] = fw_arg_pa;
            x[0] = 0xFFFF0004U; x[1] = 0x11; x[2] = 0x22; x[3] = fw_resumes; /* thread */
        } else {
            fw_finish(x);
        }
        return;
    }
    if ((u32)x[0] == 0x32000003U) {
        fw_arg_pa = fw_thread_arg[x[3] % 128U];
        fw_finish(x);
        return;
    }
    for (u32 i = 0; i < 4U; i++)
        x[i] = fw_answer[i];
}

/* The shadow pages: from here, counted; `pages_left` makes the pool short.
 * Each VM (4, CONFIG_NR_VMS) takes its own at its first std call. */
#define CALL_PAGES (2U + OPTEE_LIST_PAGES)      /* argument, page lists, RPC */
static u8 pool[CALL_PAGES * 4U * OPTEE_CALLS][PG] __attribute__((aligned(4096)));
static u32 pages_taken, pages_left = CALL_PAGES * 4U * OPTEE_CALLS;

static u64 *fake_page(void)
{
    if (pages_left == 0U)
        return NULL;
    pages_left--;
    return (u64 *)pool[pages_taken++];
}

static bool in_pool(u64 pa)
{
    return pa >= (u64)(uintptr_t)pool && pa < (u64)(uintptr_t)pool + sizeof(pool) &&
           (pa & (PG - 1U)) == 0U;
}

static const struct optee_port port = { fake_fw, fake_ram_pa, fake_copy, fake_page };

/* x0 = fid, x1..x7 = junk a guest might leave. */
static void load(u64 *x, u32 fid)
{
    x[0] = fid;
    for (u32 i = 1; i < 8U; i++)
        x[i] = 0x1111111111111111ULL * i;
    fwd_calls = 0;
}

static void forwarded_clean(u32 fid)
{
    u64 x[8];

    load(x, fid);
    fw_answer[0] = 0x0; fw_answer[1] = 0xA1; fw_answer[2] = 0xA2; fw_answer[3] = 0xA3;
    TEST_ASSERT(optee_mediate(x, 3, &port));
    TEST_ASSERT(fwd_calls == 1U && fwd_client == 4U && fwd_seen[0] == fid);
    for (u32 i = 1; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);  /* no guest junk reaches EL3; w7's
                                            client ID is the conduit's: VM id + 1 */
    TEST_ASSERT(x[0] == 0U && x[1] == 0xA1U && x[2] == 0xA2U && x[3] == 0xA3U);
}

static void shm_config(void)
{
    u64 x[8];

    load(x, 0xB2000007U);
    TEST_ASSERT(optee_mediate(x, 0, &port));
    TEST_ASSERT(fwd_calls == 0U && x[0] == 7U);   /* ENOTAVAIL, locally */
}

/* guest caps in, OP-TEE caps out: (guest, firmware a0, firmware a1) ->
 * (caps sent, a0 seen, a1 seen). */
static void caps(u64 guest, u64 fa0, u64 fa1, u64 sent, u64 a0, u64 a1)
{
    u64 x[8];

    load(x, 0xB2000009U);
    x[1] = guest;
    fw_answer[0] = fa0; fw_answer[1] = fa1; fw_answer[2] = 0; fw_answer[3] = 0;
    TEST_ASSERT(optee_mediate(x, 1, &port));
    TEST_ASSERT(fwd_calls == 1U && fwd_seen[1] == sent);
    for (u32 i = 2; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);
    TEST_ASSERT(x[0] == a0);
    TEST_ASSERT(x[1] == a1);          /* on failure: the firmware's, untouched */
}

/* --- CALL_WITH_ARG ---------------------------------------------------- */

static u8 *gpage(u32 i) { return gram[i]; }
static u64 gipa(u32 i, u32 off) { return G_BASE + (u64)i * PG + off; }

/* An argument at gram page 0 + off: cmd 1, n params of the given attrs and
 * (a, b, c) words. */
static void put_arg(u32 off, u32 n, const u64 (*p)[4])
{
    u8 *a = gpage(0) + off;

    for (u32 i = 0; i < 32U; i++)
        a[i] = 0;
    ((u32 *)a)[0] = 1;                  /* INVOKE */
    ((u32 *)a)[5] = 0xFFFFFFFFU;        /* ret, until OP-TEE writes it */
    ((u32 *)a)[7] = n;
    for (u32 i = 0; i < n; i++)
        for (u32 w = 0; w < 4U; w++)
            ((u64 *)(a + 32 + 32 * i))[w] = p[i][w];
}

static u64 call(u32 vm_id, u64 ipa, u64 *x)
{
    x[0] = 0x32000004U; x[1] = ipa >> 32; x[2] = ipa & 0xFFFFFFFFU;
    x[3] = 0x3333; x[4] = 0x4444; x[5] = 0x5555; x[6] = 0x6666; x[7] = 0x7777;
    fwd_calls = 0;
    TEST_ASSERT(optee_mediate(x, vm_id, &port));
    return x[0];
}

static u64 resume(u32 vm_id, u64 thread, u64 *x)
{
    x[0] = 0x32000003U; x[1] = 0x9999; x[2] = 0x9999; x[3] = thread;
    fwd_calls = 0;
    TEST_ASSERT(optee_mediate(x, vm_id, &port));
    return x[0];
}

/* VALUE, RMEM and a NULL TMEM go through as given; the results come back. */
static void std_plain(void)
{
    const u64 p[3][4] = {
        { 0x3, 1, 2, 3 },                       /* VALUE_INOUT */
        { 0x7, 0x10, 0x20, 0xC0FFEE },          /* RMEM_INOUT: offs, size, cookie */
        { 0xA, 0, 0x40, 0 },                    /* TMEM_OUTPUT, NULL */
    };
    u64 x[8];

    fw_mode = FW_OK;
    put_arg(0x100, 3, p);
    TEST_ASSERT(call(0, gipa(0, 0x100), x) == 0U && fwd_calls == 1U && fwd_client == 1U);
    TEST_ASSERT(in_pool(fw_arg_pa));                                    /* the shadow */
    TEST_ASSERT(fwd_seen[3] == 0U && fwd_seen[4] == 0U && fwd_seen[7] == 0U);
    TEST_ASSERT(((u32 *)fw_arg_copy)[7] == 3U && ((u32 *)fw_arg_copy)[0] == 1U);
    for (u32 i = 0; i < 3U; i++)
        for (u32 w = 0; w < 4U; w++)
            TEST_ASSERT(((u64 *)(fw_arg_copy + 32 + 32 * i))[w] == p[i][w]);
    u8 *g = gpage(0) + 0x100;
    TEST_ASSERT(((u32 *)g)[5] == 0U && ((u32 *)g)[2] == 0x55U);
    TEST_ASSERT(((u64 *)(g + 32))[1] == 0xAA);          /* value out */
    TEST_ASSERT(((u64 *)(g + 64))[2] == 0x123);         /* rmem size out */
    TEST_ASSERT(((u64 *)(g + 64))[3] == 0xC0FFEE);
    TEST_ASSERT(x[1] == 0U && x[2] == 0U && x[3] == 0U);
    TEST_ASSERT(x[4] == 0x4444U);                       /* x4+ are the guest's */
}

/* A NONCONTIG list: each guest page becomes its PA in a list of the
 * hypervisor's; the guest gets its own buf_ptr back. */
static void std_noncontig(void)
{
    u64 *list = (u64 *)gpage(1);
    const u64 bp = gipa(1, 0) | 0x10;
    const u64 p[1][4] = { { 0xB | (1ULL << 9), bp, 2 * PG, 0xAB } };
    u64 x[8];

    list[0] = gipa(3, 0); list[1] = gipa(5, 0); list[2] = gipa(4, 0);
    fw_mode = FW_OK;
    put_arg(0, 1, p);
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 1U);
    const u64 *q = (const u64 *)(fw_arg_copy + 32);
    const u64 *seen = (const u64 *)(uintptr_t)(q[1] & ~(u64)(PG - 1U));
    TEST_ASSERT((q[1] & (PG - 1U)) == 0x10U && in_pool((u64)(uintptr_t)seen));
    TEST_ASSERT(q[2] == 2 * PG && q[3] == 0xAB);
    TEST_ASSERT(seen[0] == (u64)(uintptr_t)gram[3] && seen[1] == (u64)(uintptr_t)gram[5] &&
                seen[2] == (u64)(uintptr_t)gram[4] && seen[511] == 0U);
    TEST_ASSERT(((u64 *)(gpage(0) + 32))[1] == bp);     /* no PA leaks back */
    TEST_ASSERT(((u64 *)(gpage(0) + 32))[2] == 0x123);
}

/* A buffer past one list page: the guest's chain (list pages in guest
 * pages 1..4, each one's last entry naming the next, the first's `next`)
 * becomes a chain of shadow lists, each entry a PA, the last's next 0; a
 * next list page that is not RAM or not page-aligned is refused. */
static void chained(u32 pages, u64 next, bool ok)
{
    const u32 nl = (pages + 510U) / 511U;
    const u64 p[1][4] = { { 0xB | (1ULL << 9), gipa(1, 0) | 0x20, (u64)pages * PG - 0x20, 0xCD } };
    u64 x[8];

    for (u32 i = 0; i < pages; i++)
        ((u64 *)gpage(1U + i / 511U))[i % 511U] = gipa(5U + i % 4U, 0);
    for (u32 k = 0; k + 1U < OPTEE_LIST_PAGES; k++)
        ((u64 *)gpage(1U + k))[511] = k == 0U ? next : gipa(2U + k, 0);
    fw_mode = FW_OK;
    put_arg(0, 1, p);
    if (!ok) {
        TEST_ASSERT(call(0, gipa(0, 0), x) == 4U && fwd_calls == 0U);
        return;
    }
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 1U);
    const u64 *q = (const u64 *)(fw_arg_copy + 32);
    const u64 *s[OPTEE_LIST_PAGES] = { (const u64 *)(uintptr_t)(q[1] & ~(u64)(PG - 1U)) };
    TEST_ASSERT((q[1] & (PG - 1U)) == 0x20U);
    for (u32 k = 0; k < nl; k++) {
        TEST_ASSERT(in_pool((u64)(uintptr_t)s[k]) && (k == 0U || s[k] != s[k - 1U]));
        if (!in_pool((u64)(uintptr_t)s[k]))
            return;                             /* no list to read */
        if (k + 1U < nl)
            s[k + 1U] = (const u64 *)(uintptr_t)s[k][511];
    }
    TEST_ASSERT(s[nl - 1U][511] == 0U);
    for (u32 i = 0; i < pages; i++)
        TEST_ASSERT(s[i / 511U][i % 511U] == (u64)(uintptr_t)gram[5U + i % 4U]);
    TEST_ASSERT(((u64 *)(gpage(0) + 32))[1] == (gipa(1, 0) | 0x20));   /* no PA leaks back */
}

static void std_chained(void)
{
    chained(600, gipa(2, 0), true);
    chained(1022, gipa(2, 0), true);            /* two lists full */
    chained(2044, gipa(2, 0), true);            /* all four: the limit */
    chained(600, 0x09000000ULL, false);         /* next list page: the UART */
    chained(600, gipa(2, 8), false);            /* not page-aligned */
    chained(600, gipa(2, 0) | (1ULL << 40), false);

    /* one page past the four lists, the fourth's next naming RAM: refused
     * before a fifth list is read (there is no fifth shadow to fill) */
    chained(2044, gipa(2, 0), true);
    ((u64 *)gpage(4))[511] = gipa(9, 0);
    ((u64 *)gpage(9))[0] = gipa(5, 0);          /* a valid 2045th page */
    { const u64 p[1][4] = { { 0xB | (1ULL << 9), gipa(1, 0) | 1, 2044ULL * PG, 0xCD } };
      u64 x[8];
      put_arg(0, 1, p);
      TEST_ASSERT(call(0, gipa(0, 0), x) == 4U && fwd_calls == 0U); }
}

/* Each broken argument: EBADADDR, nothing forwarded. */
static void bad(u32 off, u32 n, const u64 (*p)[4])
{
    u64 x[8];

    fw_mode = FW_OK;
    put_arg(off, n, p);
    TEST_ASSERT(call(0, gipa(0, off), x) == 4U && fwd_calls == 0U);
    TEST_ASSERT(x[1] == 0U && x[2] == 0U && x[3] == 0U);
}

static void std_refused(void)
{
    const u64 nc = 0x9 | (1ULL << 9);
    const u64 ok[1][4] = { { 0x1, 0, 0, 0 } };
    u64 *list = (u64 *)gpage(1);
    u64 x[8];

    TEST_ASSERT(call(0, 0x09000000ULL, x) == 4U && fwd_calls == 0U);    /* the UART */
    TEST_ASSERT(call(1, gipa(0, 0), x) == 4U && fwd_calls == 0U);       /* not VM1's */
    bad(PG - 48U, 1, ok);                                               /* crosses a page */
    put_arg(0, 1, ok);
    ((u32 *)gpage(0))[7] = 200;                                         /* too many params */
    TEST_ASSERT(call(0, gipa(0, 0), x) == 4U && fwd_calls == 0U);
    list[0] = gipa(3, 0); list[1] = gipa(4, 0);     /* page 1 again: the arg above spilt */
    { const u64 p[1][4] = { { 0x1 | (1ULL << 12), 0, 0, 0 } }; bad(0, 1, p); } /* unknown bit */
    { const u64 p[1][4] = { { 0x4, 0, 0, 0 } }; bad(0, 1, p); }        /* no such type */
    { const u64 p[1][4] = { { 0xC, 0, 0, 0 } }; bad(0, 1, p); }
    { const u64 p[1][4] = { { 0x1 | (1ULL << 9), 0, 0, 0 } }; bad(0, 1, p); } /* NONCONTIG value */
    { const u64 p[1][4] = { { 0x9, gipa(3, 0), 8, 0 } }; bad(0, 1, p); }       /* raw TMEM */
    { const u64 p[1][4] = { { nc, gipa(1, 0), 0, 0 } }; bad(0, 1, p); }        /* empty */
    { const u64 p[1][4] = { { nc, gipa(1, 0), 2045ULL * PG, 0 } }; bad(0, 1, p); } /* > 4 lists */
    { const u64 p[1][4] = { { nc, gipa(1, 0) | 1, 2044ULL * PG, 0 } }; bad(0, 1, p); } /* 2045 */
    { const u64 p[1][4] = { { nc, gipa(1, 0), ~0ULL, 0 } }; bad(0, 1, p); }
    { const u64 p[1][4] = { { nc, 0x09000000ULL, 8, 0 } }; bad(0, 1, p); }     /* list not RAM */
    { const u64 p[2][4] = { { nc, gipa(1, 0), 8, 0 }, { nc, gipa(1, 0), 8, 0 } };
      bad(0, 2, p); }                                                   /* two lists */
    list[1] = 0x09000000ULL;                                            /* a page not RAM */
    { const u64 p[1][4] = { { nc, gipa(1, 0), 2 * PG, 0 } }; bad(0, 1, p); }
    list[1] = gipa(4, 8);                                               /* unaligned page */
    { const u64 p[1][4] = { { nc, gipa(1, 0), 2 * PG, 0 } }; bad(0, 1, p); }
    list[1] = gipa(4, 0);                                               /* and fixed: */
    { const u64 p[1][4] = { { nc, gipa(1, 0), 2 * PG, 0 } };
      fw_mode = FW_OK; put_arg(0, 1, p);
      TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 1U); }
}

static void plan(const u32 *steps, u32 n)
{
    fw_mode = FW_PLAN;
    fw_step = 0;
    fw_rpc_pa = 0;
    fw_rpc_cookie = 0;
    fw_cmd_cookie = 0;
    for (u32 i = 0; i < 8U; i++)
        fw_plan[i] = i < n ? steps[i] : P_DONE;
}

/* The guest's answer to RPC_ALLOC: its page and cookie. */
static u64 alloc_answer(u32 vm_id, u64 ipa, u64 cookie, u64 *x)
{
    x[0] = 0x32000003U; x[1] = ipa >> 32; x[2] = ipa & 0xFFFFFFFFU; x[3] = 7;
    x[4] = cookie >> 32; x[5] = cookie & 0xFFFFFFFFU;
    fwd_calls = 0;
    TEST_ASSERT(optee_mediate(x, vm_id, &port));
    return x[0];
}

static u32 *gh(u32 page) { return (u32 *)gpage(page); }
static u64 *gq(u32 page, u32 k) { return (u64 *)(gpage(page) + 32U + 32U * k); }
static u32 *fh(void) { return (u32 *)fw_rpc_seen; }
static u64 *fs(u32 k) { return (u64 *)(fw_rpc_seen + 32U + 32U * k); }

/* OP-TEE loading a TA: its RPC page is a shadow of the guest's; each
 * command reaches the guest as OP-TEE wrote it, and only the outputs OP-TEE
 * asked for come back; the guest's buffer is translated page by page. */
static void rpc_load_ta(void)
{
    const u32 steps[] = { P_ALLOC, P_LOAD_TA, P_SHM_ALLOC, P_FREE, P_DONE };
    const u64 ck = 0xC0DE00000001ULL;
    const u64 bp = gipa(1, 0) | 0x10;           /* the call's own page list */
    const u64 p[1][4] = { { 0xB | (1ULL << 9), bp, 2 * PG, 0xAB } };
    u64 *list = (u64 *)gpage(8);
    u64 x[8];

    ((u64 *)gpage(1))[0] = gipa(3, 0);
    ((u64 *)gpage(1))[1] = gipa(4, 0);
    put_arg(0, 1, p);
    plan(steps, 5);
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0xFFFF0000U && fwd_calls == 1U);
    TEST_ASSERT(x[1] == 160U && x[3] == 7U);            /* the guest allocates */

    TEST_ASSERT(alloc_answer(0, gipa(6, 0), ck, x) == 0xFFFF0005U && fwd_calls == 1U);
    TEST_ASSERT(in_pool(fw_rpc_pa) && fw_rpc_pa != fw_arg_pa);         /* the shadow */
    TEST_ASSERT(fw_rpc_cookie == ck);                   /* the guest's cookie */
    TEST_ASSERT(((x[1] << 32) | x[2]) == ck && x[3] == 7U);
    TEST_ASSERT(gh(6)[0] == 0U && gh(6)[5] == 0xFFFF0000U && gh(6)[7] == 2U);
    TEST_ASSERT(gq(6, 0)[0] == 1U && gq(6, 0)[1] == 0x1122U && gq(6, 0)[2] == 0x3344U);
    TEST_ASSERT(gq(6, 1)[0] == 0xAU && gq(6, 1)[1] == 0U);

    /* the answer, and everything a guest might also change */
    gh(6)[5] = 0; gh(6)[6] = 3; gh(6)[7] = 5; gh(6)[0] = 6;
    gq(6, 0)[1] = 0xEE;
    gq(6, 1)[0] = 0x9 | (1ULL << 9); gq(6, 1)[1] = 0xBAD; gq(6, 1)[2] = 0x2000;
    gq(6, 1)[3] = 0x77;
    TEST_ASSERT(resume(0, 7, x) == 0xFFFF0005U && fwd_calls == 1U);
    TEST_ASSERT(fh()[5] == 0U && fh()[6] == 3U && fh()[7] == 2U && fh()[0] == 0U);
    TEST_ASSERT(fs(0)[0] == 1U && fs(0)[1] == 0x1122U);  /* an input stays */
    TEST_ASSERT(fs(1)[0] == 0xAU && fs(1)[1] == 0U && fs(1)[2] == 0x2000U && fs(1)[3] == 0U);

    /* SHM_ALLOC: the guest's pages 9 and 10, by a list at page 8 */
    TEST_ASSERT(gh(6)[0] == 6U && gq(6, 0)[2] == 0x2000U);
    list[0] = gipa(9, 0); list[1] = gipa(10, 0);
    gh(6)[5] = 0;
    gq(6, 0)[0] = 0xA | (1ULL << 9); gq(6, 0)[1] = gipa(8, 0); gq(6, 0)[2] = 0x2000;
    gq(6, 0)[3] = 0xB0F;
    TEST_ASSERT(resume(0, 7, x) == 0xFFFF0002U && fwd_calls == 1U);   /* RPC_FREE */
    TEST_ASSERT(fh()[5] == 0U && fs(0)[0] == (0xA | (1ULL << 9)));
    TEST_ASSERT(fs(0)[2] == 0x2000U && fs(0)[3] == 0xB0FU);
    const u64 *seen = (const u64 *)(uintptr_t)fs(0)[1];
    TEST_ASSERT(in_pool(fs(0)[1]) && seen[0] == (u64)(uintptr_t)gram[9] &&
                seen[1] == (u64)(uintptr_t)gram[10] && seen[511] == 0U);
    TEST_ASSERT(((x[1] << 32) | x[2]) == ck);           /* the page it frees */
    TEST_ASSERT(resume(0, 7, x) == 0U && fwd_calls == 1U);
    /* the call's own buf_ptr back, not the SHM_ALLOC list's */
    TEST_ASSERT(((u64 *)(gpage(0) + 32))[1] == bp);

    /* freed: a command naming it is not the guest's any more */
    const u32 again[] = { P_LOAD_TA, P_DONE };
    plan(again, 2);
    fw_rpc_pa = (u64)(uintptr_t)fw_arg_copy;            /* somewhere to write */
    fw_rpc_cookie = ck;
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 2U);   /* resumed here */
    TEST_ASSERT(fwd_seen[0] == 0x32000003U && fwd_seen[3] == 7U);
}

/* A guest page cached by OP-TEE (no RPC_FREE): `ck` for vm_id, the call
 * finished. */
static void cached(u32 vm_id, u32 page, u64 ck)
{
    const u32 steps[] = { P_ALLOC, P_DONE };
    u64 x[8];

    plan(steps, 2);
    TEST_ASSERT(call(vm_id, gipa(0, 0), x) == 0xFFFF0000U);
    TEST_ASSERT(alloc_answer(vm_id, gipa(page, 0), ck, x) == 0U);
    TEST_ASSERT(in_pool(fw_rpc_pa) && fw_rpc_cookie == ck);
}

/* The guest's ALLOC answer refused: OP-TEE gets PA 1 and cookie 0, so it
 * maps nothing and frees nothing. */
static void alloc_refused(u32 vm_id, u64 ipa, u64 ck)
{
    const u32 steps[] = { P_ALLOC, P_DONE };
    u64 x[8];

    plan(steps, 2);
    TEST_ASSERT(call(vm_id, gipa(0, 0), x) == 0xFFFF0000U);
    TEST_ASSERT(alloc_answer(vm_id, ipa, ck, x) == 0U && fwd_calls == 1U);
    TEST_ASSERT(fw_rpc_pa == 1U && fw_rpc_cookie == 0U);
}

static void disable_cache(u32 vm_id, u64 ck)
{
    u64 x[8];

    load(x, 0xB200000AU);
    fw_answer[0] = 0; fw_answer[1] = ck >> 32; fw_answer[2] = ck & 0xFFFFFFFFU;
    fw_answer[3] = 0;
    TEST_ASSERT(optee_mediate(x, vm_id, &port) && fwd_calls == 1U);
}

static void rpc_pages(void)
{
    const u64 p[1][4] = { { 0x1, 0, 0, 0 } };
    u64 x[8];

    put_arg(0, 1, p);
    alloc_refused(0, gipa(6, 8), 0x10);                 /* unaligned */
    alloc_refused(0, 0x09000000ULL, 0x10);              /* not RAM */
    alloc_refused(0, gipa(6, 0), 0);                    /* cookie 0 */
    { const u32 steps[] = { P_ALLOC_BIG, P_DONE };      /* over a page: never asked */
      plan(steps, 2);
      TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 2U);
      TEST_ASSERT(fwd_seen[1] == 0U && fwd_seen[2] == 1U && fwd_seen[4] == 0U &&
                  fwd_seen[5] == 0U); }

    for (u32 i = 0; i < OPTEE_CALLS; i++)               /* every thread caches one */
        cached(0, 6U + i, 0x100U + i);
    alloc_refused(0, gipa(12, 0), 0x200);               /* none left */
    disable_cache(0, 0x100);                            /* one let go */
    alloc_refused(0, gipa(12, 0), 0x101);               /* 0x101 is still in use */
    cached(0, 12, 0x200);                               /* the freed page again */

    /* VM2 is not given VM0's page, nor can it let it go */
    { const u32 steps[] = { P_LOAD_TA, P_DONE };
      plan(steps, 2);
      fw_rpc_pa = (u64)(uintptr_t)fw_arg_copy;
      fw_cmd_cookie = 0x101;
      TEST_ASSERT(call(2, gipa(0, 0), x) == 0U && fwd_calls == 2U && fwd_client == 3U); }
    disable_cache(2, 0x101);
    alloc_refused(0, gipa(13, 0), 0x300);               /* still VM0's */

    disable_cache(0, 0x101);
    disable_cache(0, 0x200);
    cached(0, 6, 0x400);
    disable_cache(0, 0x400);
}

/* Commands the guest may not see, or answers it may not give. Each runs
 * ALLOC, a command, then finishes; `answer` is the guest's to the command. */
static void cmd_case(u32 cmd, void (*answer)(void), u32 want_ret)
{
    const u32 steps[] = { P_ALLOC, cmd, P_FREE, P_DONE };
    u64 x[8];

    plan(steps, 4);
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0xFFFF0000U);
    if (answer == NULL) {                               /* not passed on */
        gh(6)[0] = 0x5A5A5A5AU;
        TEST_ASSERT(alloc_answer(0, gipa(6, 0), 0x77, x) == 0xFFFF0002U && fwd_calls == 2U);
        TEST_ASSERT(gh(6)[0] == 0x5A5A5A5AU);           /* the guest saw nothing */
    } else {
        TEST_ASSERT(alloc_answer(0, gipa(6, 0), 0x77, x) == 0xFFFF0005U);
        answer();
        TEST_ASSERT(resume(0, 7, x) == 0xFFFF0002U);
    }
    TEST_ASSERT(fh()[5] == want_ret);
    gone = G_PAGES;
    TEST_ASSERT(resume(0, 7, x) == 0U);
}

static void ans_values(void)
{
    gh(6)[5] = 0;
    gq(6, 0)[0] = 0x1; gq(6, 0)[1] = 0xA1; gq(6, 0)[2] = 0xB2; gq(6, 0)[3] = 0xC3;
    gq(6, 1)[0] = 0xA; gq(6, 1)[1] = 0xDEAD; gq(6, 1)[2] = 0x8; gq(6, 1)[3] = 0x9;
}

static void ans_gone(void) { gh(6)[5] = 0; gone = 6; }

static void ans_shm(u64 attr, u64 a, u64 b)
{
    gh(6)[5] = 0;
    gq(6, 0)[0] = attr; gq(6, 0)[1] = a; gq(6, 0)[2] = b; gq(6, 0)[3] = 0x1;
}

static void ans_shm_page(void) { ans_shm(0xA, gipa(11, 0), PG); }
static void ans_shm_unaligned(void) { ans_shm(0xA, gipa(11, 8), 16); }
static void ans_shm_big(void) { ans_shm(0xA, gipa(11, 0), PG + 1U); }
static void ans_shm_uart(void) { ans_shm(0xA, 0x09000000ULL, 16); }
static void ans_shm_rmem(void) { ans_shm(0x6, gipa(11, 0), 16); }
static void ans_shm_list_uart(void)
{
    ((u64 *)gpage(8))[0] = 0x09000000ULL;
    ans_shm(0xA | (1ULL << 9), gipa(8, 0), 16);
}
/* a failure: whatever the param says, it stays OP-TEE's */
static void ans_shm_failed(void) { ans_shm(0xA, gipa(11, 0), PG); gh(6)[5] = 0xFFFF0006U; }

/* OP-TEE's count past the page (never sent so; capped): no output taken */
static void ans_values_n(void)
{
    ans_values();
    ((u32 *)(uintptr_t)fw_rpc_pa)[7] = 1000;
}

static void rpc_cmds(void)
{
    const u64 p[1][4] = { { 0x1, 0, 0, 0 } };

    put_arg(0, 1, p);
    cmd_case(P_TMEM_PA, NULL, 0xFFFF0000U);            /* a PA: OP-TEE's GENERIC */
    gone = 6;                                           /* the guest's page unmapped */
    { const u32 steps[] = { P_ALLOC, P_LOAD_TA, P_FREE, P_DONE };
      u64 x[8];
      plan(steps, 4);
      gone = G_PAGES;
      TEST_ASSERT(call(0, gipa(0, 0), x) == 0xFFFF0000U);
      TEST_ASSERT(alloc_answer(0, gipa(6, 0), 0x77, x) == 0xFFFF0005U);
      gone = 6;
      TEST_ASSERT(resume(0, 7, x) == 0xFFFF0002U && fh()[5] == 0xFFFF0000U);  /* in */
      gone = G_PAGES;
      TEST_ASSERT(resume(0, 7, x) == 0U); }
    cmd_case(P_VALUES, ans_values, 0);
    TEST_ASSERT(fs(0)[0] == 0x2U && fs(0)[1] == 0xA1U && fs(0)[2] == 0xB2U &&
                fs(0)[3] == 0xC3U);                     /* value out: a, b, c */
    TEST_ASSERT(fs(1)[0] == 0x7U && fs(1)[1] == 0x10U && fs(1)[2] == 0x8U &&
                fs(1)[3] == 0x5U);                      /* memref: only the size */
    cmd_case(P_VALUES, ans_gone, 0xFFFF0000U);
    cmd_case(P_VALUES, ans_values_n, 0);
    TEST_ASSERT(fs(0)[1] == 0U && fs(1)[2] == 0x20U);  /* outputs not taken */
    cmd_case(P_SHM_ALLOC, ans_shm_page, 0);
    TEST_ASSERT(fs(0)[0] == 0xAU && fs(0)[1] == (u64)(uintptr_t)gram[11] && fs(0)[2] == PG);
    cmd_case(P_SHM_ALLOC, ans_shm_unaligned, 0xFFFF000CU);
    cmd_case(P_SHM_ALLOC, ans_shm_big, 0xFFFF000CU);
    cmd_case(P_SHM_ALLOC, ans_shm_uart, 0xFFFF000CU);
    cmd_case(P_SHM_ALLOC, ans_shm_rmem, 0xFFFF000CU);
    cmd_case(P_SHM_ALLOC, ans_shm_list_uart, 0xFFFF000CU);
    cmd_case(P_SHM_ALLOC, ans_shm_failed, 0xFFFF0006U);
    TEST_ASSERT(fs(0)[0] == 0x1U && fs(0)[1] == 0U && fs(0)[2] == 0x2000U); /* untouched */
}

/* 0xFFFFFFFF is not an RPC. */
static void std_unknown(void)
{
    const u64 p[1][4] = { { 0x1, 5, 6, 7 } };
    u64 x[8];

    put_arg(0, 1, p);
    fw_mode = FW_UNKNOWN;
    for (u32 i = 0; i <= OPTEE_CALLS; i++)  /* finished each time: no call is kept */
        TEST_ASSERT(call(0, gipa(0, 0), x) == 0xFFFFFFFFU && fwd_calls == 1U);
}

/* A foreign interrupt suspends the call; only the guest that owns it,
 * naming OP-TEE's thread, resumes it -- with OP-TEE's a1/a2. */
static void std_suspend(void)
{
    const u64 p[1][4] = { { 0x2, 0, 0, 0 } };
    const u32 last = 100U + OPTEE_CALLS - 1U;   /* threads 100.. last */
    u64 x[8];

    put_arg(0, 1, p);
    fw_mode = FW_INTR;
    for (fw_resumes = 100; fw_resumes <= last; fw_resumes++) {
        TEST_ASSERT(call(0, gipa(0, 0), x) == 0xFFFF0004U && fwd_calls == 1U);
        TEST_ASSERT(x[1] == 0x11U && x[2] == 0x22U && x[3] == fw_resumes);
    }
    TEST_ASSERT(call(0, gipa(0, 0), x) == 1U && fwd_calls == 0U);       /* all in flight */
    TEST_ASSERT(resume(0, 99, x) == 3U && fwd_calls == 0U);             /* no such thread */
    TEST_ASSERT(resume(1, last, x) == 3U && fwd_calls == 0U);           /* not VM1's */
    ((u32 *)gpage(0))[5] = 0xFFFFFFFFU;
    TEST_ASSERT(resume(0, last, x) == 0U && fwd_calls == 1U);
    TEST_ASSERT(fwd_seen[1] == 0U && fwd_seen[2] == 0U && fwd_seen[3] == last);
    TEST_ASSERT(((u32 *)gpage(0))[5] == 0U && ((u64 *)(gpage(0) + 32))[1] == 0xAA);
    TEST_ASSERT(resume(0, last, x) == 3U && fwd_calls == 0U);           /* done: gone */
    for (u32 t = 100; t < last; t++)
        TEST_ASSERT(resume(0, t, x) == 0U && fwd_calls == 1U);
    fw_mode = FW_OK;
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0U);                          /* slots free */
}

/* The guest raising num_params between the two reads changes nothing:
 * OP-TEE sees the count that was checked, and only that much is written
 * back. */
static void std_race(void)
{
    const u64 p[2][4] = { { 0x1, 1, 2, 3 }, { 0x1, 4, 5, 6 } };
    u64 x[8];

    fw_mode = FW_OK;
    put_arg(0, 2, p);
    ((u64 *)(gpage(0) + 32 + 2 * 32))[1] = 0xDEAD;     /* a third param, unchecked */
    race_n = 100;
    TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 1U);
    race_n = 0;
    TEST_ASSERT(((u32 *)fw_arg_copy)[7] == 2U);
    TEST_ASSERT(((u32 *)gpage(0))[7] == 2U);              /* the checked count back */
    TEST_ASSERT(((u64 *)(gpage(0) + 32 + 2 * 32))[1] == 0xDEAD);  /* untouched */
}

/* Each VM its own slots and shadows: VM0's calls all in flight leave VM2
 * its own. VM_CREATED goes out once; VM_DESTROYED only for a client, once:
 * its suspended calls and RPC pages go, its shadows are wiped, VM0's calls
 * stay; VM2 calls again after. */
static void clients(void)
{
    const u64 p[1][4] = { { 0x2, 0, 0, 0 } };
    const u32 t0 = 110U, t2 = 110U + OPTEE_CALLS;   /* VM0's threads, VM2's */
    u64 x[8], pa0, pa2, rpa2;

    fwd_calls = 0;
    optee_vm_destroyed(2, fake_fw);                         /* not a client */
    TEST_ASSERT(fwd_calls == 0U);
    fw_answer[0] = 0;
    TEST_ASSERT(optee_vm_created(2, fake_fw) == 0U && fwd_calls == 1U);
    TEST_ASSERT(optee_vm_created(2, fake_fw) == 0U && fwd_calls == 1U);  /* once */

    cached(2, 14, 0x500);                                   /* VM2's RPC page */
    rpa2 = fw_rpc_pa;
    ((u8 *)(uintptr_t)rpa2)[0] = 0xA5;                      /* OP-TEE wrote it */
    alloc_refused(2, gipa(15, 0), 0x500);                   /* in use */
    put_arg(0, 1, p);
    fw_mode = FW_INTR;
    for (fw_resumes = t0; fw_resumes < t2; fw_resumes++)
        TEST_ASSERT(call(0, gipa(0, 0), x) == 0xFFFF0004U);
    pa0 = fw_arg_pa;
    TEST_ASSERT(call(0, gipa(0, 0), x) == 1U && fwd_calls == 0U);   /* VM0's all in flight */
    for (; fw_resumes < t2 + OPTEE_CALLS; fw_resumes++)
        TEST_ASSERT(call(2, gipa(0, 0), x) == 0xFFFF0004U);         /* VM2's are its own */
    pa2 = fw_arg_pa;
    TEST_ASSERT(in_pool(pa2) && pa2 != pa0 && ((u32 *)(uintptr_t)pa2)[7] == 1U);

    fwd_calls = 0;
    optee_vm_destroyed(2, fake_fw);
    TEST_ASSERT(fwd_calls == 1U && fwd_client == 0U && fwd_seen[0] == 0xB200000EU &&
                fwd_seen[1] == 3U);
    for (u32 i = 2; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);
    TEST_ASSERT(((u32 *)(uintptr_t)pa2)[7] == 0U);                  /* wiped */
    TEST_ASSERT(((u8 *)(uintptr_t)rpa2)[0] == 0U);                  /* RPC page too */
    TEST_ASSERT(((u32 *)(uintptr_t)pa0)[7] == 1U);                  /* VM0's kept */
    for (u32 t = t2; t < t2 + OPTEE_CALLS; t++)
        TEST_ASSERT(resume(2, t, x) == 3U && fwd_calls == 0U);      /* gone */
    fwd_calls = 0;
    optee_vm_destroyed(2, fake_fw);                         /* once */
    TEST_ASSERT(fwd_calls == 0U);
    for (u32 t = t0; t < t2; t++)
        TEST_ASSERT(resume(0, t, x) == 0U && fwd_calls == 1U);      /* VM0's go on */
    cached(2, 15, 0x500);                                   /* the cookie is free again */
    fw_mode = FW_OK;
    TEST_ASSERT(call(2, gipa(0, 0), x) == 0U && fwd_calls == 1U && fwd_client == 3U);
    /* past CONFIG_NR_VMS: refused, never told to OP-TEE */
    load(x, 0xB2000000U);
    TEST_ASSERT(!optee_mediate(x, 4, &port) && fwd_calls == 0U);
    TEST_ASSERT(optee_vm_created(4, fake_fw) == OPTEE_RETURN_ENOTAVAIL && fwd_calls == 0U);
}

static bool allowed(u32 fid)
{
    return fid == 0xBF00FF01U || fid == 0xBF00FF03U || fid == 0xB2000000U ||
           fid == 0xB2000001U || fid == 0xB2000007U || fid == 0xB2000009U ||
           fid == 0xB200000AU || fid == 0xB200000BU || fid == 0xB200000FU ||
           fid == 0x32000004U || fid == 0x32000003U;
}

int main(void)
{
    u64 x[8];

    forwarded_clean(0xBF00FF01U);   /* CALLS_UID */
    forwarded_clean(0xBF00FF03U);   /* CALLS_REVISION */
    forwarded_clean(0xB2000000U);   /* GET_OS_UUID */
    forwarded_clean(0xB2000001U);   /* GET_OS_REVISION */
    forwarded_clean(0xB200000AU);   /* DISABLE_SHM_CACHE */
    forwarded_clean(0xB200000BU);   /* ENABLE_SHM_CACHE */
    shm_config();

    /* GET_THREAD_COUNT: forwarded clean; OP-TEE's count capped at the
     * calls a VM may have in flight here, a failure passed as it is */
    { static const u64 t[][3] = { { 0, 0xA1, OPTEE_CALLS }, { 0, OPTEE_CALLS + 1U, OPTEE_CALLS },
                                  { 0, OPTEE_CALLS, OPTEE_CALLS },
                                  { 0, 1, 1 }, { 0, 0, 0 }, { 1, 0xA1, 0xA1 } };
      for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
          fwd_calls = 0;
          load(x, 0xB200000FU);
          fw_answer[0] = t[i][0]; fw_answer[1] = t[i][1]; fw_answer[2] = 0; fw_answer[3] = 0;
          TEST_ASSERT(optee_mediate(x, 1, &port) && fwd_calls == 1U && fwd_client == 2U);
          TEST_ASSERT(x[0] == t[i][0] && x[1] == t[i][2] && fwd_seen[0] == 0xB200000FU);
          for (u32 j = 1; j < 8U; j++)
              TEST_ASSERT(fwd_seen[j] == 0U);        /* no guest junk reaches EL3 */
      }
    }

    /* unknown guest caps dropped; reserved SHM and unknown OP-TEE caps hidden */
    caps(0xFFFFFFFFULL, 0, 0xFFFFFFFFULL, 0x1, 0, 0x16);
    caps(0x0, 0, 0x5, 0x0, 0, 0x4);
    caps(0x0, 0, 0x1, 0x0, 7, 0x0);               /* no dynamic SHM: ENOTAVAIL */
    caps(0x1, 0xFFFFFFFFULL, 0x4, 0x1, 0xFFFFFFFFULL, 0x4); /* failure passes */
    caps(0x1, 0xFFFFFFFFULL, 0x0, 0x1, 0xFFFFFFFFULL, 0x0); /* ...unfiltered */

    /* VM_CREATED goes out as the hypervisor (client 0) naming VM id + 1 */
    fwd_calls = 0;
    fw_answer[0] = 7; fw_answer[1] = 0; fw_answer[2] = 0; fw_answer[3] = 0;
    TEST_ASSERT(optee_vm_created(2, fake_fw) == 7U);
    TEST_ASSERT(fwd_calls == 1U && fwd_client == 0U && fwd_seen[0] == 0xB200000DU &&
                fwd_seen[1] == 3U);
    for (u32 i = 2; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);

    /* the shadow pages: none before a std call; a short pool refuses it,
     * forwarding nothing, and the next call takes only what is missing */
    TEST_ASSERT(pages_taken == 0U);
    pages_left = 2;
    { const u64 p[1][4] = { { 0x1, 0, 0, 0 } };
      fw_mode = FW_OK; put_arg(0, 1, p);
      TEST_ASSERT(call(0, gipa(0, 0), x) == 7U && fwd_calls == 0U);
      TEST_ASSERT(x[1] == 0U && x[2] == 0U && x[3] == 0U && pages_taken == 2U);
      TEST_ASSERT(resume(0, 7, x) == 7U && fwd_calls == 0U);
      pages_left = 100;
      TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && fwd_calls == 1U);
      TEST_ASSERT(pages_taken == CALL_PAGES * OPTEE_CALLS);
      TEST_ASSERT(call(0, gipa(0, 0), x) == 0U && pages_taken == CALL_PAGES * OPTEE_CALLS); }

    std_plain();
    std_noncontig();
    std_chained();
    std_refused();
    rpc_load_ta();
    rpc_pages();
    rpc_cmds();
    std_unknown();
    std_suspend();
    std_race();
    clients();

    /* named refusals: memory-carrying, hypervisor-only, unknown, SMC64 */
    static const u32 refused[] = {
        0x32000002U, 0x32000012U, 0x32000013U,               /* REGD / RPC arg */
        0xB200000CU, 0xB200000DU, 0xB200000EU,               /* BOOT_SECONDARY, VM_* */
        0xB2000008U, 0xBF00FF00U, 0xB2000010U, 0xB2000011U,
        0xB0000000U, 0x30000000U, 0xB3000000U,               /* Trusted App, other TOS */
        0xF2000000U, 0xF2000009U,                            /* SMC64 forms */
        0xB2010000U, 0xB2FF0009U, 0xBF01FF01U,               /* bits 23:16 set */
    };
    for (u32 i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        load(x, refused[i]);
        TEST_ASSERT(!optee_mediate(x, 0, &port) && fwd_calls == 0U);
        TEST_ASSERT(x[0] == refused[i] && x[1] == 0x1111111111111111ULL);
    }

    /* every Trusted App / Trusted OS ID, fast and yielding, 32 and 64: only
     * the allow-list ever reaches the firmware */
    /* bits 63:32 of x0 are not part of the ID (SMCCC): ignored, not refused */
    load(x, 0xB2000000U);
    x[0] |= 0xFFFFFFFF00000000ULL;
    TEST_ASSERT(optee_mediate(x, 0, &port) && fwd_calls == 1U);

    u32 leaks = 0, passed = 0;
    for (u32 oen = 48; oen < 64U; oen++)
        for (u32 top = 0; top < 4U; top++)
            for (u32 fn = 0; fn < 0x10000U; fn++) {
                u32 fid = (top << 30) | (oen << 24) | fn;

                load(x, fid);
                bool ok = optee_mediate(x, 0, &port);
                /* the two std calls carry a junk address / thread: answered here */
                if (ok != allowed(fid) ||
                    (fwd_calls != 0U) != (ok && fid != 0xB2000007U &&
                                          fid != 0x32000004U && fid != 0x32000003U))
                    leaks++;
                passed += ok ? 1U : 0U;
            }
    TEST_ASSERT(leaks == 0U);
    TEST_ASSERT(passed == 11U);

    printf("optee mediator %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

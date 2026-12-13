/* SPDX-License-Identifier: BSD-3-Clause */
#include "optee_med.h"
#include <spinlock.h>

/*
 * OP-TEE call filter between a guest and EL3, by function ID (OP-TEE
 * core/arch/arm/include/sm/optee_smc.h; allow-list as Xen's
 * arch/arm/tee/optee.c). OP-TEE takes physical addresses, so a guest's
 * address must never reach it as given. Calls that carry no memory get
 * through with their argument registers cleared (GET_THREAD_COUNT's answer
 * capped at the calls a VM may have in flight here). CALL_WITH_ARG is copied
 * into a shadow page of the hypervisor's, each guest address in it turned
 * into the PA of the VM's own RAM; OP-TEE only ever sees the shadow, so
 * the guest cannot change what was checked. OP-TEE's RPCs go to the guest
 * the same way: the page it asks for RPC arguments is a shadow of the
 * guest's page, copied out before and back after each RPC_CMD. Every other
 * ID -- the other memory-carrying calls, the hypervisor-only VM_CREATED /
 * VM_DESTROYED and BOOT_SECONDARY, other Trusted OSes and Trusted Apps,
 * SMC64 forms -- is refused.
 */
#define OPTEE_FAST(n)             (0xB2000000U | (n))
#define OPTEE_CALLS_UID           0xBF00FF01U
#define OPTEE_CALLS_REVISION      0xBF00FF03U
#define OPTEE_GET_OS_UUID         OPTEE_FAST(0U)
#define OPTEE_GET_OS_REVISION     OPTEE_FAST(1U)
#define OPTEE_GET_SHM_CONFIG      OPTEE_FAST(7U)
#define OPTEE_EXCHANGE_CAPS       OPTEE_FAST(9U)
#define OPTEE_DISABLE_SHM_CACHE   OPTEE_FAST(10U)
#define OPTEE_ENABLE_SHM_CACHE    OPTEE_FAST(11U)
#define OPTEE_VM_CREATED          OPTEE_FAST(13U)
#define OPTEE_VM_DESTROYED        OPTEE_FAST(14U)
#define OPTEE_GET_THREAD_COUNT    OPTEE_FAST(15U)
#define OPTEE_RETURN_FROM_RPC     0x32000003U
#define OPTEE_CALL_WITH_ARG       0x32000004U

#define OPTEE_RETURN_ETHREAD_LIMIT 0x1U
#define OPTEE_RETURN_ERESUME      0x3U
#define OPTEE_RETURN_EBADADDR     0x4U
#define OPTEE_UNKNOWN_FUNCTION    0xFFFFFFFFU
#define OPTEE_RPC_PREFIX          0xFFFF0000U
#define OPTEE_RPC_ALLOC           0xFFFF0000U
#define OPTEE_RPC_FREE            0xFFFF0002U
#define OPTEE_RPC_FOREIGN_INTR    0xFFFF0004U
#define OPTEE_RPC_CMD             0xFFFF0005U
#define OPTEE_RPC_CMD_SHM_ALLOC   6U
#define TEE_ERROR_OUT_OF_MEMORY   0xFFFF000CU

/* struct optee_msg_arg (OP-TEE core/include/optee_msg.h): a 32-byte header,
 * num_params at byte 28, then 32-byte params { attr, a, b, c }; a temporary
 * memref (TMEM) is { attr, buf_ptr, size, shm_ref }. */
#define MSG_PAGE                  4096U
#define MSG_HDR                   32U
#define MSG_PARAM                 32U
#define MSG_MAX_PARAMS            ((MSG_PAGE - MSG_HDR) / MSG_PARAM)
#define MSG_ATTR_TYPE             0xFFULL
#define MSG_ATTR_META             (1ULL << 8)
#define MSG_ATTR_NONCONTIG        (1ULL << 9)
#define MSG_ATTR_CACHE            (7ULL << 16)
#define MSG_TYPE_VALUE_OUTPUT     0x2ULL
#define MSG_TYPE_VALUE_INOUT      0x3ULL
#define MSG_TYPE_RMEM_INPUT       0x5ULL
#define MSG_TYPE_TMEM_INPUT       0x9ULL
#define MSG_TYPE_TMEM_OUTPUT      0xAULL
#define MSG_TYPE_TMEM_INOUT       0xBULL
/* a NONCONTIG page list: 511 page addresses, then the next list page's */
#define MSG_LIST_PAGES            (MSG_PAGE / 8U - 1U)

struct msg_param {
    u64 attr, a, b, c;
};

/* An in-flight CALL_WITH_ARG and its shadow: the argument page and its
 * OPTEE_LIST_PAGES page-list pages. More calls than OP-TEE has threads could only wait, and a
 * guest told ETHREAD_LIMIT waits the same way.
 * shortcut: one NONCONTIG param each, of at most OPTEE_LIST_PAGES chained
 * list pages (about 8 MB), and the same for an SHM_ALLOC buffer (a TA over
 * that fails to load); raise OPTEE_LIST_PAGES when a larger buffer is
 * needed. */
enum { CALL_FREE, CALL_RUNNING, CALL_SUSPENDED };

struct optee_call {
    u32 state;
    u32 vm_id;
    u32 thread;          /* OP-TEE's thread, while SUSPENDED */
    u32 rpc;             /* the RPC the guest is answering, while SUSPENDED */
    u64 rpc_a;           /* its a1:a2: a size, or a cookie */
    u32 arg_len;
    u32 list_param;      /* 1 + index of the NONCONTIG param, 0 if none */
    u64 arg_ipa;
    u64 guest_buf_ptr;   /* that param's buf_ptr as the guest gave it */
};

/* Every table is per VM: OP-TEE built for virtualization runs its threads
 * per guest partition (each has its own .data/.bss, threads[] and their
 * cached RPC argument pages included), so one VM never waits on another's
 * calls, and a slot or shadow page never passes from one VM to another. */
#ifndef CONFIG_NR_VMS
#define CONFIG_NR_VMS 1
#endif
#define OPTEE_VMS ((u32)CONFIG_NR_VMS)

static struct optee_call calls[OPTEE_VMS][OPTEE_CALLS];
/* Each call's shadow pages -- its argument, then its page lists -- and
 * below each RPC argument page: taken at
 * the VM's first std call, so none without OP-TEE's clients; kept for good,
 * and wiped when the VM goes (optee_vm_destroyed). Their addresses are
 * what OP-TEE reads. */
#define CALL_SHADOWS (1U + OPTEE_LIST_PAGES)
static u8 *shadow[OPTEE_VMS][OPTEE_CALLS][CALL_SHADOWS];
static struct spinlock calls_lock = SPINLOCK_INIT;

/* The pages OP-TEE took for RPC arguments (RPC_ALLOC), each the shadow of
 * a guest page and named by the guest's cookie. A thread keeps its page
 * until RPC_FREE or DISABLE_SHM_CACHE, so one per OP-TEE thread. */
struct rpc_arg {
    bool used;
    u64 cookie;
    u64 ipa;
};

static struct rpc_arg rpc_args[OPTEE_VMS][OPTEE_CALLS];
static u8 *rpc_shadow[OPTEE_VMS][OPTEE_CALLS];
static bool shadows_ready[OPTEE_VMS];
/* VMs OP-TEE has as clients (VM_CREATED answered OK), until VM_DESTROYED */
static bool clients[OPTEE_VMS];

static bool take(u8 **pg, const struct optee_port *p)
{
    if (*pg == NULL)
        *pg = (u8 *)p->page();
    return *pg != NULL;
}

/* vm_id's shadow pages, taken once; a short pool leaves the rest for the
 * next call to take. Lock order: calls_lock, then the pool's (s2_op_lock). */
static bool shadows_take(u32 vm_id, const struct optee_port *p)
{
    bool ok = true;

    spin_lock(&calls_lock);
    for (u32 i = 0; i < OPTEE_CALLS && !shadows_ready[vm_id] && ok; i++) {
        for (u32 k = 0; k < CALL_SHADOWS && ok; k++)
            ok = take(&shadow[vm_id][i][k], p);
        ok = ok && take(&rpc_shadow[vm_id][i], p);
    }
    if (ok)
        shadows_ready[vm_id] = true;
    spin_unlock(&calls_lock);
    return ok;
}

/* OP-TEE's client IDs: 0 is the hypervisor (HYP_CLNT_ID), so a VM is its
 * id + 1 (Xen's precedent). A guest never chooses its own. */
#define OPTEE_HYP_CLIENT          0U
#define OPTEE_CLIENT(vm_id)       ((u16)((vm_id) + 1U))

#define OPTEE_NSEC_CAP_UNIPROCESSOR   (1ULL << 0)
#define OPTEE_SEC_CAP_RESERVED_SHM    (1ULL << 0)
#define OPTEE_SEC_CAP_UNREGISTERED    (1ULL << 1)
#define OPTEE_SEC_CAP_DYNAMIC_SHM     (1ULL << 2)
#define OPTEE_SEC_CAP_MEMREF_NULL     (1ULL << 4)
/* What a guest may see: no reserved (physical) SHM, known bits only. */
#define OPTEE_SEC_CAPS_GUEST (OPTEE_SEC_CAP_UNREGISTERED | \
                              OPTEE_SEC_CAP_DYNAMIC_SHM | \
                              OPTEE_SEC_CAP_MEMREF_NULL)

/* Forward with x1..x7 cleared but `keep_x1`: none of these calls reads
 * them, so nothing the guest leaves there reaches the firmware; the
 * conduit writes w7's Client ID. */
static void forward(u64 *x, u32 vm_id, optee_fwd_fn fwd, bool keep_x1)
{
    for (u32 i = keep_x1 ? 2U : 1U; i < 8U; i++) {
        x[i] = 0;
    }
    fwd(x, OPTEE_CLIENT(vm_id));
}

/* vm_id's FREE call made RUNNING (want == CALL_FREE), or its call
 * SUSPENDED on OP-TEE thread `thread` made RUNNING again; NULL if none. */
static struct optee_call *call_take(u32 want, u32 vm_id, u32 thread)
{
    struct optee_call *c = NULL;

    spin_lock(&calls_lock);
    for (u32 i = 0; i < OPTEE_CALLS && c == NULL; i++) {
        if (calls[vm_id][i].state == want &&
            (want == CALL_FREE || calls[vm_id][i].thread == thread))
            c = &calls[vm_id][i];
    }
    if (c != NULL) {
        c->state = CALL_RUNNING;
        c->vm_id = vm_id;
    }
    spin_unlock(&calls_lock);
    return c;
}

static void call_set(struct optee_call *c, u32 state)
{
    spin_lock(&calls_lock);
    c->state = state;
    spin_unlock(&calls_lock);
}

static u64 pair(u64 hi, u64 lo)
{
    return ((u64)(u32)hi << 32) | (u32)lo;
}

/* vm_id's RPC argument page named `cookie`: its index, or OPTEE_CALLS.
 * Under calls_lock. */
static u32 rpc_index(u32 vm_id, u64 cookie)
{
    u32 i;

    for (i = 0; i < OPTEE_CALLS; i++) {
        if (rpc_args[vm_id][i].used && rpc_args[vm_id][i].cookie == cookie)
            break;
    }
    return i;
}

static u32 rpc_find(u32 vm_id, u64 cookie)
{
    u32 i;

    spin_lock(&calls_lock);
    i = rpc_index(vm_id, cookie);
    spin_unlock(&calls_lock);
    return i;
}

/* A free page for vm_id's `cookie`, unless 0 (no page to OP-TEE) or in use. */
static u32 rpc_add(u32 vm_id, u64 cookie, u64 ipa)
{
    u32 i = OPTEE_CALLS;

    spin_lock(&calls_lock);
    if (cookie != 0U && rpc_index(vm_id, cookie) == OPTEE_CALLS) {
        for (i = 0; i < OPTEE_CALLS && rpc_args[vm_id][i].used; i++) {
        }
        if (i < OPTEE_CALLS)
            rpc_args[vm_id][i] = (struct rpc_arg){ true, cookie, ipa };
    }
    spin_unlock(&calls_lock);
    return i;
}

static void rpc_drop(u32 vm_id, u64 cookie)
{
    u32 i;

    spin_lock(&calls_lock);
    i = rpc_index(vm_id, cookie);
    if (i < OPTEE_CALLS)
        rpc_args[vm_id][i].used = false;
    spin_unlock(&calls_lock);
}

/* The NONCONTIG list of param q -- a chain of list pages, each naming 511
 * pages and then the next list page -- turned into a chain of PAs in
 * `lists` (OPTEE_LIST_PAGES pages). */
static bool xlate_list(struct optee_call *c, struct msg_param *q, u8 *const *lists,
                       const struct optee_port *p)
{
    const u64 off = q->a & (MSG_PAGE - 1U);
    u64 ipa = q->a - off;
    u64 pages;

    if (q->b == 0U || q->b > (u64)OPTEE_LIST_PAGES * MSG_LIST_PAGES * MSG_PAGE)
        return false;
    pages = (off + q->b + MSG_PAGE - 1U) / MSG_PAGE;
    if (pages > (u64)OPTEE_LIST_PAGES * MSG_LIST_PAGES)
        return false;
    for (u32 l = 0; pages != 0U; l++) {
        u64 *const list = (u64 *)lists[l];
        const u64 n = pages < MSG_LIST_PAGES ? pages : MSG_LIST_PAGES;

        if (p->copy(c->vm_id, ipa, list, (u32)n * 8U, false) != 0)
            return false;
        for (u64 i = 0; i < n; i++) {
            if ((list[i] & (MSG_PAGE - 1U)) != 0U ||
                p->ram_pa(c->vm_id, list[i], &list[i]) != 0)
                return false;
        }
        pages -= n;
        list[MSG_LIST_PAGES] = 0;                   /* no next list page */
        if (pages != 0U) {                          /* the guest's next one */
            if (p->copy(c->vm_id, ipa + MSG_LIST_PAGES * 8U, &ipa, 8U, false) != 0 ||
                (ipa & (MSG_PAGE - 1U)) != 0U)
                return false;
            list[MSG_LIST_PAGES] = (u64)(uintptr_t)lists[l + 1U];
        }
    }
    q->a = (u64)(uintptr_t)lists[0] | off;
    return true;
}

/* The guest's argument at c->arg_ipa into sh[0], its addresses translated
 * (sh[1..] its chained page lists); false leaves nothing to forward. */
static bool xlate_arg(struct optee_call *c, u8 *const *sh, const struct optee_port *p)
{
    const u32 off = (u32)(c->arg_ipa & (MSG_PAGE - 1U));
    u32 n;

    if (off + MSG_HDR > MSG_PAGE || p->copy(c->vm_id, c->arg_ipa, sh[0], MSG_HDR, false) != 0)
        return false;
    n = ((u32 *)sh[0])[7];
    if (n > MSG_MAX_PARAMS || off + MSG_HDR + n * MSG_PARAM > MSG_PAGE)
        return false;
    c->arg_len = MSG_HDR + n * MSG_PARAM;
    if (p->copy(c->vm_id, c->arg_ipa, sh[0], c->arg_len, false) != 0)
        return false;
    ((u32 *)sh[0])[7] = n;      /* the count checked above, whatever the guest wrote since */
    c->list_param = 0;
    for (u32 i = 0; i < n; i++) {
        struct msg_param *q = (struct msg_param *)(sh[0] + MSG_HDR + i * MSG_PARAM);
        const u64 type = q->attr & MSG_ATTR_TYPE;
        const bool tmem = type >= MSG_TYPE_TMEM_INPUT && type <= MSG_TYPE_TMEM_INOUT;

        if ((q->attr & ~(MSG_ATTR_TYPE | MSG_ATTR_META | MSG_ATTR_NONCONTIG |
                         MSG_ATTR_CACHE)) != 0U ||
            type == 4U || type == 8U || type > MSG_TYPE_TMEM_INOUT)
            return false;                           /* unknown bits or type */
        if ((q->attr & MSG_ATTR_NONCONTIG) == 0U) {
            if (tmem && q->a != 0U)                 /* only a NULL memref */
                return false;
            continue;
        }
        c->guest_buf_ptr = q->a;
        if (!tmem || c->list_param != 0U || !xlate_list(c, q, sh + 1, p))
            return false;
        c->list_param = i + 1U;
    }
    return true;
}

/* RPC_CMD out: OP-TEE's argument in page i, as it wrote it, to the guest's
 * page. A TMEM's buf_ptr would be a PA: OP-TEE gives none to a guest that
 * has no reserved SHM, so one there is not passed on. */
static bool rpc_out(u32 vm_id, u32 i, const struct optee_port *p)
{
    u8 *a = rpc_shadow[vm_id][i];
    const u32 n = ((const u32 *)a)[7];

    if (n > MSG_MAX_PARAMS)
        return false;
    for (u32 k = 0; k < n; k++) {
        const struct msg_param *q = (const struct msg_param *)(a + MSG_HDR + k * MSG_PARAM);
        const u64 type = q->attr & MSG_ATTR_TYPE;

        if (type >= MSG_TYPE_TMEM_INPUT && type <= MSG_TYPE_TMEM_INOUT && q->a != 0U)
            return false;
    }
    return p->copy(vm_id, rpc_args[vm_id][i].ipa, a, MSG_HDR + n * MSG_PARAM, true) == 0;
}

/* SHM_ALLOC's answer g, the guest's buffer, into q as OP-TEE takes it: a
 * page list translated into c's list pages (OP-TEE copies it before it
 * returns; it copied the call's own at entry), or one page. */
static bool shm_alloc(struct optee_call *c, struct msg_param *q, struct msg_param *g,
                      const struct optee_port *p)
{
    if (g->attr == (MSG_TYPE_TMEM_OUTPUT | MSG_ATTR_NONCONTIG)) {
        if (!xlate_list(c, g, shadow[c->vm_id][c - calls[c->vm_id]] + 1, p))
            return false;
    } else if (g->attr != MSG_TYPE_TMEM_OUTPUT || (g->a & (MSG_PAGE - 1U)) != 0U ||
               g->b > MSG_PAGE || p->ram_pa(c->vm_id, g->a, &g->a) != 0) {
        return false;
    }
    *q = *g;
    return true;
}

/* RPC_CMD back: from the guest's page only its answer -- ret, ret_origin,
 * the outputs of the params OP-TEE typed; SHM_ALLOC's buffer translated.
 * OP-TEE's count, types and buffers stay. ret is written last: until then
 * it is OP-TEE's preset TEE_ERROR_GENERIC, so a failed copy fails the RPC. */
static void rpc_in(struct optee_call *c, const struct optee_port *p)
{
    const u32 i = rpc_find(c->vm_id, c->rpc_a);
    u32 *h;
    u32 gh[8];
    u32 n;

    if (i == OPTEE_CALLS)
        return;                         /* not reached: only OP-TEE frees */
    h = (u32 *)rpc_shadow[c->vm_id][i];
    n = h[7] <= MSG_MAX_PARAMS ? h[7] : 0U;
    if (p->copy(c->vm_id, rpc_args[c->vm_id][i].ipa, gh, MSG_HDR, false) != 0)
        return;
    for (u32 k = 0; k < n; k++) {
        struct msg_param *q = (struct msg_param *)(rpc_shadow[c->vm_id][i] + MSG_HDR + k * MSG_PARAM);
        const u64 type = q->attr & MSG_ATTR_TYPE;
        struct msg_param g;

        if (p->copy(c->vm_id, rpc_args[c->vm_id][i].ipa + MSG_HDR + k * MSG_PARAM, &g, MSG_PARAM,
                    false) != 0)
            return;
        if (h[0] == OPTEE_RPC_CMD_SHM_ALLOC && k == 0U) {
            if (gh[5] == 0U && !shm_alloc(c, q, &g, p)) {
                h[5] = TEE_ERROR_OUT_OF_MEMORY;
                return;
            }
        } else if (type == MSG_TYPE_VALUE_OUTPUT || type == MSG_TYPE_VALUE_INOUT) {
            q->a = g.a;
            q->b = g.b;
            q->c = g.c;
        } else if (type >= MSG_TYPE_RMEM_INPUT && type <= MSG_TYPE_TMEM_INOUT) {
            q->b = g.b;                 /* size; RMEM's and TMEM's alike */
        }
    }
    h[5] = gh[5];
    h[6] = gh[6];
}

/* RPC_ALLOC back: the guest's page (x1:x2) for its cookie (x4:x5) becomes
 * a shadow page; refused, OP-TEE gets PA 1 and cookie 0. */
static void rpc_alloc_done(struct optee_call *c, const u64 *x, u64 *y,
                           const struct optee_port *p)
{
    const u64 ipa = pair(x[1], x[2]);
    const u64 cookie = pair(x[4], x[5]);
    u64 pa;
    u32 i;

    y[2] = 1;                           /* see run() */
    if ((ipa & (MSG_PAGE - 1U)) != 0U || p->ram_pa(c->vm_id, ipa, &pa) != 0)
        return;
    i = rpc_add(c->vm_id, cookie, ipa);
    if (i == OPTEE_CALLS)
        return;
    y[1] = (u64)(uintptr_t)rpc_shadow[c->vm_id][i] >> 32;
    y[2] = (u64)(uintptr_t)rpc_shadow[c->vm_id][i] & 0xFFFFFFFFULL;
    y[4] = cookie >> 32;
    y[5] = cookie & 0xFFFFFFFFULL;
}

/* Forward y (a std call of c's) until OP-TEE finishes it or hands the
 * guest an RPC; y[0..3] is then the guest's answer. The RPCs answered here
 * (unknown, an allocation over a page, a command not passed on) fail, and
 * OP-TEE, trusted, ends the call on them. */
static void run(u64 *y, struct optee_call *c, const struct optee_port *p)
{
    u8 *const *sh = shadow[c->vm_id][c - calls[c->vm_id]];

    for (;;) {
        u32 r;

        p->fwd(y, OPTEE_CLIENT(c->vm_id));
        r = (u32)y[0];
        if (r != OPTEE_UNKNOWN_FUNCTION && (r & OPTEE_RPC_PREFIX) == OPTEE_RPC_PREFIX) {
            const u64 thread = y[3];
            const u64 a = pair(y[1], y[2]);
            u32 i = OPTEE_CALLS;

            if (r == OPTEE_RPC_CMD) {
                i = rpc_find(c->vm_id, a);
                if (i < OPTEE_CALLS && !rpc_out(c->vm_id, i, p))
                    i = OPTEE_CALLS;
            }
            if (r == OPTEE_RPC_FOREIGN_INTR || r == OPTEE_RPC_FREE || i < OPTEE_CALLS ||
                (r == OPTEE_RPC_ALLOC && y[1] <= MSG_PAGE)) {
                if (r == OPTEE_RPC_FREE)
                    rpc_drop(c->vm_id, a);  /* OP-TEE is done with it */
                c->thread = (u32)thread;
                c->rpc = r;
                c->rpc_a = r == OPTEE_RPC_ALLOC ? y[1] : a;
                call_set(c, CALL_SUSPENDED);
                return;                     /* the guest answers and resumes */
            }
            /* An allocation fails with PA 1 -- unaligned, so OP-TEE refuses
             * it before mapping anything, where PA 0 would be mapped if it
             * is NS DRAM. */
            for (u32 i = 1; i < 8U; i++)
                y[i] = 0;
            y[0] = OPTEE_RETURN_FROM_RPC;
            y[2] = (r == OPTEE_RPC_ALLOC) ? 1U : 0U;
            y[3] = thread;
            continue;
        }
        if (r == OPTEE_RETURN_OK) {
            if (c->list_param != 0U)                /* the guest's address back */
                ((struct msg_param *)(sh[0] + MSG_HDR))[c->list_param - 1U].a =
                    c->guest_buf_ptr;
            /* the page was RAM at entry; if the guest unmapped it since,
             * only its own output is lost */
            (void)p->copy(c->vm_id, c->arg_ipa, sh[0], c->arg_len, true);
        }
        y[1] = 0;
        y[2] = 0;
        y[3] = 0;
        call_set(c, CALL_FREE);
        return;
    }
}

/* CALL_WITH_ARG (x1:x2 the argument's IPA) or RETURN_FROM_RPC (x3 the
 * thread): a call of the guest's own, run to its next answer. */
static void std_call(u64 *x, u32 vm_id, const struct optee_port *p)
{
    u64 y[8] = { 0 };
    struct optee_call *c;

    if (!shadows_take(vm_id, p)) {
        x[0] = OPTEE_RETURN_ENOTAVAIL;
        x[1] = 0;
        x[2] = 0;
        x[3] = 0;
        return;
    }
    if ((u32)x[0] == OPTEE_RETURN_FROM_RPC) {
        c = call_take(CALL_SUSPENDED, vm_id, (u32)x[3]);
        if (c == NULL) {
            x[0] = OPTEE_RETURN_ERESUME;
            return;
        }
        y[0] = OPTEE_RETURN_FROM_RPC;  /* a3, and the guest's answer as checked */
        y[3] = c->thread;
        if (c->rpc == OPTEE_RPC_ALLOC)
            rpc_alloc_done(c, x, y, p);
        else if (c->rpc == OPTEE_RPC_CMD)
            rpc_in(c, p);
    } else {
        c = call_take(CALL_FREE, vm_id, 0);
        if (c == NULL) {
            x[0] = OPTEE_RETURN_ETHREAD_LIMIT;      /* the guest retries */
            return;
        }
        c->arg_ipa = ((u64)(u32)x[1] << 32) | (u32)x[2];
        if (!xlate_arg(c, shadow[vm_id][c - calls[vm_id]], p)) {
            call_set(c, CALL_FREE);
            x[0] = OPTEE_RETURN_EBADADDR;
            x[1] = 0;
            x[2] = 0;
            x[3] = 0;
            return;
        }
        y[0] = OPTEE_CALL_WITH_ARG;
        y[1] = (u64)(uintptr_t)shadow[vm_id][c - calls[vm_id]][0] >> 32;
        y[2] = (u64)(uintptr_t)shadow[vm_id][c - calls[vm_id]][0] & 0xFFFFFFFFULL;
    }
    run(y, c, p);
    for (u32 i = 0; i < 4U; i++)
        x[i] = y[i];
}

/* OP-TEE does not check for a client twice: a second VM_CREATED would
 * build a second partition and leak the first, so a client is told once. */
u32 optee_vm_created(u32 vm_id, optee_fwd_fn fwd)
{
    u64 x[8] = { OPTEE_VM_CREATED, OPTEE_CLIENT(vm_id) };

    if (vm_id >= OPTEE_VMS)
        return OPTEE_RETURN_ENOTAVAIL;
    /* Unlocked read: create and destroy of one VM run under its vm_lc_lock. */
    if (clients[vm_id])
        return OPTEE_RETURN_OK;
    fwd(x, OPTEE_HYP_CLIENT);
    if ((u32)x[0] == OPTEE_RETURN_OK) {
        spin_lock(&calls_lock);
        clients[vm_id] = true;
        spin_unlock(&calls_lock);
    }
    return (u32)x[0];
}

/* OP-TEE frees the client's partition -- its threads, suspended ones too,
 * and its sessions -- so its calls and RPC pages here go with it, and the
 * shadows are wiped before another VM with this id takes them. The VM is
 * not running (ADR-0037): no call of its is in flight. */
void optee_vm_destroyed(u32 vm_id, optee_fwd_fn fwd)
{
    u64 x[8] = { OPTEE_VM_DESTROYED, OPTEE_CLIENT(vm_id) };

    if (vm_id >= OPTEE_VMS || !clients[vm_id])
        return;
    fwd(x, OPTEE_HYP_CLIENT);
    spin_lock(&calls_lock);
    clients[vm_id] = false;
    for (u32 i = 0; i < OPTEE_CALLS; i++) {
        calls[vm_id][i].state = CALL_FREE;
        rpc_args[vm_id][i].used = false;
        for (u32 k = 0; k <= CALL_SHADOWS; k++) {
            u8 *const pg = k < CALL_SHADOWS ? shadow[vm_id][i][k] : rpc_shadow[vm_id][i];

            for (u32 b = 0; pg != NULL && b < MSG_PAGE; b++)
                pg[b] = 0;
        }
    }
    spin_unlock(&calls_lock);
}

bool optee_mediate(u64 *x, u32 vm_id, const struct optee_port *port)
{
    const optee_fwd_fn fwd = port->fwd;

    if (vm_id >= OPTEE_VMS)
        return false;
    switch ((u32)x[0]) {
    case OPTEE_CALL_WITH_ARG:
    case OPTEE_RETURN_FROM_RPC:
        std_call(x, vm_id, port);
        return true;
    case OPTEE_CALLS_UID:
    case OPTEE_CALLS_REVISION:
    case OPTEE_GET_OS_UUID:
    case OPTEE_GET_OS_REVISION:
    case OPTEE_ENABLE_SHM_CACHE:
        forward(x, vm_id, fwd, false);
        return true;
    case OPTEE_DISABLE_SHM_CACHE:
        forward(x, vm_id, fwd, false);
        if ((u32)x[0] == OPTEE_RETURN_OK)
            rpc_drop(vm_id, pair(x[1], x[2]));  /* a thread let its page go */
        return true;
    case OPTEE_GET_THREAD_COUNT:
        /* no more than the calls a VM may have in flight here: Linux keeps
         * one of them for its system calls (optee_cq_init) */
        forward(x, vm_id, fwd, false);
        if ((u32)x[0] == OPTEE_RETURN_OK && x[1] > OPTEE_CALLS)
            x[1] = OPTEE_CALLS;
        return true;
    case OPTEE_GET_SHM_CONFIG:
        /* the reserved SHM is a physical range no VM has mapped */
        x[0] = OPTEE_RETURN_ENOTAVAIL;
        return true;
    case OPTEE_EXCHANGE_CAPS:
        x[1] &= OPTEE_NSEC_CAP_UNIPROCESSOR;
        forward(x, vm_id, fwd, true);
        if ((u32)x[0] == OPTEE_RETURN_OK) {
            x[1] &= OPTEE_SEC_CAPS_GUEST;
            /* without dynamic SHM a VM could only share reserved SHM */
            if ((x[1] & OPTEE_SEC_CAP_DYNAMIC_SHM) == 0U)
                x[0] = OPTEE_RETURN_ENOTAVAIL;
        }
        return true;
    default:
        return false;
    }
}

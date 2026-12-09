/* SPDX-License-Identifier: BSD-3-Clause */
#include "optee_med.h"
#include <spinlock.h>

/*
 * OP-TEE call filter between a guest and EL3, by function ID (OP-TEE
 * core/arch/arm/include/sm/optee_smc.h; allow-list as Xen's
 * arch/arm/tee/optee.c). OP-TEE takes physical addresses, so a guest's
 * address must never reach it as given. Calls that carry no memory get
 * through with their argument registers cleared. CALL_WITH_ARG is copied
 * into a shadow page of the hypervisor's, each guest address in it turned
 * into the PA of the VM's own RAM; OP-TEE only ever sees the shadow, so
 * the guest cannot change what was checked. Every other ID -- the other
 * memory-carrying calls, the hypervisor-only VM_CREATED / VM_DESTROYED and
 * BOOT_SECONDARY, other Trusted OSes and Trusted Apps, SMC64 forms -- is
 * refused.
 * shortcut: OP-TEE's RPC memory requests are answered "no memory" here, so
 * only pseudo and embedded TAs work, none loaded from the REE file system;
 * translating RPC_ALLOC / RPC_CMD is the next slice.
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
#define OPTEE_RETURN_FROM_RPC     0x32000003U
#define OPTEE_CALL_WITH_ARG       0x32000004U

#define OPTEE_RETURN_ETHREAD_LIMIT 0x1U
#define OPTEE_RETURN_ERESUME      0x3U
#define OPTEE_RETURN_EBADADDR     0x4U
#define OPTEE_UNKNOWN_FUNCTION    0xFFFFFFFFU
#define OPTEE_RPC_PREFIX          0xFFFF0000U
#define OPTEE_RPC_FOREIGN_INTR    0xFFFF0004U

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
#define MSG_TYPE_TMEM_INPUT       0x9ULL
#define MSG_TYPE_TMEM_INOUT       0xBULL
/* a NONCONTIG page list: 511 page addresses, then the next list page's */
#define MSG_LIST_PAGES            (MSG_PAGE / 8U - 1U)

struct msg_param {
    u64 attr, a, b, c;
};

/* An in-flight CALL_WITH_ARG and its shadow: the argument page and one
 * page list. More calls than OP-TEE has threads could only wait, and a
 * guest told ETHREAD_LIMIT waits the same way.
 * shortcut: OPTEE_CALLS shadows in the image (it must end below the Service
 * VM's RAM), one NONCONTIG param each, of at most 511 pages (2 MB); take the
 * pages from a pool when OP-TEE runs more threads, chain list pages when a
 * larger buffer is registered. */
enum { CALL_FREE, CALL_RUNNING, CALL_SUSPENDED };

struct optee_call {
    u32 state;
    u32 vm_id;
    u32 thread;          /* OP-TEE's thread, while SUSPENDED */
    u32 arg_len;
    u32 list_param;      /* 1 + index of the NONCONTIG param, 0 if none */
    u64 arg_ipa;
    u64 guest_buf_ptr;   /* that param's buf_ptr as the guest gave it */
};

static struct optee_call calls[OPTEE_CALLS];
/* EL2 maps its image 1:1, so these pages' addresses are what OP-TEE reads. */
static u8 shadow[OPTEE_CALLS][2][MSG_PAGE] __attribute__((aligned(MSG_PAGE)));
static struct spinlock calls_lock = SPINLOCK_INIT;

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

/* A FREE call made RUNNING for vm_id (want == CALL_FREE), or vm_id's call
 * SUSPENDED on OP-TEE thread `thread` made RUNNING again; NULL if none. */
static struct optee_call *call_take(u32 want, u32 vm_id, u32 thread)
{
    struct optee_call *c = NULL;

    spin_lock(&calls_lock);
    for (u32 i = 0; i < OPTEE_CALLS && c == NULL; i++) {
        if (calls[i].state == want &&
            (want == CALL_FREE || (calls[i].vm_id == vm_id && calls[i].thread == thread)))
            c = &calls[i];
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

/* The NONCONTIG list of param q, turned into PAs in `list`. */
static bool xlate_list(struct optee_call *c, struct msg_param *q, u64 *list,
                       const struct optee_port *p)
{
    const u64 off = q->a & (MSG_PAGE - 1U);
    u64 pages;

    if (q->b == 0U || q->b > (u64)MSG_LIST_PAGES * MSG_PAGE)
        return false;
    pages = (off + q->b + MSG_PAGE - 1U) / MSG_PAGE;
    if (pages > MSG_LIST_PAGES ||
        p->copy(c->vm_id, q->a - off, list, (u32)pages * 8U, false) != 0)
        return false;
    for (u64 i = 0; i < pages; i++) {
        if ((list[i] & (MSG_PAGE - 1U)) != 0U ||
            p->ram_pa(c->vm_id, list[i], &list[i]) != 0)
            return false;
    }
    list[MSG_LIST_PAGES] = 0;                       /* no next list page */
    c->guest_buf_ptr = q->a;
    q->a = (u64)(uintptr_t)list | off;
    return true;
}

/* The guest's argument at c->arg_ipa into sh[0], its addresses translated
 * (sh[1] the page list); false leaves nothing to forward. */
static bool xlate_arg(struct optee_call *c, u8 (*sh)[MSG_PAGE], const struct optee_port *p)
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
        if (!tmem || c->list_param != 0U || !xlate_list(c, q, (u64 *)sh[1], p))
            return false;
        c->list_param = i + 1U;
    }
    return true;
}

/* Forward y (a std call of c's) until OP-TEE finishes it or hands the
 * guest an interrupt; y[0..3] is then the guest's answer.
 * shortcut: the RPCs answered here are not counted -- OP-TEE, trusted,
 * ends them (a failed allocation, a free); bound the loop once RPC memory
 * is translated and the guest takes part. */
static void run(u64 *y, struct optee_call *c, const struct optee_port *p)
{
    u8 (*sh)[MSG_PAGE] = shadow[c - calls];

    for (;;) {
        u32 r;

        p->fwd(y, OPTEE_CLIENT(c->vm_id));
        r = (u32)y[0];
        if (r != OPTEE_UNKNOWN_FUNCTION && (r & OPTEE_RPC_PREFIX) == OPTEE_RPC_PREFIX) {
            const u64 thread = y[3];

            if (r == OPTEE_RPC_FOREIGN_INTR) {      /* the guest resumes it */
                c->thread = (u32)thread;
                call_set(c, CALL_SUSPENDED);
                return;
            }
            /* No RPC memory (see top): the rest resume, an allocation with
             * PA 1 -- unaligned, so OP-TEE refuses it before mapping
             * anything, where PA 0 would be mapped if it is NS DRAM. */
            for (u32 i = 1; i < 8U; i++)
                y[i] = 0;
            y[0] = OPTEE_RETURN_FROM_RPC;
            y[2] = (r == OPTEE_RPC_PREFIX) ? 1U : 0U;   /* RPC_ALLOC */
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

    if ((u32)x[0] == OPTEE_RETURN_FROM_RPC) {
        c = call_take(CALL_SUSPENDED, vm_id, (u32)x[3]);
        if (c == NULL) {
            x[0] = OPTEE_RETURN_ERESUME;
            return;
        }
        y[0] = OPTEE_RETURN_FROM_RPC;  /* OP-TEE reads only a3 after an interrupt */
        y[3] = c->thread;
    } else {
        c = call_take(CALL_FREE, vm_id, 0);
        if (c == NULL) {
            x[0] = OPTEE_RETURN_ETHREAD_LIMIT;      /* the guest retries */
            return;
        }
        c->arg_ipa = ((u64)(u32)x[1] << 32) | (u32)x[2];
        if (!xlate_arg(c, shadow[c - calls], p)) {
            call_set(c, CALL_FREE);
            x[0] = OPTEE_RETURN_EBADADDR;
            x[1] = 0;
            x[2] = 0;
            x[3] = 0;
            return;
        }
        y[0] = OPTEE_CALL_WITH_ARG;
        y[1] = (u64)(uintptr_t)shadow[c - calls][0] >> 32;
        y[2] = (u64)(uintptr_t)shadow[c - calls][0] & 0xFFFFFFFFULL;
    }
    run(y, c, p);
    for (u32 i = 0; i < 4U; i++)
        x[i] = y[i];
}

u32 optee_vm_created(u32 vm_id, optee_fwd_fn fwd)
{
    u64 x[8] = { OPTEE_VM_CREATED, OPTEE_CLIENT(vm_id) };

    fwd(x, OPTEE_HYP_CLIENT);
    return (u32)x[0];
}

bool optee_mediate(u64 *x, u32 vm_id, const struct optee_port *port)
{
    const optee_fwd_fn fwd = port->fwd;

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
    case OPTEE_DISABLE_SHM_CACHE:
        forward(x, vm_id, fwd, false);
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

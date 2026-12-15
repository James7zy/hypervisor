/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "tee": the Service VM's OP-TEE calls through the mediator
 * (optee_med.c). Memory-free calls are forwarded: plain QEMU's firmware has
 * no Trusted OS and answers NOT_SUPPORTED, so there "forwarded" shows as
 * the absence of a refusal line (tee-forbid.txt); under TF-A + OP-TEE the
 * answer is OP-TEE's, which is ENOTAVAIL unless the hypervisor registered
 * this VM (VM_CREATED) -- so ENOTAVAIL fails both. GET_SHM_CONFIG is answered
 * by the hypervisor; the hypervisor-only VM_CREATED and a Trusted App call
 * are refused before EL3.
 * CALL_WITH_ARG goes through a shadow (optee_med.c): an argument outside
 * this VM's RAM, across a page, or listing a page that is not RAM gets
 * EBADADDR without reaching EL3 -- so does a page list naming the
 * hypervisor's own image (PA 0x40080000, just below this identity-mapped
 * VM's RAM) or the first page past this VM's RAM, an argument or a page
 * list naming this VM's io_req page (mapped read-write write-back, but not
 * its RAM), and a chain longer than the mediator's 4 list pages -- and
 * resuming a thread that is not ours
 * ERESUME. A whole session -- register 2 pages, open the device-enumeration
 * pseudo TA, invoke it on the registered memory, close, unregister -- must
 * succeed under OP-TEE; plain QEMU answers its first call NOT_SUPPORTED.
 * Then, under OP-TEE only, this VM is OP-TEE's supplicant: opening a TA
 * that does not exist, OP-TEE allocates its RPC page here, looks in secure
 * storage (none), asks for the TA (LOAD_TA), takes a buffer of ours
 * (SHM_ALLOC), gets an empty "TA", frees both and fails the open. Each
 * request must name our pages by our cookies.
 */
#include "../svm_lib.h"

#define OPTEE_GET_OS_UUID     0xB2000000UL
#define OPTEE_GET_SHM_CONFIG  0xB2000007UL
#define OPTEE_EXCHANGE_CAPS   0xB2000009UL
#define OPTEE_VM_CREATED      0xB200000DUL
#define OPTEE_GET_THREAD_COUNT 0xB200000FUL
#define OPTEE_CALL_WITH_ARG   0x32000004UL
#define TRUSTED_APP_FN        0xB0000000UL
#define OPTEE_ENOTAVAIL       7UL
#define OPTEE_OK              0UL
#define OPTEE_OS_UUID_0       0x486178e0UL   /* OPTEE_MSG_OS_OPTEE_UUID_0 */
#define NOT_SUPPORTED         (~0UL)
#define OPTEE_RETURN_FROM_RPC 0x32000003UL
#define OPTEE_RPC_ALLOC       0xFFFF0000UL
#define OPTEE_RPC_FREE        0xFFFF0002UL
#define OPTEE_RPC_FOREIGN_INTR 0xFFFF0004UL
#define OPTEE_RPC_CMD         0xFFFF0005UL
#define OPTEE_ERESUME         3UL
#define OPTEE_EBADADDR        4UL
#define UART_PA               0x09000000UL
#define HV_IMAGE_PA           0x40080000UL   /* the hypervisor, below our RAM (linker.lds ASSERT) */
#define RAM_END               0x40400000UL   /* BOARD_SVM_MEM_BASE + _SIZE */
/* board.h BOARD_IO_REQ_IPA: a hypervisor page mapped read-write write-back
 * into the Service VM's Stage-2, outside its RAM window */
#define IO_REQ_IPA            0x09100000UL

/* optee_msg.h */
#define MSG_OPEN_SESSION      0U
#define MSG_INVOKE            1U
#define MSG_CLOSE_SESSION     2U
#define MSG_REGISTER_SHM      4U
#define MSG_UNREGISTER_SHM    5U
#define ATTR_VALUE_INPUT      0x1UL
#define ATTR_RMEM_INPUT       0x5UL
#define ATTR_RMEM_OUTPUT      0x6UL
#define ATTR_TMEM_OUTPUT      0xAUL
#define ATTR_META             (1UL << 8)
#define ATTR_NONCONTIG        (1UL << 9)
#define SHM_COOKIE            0x5EEDUL
#define LOGIN_REE_KERNEL      0x80000000UL
#define TEE_ERROR_SHORT_BUFFER 0xFFFF0010U
#define TEE_ERROR_NOT_SUPPORTED 0xFFFF000AU
#define ATTR_TYPE             0xFFUL
#define RPC_LOAD_TA           0U
#define RPC_FS                2U
#define TEE_ERROR_ITEM_NOT_FOUND 0xFFFF0008U
#define RPC_SHM_ALLOC         6U
#define RPC_SHM_FREE          7U
#define RPC_COOKIE            0xA11CUL
#define TA_COOKIE             0x7AUL

static unsigned char arg[4096] __attribute__((aligned(4096)));
static unsigned long list[512] __attribute__((aligned(4096)));
static unsigned char shm[2][4096] __attribute__((aligned(4096)));
static unsigned long r[4];
/* the supplicant's: OP-TEE's RPC page, a TA buffer and its page list */
static unsigned char rpc[4096] __attribute__((aligned(4096)));
static unsigned long ta_list[512] __attribute__((aligned(4096)));
static unsigned char ta[2][4096] __attribute__((aligned(4096)));
static unsigned int seen;               /* 1 << each RPC / command answered */
static unsigned int odd;                /* a request that was not as expected */

static void smc6(unsigned long x0, unsigned long x1, unsigned long x2, unsigned long x3,
                 unsigned long x4, unsigned long x5)
{
    register unsigned long r0 __asm__("x0") = x0;
    register unsigned long r1 __asm__("x1") = x1;
    register unsigned long r2 __asm__("x2") = x2;
    register unsigned long r3 __asm__("x3") = x3;
    register unsigned long r4 __asm__("x4") = x4;
    register unsigned long r5 __asm__("x5") = x5;

    __asm__ volatile("smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5)
                     :: "memory");
    r[0] = r0; r[1] = r1; r[2] = r2; r[3] = r3;
}

static void smc4(unsigned long x0, unsigned long x1, unsigned long x2, unsigned long x3)
{
    smc6(x0, x1, x2, x3, 0, 0);
}

static unsigned long *rq(unsigned int i) { return (unsigned long *)(rpc + 32 + 32 * i); }

/* One RPC_CMD on our RPC page, answered as tee-supplicant would. */
static void supplicant(void)
{
    unsigned int *h = (unsigned int *)rpc;

    h[5] = 0;
    switch (h[0]) {
    case RPC_LOAD_TA:                   /* uuid; a NULL TMEM asks the size */
        seen |= 1U << 8;
        if ((rq(1)[0] & ATTR_TYPE) == ATTR_TMEM_OUTPUT) {
            odd |= rq(1)[1] != 0U;      /* never a PA */
        } else {
            odd |= rq(1)[0] != ATTR_RMEM_OUTPUT || rq(1)[3] != TA_COOKIE ||
                   rq(1)[2] != sizeof(ta);
            seen |= 1U << 9;            /* our buffer, by our cookie */
        }
        rq(1)[2] = sizeof(ta);
        break;
    case RPC_SHM_ALLOC:                 /* type, size, alignment */
        seen |= 1U << 10;
        if (rq(0)[2] > sizeof(ta)) {
            odd |= 1U;
            h[5] = 0xFFFF000CU;
            break;
        }
        ta_list[0] = (unsigned long)ta[0];
        ta_list[1] = (unsigned long)ta[1];
        rq(0)[0] = ATTR_TMEM_OUTPUT | ATTR_NONCONTIG;
        rq(0)[1] = (unsigned long)ta_list;
        rq(0)[3] = TA_COOKIE;
        break;
    case RPC_FS:                        /* secure storage: no files here */
        h[5] = TEE_ERROR_ITEM_NOT_FOUND;
        break;
    case RPC_SHM_FREE:                  /* type, cookie */
        seen |= 1U << 11;
        odd |= rq(0)[2] != TA_COOKIE;
        break;
    default:
        h[5] = TEE_ERROR_NOT_SUPPORTED;
        break;
    }
}

/* CALL_WITH_ARG on the argument at a, its RPCs answered: interrupts
 * resumed, RPC memory ours, commands by supplicant(). */
static unsigned long call(unsigned long a)
{
    smc4(OPTEE_CALL_WITH_ARG, a >> 32, a & 0xFFFFFFFFUL, 0);
    for (;;) {
        const unsigned long t = r[3];
        const unsigned long ck = (r[1] << 32) | (r[2] & 0xFFFFFFFFUL);

        if (r[0] == OPTEE_RPC_FOREIGN_INTR) {
            smc4(OPTEE_RETURN_FROM_RPC, r[1], r[2], t);
        } else if (r[0] == OPTEE_RPC_ALLOC) {
            seen |= 1U << 0;
            odd |= r[1] > sizeof(rpc);
            smc6(OPTEE_RETURN_FROM_RPC, (unsigned long)rpc >> 32,
                 (unsigned long)rpc & 0xFFFFFFFFUL, t, 0, RPC_COOKIE);
        } else if (r[0] == OPTEE_RPC_FREE) {
            seen |= 1U << 2;
            odd |= ck != RPC_COOKIE;
            smc4(OPTEE_RETURN_FROM_RPC, 0, 0, t);
        } else if (r[0] == OPTEE_RPC_CMD) {
            odd |= ck != RPC_COOKIE;
            supplicant();
            smc4(OPTEE_RETURN_FROM_RPC, 0, 0, t);
        } else {
            return r[0];
        }
    }
}

static unsigned int *hdr(void) { return (unsigned int *)arg; }
static unsigned long *param(unsigned int i) { return (unsigned long *)(arg + 32 + 32 * i); }

static void msg(unsigned int cmd, unsigned int session, unsigned int n)
{
    for (unsigned int i = 0; i < 32U + 32U * n; i++)
        arg[i] = 0;
    hdr()[0] = cmd;
    hdr()[2] = session;
    hdr()[5] = 0xFFFFFFFFU;          /* ret, until OP-TEE writes it */
    hdr()[7] = n;
}

static void register_shm(void)
{
    msg(MSG_REGISTER_SHM, 0, 1);
    param(0)[0] = ATTR_TMEM_OUTPUT | ATTR_NONCONTIG;
    param(0)[1] = (unsigned long)list;
    param(0)[2] = sizeof(shm);
    param(0)[3] = SHM_COOKIE;
}

#ifndef TEE_CLIENTS     /* tee_clients.c uses none of these */
/* a buffer over up to 5 chained list pages (the mediator follows 4,
 * 2044 pages), its pages shm[] again */
static unsigned long chain[5][512] __attribute__((aligned(4096)));
#define CHAIN_PAGES           600U
#define CHAIN_MAX             2044U
#define CHAIN_COOKIE          0xC4A1UL

/* REGISTER_SHM of an n-page chained buffer; `next`, unless 0, replaces
 * the first list page's link to the second. */
static unsigned long register_chain(unsigned int n, unsigned long next)
{
    for (unsigned int i = 0; i < n; i++)
        chain[i / 511U][i % 511U] = (unsigned long)shm[i % 2U];
    for (unsigned int k = 0; k < 4U; k++)
        chain[k][511] = (unsigned long)chain[k + 1U];
    if (next != 0UL)
        chain[0][511] = next;
    msg(MSG_REGISTER_SHM, 0, 1);
    param(0)[0] = ATTR_TMEM_OUTPUT | ATTR_NONCONTIG;
    param(0)[1] = (unsigned long)chain[0];
    param(0)[2] = n * 4096UL;
    param(0)[3] = CHAIN_COOKIE;
    return call((unsigned long)arg);
}

/* 1 if OP-TEE took the n-page chained buffer and gave it back. */
static int chained(unsigned int n)
{
    if (register_chain(n, 0UL) != OPTEE_OK || hdr()[5] != 0U ||
        param(0)[1] != (unsigned long)chain[0])         /* our address, not a PA */
        return 0;
    msg(MSG_UNREGISTER_SHM, 0, 1);
    param(0)[0] = ATTR_RMEM_INPUT;
    param(0)[3] = CHAIN_COOKIE;
    return call((unsigned long)arg) == OPTEE_OK && hdr()[5] == 0U;
}
#endif

/* 1 if a whole session worked, 2 if there is no Trusted OS, 0 otherwise. */
static int session(void)
{
    static const unsigned char pta[16] = {          /* device enumeration */
        0x70, 0x11, 0xa6, 0x88, 0xdd, 0xde, 0x40, 0x53,
        0xa5, 0xa9, 0x7b, 0x3c, 0x4d, 0xdf, 0x13, 0xb8,
    };
    unsigned int sid;

    list[0] = (unsigned long)shm[0];
    list[1] = (unsigned long)shm[1];
    register_shm();
    if (call((unsigned long)arg) == NOT_SUPPORTED)
        return 2;
    if (r[0] != OPTEE_OK || hdr()[5] != 0U ||
        param(0)[1] != (unsigned long)list)             /* our address, not a PA */
        return 0;

    msg(MSG_OPEN_SESSION, 0, 2);
    param(0)[0] = ATTR_VALUE_INPUT | ATTR_META;
    for (unsigned int i = 0; i < 16U; i++)
        ((unsigned char *)&param(0)[1])[i] = pta[i];
    param(1)[0] = ATTR_VALUE_INPUT | ATTR_META;
    param(1)[3] = LOGIN_REE_KERNEL;
    if (call((unsigned long)arg) != OPTEE_OK || hdr()[5] != 0U)
        return 0;
    sid = hdr()[2];

    msg(MSG_INVOKE, sid, 1);                    /* func 0: GET_DEVICES */
    param(0)[0] = ATTR_RMEM_OUTPUT;
    param(0)[2] = sizeof(shm[0]);
    param(0)[3] = SHM_COOKIE;
    if (call((unsigned long)arg) != OPTEE_OK ||
        (hdr()[5] != 0U && hdr()[5] != TEE_ERROR_SHORT_BUFFER))
        return 0;

    msg(MSG_CLOSE_SESSION, sid, 0);
    if (call((unsigned long)arg) != OPTEE_OK || hdr()[5] != 0U)
        return 0;

    msg(MSG_UNREGISTER_SHM, 0, 1);
    param(0)[0] = ATTR_RMEM_INPUT;
    param(0)[3] = SHM_COOKIE;
    return call((unsigned long)arg) == OPTEE_OK && hdr()[5] == 0U;
}

/* 1 if OP-TEE asked this VM for a TA that does not exist, through every RPC
 * a TA load takes, and refused the empty one it got. */
static int load_ta(void)
{
    static const unsigned char none[16] = {
        0x5e, 0xed, 0x00, 0x01, 0x00, 0x00, 0x40, 0x00,
        0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    const unsigned int all = (1U << 0) | (1U << 2) | (1U << 8) | (1U << 9) | (1U << 10) |
                             (1U << 11);

    seen = 0;
    odd = 0;
    msg(MSG_OPEN_SESSION, 0, 2);
    param(0)[0] = ATTR_VALUE_INPUT | ATTR_META;
    for (unsigned int i = 0; i < 16U; i++)
        ((unsigned char *)&param(0)[1])[i] = none[i];
    param(1)[0] = ATTR_VALUE_INPUT | ATTR_META;
    param(1)[3] = LOGIN_REE_KERNEL;
    return call((unsigned long)arg) == OPTEE_OK && hdr()[5] != 0U && seen == all && odd == 0U;
}

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "SVM: CHECK FAILED\n");
}

#ifndef TEE_CLIENTS     /* tee_clients.c has its own */
void SVM_ENTRY _start(void)
{
    check(svm_smc(OPTEE_GET_SHM_CONFIG, 0) == OPTEE_ENOTAVAIL,
          "SVM: tee: GET_SHM_CONFIG == ENOTAVAIL\n");
    u64 v = svm_smc(OPTEE_GET_OS_UUID, 0x40000000UL);

    check(v == NOT_SUPPORTED || v == OPTEE_OS_UUID_0,
          "SVM: tee: GET_OS_UUID forwarded\n");
    v = svm_smc(OPTEE_EXCHANGE_CAPS, ~0UL);
    check(v == NOT_SUPPORTED || v == OPTEE_OK,
          "SVM: tee: EXCHANGE_CAPABILITIES forwarded\n");
    smc4(OPTEE_GET_THREAD_COUNT, ~0UL, ~0UL, ~0UL);   /* at most our 2 calls */
    check(r[0] == NOT_SUPPORTED || (r[0] == OPTEE_OK && r[1] >= 1U && r[1] <= 2U),
          "SVM: tee: GET_THREAD_COUNT forwarded\n");
    check(call(UART_PA) == OPTEE_EBADADDR,
          "SVM: tee: CALL_WITH_ARG outside RAM: EBADADDR\n");
    check(call(IO_REQ_IPA) == OPTEE_EBADADDR,
          "SVM: tee: CALL_WITH_ARG on our io_req page: EBADADDR\n");
    msg(MSG_INVOKE, 0, 0);
    for (unsigned int i = 0; i < 32U; i++)
        arg[4064U + i] = arg[i];
    ((unsigned int *)(arg + 4064))[7] = 1;      /* its one param is past the page */
    check(call((unsigned long)arg + 4064UL) == OPTEE_EBADADDR,
          "SVM: tee: CALL_WITH_ARG across a page: EBADADDR\n");
    list[0] = (unsigned long)shm[0];
    list[1] = UART_PA;
    register_shm();
    check(call((unsigned long)arg) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: page list naming a device: EBADADDR\n");
    check(register_chain(CHAIN_PAGES, UART_PA) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: second list page naming a device: EBADADDR\n");
    list[1] = HV_IMAGE_PA;
    register_shm();
    check(call((unsigned long)arg) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: page list naming the hypervisor: EBADADDR\n");
    list[1] = RAM_END;
    register_shm();
    check(call((unsigned long)arg) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: page list naming the page past our RAM: EBADADDR\n");
    list[1] = IO_REQ_IPA;
    register_shm();
    check(call((unsigned long)arg) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: page list naming our io_req page: EBADADDR\n");
    check(register_chain(CHAIN_PAGES, HV_IMAGE_PA) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: second list page in the hypervisor: EBADADDR\n");
    check(register_chain(CHAIN_MAX + 1U, 0UL) == OPTEE_EBADADDR && hdr()[5] == 0xFFFFFFFFU,
          "SVM: tee: a chain past 4 list pages: EBADADDR\n");
    smc4(OPTEE_RETURN_FROM_RPC, 0, 0, 0x1234);
    check(r[0] == OPTEE_ERESUME, "SVM: tee: RETURN_FROM_RPC unknown thread: ERESUME\n");
    {
        const int ses = session();

        check(ses != 0, "SVM: tee: session through the shadow\n");
        if (ses == 1) {     /* only under a real OP-TEE (not in tee.txt) */
            svm_puts("SVM: tee: OP-TEE session opened, invoked, closed\n");
            check(load_ta(), "SVM: tee: OP-TEE asked this VM for a TA, by its RPC memory\n");
            check(chained(CHAIN_PAGES), "SVM: tee: a buffer over two chained list pages registered\n");
            check(chained(CHAIN_MAX), "SVM: tee: a buffer over four full list pages registered\n");
        }
    }
    check(svm_smc(OPTEE_VM_CREATED, 0) == NOT_SUPPORTED,
          "SVM: tee: VM_CREATED refused\n");
    check(svm_smc(TRUSTED_APP_FN, 0) == NOT_SUPPORTED,
          "SVM: tee: Trusted App refused\n");
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
#endif

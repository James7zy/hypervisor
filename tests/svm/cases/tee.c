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
 * EBADADDR without reaching EL3, and resuming a thread that is not ours
 * ERESUME. A whole session -- register 2 pages, open the device-enumeration
 * pseudo TA, invoke it on the registered memory, close, unregister -- must
 * succeed under OP-TEE; plain QEMU answers its first call NOT_SUPPORTED.
 */
#include "../svm_lib.h"

#define OPTEE_GET_OS_UUID     0xB2000000UL
#define OPTEE_GET_SHM_CONFIG  0xB2000007UL
#define OPTEE_EXCHANGE_CAPS   0xB2000009UL
#define OPTEE_VM_CREATED      0xB200000DUL
#define OPTEE_CALL_WITH_ARG   0x32000004UL
#define TRUSTED_APP_FN        0xB0000000UL
#define OPTEE_ENOTAVAIL       7UL
#define OPTEE_OK              0UL
#define OPTEE_OS_UUID_0       0x486178e0UL   /* OPTEE_MSG_OS_OPTEE_UUID_0 */
#define NOT_SUPPORTED         (~0UL)
#define OPTEE_RETURN_FROM_RPC 0x32000003UL
#define OPTEE_RPC_FOREIGN_INTR 0xFFFF0004UL
#define OPTEE_ERESUME         3UL
#define OPTEE_EBADADDR        4UL
#define UART_PA               0x09000000UL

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

static unsigned char arg[4096] __attribute__((aligned(4096)));
static unsigned long list[512] __attribute__((aligned(4096)));
static unsigned char shm[2][4096] __attribute__((aligned(4096)));
static unsigned long r[4];

static void smc4(unsigned long x0, unsigned long x1, unsigned long x2, unsigned long x3)
{
    register unsigned long r0 __asm__("x0") = x0;
    register unsigned long r1 __asm__("x1") = x1;
    register unsigned long r2 __asm__("x2") = x2;
    register unsigned long r3 __asm__("x3") = x3;

    __asm__ volatile("smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
    r[0] = r0; r[1] = r1; r[2] = r2; r[3] = r3;
}

/* CALL_WITH_ARG on the argument at a, resumed past foreign interrupts. */
static unsigned long call(unsigned long a)
{
    smc4(OPTEE_CALL_WITH_ARG, a >> 32, a & 0xFFFFFFFFUL, 0);
    while (r[0] == OPTEE_RPC_FOREIGN_INTR)
        smc4(OPTEE_RETURN_FROM_RPC, r[1], r[2], r[3]);
    return r[0];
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

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "SVM: CHECK FAILED\n");
}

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
    check(call(UART_PA) == OPTEE_EBADADDR,
          "SVM: tee: CALL_WITH_ARG outside RAM: EBADADDR\n");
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
    smc4(OPTEE_RETURN_FROM_RPC, 0, 0, 0x1234);
    check(r[0] == OPTEE_ERESUME, "SVM: tee: RETURN_FROM_RPC unknown thread: ERESUME\n");
    {
        const int ses = session();

        check(ses != 0, "SVM: tee: session through the shadow\n");
        if (ses == 1)       /* only under a real OP-TEE (not in tee.txt) */
            svm_puts("SVM: tee: OP-TEE session opened, invoked, closed\n");
    }
    check(svm_smc(OPTEE_VM_CREATED, 0) == NOT_SUPPORTED,
          "SVM: tee: VM_CREATED refused\n");
    check(svm_smc(TRUSTED_APP_FN, 0) == NOT_SUPPORTED,
          "SVM: tee: Trusted App refused\n");
    svm_done(svm_hvc(PSCI_VERSION, 0));
}

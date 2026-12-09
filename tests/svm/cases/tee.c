/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "tee": the Service VM's OP-TEE calls through the mediator
 * (optee_med.c). Memory-free calls are forwarded: plain QEMU's firmware has
 * no Trusted OS and answers NOT_SUPPORTED, so there "forwarded" shows as
 * the absence of a refusal line (tee-forbid.txt); under TF-A + OP-TEE the
 * answer is OP-TEE's, which is ENOTAVAIL unless the hypervisor registered
 * this VM (VM_CREATED) -- so ENOTAVAIL fails both. GET_SHM_CONFIG is answered
 * by the hypervisor; calls that carry an address, the hypervisor-only
 * VM_CREATED and a Trusted App call are refused before EL3.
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

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "SVM: CHECK FAILED\n");
}

void SVM_ENTRY _start(void)
{
    check(svm_smc(OPTEE_GET_SHM_CONFIG, 0) == OPTEE_ENOTAVAIL,
          "SVM: tee: GET_SHM_CONFIG == ENOTAVAIL\n");
    u64 r = svm_smc(OPTEE_GET_OS_UUID, 0x40000000UL);

    check(r == NOT_SUPPORTED || r == OPTEE_OS_UUID_0,
          "SVM: tee: GET_OS_UUID forwarded\n");
    r = svm_smc(OPTEE_EXCHANGE_CAPS, ~0UL);
    check(r == NOT_SUPPORTED || r == OPTEE_OK,
          "SVM: tee: EXCHANGE_CAPABILITIES forwarded\n");
    /* refused whatever its address argument: none is translated yet */
    check(svm_smc(OPTEE_CALL_WITH_ARG, 0) == NOT_SUPPORTED,
          "SVM: tee: CALL_WITH_ARG refused\n");
    check(svm_smc(OPTEE_VM_CREATED, 0) == NOT_SUPPORTED,
          "SVM: tee: VM_CREATED refused\n");
    check(svm_smc(TRUSTED_APP_FN, 0) == NOT_SUPPORTED,
          "SVM: tee: Trusted App refused\n");
    svm_done(svm_hvc(PSCI_VERSION, 0));
}

/* SPDX-License-Identifier: BSD-3-Clause */
#include "optee_med.h"

/*
 * OP-TEE call filter between a guest and EL3, by function ID (OP-TEE
 * core/arch/arm/include/sm/optee_smc.h; allow-list as Xen's
 * arch/arm/tee/optee.c). OP-TEE takes physical addresses: a forwarded
 * CALL_WITH_ARG or RPC return could point it at any non-secure memory,
 * the hypervisor's included. Only calls that carry no memory get through,
 * with their argument registers cleared. Every other ID -- the calls that
 * carry memory, the hypervisor-only VM_CREATED / VM_DESTROYED and
 * BOOT_SECONDARY, other Trusted OSes and Trusted Apps, SMC64 forms -- is
 * refused.
 * ponytail: no memory-carrying call yet, so a guest cannot open a TEE
 * session; translating CALL_WITH_ARG and its RPCs is the next slice.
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

u32 optee_vm_created(u32 vm_id, optee_fwd_fn fwd)
{
    u64 x[8] = { OPTEE_VM_CREATED, OPTEE_CLIENT(vm_id) };

    fwd(x, OPTEE_HYP_CLIENT);
    return (u32)x[0];
}

bool optee_mediate(u64 *x, u32 vm_id, optee_fwd_fn fwd)
{
    switch ((u32)x[0]) {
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

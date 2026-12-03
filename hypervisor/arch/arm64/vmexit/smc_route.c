/* SPDX-License-Identifier: BSD-3-Clause */
#include "smc_route.h"

/*
 * HV-010: the SMC routing table, by Owning Entity Number (fid bits[29:24],
 * DEN 0028). What the hypervisor itself answers over hvc is answered the
 * same over smc. Only Trusted Application / Trusted OS calls ever reach
 * EL3: PSCI and the rest of Standard Secure (FF-A, TRNG, SDEI) stay local,
 * so a guest can never power a CPU or the system behind the hypervisor's
 * back. SiP and OEM calls are denied: on a vendor's TF-A they reach clocks,
 * DRAM and secure-memory setup (see the spec before widening this).
 */
static const enum smc_route fast_route[64] = {
    [0]  = SMC_LOCAL,   /* Arm Architecture: SMCCC_VERSION, ARCH_FEATURES */
    [4]  = SMC_LOCAL,   /* Standard Secure: PSCI */
    [5]  = SMC_LOCAL,   /* Standard Hypervisor */
    [6]  = SMC_LOCAL,   /* Vendor Hypervisor: the hypercall ABI */
    /* 1 CPU, 2 SiP, 3 OEM, 7-47 reserved: SMC_DENY (0) */
};

enum smc_route smc_route(u32 fid, bool vm_may_forward, bool smc_firmware)
{
    u32 oen = (fid >> 24) & 0x3FU;

    if (oen >= 48U)   /* 48-49 Trusted Apps, 50-63 Trusted OS: fast or yielding */
        return (vm_may_forward && smc_firmware) ? SMC_FORWARD : SMC_DENY;
    if ((fid & (1U << 31)) == 0U)   /* yielding calls are the TEE's alone */
        return SMC_DENY;
    return fast_route[oen];
}

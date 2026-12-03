/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_SMC_ROUTE_H
#define ARM64_SMC_ROUTE_H

#include <types.h>

/* Where a guest's trapped smc goes (HV-010). */
enum smc_route {
    SMC_DENY = 0,  /* answer SMCCC_NOT_SUPPORTED */
    SMC_LOCAL,     /* the hvc conduit's handler: SMCCC, PSCI, hypercalls */
    SMC_FORWARD,   /* re-issue from EL2 to the firmware (x0-x7 only) */
};

/* Route by SMCCC function ID (ARM DEN 0028). vm_may_forward: the caller is
 * allowed to reach the TEE; smc_firmware: an smc from EL2 reaches firmware
 * (BOARD_SMC_FIRMWARE). Asm-free (host-tested). */
enum smc_route smc_route(u32 fid, bool vm_may_forward, bool smc_firmware);

#endif

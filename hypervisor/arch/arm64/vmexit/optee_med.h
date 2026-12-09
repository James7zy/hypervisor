/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_OPTEE_MED_H
#define ARM64_OPTEE_MED_H

#include <types.h>

/* Re-issue x[0..7] to the firmware with w7[15:0] = client (the SMCCC
 * Client ID; 0 is the hypervisor); the answer comes back in x[0..3]. */
typedef void (*optee_fwd_fn)(u64 *x, u16 client);

#define OPTEE_RETURN_OK           0x0U
#define OPTEE_RETURN_ENOTAVAIL    0x7U

/* The EL2 conduit (vmexit.c). */
void smc_forward(u64 *x, u16 client);

/* A Trusted OS call that smc_route() would forward (x = the guest's x0-x7).
 * Returns true with the guest's answer in x[0..3] -- forwarded through fwd
 * or answered here; false if the call is refused and must not reach EL3.
 * Asm-free (host-tested). */
bool optee_mediate(u64 *x, u32 vm_id, optee_fwd_fn fwd);

/* Tell the Trusted OS that vm_id is a new client (OP-TEE VM_CREATED, issued
 * as the hypervisor). Returns its x0: OK when registered; an OP-TEE built
 * without virtualization, or no Trusted OS, answers it as unknown. */
u32 optee_vm_created(u32 vm_id, optee_fwd_fn fwd);

#endif

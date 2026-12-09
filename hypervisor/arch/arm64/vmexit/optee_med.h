/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_OPTEE_MED_H
#define ARM64_OPTEE_MED_H

#include <types.h>

/* Re-issue x[0..7] to the firmware for client vm_id; the answer comes back
 * in x[0..3]. */
typedef void (*optee_fwd_fn)(u64 *x, u32 vm_id);

/* A Trusted OS call that smc_route() would forward (x = the guest's x0-x7).
 * Returns true with the guest's answer in x[0..3] -- forwarded through fwd
 * or answered here; false if the call is refused and must not reach EL3.
 * Asm-free (host-tested). */
bool optee_mediate(u64 *x, u32 vm_id, optee_fwd_fn fwd);

#endif

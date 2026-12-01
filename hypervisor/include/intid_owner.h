/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_INTID_OWNER_H
#define HV_INTID_OWNER_H

#include <types.h>

/* XL-004: one table is the authority for who owns each physical INTID. The
 * board config fills the initial EL2 claims at boot; PTDEV (ptdev.c) is the
 * only runtime claimer and releaser, serialized by its ptdev_lock (the table
 * has no lock of its own). Arch-neutral: no registers, host-testable. */

#define INTID_OWNER_MAX 1024U

#define INTID_OWNER_UNASSIGNED 0U
#define INTID_OWNER_HYP        1U
#define INTID_OWNER_SERVICE    2U
#define INTID_OWNER_USER_VM    3U

void intid_owner_reset(void);
/* Boot-time claim; -1 on a bad INTID or an already-claimed one. */
int  intid_owner_claim(u32 intid, u8 owner, u8 vmid);
/* HV-019/common: free a claim; -1 unless `intid` is held by exactly
 * (owner, vmid). */
int  intid_owner_release(u32 intid, u8 owner, u8 vmid);
/* Query word: bits[1:0] owner, bits[15:8] vmid; ~0ULL when out of range. */
u64  intid_owner_query(u32 intid);

#endif /* HV_INTID_OWNER_H */

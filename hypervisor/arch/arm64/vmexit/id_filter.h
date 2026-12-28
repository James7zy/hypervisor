/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_ID_FILTER_H
#define ARM64_ID_FILTER_H

#include <types.h>

/* A TID3-trapped ID register (Op0=3, Op1=0, CRn=0) as (CRm << 4) | Op2. */
#define ID_ENC(crm, op2) (((crm) << 4) | (op2))

/* what a guest reads where the CPU has v: only the fields listed in
 * id_filter.c, the rest 0. pmu: its VM has the PMU passed through, and sees
 * its version. Asm-free (host-tested). */
u64 id_reg_filter(u32 enc, u64 v, bool pmu);

#endif

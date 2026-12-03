/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_ID_FILTER_H
#define ARM64_ID_FILTER_H

#include <types.h>

/* A TID3-trapped ID register (Op0=3, Op1=0, CRn=0) as (CRm << 4) | Op2. */
#define ID_ENC(crm, op2) (((crm) << 4) | (op2))

/* HV-009: the forwarded value with every feature EL2 neither switches nor
 * emulates reported as not implemented. Asm-free (host-tested). */
u64 id_reg_filter(u32 enc, u64 v);

#endif

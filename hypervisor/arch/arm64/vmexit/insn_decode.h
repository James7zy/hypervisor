/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_INSN_DECODE_H
#define HV_INSN_DECODE_H

#include <types.h>

/*
 * HV-024: decode an AArch64 load/store instruction that reported a stage-2
 * Data Abort with ESR_EL2.ISS.ISV=0 (writeback single-register forms and
 * LDP/STP). The fault IPA comes from the abort snapshot and is authoritative;
 * this descriptor only supplies what the ESR syndrome cannot.
 *
 * Pure logic (no arch headers/asm) so the host compiler sees the same source.
 */
struct insn_access {
    bool valid;
    bool is_write;
    bool pair;          /* LDP/STP */
    bool sign_extend;   /* LDPSW / LDRS* */
    bool post_index;    /* writeback after the access; false = pre-index */
    bool writeback;     /* pair offset form is false; single-register always true */
    u8   size;          /* bytes per register access: 1, 2, 4 or 8 */
    u8   reg_size;      /* destination/source register width: 4 (Wt) or 8 (Xt) */
    u8   rt;            /* transfer register 0..31 (31 = zero register) */
    u8   rt2;           /* second transfer register, pair only */
    u8   rn;            /* base register 0..31 (31 = SP) */
    s32  offset;        /* signed byte offset from Rn to the first access */
};

/*
 * Fill *out from the ESR word and the faulting instruction. Returns false for
 * encodings outside the supported set, invalid/reserved encodings, or when the
 * instruction's read/write direction contradicts ESR.WnR.
 */
bool insn_decode(u32 esr, u32 insn, struct insn_access *out);

#endif /* HV_INSN_DECODE_H */

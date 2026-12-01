/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-024: AArch64 load/store decoder for stage-2 Data Aborts with
 * ESR_EL2.ISS.ISV=0. Pure logic: no arch headers, no asm; the host test
 * compiles this same file.
 *
 * Supported: writeback (pre/post-index) single-register loads/stores and
 * LDP/STP/LDPSW on general-purpose registers. The unsigned-offset single
 * forms and register-offset forms report ISV=1 and are the ESR syndrome's
 * job; SIMD/FP, exclusive/atomic, cache maintenance and MTE are out of scope
 * and rejected here so the caller parks instead of guessing.
 */
#include "insn_decode.h"

#define WNR (1U << 6)

/* Load/store pair: bits[29:27]=101, V=0, bit25=0. */
#define PAIR_CLASS_MASK 0x3E000000U
#define PAIR_CLASS_VAL  0x28000000U

/* Single-register immediate: bits[29:27]=111, V=0, bits[25:24]=00. */
#define SINGLE_CLASS_MASK 0x3F000000U
#define SINGLE_CLASS_VAL  0x38000000U

static s32 sign_extend(u32 value, u32 bits)
{
    u32 shift = 32U - bits;

    return (s32)(value << shift) >> shift;
}

static bool decode_pair(u32 insn, struct insn_access *out)
{
    u32 opc = (insn >> 30) & 0x3U;
    u32 idx = (insn >> 23) & 0x3U;
    bool load = ((insn >> 22) & 1U) != 0U;
    u32 scale;

    if (opc == 3U)                  /* SIMD/FP pair */
        return false;
    if (idx == 0U)                  /* LDNP/STNP (non-temporal pair) */
        return false;
    if (opc == 1U && !load)         /* STGP / reserved, not LDPSW */
        return false;

    if (opc == 0U) {
        out->size = 4;
        out->reg_size = 4;
        scale = 4;
    } else if (opc == 1U) {
        out->size = 4;              /* LDPSW: two 32-bit words, sign-extended */
        out->reg_size = 8;          /* destination is Xt */
        scale = 4;                  /* imm7 is scaled by the 32-bit element */
    } else {
        out->size = 8;              /* 64-bit pair */
        out->reg_size = 8;
        scale = 8;
    }
    out->is_write = !load;
    out->pair = true;
    out->sign_extend = opc == 1U;
    out->post_index = idx == 1U;
    out->writeback = idx != 2U;
    out->rt = (u8)(insn & 0x1FU);
    out->rt2 = (u8)((insn >> 10) & 0x1FU);
    out->rn = (u8)((insn >> 5) & 0x1FU);
    out->offset = sign_extend((insn >> 15) & 0x7FU, 7U) * (s32)scale;
    return true;
}

static bool decode_single(u32 insn, struct insn_access *out)
{
    u32 size = (insn >> 30) & 0x3U;
    u32 opc = (insn >> 22) & 0x3U;
    u32 idx = (insn >> 10) & 0x3U;

    if (idx != 1U && idx != 3U)     /* pre/post-index only: ISV=0 forms */
        return false;
    if ((insn & (1U << 21)) != 0)   /* fixed 0 in the immediate pre/post form */
        return false;
    if (opc == 2U && size == 3U)    /* sign-extending load to Xt has no dword */
        return false;
    if (opc == 3U && size >= 2U)    /* sign-extending load to Wt: B/H only */
        return false;

    out->is_write = opc == 0U;
    out->sign_extend = opc == 2U || opc == 3U;
    out->post_index = idx == 1U;
    out->writeback = true;
    out->size = (u8)(1U << size);
    if (opc == 2U)                  /* LDRS* to Xt */
        out->reg_size = 8;
    else if (opc == 3U)             /* LDRS* to Wt */
        out->reg_size = 4;
    else                            /* LDR/STR: Xt only for the doubleword */
        out->reg_size = (size == 3U) ? 8 : 4;
    out->rt = (u8)(insn & 0x1FU);
    out->rn = (u8)((insn >> 5) & 0x1FU);
    out->offset = sign_extend((insn >> 12) & 0x1FFU, 9U);
    return true;
}

bool insn_decode(u32 esr, u32 insn, struct insn_access *out)
{
    bool ok;

    if (out == NULL)
        return false;
    *out = (struct insn_access){ 0 };

    if ((insn & PAIR_CLASS_MASK) == PAIR_CLASS_VAL)
        ok = decode_pair(insn, out);
    else if ((insn & SINGLE_CLASS_MASK) == SINGLE_CLASS_VAL)
        ok = decode_single(insn, out);
    else
        return false;

    if (!ok)
        return false;
    out->valid = true;

    /* WnR is authoritative for a stage-2 Data Abort; refuse contradictions
     * rather than back-fill a write into the wrong register direction. */
    if (((esr & WNR) != 0U) != out->is_write) {
        *out = (struct insn_access){ 0 };
        return false;
    }
    return true;
}

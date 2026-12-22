/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: AArch64 load/store decoding for ISV=0 Data Aborts.
 * Table-driven against the real insn_decode.c; the fault IPA is not part of
 * this contract (the abort snapshot owns it).
 */
#include <insn_decode.h>
#include "host_test.h"

int tests_run;
int tests_failed;

#define WNR (1U << 6)

/* Same field layout as the ARM ARM / Linux v6.12 masks. Macros so the
 * table below stays a constant initializer. */
#define enc_pair(opc, idx, l, imm7, rt2, rn, rt) \
    (((u32)(opc) << 30) | (0x5U << 27) | ((idx) << 23) | ((l) << 22) | \
     (((u32)(imm7) & 0x7fU) << 15) | ((rt2) << 10) | ((rn) << 5) | (rt))

#define enc_single(size, opc, idx, imm9, rn, rt) \
    (((u32)(size) << 30) | (0x7U << 27) | ((opc) << 22) | \
     (((u32)(imm9) & 0x1ffU) << 12) | ((idx) << 10) | ((rn) << 5) | (rt))

static void case_check(const char *name, int cond)
{
    tests_run++;
    if (!cond) {
        tests_failed++;
        printf("FAIL insn_decode: %s\n", name);
    }
}

struct pos {
    const char *name;
    u32 insn;
    bool write;
    bool pair;
    bool sign;
    bool post;
    bool wb;
    u8 size;
    u8 reg_size;
    u8 rt;
    u8 rt2;
    s32 off;
};

static const struct pos positives[] = {
    /* LDP/STP: opc 00=32-bit, 01=LDPSW, 10=64-bit; idx 01=post,10=offset,11=pre.
     * LDPSW's imm7 is scaled by 4 (32-bit elements), not 8. The offset form
     * carries its access offset but has no writeback. */
    { "stp64_offset", enc_pair(2, 2, 0, 1, 1, 2, 0),
      true, true, false, false, false, 8, 8, 0, 1, 8 },
    { "stp32_offset", enc_pair(0, 2, 0, 1, 31, 2, 0),
      true, true, false, false, false, 4, 4, 0, 31, 4 },
    { "ldp64_offset", enc_pair(2, 2, 1, -1, 3, 4, 5),
      false, true, false, false, false, 8, 8, 5, 3, -8 },
    { "ldp64_pre", enc_pair(2, 3, 1, 2, 3, 4, 5),
      false, true, false, false, true, 8, 8, 5, 3, 16 },
    { "stp64_post", enc_pair(2, 1, 0, -1, 1, 2, 0),
      true, true, false, true, true, 8, 8, 0, 1, -8 },
    { "stp32_post", enc_pair(0, 1, 0, -1, 1, 2, 0),
      true, true, false, true, true, 4, 4, 0, 1, -4 },
    { "ldp32_pre", enc_pair(0, 3, 1, 2, 3, 4, 5),
      false, true, false, false, true, 4, 4, 5, 3, 8 },
    { "ldpsw_offset", enc_pair(1, 2, 1, 0, 1, 2, 0),
      false, true, true, false, false, 4, 8, 0, 1, 0 },
    { "ldpsw_pre", enc_pair(1, 3, 1, 1, 1, 2, 0),
      false, true, true, false, true, 4, 8, 0, 1, 4 },
    { "ldpsw_post", enc_pair(1, 1, 1, -1, 1, 2, 0),
      false, true, true, true, true, 4, 8, 0, 1, -4 },
    /* Real assembler words: GAS ldpsw x24,x25,[x26,#252]! and
     * ldpsw x27,x28,[x29],#-256. */
    { "ldpsw_pre_252", 0x69DFE758U,
      false, true, true, false, true, 4, 8, 24, 25, 252 },
    { "ldpsw_post_m256", 0x68E073BBU,
      false, true, true, true, true, 4, 8, 27, 28, -256 },

    /* Single register pre/post-index, GPR: always writeback. */
    { "str64_pre", enc_single(3, 0, 3, -8, 1, 2),
      true, false, false, false, true, 8, 8, 2, 0, -8 },
    { "ldr32_post", enc_single(2, 1, 1, 4, 1, 2),
      false, false, false, true, true, 4, 4, 2, 0, 4 },
    { "strh_pre", enc_single(1, 0, 3, 2, 1, 2),
      true, false, false, false, true, 2, 4, 2, 0, 2 },
    { "ldrb_post", enc_single(0, 1, 1, -1, 1, 2),
      false, false, false, true, true, 1, 4, 2, 0, -1 },
    { "ldrh_pre", enc_single(1, 1, 3, 4, 1, 2),
      false, false, false, false, true, 2, 4, 2, 0, 4 },
    { "ldrx_post", enc_single(3, 1, 1, 8, 1, 2),
      false, false, false, true, true, 8, 8, 2, 0, 8 },
    { "ldrsb_xt_pre", enc_single(0, 2, 3, 1, 1, 2),
      false, false, true, false, true, 1, 8, 2, 0, 1 },
    { "ldrsh_xt_post", enc_single(1, 2, 1, -2, 1, 2),
      false, false, true, true, true, 2, 8, 2, 0, -2 },
    { "ldrsw_xt_pre", enc_single(2, 2, 3, 0, 1, 2),
      false, false, true, false, true, 4, 8, 2, 0, 0 },
    { "ldrsb_wt_pre", enc_single(0, 3, 3, 12, 1, 2),
      false, false, true, false, true, 1, 4, 2, 0, 12 },
    { "ldrsh_wt_post", enc_single(1, 3, 1, -13, 1, 2),
      false, false, true, true, true, 2, 4, 2, 0, -13 },
    { "strb_pre_rt31", enc_single(0, 0, 3, 0, 1, 31),
      true, false, false, false, true, 1, 4, 31, 0, 0 },
    /* Real assembler words: ldrsb w25,[x26,#12]! and ldrsh w27,[x28],#-13. */
    { "ldrsb_wt_real", 0x38C0CF59U,
      false, false, true, false, true, 1, 4, 25, 0, 12 },
    { "ldrsh_wt_real", 0x78DF379BU,
      false, false, true, true, true, 2, 4, 27, 0, -13 },
};

static void test_positives(void)
{
    for (unsigned i = 0; i < sizeof(positives) / sizeof(positives[0]); i++) {
        const struct pos *p = &positives[i];
        struct insn_access a;
        bool ok = insn_decode(p->write ? WNR : 0U, p->insn, &a);

        case_check(p->name, ok);
        if (!ok)
            continue;
        case_check(p->name, a.valid);
        case_check(p->name, a.is_write == p->write);
        case_check(p->name, a.pair == p->pair);
        case_check(p->name, a.sign_extend == p->sign);
        case_check(p->name, a.post_index == p->post);
        case_check(p->name, a.writeback == p->wb);
        case_check(p->name, a.size == p->size);
        case_check(p->name, a.reg_size == p->reg_size);
        case_check(p->name, a.rt == p->rt);
        case_check(p->name, a.rt2 == p->rt2);
        case_check(p->name, a.offset == p->off);
    }
}

static void reject(const char *name, u32 esr, u32 insn)
{
    struct insn_access a;
    case_check(name, !insn_decode(esr, insn, &a));
    case_check(name, !a.valid);
}

static void test_rejects(void)
{
    /* SIMD/FP pair (opc=11), LDNP/STNP (idx=00), STGP (opc=01,L=0). */
    reject("pair_simd_opc", WNR, enc_pair(3, 2, 1, 0, 1, 2, 0));
    reject("pair_v1", WNR, enc_pair(2, 2, 1, 0, 1, 2, 0) | (1U << 26));
    reject("pair_nontemporal", WNR, enc_pair(2, 0, 1, 0, 1, 2, 0));
    reject("pair_stgp", WNR, enc_pair(1, 2, 0, 0, 1, 2, 0));

    /* Single-register reserved encodings. */
    reject("single_ldrsw_dw", WNR, enc_single(3, 2, 3, 0, 1, 2));
    reject("single_wt_size2", WNR, enc_single(2, 3, 3, 0, 1, 2));
    reject("single_wt_size3", WNR, enc_single(3, 3, 3, 0, 1, 2));
    reject("single_idx0", WNR, enc_single(2, 1, 0, 0, 1, 2));
    reject("single_bit21", WNR, enc_single(2, 1, 3, 0, 1, 2) | (1U << 21));

    /* Real assembler words outside the decoder's classes. */
    reject("real_unsigned_offset", WNR, 0xF9400440U);   /* ldr x0,[x2,#8] */
    reject("real_register_offset", WNR, 0xF8646860U);   /* ldr x0,[x3,x4] */
    reject("exclusive", WNR, 0x08000000U);

    /* WnR must agree with the decoded direction. */
    reject("wnr_store_mismatch", 0U, enc_single(2, 0, 3, 0, 1, 2));
    reject("wnr_load_mismatch", WNR, enc_single(2, 1, 1, 0, 1, 2));

    /* NULL output is refused, not dereferenced. */
    case_check("null_out", !insn_decode(0U, positives[0].insn, NULL));
}

static void test_basenames(void)
{
    struct insn_access a;

    /* Rn drives writeback in the MMIO path; pin the extraction for both
     * classes. enc_single(rn=7) / enc_pair(rn=9). */
    case_check("rn_single", insn_decode(WNR, enc_single(2, 0, 1, 4, 7, 3), &a) &&
                            a.rn == 7);
    case_check("rn_pair", insn_decode(WNR, enc_pair(0, 2, 0, 1, 5, 9, 3), &a) &&
                          a.rn == 9);
}

int main(void)
{
    test_positives();
    test_rejects();
    test_basenames();

    printf("insn_decode %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

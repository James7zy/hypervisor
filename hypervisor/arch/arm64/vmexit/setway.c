/* SPDX-License-Identifier: BSD-3-Clause */
#include "setway.h"

#define SCTLR_M (1ULL << 0)
#define SCTLR_C (1ULL << 2)

static bool caches_on(u64 sctlr)
{
    return (sctlr & (SCTLR_M | SCTLR_C)) == (SCTLR_M | SCTLR_C);
}

u32 setway_on_dc(bool tvm)
{
    /* A guest walks every set and way: the first op of the walk cleans the
     * whole VM by VA, the rest change nothing until the caches move. */
    return tvm ? 0U : (SW_FLUSH | SW_TVM_ON);
}

u32 setway_on_sctlr(u64 old, u64 new_val)
{
    u32 r = caches_on(old) != caches_on(new_val) ? SW_FLUSH : 0U;

    return caches_on(new_val) ? (r | SW_TVM_OFF) : r;
}

bool setway_is_dc(u32 op0, u32 op1, u32 crn, u32 crm, u32 op2)
{
    return op0 == 1U && op1 == 0U && crn == 7U && op2 == 2U &&
           (crm == 6U || crm == 10U || crm == 14U);   /* ISW, CSW, CISW */
}

bool setway_is_tvm_reg(u32 op0, u32 op1, u32 enc)
{
    if (op0 != 3U || op1 != 0U)
        return false;
    switch (enc) {
    case TVM_SCTLR: case TVM_TTBR0: case TVM_TTBR1: case TVM_TCR:
    case TVM_AFSR0: case TVM_AFSR1: case TVM_ESR:   case TVM_FAR:
    case TVM_MAIR:  case TVM_AMAIR: case TVM_CONTEXTIDR:
        return true;
    default:
        return false;
    }
}

/* SPDX-License-Identifier: BSD-3-Clause */
#include <arch/setway.h>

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

u32 setway_begin(struct setway_clean *c, u64 pc, u32 act)
{
    if ((c->act & SW_FLUSH) != 0U && c->pc == pc)
        return c->act;                      /* the same instruction, again */
    *c = (struct setway_clean){ .pc = pc, .ipa = 0, .done = 0, .act = act };
    return act;
}

bool setway_advance(struct setway_clean *c, u64 next)
{
    c->ipa = next;
    if (next != 0U)
        return false;
    c->act = 0U;
    return true;
}

/*
 * shortcut: an exception the guest takes to its own EL1 at the held pc (a
 * Stage-1 abort, a breakpoint) and returns from with no exit leaves the
 * clean going on from the cursor, missing lines its handler dirtied behind
 * it; that handler gets no interrupts until its next exit, bounded by the
 * 10 ms tick, but not on a real-time vCPU, which has none. Compare ELR_EL1
 * saved at the hold once a guest that debugs or remaps its own set/way
 * code turns up.
 */
bool setway_void(struct setway_clean *c, u64 pc)
{
    if ((c->act & SW_FLUSH) == 0U || pc == c->pc)
        return false;
    c->act = 0U;
    return true;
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

/* SPDX-License-Identifier: BSD-3-Clause */
#include <arch/vdebug.h>

/* Writable bits; the rest are RES0 or status the guest cannot set. */
#define MDSCR_RW  ((1ULL << 15) | (1ULL << 13) | (1ULL << 12) | 1ULL) /* MDE KDE TDCC SS */
#define BCR_RW    0x00FFE1E7ULL     /* E PMC BAS HMC SSC LBN BT */
#define WCR_RW    0x1F1FFFFFULL     /* E PAC LSC BAS HMC SSC LBN WT MASK */
#define WVR_RW    (~3ULL)           /* [1:0] RES0; not in a BVR: a context ID has them */
#define OSLSR_OSLM 0x8ULL           /* OSLM = 0b10: OS lock implemented */

static u32 cap(u64 dfr0, u32 lsb, u32 max)
{
    u32 n = (u32)((dfr0 >> lsb) & 0xFULL) + 1U;

    return n < max ? n : max;
}

u32 vdebug_brps(u64 dfr0) { return cap(dfr0, DFR0_BRPS_LSB, VDEBUG_BRPS); }
u32 vdebug_wrps(u64 dfr0) { return cap(dfr0, DFR0_WRPS_LSB, VDEBUG_WRPS); }

void vdebug_reset(struct vdebug *d)
{
    __builtin_memset(d, 0, sizeof(*d));
    d->oslk = true;
}

static void rw(u64 *reg, bool wr, u64 *val, u64 mask)
{
    if (wr)
        *reg = *val & mask;
    else
        *val = *reg;
}

bool vdebug_access(struct vdebug *d, u32 crn, u32 crm, u32 op2, bool wr, u64 *val,
                   u64 dfr0)
{
    u64 none = 0;

    if (crn == 0U && op2 >= 4U) {          /* DBG{B,W}{V,C}R<CRm>_EL1 */
        bool bp = op2 < 6U;
        u32 n = bp ? vdebug_brps(dfr0) : vdebug_wrps(dfr0);
        u64 *reg = &none;

        if (crm < n)
            reg = bp ? (op2 == 4U ? &d->bvr[crm] : &d->bcr[crm])
                     : (op2 == 6U ? &d->wvr[crm] : &d->wcr[crm]);
        rw(reg, wr, val, (op2 & 1U) == 0U ? (bp ? ~0ULL : WVR_RW) : (bp ? BCR_RW : WCR_RW));
        return true;
    }
    if (crn == 0U && crm == 2U && op2 == 2U) {          /* MDSCR_EL1 */
        rw(&d->mdscr, wr, val, MDSCR_RW);
        return true;
    }
    if (crn == 1U && op2 == 4U) {
        if (crm == 0U && wr)                            /* OSLAR_EL1 */
            d->oslk = (*val & 1ULL) != 0ULL;
        else if (crm == 1U && !wr)                      /* OSLSR_EL1 */
            *val = OSLSR_OSLM | (d->oslk ? OSLSR_OSLK : 0ULL);
        else if (crm == 3U || crm == 4U) {              /* OSDLR, DBGPRCR: RAZ/WI */
            if (!wr)
                *val = 0;
        } else
            return false;
        return true;
    }
    return false;
}

u64 vdebug_mdscr_hw(const struct vdebug *d)
{
    return d->oslk ? 0ULL : d->mdscr;
}

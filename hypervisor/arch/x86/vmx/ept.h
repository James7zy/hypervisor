/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VMX_EPT_H
#define X86_VMX_EPT_H

/*
 * Intel EPT (HV-046/Intel, ACRN guest/ept.c): the leaf format for
 * svm/npt.c's walker, which builds, edits, splits and rolls back the EPT
 * exactly as it does the NPT. SDM vol. 3C, "EPT Translation Mechanism":
 * R 0, W 1, X 2, memory type 5:3, ignore PAT 6, PS 7.
 */
#include "../svm/npt.h"

#define EPT_W    (1ULL << 1)
#define EPT_X    (1ULL << 2)
#define EPT_UC   (0ULL << 3)
#define EPT_WC   (1ULL << 3)
#define EPT_WB   (6ULL << 3)
#define EPT_IPAT (1ULL << 6)

/* R in every leaf; RAM WB with the guest's PAT, device UC whatever the
 * guest's PAT says (IPAT), WC with the guest's PAT. */
extern const struct npt_fmt ept_fmt;

#endif /* X86_VMX_EPT_H */

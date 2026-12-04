/* SPDX-License-Identifier: BSD-3-Clause */
#include "ept.h"

/* IPAT on UC only: without it the EPT type is combined with the guest's
 * PAT by the MTRR rules (SDM vol. 3C, "Memory Type Used for Translated
 * Guest-Physical Addresses"), and a guest PAT of WC would turn a device's
 * UC into WC -- where on the NPT the host's UC wins. */
const struct npt_fmt ept_fmt = {
    .leaf = 1, .attrs = EPT_W | EPT_X | (7ULL << 3) | EPT_IPAT,
    .w = EPT_W, .x = EPT_X, .nx = 0, .type_mask = (7ULL << 3) | EPT_IPAT,
    .type = { EPT_WB, EPT_UC | EPT_IPAT, EPT_WC },
};

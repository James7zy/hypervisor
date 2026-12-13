/* SPDX-License-Identifier: BSD-3-Clause */
#include "el2_pt.h"

int el2_pt_stack_guard(const struct el2_image *img, u64 va)
{
    u64 off = va - img->stacks;

    if (va < img->stacks || va >= img->end || off % EL2_STACK_SLOT >= EL2_PAGE)
        return -1;
    return (int)(off / EL2_STACK_SLOT);
}

u64 el2_pt_image_page(u64 pa, const struct el2_image *img)
{
    if (pa < img->text || pa >= img->end || el2_pt_stack_guard(img, pa) >= 0)
        return 0;
    if (pa < img->rodata)
        return pa | S1_PAGE | S1_NORMAL | S1_RO;
    if (pa < img->data)
        return pa | S1_PAGE | S1_NORMAL | S1_RO | S1_XN;
    return pa | S1_PAGE | S1_NORMAL | S1_XN;
}

int el2_pt_span(u64 pa, u64 len, u32 *n)
{
    u64 off = pa & (EL2_BLOCK - 1ULL);

    if (len == 0U || len > EL2_WIN_SIZE - off)
        return -1;
    *n = (u32)((off + len + EL2_BLOCK - 1ULL) >> EL2_BLOCK_SHIFT);
    return 0;
}

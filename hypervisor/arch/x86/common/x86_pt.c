/* SPDX-License-Identifier: BSD-3-Clause */
#include "x86_pt.h"

u64 x86_pt_low_page(u64 pa, const struct x86_image *img)
{
    u64 e = (pa & X86_PTE_ADDR) | X86_PTE_P;

    if (pa == img->tramp || (pa >= img->text && pa < img->rodata))
        return e;
    if (pa < img->data)                     /* low memory or rodata */
        return e | X86_PTE_NX;
    return e | X86_PTE_RW | X86_PTE_NX;
}

int x86_pt_span(u64 pa, u64 len, u32 *n)
{
    u64 off = pa & (X86_BLOCK - 1ULL);

    if (len == 0U || len > X86_WIN_SIZE - off)
        return -1;
    *n = (u32)((off + len + X86_BLOCK - 1ULL) >> X86_BLOCK_SHIFT);
    return 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * <pci.h>'s configuration access on arm64, through the board's
 * ECAM (EL2 maps it Device-nGnRE in the board's device region, el2_mmu.c). One
 * single-copy-atomic load or store per access, so no lock: unlike x86's
 * 0xCF8/0xCFC there is no address latch to share.
 */
#include <board.h>
#include <pci.h>

static volatile u8 *cfg(u16 bdf, u32 off)
{
    return (volatile u8 *)(BOARD_PCIE_ECAM + ((uintptr_t)bdf << 12) + off);
}

/* A function whose 4 KB ends past the window reads as empty (all of them
 * on a board with no ECAM). */
static bool absent(u16 bdf)
{
    return (((u64)bdf + 1U) << 12) > BOARD_PCIE_ECAM_SIZE;
}

u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    volatile u8 *a = cfg(bdf, off);

    if (absent(bdf))
        return size == 4U ? ~0U : (1U << (8U * size)) - 1U;
    return size == 1U ? *a : size == 2U ? *(volatile u16 *)a : *(volatile u32 *)a;
}

void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    volatile u8 *a = cfg(bdf, off);

    if (absent(bdf))
        return;
    if (size == 1U)
        *a = (u8)val;
    else if (size == 2U)
        *(volatile u16 *)a = (u16)val;
    else
        *(volatile u32 *)a = val;
}

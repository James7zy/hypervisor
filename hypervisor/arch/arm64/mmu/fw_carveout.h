/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef FW_CARVEOUT_H
#define FW_CARVEOUT_H

#include <board.h>
#include <vm_config.h>

/*
 * [pa, pa + len) touches physical memory the board's firmware keeps for
 * itself (BOARD_FW_CARVEOUT: TF-A, a TEE). No VM's Stage-2 may point there:
 * stage2_build refuses a configuration that would, stage2_region_op a map.
 * len 0 touches nothing; callers have checked pa + len does not wrap.
 */
static inline bool fw_carveout_hit(u64 pa, u64 len)
{
    static const struct vm_dev_window fw[] = BOARD_FW_CARVEOUT;

    for (u32 i = 0; i < sizeof(fw) / sizeof(fw[0]); i++)
        if (len != 0U && fw[i].size != 0U &&
            pa < fw[i].base + fw[i].size && fw[i].base < pa + len)
            return true;
    return false;
}

#endif /* FW_CARVEOUT_H */

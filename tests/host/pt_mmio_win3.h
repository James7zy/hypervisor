/* SPDX-License-Identifier: BSD-3-Clause */
/* Forced in (-include) ahead of every file of pt_mmio_win3_test: a board
 * whose first platform device has three pages, a second one right behind. */
#include <board.h>
#undef BOARD_PT_MMIO_DEVS
#define BOARD_PT_MMIO_DEVS { { 0x09030000UL, 0x3000 }, { 0x09033000UL, 0x1000 } }

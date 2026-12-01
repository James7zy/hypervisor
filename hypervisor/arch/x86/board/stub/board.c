/* SPDX-License-Identifier: BSD-3-Clause */
#include <board.h>
#include <irq_owner.h>
#include <board_info.h>

const char      board_name[]    = "x86_stub";
const uintptr_t board_uart_base = BOARD_UART_BASE;

void board_irq_owners_init(void)
{
    irq_owner_reset();
}

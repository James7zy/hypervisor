/* SPDX-License-Identifier: BSD-3-Clause */
#include <board.h>
#include <intid_owner.h>
#include <board_info.h>

const char      board_name[]    = "qemu_virt";
const uintptr_t board_uart_base = BOARD_UART_BASE;

/* XL-004: this board's initial EL2 INTID claims. Keep equal to what
 * irq_handler.c dispatches by INTID; a new EL2 INTID must appear here. */
void board_intid_owners_init(void)
{
    intid_owner_reset();
    intid_owner_claim(BOARD_KICK_SGI, INTID_OWNER_HYP, 0);
    intid_owner_claim(25U, INTID_OWNER_HYP, 0);            /* vGIC maintenance PPI */
    intid_owner_claim(26U, INTID_OWNER_HYP, 0);            /* CNTHP */
    intid_owner_claim(BOARD_VTIMER_IRQ, INTID_OWNER_HYP, 0);
    intid_owner_claim(BOARD_PL011_IRQ, INTID_OWNER_HYP, 0);
}

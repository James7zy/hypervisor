/* SPDX-License-Identifier: BSD-3-Clause */
#include <board.h>
#include <irq_owner.h>
#include <board_info.h>

const char      board_name[]    = "qemu_virt";
const uintptr_t board_uart_base = BOARD_UART_BASE;

/* XL-004: this board's initial EL2 INTID claims. Keep equal to what
 * irq_handler.c dispatches by INTID; a new EL2 INTID must appear here. */
void board_irq_owners_init(void)
{
    irq_owner_reset();
    irq_owner_claim(BOARD_KICK_SGI, IRQ_OWNER_HYP, 0);
    irq_owner_claim(25U, IRQ_OWNER_HYP, 0);            /* vGIC maintenance PPI */
    irq_owner_claim(26U, IRQ_OWNER_HYP, 0);            /* CNTHP */
    irq_owner_claim(BOARD_VTIMER_IRQ, IRQ_OWNER_HYP, 0);
#ifdef CONFIG_DEBUG_UART
    irq_owner_claim(BOARD_PL011_IRQ, IRQ_OWNER_HYP, 0);   /* release: VM0's */
#endif
}

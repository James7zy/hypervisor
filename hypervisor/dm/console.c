/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Physical console RX arbitration (see console.h).
 *
 * Moved out of the arch's IRQ handler: deciding which consumer owns a typed
 * character is console policy, not interrupt-controller work. The interrupt
 * layer now only recognises the console UART interrupt and calls
 * console_rx_drain() (arm64: the GIC layer and the PL011 SPI).
 */
#include <types.h>
#include <vm.h>
#include <uart.h>
#include <vuart.h>
#include <hv_shell.h>
#include <console.h>

/* Owned here rather than in vuart.c: focus is arbitration state shared by the
 * shell and the vuarts, not part of any one VM's UART model. */
u32 console_focus = 0;

void console_rx_drain(void)
{
    /*
     * Drain everything the physical FIFO holds (DM-011 / H-249). The old
     * per-consumer room check stopped the loop when the focused VM's ring
     * was full, so with focus on a VM that never reads its input (EMPTY,
     * powered off, a test guest) the Ctrl-T behind those bytes could never
     * be read and the console froze. The vuart now drops and counts what it
     * has no room for; the shell's line buffer always has room.
     */
    for (;;) {
        int c = uart_getc();
        if (c < 0) {
            break;
        }

        /*
         * Ctrl-T (HV_SHELL_ESCAPE_KEY) is intercepted here and delivered to
         * NOBODY: it toggles the debug shell (hv_shell.h). This is the right
         * layer for it precisely because both consumers below are downstream
         * of that decision.
         */
        if (c == (int)HV_SHELL_ESCAPE_KEY) {
            if (shell_active) {
                hv_shell_exit();
            } else {
                hv_shell_enter();
            }
            continue;
        }

        /* The vuart buffers the byte and injects a SOFTWARE interrupt into that
         * guest if its virtual interrupt mask is clear (arm64: an SPI into the
         * guest's vGIC when the vuart IMSC is unmasked). */
        if (shell_active) {
            hv_shell_rx((u8)c);
        } else {
            vuart_rx(&vm[console_focus], (u8)c);
        }
    }
}

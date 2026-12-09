/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Synopsys DW-APB UART (8250 compatible), registers 32 bits wide and 4 bytes
 * apart (reg-shift 2), as on RK3588. The boot firmware has set the baud rate
 * from a clock EL2 does not own: uart_init keeps it.
 */
#include <types.h>
#include <uart.h>

#define UART_RBR   0x00U   /* receive buffer (read)           */
#define UART_THR   0x00U   /* transmit holding (write)        */
#define UART_IER   0x04U
#define UART_LSR   0x14U
#define IER_ERBFI  (1U << 0)   /* received data available interrupt */
#define LSR_DR     (1U << 0)   /* data ready                     */
#define LSR_THRE   (1U << 5)   /* transmit holding register empty */

static uintptr_t uart_base_addr;

static inline void mmio_write32(uintptr_t addr, u32 val)
{
    *(volatile u32 *)addr = val;
}

static inline u32 mmio_read32(uintptr_t addr)
{
    return *(volatile u32 *)addr;
}

void uart_init(uintptr_t base)
{
    uart_base_addr = base;
    mmio_write32(base + UART_IER, 0U);
}

static void put_raw(char c)
{
    while ((mmio_read32(uart_base_addr + UART_LSR) & LSR_THRE) == 0U)
        ;
    mmio_write32(uart_base_addr + UART_THR, (u32)(unsigned char)c);
}

/* A real terminal needs CR before LF; QEMU's PL011 console does not. */
void uart_putc(char c)
{
    if (c == '\n')
        put_raw('\r');
    put_raw(c);
}

int uart_getc(void)
{
    if ((mmio_read32(uart_base_addr + UART_LSR) & LSR_DR) == 0U)
        return -1;
    return (int)(mmio_read32(uart_base_addr + UART_RBR) & 0xFFU);
}

void uart_rx_irq_enable(void)
{
    mmio_write32(uart_base_addr + UART_IER, IER_ERBFI);
}

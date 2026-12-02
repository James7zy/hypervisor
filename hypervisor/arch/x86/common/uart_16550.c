/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * 16550 console (XL-018): the uart.h interface over port I/O. Lives under
 * arch/x86 because IN / OUT are x86 instructions (ADR-0015); the base is a
 * port number (COM1 = 0x3F8).
 */
#include <types.h>
#include <uart.h>

#define THR 0           /* transmit holding (write) / receive buffer (read) */
#define IER 1
#define FCR 2
#define LCR 3
#define MCR 4
#define LSR 5
#define DLL 0           /* with LCR.DLAB */
#define DLM 1

#define LSR_DR    0x01U
#define LSR_THRE  0x20U
#define LCR_8N1   0x03U
#define LCR_DLAB  0x80U
#define IER_RDA   0x01U

static u16 port;

static inline void outb(u16 p, u8 v)
{
    __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p));
}

static inline u8 inb(u16 p)
{
    u8 v;

    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}

void uart_init(uintptr_t base)
{
    port = (u16)base;
    outb(port + IER, 0);
    outb(port + LCR, LCR_DLAB);
    outb(port + DLL, 1);                    /* 115200 baud */
    outb(port + DLM, 0);
    outb(port + LCR, LCR_8N1);
    outb(port + FCR, 0x07);                 /* enable and clear FIFOs */
    outb(port + MCR, 0x0B);                 /* DTR | RTS | OUT2 (IRQ line on a PC) */
}

void uart_putc(char c)
{
    while (!(inb(port + LSR) & LSR_THRE))
        ;
    outb(port + THR, (u8)c);
}

int uart_getc(void)
{
    if (!(inb(port + LSR) & LSR_DR))
        return -1;
    return inb(port + THR);
}

void uart_rx_irq_enable(void)
{
    outb(port + IER, IER_RDA);
}

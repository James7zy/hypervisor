/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * 16550 console (XL-018): the uart.h interface over port I/O. Lives under
 * arch/x86 because IN / OUT are x86 instructions (ADR-0015); the base is a
 * port number (COM1 = 0x3F8).
 */
#include <types.h>
#include <uart.h>
#include <cpu.h>
#include <percpu.h>
#include <console.h>
#include <hv_timer.h>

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

/*
 * COM1's interrupt is not routed (ioapic.c routes only level, active-low
 * PCI lines): a timer on
 * this pCPU (0) drains it every 10 ms instead, whether or not the pCPU has
 * a vCPU to run -- a tick-based poll left input waiting while pCPU0 idled.
 * shortcut: a 16-byte FIFO polled at 100 Hz overruns above ~1600 bytes/s
 * on real hardware (a paste at 115200 baud); give ioapic.c an edge,
 * active-high route and a handler of its own for IRQ 4 when that matters.
 */
static struct hv_timer rx_poll;

static u64 rx_poll_next(void)
{
    return cpu_arch_now() + cpu_arch_timer_freq() / 100U;
}

static void rx_poll_fire(struct hv_timer *t)
{
    console_rx_drain();
    hv_timer_add(t, current_vcpu_id(), rx_poll_next());
}

void uart_rx_irq_enable(void)
{
    outb(port + IER, IER_RDA);
    rx_poll = HV_TIMER_INIT(rx_poll_fire);
    if (cpu_arch_timer_freq() != 0U)
        hv_timer_add(&rx_poll, current_vcpu_id(), rx_poll_next());
}

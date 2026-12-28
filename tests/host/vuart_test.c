/* SPDX-License-Identifier: BSD-3-Clause */
/* Built twice: PL011 front end, and with -DCONFIG_VUART_NS16550 the 16550
 * one over the same backend.
 * the vUART's console multiplexing -- input never stalls (a
 * full ring drops and counts), output of a VM without the console's focus
 * comes out in whole "[vmN] " lines, a VM taking the focus gets its part
 * line out first, and create/reset/destroy empty it. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <types.h>
#include <percpu.h>
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <vuart.h>
#include "host_test.h"

int tests_run, tests_failed;

struct vm vm[NR_VMS];
#ifdef CONFIG_VUART_NS16550
#define UART_BASE 0x3F8ULL                  /* COM1 */
#else
#define UART_BASE 0x09000000ULL
#endif
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .vuart_base = UART_BASE, .vuart_irq = 33 },
    [1] = { .vuart_base = UART_BASE, .vuart_irq = 33 },
};
u32 console_focus;
bool shell_active;
struct percpu *x86_this_percpu;
static struct percpu pc;

static char out[4096];          /* everything that reached the "UART" */
static size_t outlen;
static int pulses;
static mmio_handler_t handler;

void console_putc(char c)
{
    out[outlen++] = c;
}

static int drops;               /* console_line_drop calls */
void console_line_drop(void)
{
    drops++;
}

int printk(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(out + outlen, sizeof(out) - outlen, fmt, ap);
    va_end(ap);
    outlen += (size_t)n;
    return n;
}

int virq_claim(struct vm *m, u32 virq, u8 src, bool level)
{
    (void)m; (void)virq; (void)src; (void)level;
    return 0;
}

/* whether the last pulse was made under its VM's irq_lock (vm.h) */
static bool pulse_locked;
int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    (void)virq; (void)src;
    pulse_locked = m->irq_lock.owner != m->irq_lock.next;
    pulses++;
    return 0;
}

static bool vcpus_on = true;
bool vm_any_vcpu_on(const struct vm *v)
{
    (void)v;
    return vcpus_on;
}

#ifdef CONFIG_VUART_NS16550
#define BUS_REGISTER pio_bus_register
#define ACC_SIZE     1
#define REG_RXIE     1                      /* IER */
#define RXIE_ON      0x01                   /* ERBFI */
#define REG_STATUS   5                      /* LSR */
#define RX_EMPTY(v)  (((v) & 0x01) == 0)    /* DR clear */
#else
#define BUS_REGISTER mmio_bus_register
#define ACC_SIZE     4
#define REG_RXIE     0x038                  /* UARTIMSC */
#define RXIE_ON      0x50                   /* RX, RT */
#define REG_STATUS   0x018                  /* UARTFR */
#define RX_EMPTY(v)  (((v) & 0x10) != 0)    /* RXFE */
#endif
static u64 regbase;

int BUS_REGISTER(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)len; (void)ctx;
    handler = h;
    regbase = base;
    return 0;
}

/* A guest access to its vUART, from VM `id`'s vCPU. */
static u64 access(u32 id, u64 off, bool write, u64 data)
{
    struct mmio_access a = { .offset = off, .size = ACC_SIZE, .is_write = write, .data = data };

    pc.cur_vcpu = &vm[id].vcpu[0];
    TEST_ASSERT(handler(&a, NULL) == 0);
    return a.data;
}

static void puts_vm(u32 id, const char *s)
{
    while (*s)
        access(id, 0x000, true, (u8)*s++);          /* UARTDR / THR */
}

static int saw(const char *s)
{
    out[outlen] = '\0';
    return strstr(out, s) != NULL;
}

int main(void)
{
    x86_this_percpu = &pc;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
        vm[i].vcpu[0].owner = &vm[i];
    }
    vuart_bus_init();
    TEST_ASSERT(handler != NULL);

    /* The focus (VM0) goes straight out; VM1 is gathered into lines. */
    outlen = 0;
    puts_vm(0, "ab");
    puts_vm(1, "hel");
    TEST_ASSERT(outlen == 2);                        /* VM1's half line waits */
    TEST_ASSERT(memcmp(out, "ab", 2) == 0);
    puts_vm(1, "lo\r\n");
    TEST_ASSERT(saw("ab[vm1] hello\n"));            /* whole, prefixed, no \r */

    /* A line too long for the buffer is ended early, the rest follows. */
    outlen = 0;
    char longl[140];
    memset(longl, 'x', 130);
    longl[130] = '\0';
    puts_vm(1, longl);
    TEST_ASSERT(outlen == strlen("[vm1] ") + 127 + 1);  /* 127 x's and a \n */
    puts_vm(1, "\n");
    TEST_ASSERT(saw("[vm1] xxx\n"));                 /* the other 3 */

    /* VM1 takes the focus: its part line comes out as is, then raw bytes. */
    outlen = 0;
    puts_vm(1, "pro");
    TEST_ASSERT(outlen == 0);
    console_focus = 1;
    shell_active = true;                             /* vm_console runs in the shell */
    vuart_take_focus(&vm[1]);
    TEST_ASSERT(!shell_active && outlen == 3 && memcmp(out, "pro", 3) == 0);
    puts_vm(1, "mpt");
    puts_vm(0, "bg\n");
    out[outlen] = '\0';
    TEST_ASSERT(strcmp(out, "prompt[vm0] bg\n") == 0);

    /* The shell in front: every VM is in the background. */
    outlen = 0;
    shell_active = true;
    puts_vm(1, "x\n");
    TEST_ASSERT(saw("[vm1] x\n"));
    vuart_take_focus(&vm[1]);

    /* Input: a whole typed line lands in one drain before the guest reads
     * any of it (x86's late 10 ms poll): none of it is lost, in order. */
    access(1, REG_RXIE, true, RXIE_ON);
    pulses = 0;
    for (int i = 0; i < 700; i++)               /* the gates' longest line */
        vuart_rx(&vm[1], (u8)('a' + i % 26));
    TEST_ASSERT(vuart_rx_dropped(&vm[1]) == 0 && pulses == 700);
    int order = 1;

    for (int i = 0; i < 700; i++)
        order &= access(1, 0x000, false, 0) == (u64)('a' + i % 26);
    TEST_ASSERT(order && RX_EMPTY(access(1, REG_STATUS, false, 0)));

    /* 4095 bytes fill the ring; more are dropped and counted, and draw no
     * interrupt; the console is never stopped. */
    pulses = 0;
    for (int i = 0; i < 4140; i++)
        vuart_rx(&vm[1], 'k');
    TEST_ASSERT(vuart_rx_dropped(&vm[1]) == 45 && pulses == 4095);
    TEST_ASSERT(vuart_rx_dropped(&vm[0]) == 0);
    TEST_ASSERT(access(1, 0x000, false, 0) == 'k');  /* the guest reads it */

    /* create / reset / destroy empty it: no input, no mask, no part line;
     * the focused VM's reset also drops the console's kept line (print.c),
     * a background VM's does not, nor any with the shell in front. */
#ifndef CONFIG_VUART_NS16550
    /* nor what the old guest stored in UARTIBRD, FBRD, LCR_H, CR and IFLS */
    for (u64 off = 0x024; off <= 0x034; off += 4U) {
        access(1, off, true, 0xDEAD0000U | off);
        TEST_ASSERT(access(1, off, false, 0) == (0xDEAD0000U | off));
    }
#endif
    puts_vm(0, "half");                              /* VM0 is not the focus */
    drops = 0;
    vuart_reset(&vm[1]);
    TEST_ASSERT(drops == 1);
    vuart_reset(&vm[0]);
    TEST_ASSERT(drops == 1);
    shell_active = true;
    vuart_reset(&vm[1]);
    shell_active = false;
    TEST_ASSERT(drops == 1);
    TEST_ASSERT(RX_EMPTY(access(1, REG_STATUS, false, 0)));
    TEST_ASSERT(access(1, REG_RXIE, false, 0) == 0);
#ifndef CONFIG_VUART_NS16550
    TEST_ASSERT(access(1, 0x03C, false, 0) == 0);    /* UARTRIS */
    TEST_ASSERT(access(1, 0x024, false, 0) == 0 && "UARTIBRD outlives a reset");
    TEST_ASSERT(access(1, 0x028, false, 0) == 0 && "UARTFBRD outlives a reset");
    TEST_ASSERT(access(1, 0x02C, false, 0) == 0 && "UARTLCR_H outlives a reset");
    TEST_ASSERT(access(1, 0x030, false, 0) == 0 && "UARTCR outlives a reset");
    TEST_ASSERT(access(1, 0x034, false, 0) == 0 && "UARTIFLS outlives a reset");
#endif
    pulses = 0;
    vuart_rx(&vm[1], 'z');
    TEST_ASSERT(pulses == 0);                        /* masked again */
    /* Unmasked with a byte waiting (Linux's 8250 console write clears IER
     * and puts it back): the line rises for it, once. */
    access(1, REG_RXIE, true, RXIE_ON);
    TEST_ASSERT(pulses == 1);
    access(1, REG_RXIE, true, RXIE_ON);
    TEST_ASSERT(pulses == 1);                        /* already on */
    TEST_ASSERT(access(1, 0x000, false, 0) == 'z');
    access(1, REG_RXIE, true, 0);
    access(1, REG_RXIE, true, RXIE_ON);
    TEST_ASSERT(pulses == 1);                        /* nothing waiting */
    access(1, REG_RXIE, true, 0);
    outlen = 0;
    console_focus = 0;
    vuart_take_focus(&vm[0]);
    TEST_ASSERT(outlen == 0);                        /* "half" is gone */

#ifdef CONFIG_VUART_NS16550
    /* The 16550 registers, VM0 the focus. */
    TEST_ASSERT(regbase == UART_BASE);
    TEST_ASSERT(access(0, 5, false, 0) == 0x60);     /* LSR: THRE TEMT, no DR */
    access(0, 7, true, 0xA5);
    TEST_ASSERT(access(0, 7, false, 0) == 0xA5);     /* SCR */
    TEST_ASSERT(access(1, 7, false, 0) == 0);        /* per VM */
    access(0, 3, true, 0x83);                        /* LCR: DLAB */
    outlen = 0;
    access(0, 0, true, 0x0C);                        /* DLL, not THR */
    access(0, 1, true, 0x05);                        /* DLM, not IER */
    TEST_ASSERT(outlen == 0);
    TEST_ASSERT(access(0, 0, false, 0) == 0x0C && access(0, 3, false, 0) == 0x83);
    TEST_ASSERT(access(0, 1, false, 0) == 0x05);
    access(0, 3, true, 0x03);
    TEST_ASSERT(access(0, 1, false, 0) == 0);        /* IER untouched by DLM */
    access(0, 1, true, 0xFF);
    TEST_ASSERT(access(0, 1, false, 0) == 0x0F);     /* IER keeps 4 bits (UUE probe) */
    access(0, 1, true, 0x00);
    access(0, 0, true, 'q');
    TEST_ASSERT(outlen == 1 && out[0] == 'q');       /* THR again */
    TEST_ASSERT(access(0, 2, false, 0) == 0x01);     /* IIR: none pending */
    access(0, 2, true, 0x01);                        /* FCR: FIFO on */
    access(0, 1, true, 0x03);                        /* IER: RX, THRE */
    TEST_ASSERT(access(0, 2, false, 0) == 0xC2);     /* THR empty */
    pulses = 0;
    vuart_rx(&vm[0], 'r');
    vuart_rx(&vm[0], 's');
    TEST_ASSERT(pulses == 2);
    TEST_ASSERT(access(0, 2, false, 0) == 0xC4);     /* data first */
    access(0, 1, true, 0x02);                        /* IER: THRE only, still on */
    TEST_ASSERT(access(0, 2, false, 0) == 0xC1);     /* data not reported unasked; THRE read */
    access(0, 1, true, 0x03);
    TEST_ASSERT(access(0, 5, false, 0) == 0x61);     /* DR */
    TEST_ASSERT(access(0, 0, false, 0) == 'r');
    access(0, 2, true, 0x03);                        /* FCR: clear RX */
    /* THR empty is one-shot, as Linux's THRE test probes it: set
     * when ETBEI turns on and after each THR write, cleared by its IIR
     * read; the line pulses only as it sets with ETBEI on. */
    access(0, 1, true, 0x00);
    pulses = 0;
    access(0, 1, true, 0x02);
    TEST_ASSERT(pulses == 1 && access(0, 2, false, 0) == 0xC2);
    TEST_ASSERT(access(0, 2, false, 0) == 0xC1);     /* read: gone */
    access(0, 1, true, 0x02);                        /* already on: no new edge */
    TEST_ASSERT(pulses == 1 && access(0, 2, false, 0) == 0xC1);
    access(0, 1, true, 0x00);
    access(0, 1, true, 0x02);                        /* off and on: again */
    TEST_ASSERT(pulses == 2 && access(0, 2, false, 0) == 0xC2);
    puts_vm(0, "ab");                                /* a burst: one edge */
    TEST_ASSERT(pulses == 3 && access(0, 2, false, 0) == 0xC2);
    access(0, 1, true, 0x00);
    puts_vm(0, "c");                                 /* ETBEI off: latched, no edge */
    TEST_ASSERT(pulses == 3 && access(0, 2, false, 0) == 0xC1);
    /* Received data outranks THR empty in IIR and leaves it latched; a THR
     * write then adds no edge, and the next IIR read reports it (Linux's
     * interrupt loop reads IIR until none is left). */
    access(0, 1, true, 0x03);                        /* RX and ETBEI on: edge, latched */
    vuart_rx(&vm[0], 'z');
    TEST_ASSERT(pulses == 5 && access(0, 2, false, 0) == 0xC4);
    puts_vm(0, "d");
    TEST_ASSERT(pulses == 5 && access(0, 0, false, 0) == 'z');
    TEST_ASSERT(access(0, 2, false, 0) == 0xC2 && access(0, 2, false, 0) == 0xC1);
    access(0, 1, true, 0x03);
    TEST_ASSERT(access(0, 5, false, 0) == 0x60);
    TEST_ASSERT(access(0, 6, false, 0) == 0xB0);     /* MSR */
    access(0, 4, true, 0xFF);
    TEST_ASSERT(access(0, 4, false, 0) == 0x1F);     /* MCR */
    access(0, 2, true, 0xFF);                        /* FCR: also clears RX */
    access(0, 3, true, 0x83);
    vuart_reset(&vm[0]);
    TEST_ASSERT(access(0, 7, false, 0) == 0 && access(0, 1, false, 0) == 0);
    TEST_ASSERT(access(0, 3, false, 0) == 0 && access(0, 4, false, 0) == 0);
    TEST_ASSERT(access(0, 2, false, 0) == 0x01);     /* FIFO off, nothing pending */
    TEST_ASSERT(access(0, 0, false, 0) == 0);        /* DLAB off: RBR, empty */
#endif

    /* Input while the VM is torn down (vm.h, irq_shut: a reset or destroy
     * on another pCPU, before vuart_reset masks it) pulses nothing: the
     * pending state it would set outlives that teardown, into the next
     * guest. Otherwise the pulse is made under irq_lock, which is what
     * lets the teardown wait one out. */
    vuart_reset(&vm[1]);
    access(1, REG_RXIE, true, RXIE_ON);
    pulses = 0;
    vuart_rx(&vm[1], 'q');
    TEST_ASSERT(pulses == 1 && pulse_locked);
    (void)access(1, 0x000, false, 0);               /* read it: FIFO empty */
    vm[1].irq_shut = true;
    vuart_rx(&vm[1], 'w');
    TEST_ASSERT(pulses == 1);
    vm[1].irq_shut = false;
    vcpus_on = false;               /* reset since, not started yet */
    vuart_rx(&vm[1], 'e');
    TEST_ASSERT(pulses == 1);
    vcpus_on = true;
    vuart_reset(&vm[1]);

    printf("vuart %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

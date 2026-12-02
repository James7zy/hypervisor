/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-011: the PL011 vUART's console multiplexing -- input never stalls (a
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
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .vuart_base = 0x09000000ULL, .vuart_irq = 33 },
    [1] = { .vuart_base = 0x09000000ULL, .vuart_irq = 33 },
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

int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    (void)m; (void)virq; (void)src;
    pulses++;
    return 0;
}

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)base; (void)len; (void)ctx;
    handler = h;
    return 0;
}

/* A guest access to its PL011, from VM `id`'s vCPU. */
static u64 access(u32 id, u64 off, bool write, u64 data)
{
    struct mmio_access a = { .offset = off, .size = 4, .is_write = write, .data = data };

    pc.cur_vcpu = &vm[id].vcpu[0];
    TEST_ASSERT(handler(&a, NULL) == 0);
    return a.data;
}

static void puts_vm(u32 id, const char *s)
{
    while (*s)
        access(id, 0x000, true, (u8)*s++);          /* UARTDR */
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

    /* Input: 255 bytes fill the ring; more are dropped and counted, and
     * draw no interrupt; the console is never stopped. */
    access(1, 0x038, true, 0x50);                    /* UARTIMSC: RX, RT */
    pulses = 0;
    for (int i = 0; i < 300; i++)
        vuart_rx(&vm[1], 'k');
    TEST_ASSERT(vuart_rx_dropped(&vm[1]) == 45 && pulses == 255);
    TEST_ASSERT(vuart_rx_dropped(&vm[0]) == 0);
    TEST_ASSERT(access(1, 0x000, false, 0) == 'k');  /* the guest reads it */

    /* create / reset / destroy empty it: no input, no mask, no part line. */
    puts_vm(0, "half");                              /* VM0 is not the focus */
    vuart_reset(&vm[1]);
    vuart_reset(&vm[0]);
    TEST_ASSERT(access(1, 0x018, false, 0) & 0x10);  /* UARTFR: RXFE */
    TEST_ASSERT(access(1, 0x038, false, 0) == 0 && access(1, 0x03C, false, 0) == 0);
    pulses = 0;
    vuart_rx(&vm[1], 'z');
    TEST_ASSERT(pulses == 0);                        /* masked again */
    outlen = 0;
    console_focus = 0;
    vuart_take_focus(&vm[0]);
    TEST_ASSERT(outlen == 0);                        /* "half" is gone */

    printf("vuart %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

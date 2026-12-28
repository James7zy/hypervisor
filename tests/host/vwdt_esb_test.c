/* SPDX-License-Identifier: BSD-3-Clause */
/* the i6300ESB front end of the virtual watchdog -- its
 * configuration header and registers, the 0x80/0x86 unlock, the lock bit,
 * the two preloads counted as two stages, the stage-1 interrupt, the reset
 * and the timeout flag across it -- on a faked hv_timer and clock (the
 * SP805 harness, vwdt_test.c). */
#include <stdarg.h>
#include <stdio.h>
#include <types.h>
#include <percpu.h>
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <virq.h>
#include <hv_timer.h>
#include <vwdt.h>
#include "host_test.h"

int tests_run, tests_failed;

#define BAR   0xFEBFF000ULL
#define GSI   20U
#define FREQ  1000000000ULL                 /* cpu_arch_now() counts per second: ns */
#define KHZ   983040ULL                     /* ns a tick, 1 kHz scale: 2^15 * 30 ns */
#define MHZ   960ULL                        /* 1 MHz scale: 2^5 * 30 ns */
/* `ticks` of `tick` ns in counts, whole microseconds first (vwdt.c). */
#define CNT(ticks, tick) ((u64)(ticks) * (tick) / 1000U * (FREQ / 1000U) / 1000U)

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS] = {
    [1] = { .vwdt_base = BAR, .vwdt_irq = GSI },
};
struct percpu *x86_this_percpu;
static struct percpu pc;

static u64 now;
static int pulses, stops, kicks, registered, claims;
static bool vcpus_on = true;
static struct hv_timer *armed;
static mmio_handler_t handler;
static void *hctx;

u64 cpu_arch_now(void) { return now; }
u64 cpu_arch_timer_freq(void) { return FREQ; }
void cpu_arch_kick(u32 pcpu) { (void)pcpu; kicks++; }
int printk(const char *fmt, ...) { (void)fmt; return 0; }
bool vm_any_vcpu_on(const struct vm *v) { (void)v; return vcpus_on; }

void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline)
{
    armed = t;
    t->pcpu = pcpu;
    t->deadline = deadline;
}

void hv_timer_del(struct hv_timer *t) { t->pcpu = HV_TIMER_IDLE; }

int virq_claim(struct vm *m, u32 virq, u8 src, bool level)
{
    TEST_ASSERT(m == &vm[1] && virq == GSI && src == VIRQ_SRC_HV && !level);
    claims++;
    return 0;
}

int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    TEST_ASSERT(m == &vm[1] && virq == GSI && src == VIRQ_SRC_HV);
    pulses++;
    return 0;
}

static bool stop_locked;     /* under the VM's irq_lock (vm.h, vwdt_fire) */
void vm_guest_stop(struct vm *m, u32 event)
{
    TEST_ASSERT(m == &vm[1] && event == VM_LIFELINE_GUEST_RESET);
    stop_locked = m->irq_lock.owner != m->irq_lock.next;
    stops++;
}

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    TEST_ASSERT(m == &vm[1] && base == BAR && len == 0x1000 && ctx == m);
    handler = h;
    hctx = ctx;
    registered++;
    return 0;
}

static u32 rd(u64 off, u32 size)
{
    struct mmio_access a = { .offset = off, .size = size };

    TEST_ASSERT(handler(&a, hctx) == 0);
    return (u32)a.data;
}

static void wr(u64 off, u32 size, u32 val)
{
    struct mmio_access a = { .offset = off, .size = size, .is_write = true, .data = val };

    TEST_ASSERT(handler(&a, hctx) == 0);
}

static void unlock(void) { wr(0x0C, 2, 0x80); wr(0x0C, 2, 0x86); }
static void kick(void) { unlock(); wr(0x0C, 2, 0x100); }          /* esb_timer_keepalive */
static u32 cfg(u32 off, u32 size) { return vwdt_cfg_read(&vm[1], off, size); }
static void cfgw(u32 off, u32 size, u32 val) { vwdt_cfg_write(&vm[1], off, size, val); }

/* Linux's esb_timer_set_heartbeat: both preloads, then a reload. */
static void heartbeat(u32 val)
{
    unlock();
    wr(0x00, 4, val);
    unlock();
    wr(0x04, 4, val);
    kick();
}

static void fire(void)
{
    now = armed->deadline;
    armed->pcpu = HV_TIMER_IDLE;
    armed->fn(armed);
}

static bool running(void) { return armed != NULL && armed->pcpu != HV_TIMER_IDLE; }

int main(void)
{
    x86_this_percpu = &pc;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
    }
    vwdt_init();
    TEST_ASSERT(registered == 1 && claims == 1);    /* VM1 only */

    /* The header Linux's i6300esb matches: 8086:25ab, class 0880, INTA,
     * BAR0 a 16-byte memory BAR that never moves. */
    TEST_ASSERT(cfg(0x00, 4) == 0x25AB8086U && cfg(0x02, 2) == 0x25AB && cfg(0x0B, 1) == 0x08);
    TEST_ASSERT(cfg(0x08, 4) == 0x08800000U && cfg(0x0E, 1) == 0 && cfg(0x34, 1) == 0);
    TEST_ASSERT(cfg(0x3D, 1) == 1 && cfg(0x10, 4) == BAR && cfg(0x14, 4) == 0);
    cfgw(0x10, 4, ~0U);
    TEST_ASSERT(cfg(0x10, 4) == 0xFFFFFFF0U);
    cfgw(0x10, 4, 0x12345000U);                     /* a move is not taken */
    TEST_ASSERT(cfg(0x10, 4) == BAR);
    cfgw(0x04, 2, 0xFFFF);
    TEST_ASSERT(cfg(0x04, 2) == 0x0406);
    cfgw(0x04, 2, 0x0006);
    cfgw(0x3C, 1, 11);
    TEST_ASSERT(cfg(0x3C, 1) == 11 && cfg(0x3D, 1) == 1);
    /* The configuration word and the lock byte only at their own width. */
    cfgw(0x60, 4, 0x23);
    cfgw(0x68, 2, 0x02);
    TEST_ASSERT(cfg(0x60, 2) == 0 && cfg(0x68, 1) == 0 && armed == NULL);
    /* Reset state: stopped, unlocked, both preloads 0xFFFFF. */
    TEST_ASSERT(cfg(0x60, 2) == 0 && cfg(0x68, 1) == 0 && rd(0x0C, 2) == 0 && rd(0x08, 4) == 0);

    /* esb_initdevice: no interrupt, watchdog mode, disabled; the timeout
     * flag clear; a 2 s heartbeat (1024 ticks a stage). Nothing counts. */
    now = 1000;
    cfgw(0x60, 2, 0x0003);
    cfgw(0x68, 1, 0x00);
    unlock();
    wr(0x0C, 2, 0x300);
    heartbeat(1024);
    TEST_ASSERT(cfg(0x60, 2) == 3 && armed == NULL);

    /* Enabled: stage 1 counts Timer1. */
    cfgw(0x68, 1, 0x02);
    TEST_ASSERT(cfg(0x68, 1) == 2 && running() && armed->deadline == 1000 + CNT(1024, KHZ));

    /* The preloads change only right after 0x80, 0x86 -- not after 0x86
     * alone, nor a second time -- and keep 20 bits. */
    wr(0x00, 4, 7);
    wr(0x0C, 2, 0x86);
    wr(0x00, 4, 7);
    kick();
    TEST_ASSERT(armed->deadline == now + CNT(1024, KHZ));
    unlock();
    wr(0x00, 4, 0xFFF00000U | 100);                 /* Timer1 = 100 */
    wr(0x04, 4, 9);                                 /* the sequence is spent */
    kick();
    TEST_ASSERT(armed->deadline == now + CNT(100, KHZ));
    unlock();
    wr(0x08, 4, 1);                                 /* GINTSR is no register to unlock */
    wr(0x04, 4, 200);                               /* Timer2 = 200 */
    /* A kick without the sequence is ignored. */
    now += 10;
    wr(0x0C, 2, 0x100);
    TEST_ASSERT(armed->deadline == now - 10 + CNT(100, KHZ));

    /* Stage 1 runs out: no line (INTTYPE none), stage 2 counts Timer2. */
    fire();
    TEST_ASSERT(pulses == 0 && stops == 0 && running() && armed->deadline == now + CNT(200, KHZ));
    /* Stale expiries: before the deadline, or requeued (even once that
     * deadline has passed: it is the queued one's to count). */
    armed->fn(armed);
    TEST_ASSERT(stops == 0 && running());
    now = armed->deadline;
    armed->fn(armed);
    TEST_ASSERT(stops == 0 && running());
    /* A kick in stage 2 goes back to Timer1. */
    now += 50;
    kick();
    TEST_ASSERT(armed->deadline == now + CNT(100, KHZ));

    /* Not counted while the VM is torn down (irq_shut, vm.h). */
    vm[1].irq_shut = true;
    fire();
    fire();
    TEST_ASSERT(stops == 0 && pulses == 0);
    vm[1].irq_shut = false;
    /* Not kicked: two stages, then the reset -- once, the counter stopped,
     * the flag up for the next boot. */
    fire();
    fire();
    TEST_ASSERT(stops == 1 && stop_locked && kicks == 1 && !running() && cfg(0x68, 1) == 0);
    armed->fn(armed);
    TEST_ASSERT(stops == 1);
    TEST_ASSERT(rd(0x0C, 2) == 0x200);

    /* The VM's reset: back to the reset state, the flag kept until the
     * guest writes it, behind the sequence. */
    vwdt_reset(&vm[1]);
    TEST_ASSERT(cfg(0x60, 2) == 0 && cfg(0x68, 1) == 0 && cfg(0x04, 2) == 0 && cfg(0x3C, 1) == 0);
    TEST_ASSERT(rd(0x0C, 2) == 0x200);
    wr(0x0C, 2, 0x200);
    TEST_ASSERT(rd(0x0C, 2) == 0x200);
    unlock();
    wr(0x0C, 2, 0x200);
    TEST_ASSERT(rd(0x0C, 2) == 0 && !running());
    cfgw(0x68, 1, 0x02);                            /* the 0xFFFFF preloads */
    TEST_ASSERT(armed->deadline == now + CNT(0xFFFFFULL, KHZ));

    /* The 1 MHz scale. */
    cfgw(0x60, 2, 0x0007);
    heartbeat(1000);
    TEST_ASSERT(armed->deadline == now + CNT(1000, MHZ));

    /* Lock: ENABLE frozen (a stop is ignored) until the VM's reset. */
    cfgw(0x68, 1, 0x03);
    cfgw(0x68, 1, 0x00);
    TEST_ASSERT(cfg(0x68, 1) == 3 && running());
    vwdt_reset(&vm[1]);
    TEST_ASSERT(cfg(0x68, 1) == 0 && !running());

    /* INTTYPE IRQ: stage 1 raises INTA once until GINTSR is cleared (write
     * one); INTx Disable holds it back. */
    cfgw(0x60, 2, 0x0000);
    heartbeat(10);
    cfgw(0x68, 1, 0x02);
    fire();
    TEST_ASSERT(pulses == 1 && rd(0x08, 4) == 1);
    kick();
    fire();
    TEST_ASSERT(pulses == 1 && rd(0x08, 4) == 1);  /* still set: no new edge */
    wr(0x08, 4, 0);
    TEST_ASSERT(rd(0x08, 4) == 1);
    wr(0x08, 4, 1);
    TEST_ASSERT(rd(0x08, 4) == 0);
    kick();
    fire();
    TEST_ASSERT(pulses == 2);
    cfgw(0x04, 2, 0x0402);
    wr(0x08, 4, 1);
    kick();
    fire();
    TEST_ASSERT(pulses == 2 && rd(0x08, 4) == 1);

    /* WDT_OUTPUT off (config bit 5): stage 2 counts stage 1 again. */
    cfgw(0x60, 2, 0x0023);
    for (int i = 0; i < 6; i++)
        fire();
    TEST_ASSERT(stops == 1 && running());

    /* A disabled counter or a guest that is off: nothing. */
    cfgw(0x60, 2, 0x0003);
    cfgw(0x68, 1, 0x00);
    TEST_ASSERT(!running());
    armed->fn(armed);
    TEST_ASSERT(stops == 1);
    cfgw(0x68, 1, 0x02);
    vcpus_on = false;
    fire();
    fire();
    TEST_ASSERT(stops == 1 && !running());

    /* Both preloads zero and WDT_OUTPUT off: the stages take turns for
     * ever, each an EL2 timer interrupt, so never closer than 500 us (the
     * vLAPIC's periodic floor); a period above that is the guest's own. */
    vcpus_on = true;
    for (u32 i = 0; i < 2U; i++) {                  /* 1 kHz, then 1 MHz scale */
        vwdt_reset(&vm[1]);
        cfgw(0x60, 2, 0x0023U | i << 2);
        heartbeat(i * 100U);                        /* 0, then 96 us */
        cfgw(0x68, 1, 0x02);
        for (int z = 0; z < 4; z++) {
            u64 gap = armed->deadline - now;

            if (gap < FREQ / 2000U)
                printf("vwdt_esb: preload %u, zero %d: EL2's next timer interrupt in %lu ns: a storm\n",
                       i * 100U, z, (unsigned long)gap);
            TEST_ASSERT(gap >= FREQ / 2000U);
            fire();
        }
    }
    heartbeat(1000);
    TEST_ASSERT(running() && armed->deadline == now + CNT(1000, MHZ));

    printf("vwdt_esb %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

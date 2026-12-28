/* SPDX-License-Identifier: BSD-3-Clause */
/* the SP805 virtual watchdog -- its registers, the two-stage
 * countdown on a faked hv_timer and clock, the interrupt, the reset
 * through vm_guest_stop, and that a stale expiry does nothing. */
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

#define WDT_BASE 0x090c0000ULL
#define FREQ     62500000ULL                /* cpu_arch_now() counts per second */
#define CLK      24000000ULL                /* WDOGCLK */

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS] = {
    [1] = { .vwdt_base = WDT_BASE, .vwdt_irq = 42 },
};
struct percpu *x86_this_percpu;
static struct percpu pc;

static u64 now;
static int pulses, stops, kicks, registered, claims;
static u32 stop_event;
static bool vcpus_on = true;
static struct hv_timer *armed;              /* the vwdt's timer, once seen */
static mmio_handler_t handler;
static void *hctx;

u64 cpu_arch_now(void) { return now; }
u64 cpu_arch_timer_freq(void) { return FREQ; }
void cpu_arch_kick(u32 pcpu) { (void)pcpu; kicks++; }
int printk(const char *fmt, ...) { (void)fmt; return 0; }
/* whether the expiry's check of the guest, and its reset request, were
 * made under the VM's irq_lock (vm.h) */
static bool check_locked, stop_locked;
bool vm_any_vcpu_on(const struct vm *v)
{
    check_locked = v->irq_lock.owner != v->irq_lock.next;
    return vcpus_on;
}

void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline)
{
    armed = t;
    t->pcpu = pcpu;
    t->deadline = deadline;
}

void hv_timer_del(struct hv_timer *t)
{
    t->pcpu = HV_TIMER_IDLE;
}

int virq_claim(struct vm *m, u32 virq, u8 src, bool level)
{
    TEST_ASSERT(m == &vm[1] && virq == 42 && src == VIRQ_SRC_HV && !level);
    claims++;
    return 0;
}

/* whether the last pulse was made under its VM's irq_lock (vm.h) */
static bool pulse_locked;
int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    TEST_ASSERT(m == &vm[1] && virq == 42 && src == VIRQ_SRC_HV);
    pulse_locked = m->irq_lock.owner != m->irq_lock.next;
    pulses++;
    return 0;
}

void vm_guest_stop(struct vm *m, u32 event)
{
    TEST_ASSERT(m == &vm[1]);
    stop_event = event;
    stop_locked = m->irq_lock.owner != m->irq_lock.next;
    stops++;
}

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    TEST_ASSERT(m == &vm[1] && base == WDT_BASE && len == 0x1000 && ctx == m);
    handler = h;
    hctx = ctx;
    registered++;
    return 0;
}

static u32 rd(u64 off)
{
    struct mmio_access a = { .offset = off, .size = 4 };

    TEST_ASSERT(handler(&a, hctx) == 0);
    return (u32)a.data;
}

static void wr(u64 off, u32 val)
{
    struct mmio_access a = { .offset = off, .size = 4, .is_write = true, .data = val };

    TEST_ASSERT(handler(&a, hctx) == 0);
}

/* The queue's expiry: off the queue, then the callback, at its deadline. */
static void fire(void)
{
    now = armed->deadline;
    armed->pcpu = HV_TIMER_IDLE;
    armed->fn(armed);
}

int main(void)
{
    static const u8 id[8] = { 0x05, 0x18, 0x14, 0x00, 0x0D, 0xF0, 0x05, 0xB1 };

    x86_this_percpu = &pc;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
    }
    vwdt_init();
    TEST_ASSERT(registered == 1 && claims == 1);    /* VM1 only: VM0 has none */

    /* The PrimeCell ids Linux's amba bus matches (0x00141805). */
    for (u32 i = 0; i < 8; i++)
        TEST_ASSERT(rd(0xFE0 + 4 * i) == id[i]);
    /* Reset state: load and value all ones, stopped, unlocked. */
    TEST_ASSERT(rd(0x000) == ~0U && rd(0x004) == ~0U && rd(0x008) == 0 && rd(0xC00) == 0);

    /* A one-second load counts nothing until INTEN, then from the load. */
    now = 1000;
    wr(0x000, (u32)CLK - 1);
    TEST_ASSERT(armed == NULL);
    wr(0x008, 3);                                    /* INTEN | RESEN */
    TEST_ASSERT(armed != NULL && armed->deadline == 1000 + FREQ);
    now = 1000 + FREQ / 2;
    TEST_ASSERT(rd(0x004) == CLK / 2 - 1);           /* half way down */

    /* Locked, every other write is ignored; the key unlocks. */
    wr(0xC00, 1);
    TEST_ASSERT(rd(0xC00) == 1);
    wr(0x008, 0);
    TEST_ASSERT(rd(0x008) == 3);
    wr(0xC00, 0x1ACCE551);
    TEST_ASSERT(rd(0xC00) == 0);

    /* First zero: interrupt raised, the counter goes round again. */
    fire();
    TEST_ASSERT(pulses == 1 && stops == 0 && rd(0x010) == 1 && rd(0x014) == 1);
    TEST_ASSERT(armed->pcpu != HV_TIMER_IDLE && armed->deadline == now + FREQ);
    /* An expiry that finds the timer queued again is stale, even once the
     * new deadline has passed too (it is that one's to count). */
    armed->fn(armed);
    TEST_ASSERT(pulses == 1 && stops == 0);
    now = armed->deadline;
    armed->fn(armed);
    TEST_ASSERT(pulses == 1 && stops == 0 && armed->pcpu != HV_TIMER_IDLE);

    /* The kick (WDOGIntClr) clears it and reloads; no line rises. */
    now += FREQ / 4;
    wr(0x00C, 1);
    TEST_ASSERT(rd(0x010) == 0 && armed->deadline == now + FREQ && pulses == 1);

    /* Not kicked: interrupt, then the second zero resets the VM. */
    fire();
    TEST_ASSERT(pulses == 2 && stops == 0);
    fire();
    TEST_ASSERT(stops == 1 && stop_event == VM_LIFELINE_GUEST_RESET && kicks == 1);
    TEST_ASSERT(armed->pcpu == HV_TIMER_IDLE && rd(0x008) == 2 && rd(0x004) == 0);
    armed->fn(armed);                                /* a late duplicate: once only */
    TEST_ASSERT(stops == 1);

    /* The VM's reset puts it back; RESEN clear only ever interrupts. */
    vwdt_reset(&vm[1]);
    TEST_ASSERT(rd(0x008) == 0 && rd(0x010) == 0 && rd(0x000) == ~0U);
    wr(0x000, 99);
    wr(0x008, 1);                                    /* INTEN */
    for (int i = 0; i < 5; i++)
        fire();
    TEST_ASSERT(pulses == 3 && stops == 1 && armed->pcpu != HV_TIMER_IDLE);

    /* Disabling stops the counter where it is and masks the interrupt;
     * enabling again with it still set raises the line. */
    now += 125;                                      /* 48 WDOGCLK ticks */
    wr(0x008, 0);
    TEST_ASSERT(armed->pcpu == HV_TIMER_IDLE && rd(0x004) == 51 && rd(0x014) == 0);
    armed->fn(armed);                                /* stopped: nothing */
    TEST_ASSERT(pulses == 3 && stops == 1);
    wr(0x008, 1);
    TEST_ASSERT(pulses == 4 && armed->pcpu != HV_TIMER_IDLE && rd(0x014) == 1);

    /* A guest that is off already is not reset or counted. */
    wr(0x008, 3);
    vcpus_on = false;
    fire();
    TEST_ASSERT(stops == 1 && armed->pcpu == HV_TIMER_IDLE);

    /* The expiry is made under irq_lock (vm.h); while the VM is torn down
     * (irq_shut: a reset or destroy on another pCPU, the vCPUs still on
     * until vcpus_off) it pulses nothing, as its pending state would
     * outlive the teardown into the next guest. */
    vcpus_on = true;
    vwdt_reset(&vm[1]);
    wr(0x000, 99);
    wr(0x008, 1);                                    /* INTEN */
    int p0 = pulses;
    fire();
    TEST_ASSERT(pulses == p0 + 1 && pulse_locked);
    vwdt_reset(&vm[1]);
    wr(0x000, 99);
    wr(0x008, 1);
    vm[1].irq_shut = true;
    fire();
    TEST_ASSERT(pulses == p0 + 1);
    vm[1].irq_shut = false;

    /* A quiesced pCPU idles and still takes this timer, so a second zero
     * can come while the VM is reset or destroyed on another pCPU. Its
     * reset request is then asked for nothing (irq_shut): one that lands
     * after the teardown's vcpus_off leaves `stopping` set for the next
     * guest, posts it a reset it never asked for, and once it has started
     * stops its vCPUs. Otherwise the check of the guest and the request
     * are made in one irq_lock section, which the teardown's dm_irq_shut
     * waits out -- a check made before the teardown cannot act after it. */
    vcpus_on = true;
    vwdt_reset(&vm[1]);
    wr(0x000, 99);
    wr(0x008, 3);                                    /* INTEN | RESEN */
    fire();                                          /* first zero */
    int s0 = stops;
    fire();
    TEST_ASSERT(stops == s0 + 1 && stop_locked && check_locked);
    vwdt_reset(&vm[1]);
    wr(0x000, 99);
    wr(0x008, 3);
    fire();
    vm[1].irq_shut = true;
    fire();
    TEST_ASSERT(stops == s0 + 1);
    vm[1].irq_shut = false;
    vwdt_reset(&vm[1]);

    /* A period the guest chooses is EL2's timer interrupt: a load of no
     * ticks, interrupt only, re-arms itself for ever, and with nothing in
     * between the pCPU never leaves EL2. 500 us at least, as the vLAPIC's
     * periodic timer; a period above that is the guest's own. */
    static const u32 tiny[] = { 0, 1, 99, (u32)(CLK / 2500U) };
    for (u32 i = 0; i < 4U; i++) {
        wr(0x000, tiny[i]);
        wr(0x008, 1);                                /* INTEN */
        for (int z = 0; z < 3; z++) {
            u64 gap = armed->deadline - now;

            if (gap < FREQ / 2000U)
                printf("vwdt: load %u, zero %d: EL2's next timer interrupt in %lu ns: a storm\n",
                       tiny[i], z, (unsigned long)(gap * 1000000000U / FREQ));
            TEST_ASSERT(gap >= FREQ / 2000U);
            fire();
        }
        vwdt_reset(&vm[1]);
    }
    wr(0x000, (u32)(CLK / 1000U * 6U / 10U) - 1U);   /* 600 us */
    wr(0x008, 1);
    TEST_ASSERT(armed->deadline == now + FREQ / 1000U * 6U / 10U);
    vwdt_reset(&vm[1]);

    printf("vwdt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

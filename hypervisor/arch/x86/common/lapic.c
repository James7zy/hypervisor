/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Physical local APIC: xAPIC MMIO, EOI, IPIs, the one-shot timer
 * behind hv_timer (cpu_arch_now / timer_freq / timer_program),
 * and the cpu_arch_* hooks built on them.
 * ponytail: xAPIC only -- add x2APIC for > 255 CPUs or with AVIC.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <sched.h>
#include <ptdev.h>
#include <hv_timer.h>
#include <trace.h>
#include "x86.h"
#include "ioapic.h"
#include "vendor.h"

_Static_assert(X86_MSI_VECS == PTDEV_MSI_MAX, "one host vector per MSI binding slot");

#define LAPIC_BASE     0xFEE00000UL
#define LAPIC_ID       0x020U
#define LAPIC_TPR      0x080U
#define LAPIC_EOI      0x0B0U
#define LAPIC_SVR      0x0F0U
#define LAPIC_ICR_LO   0x300U
#define LAPIC_ICR_HI   0x310U
#define LAPIC_LVT_TMR  0x320U
#define LAPIC_TMR_INIT 0x380U
#define LAPIC_TMR_CUR  0x390U
#define LAPIC_TMR_DIV  0x3E0U

#define SVR_ENABLE     (1U << 8)
#define LVT_MASKED     (1U << 16)
#define ICR_PENDING    (1U << 12)
#define TMR_DIV_16     0x3U
#define PIT_HZ         1193182U

u8 x86_apic_id[NR_CPUS];
volatile u32 x86_kicks[NR_CPUS];
volatile u64 x86_ticks[NR_CPUS];
volatile u32 x86_pi_sent[NR_CPUS];
volatile u32 x86_pi_host[NR_CPUS];
static u32 lapic_counts_per_ms;          /* at divide-by-16, same on every core */
static u64 tsc_per_ms;                   /* hv_timer's clock (ADR-0041 rule 6) */

/* Deadlines compare TSCs of one core only (add and expire run on the
 * queue's own pCPU, del ignores deadlines, affinity is static), so cores
 * need not be synchronized; the rate must be invariant (AMD Zen; QEMU's
 * is too, but its default CPU model does not say so, so it warns).
 * ponytail: a non-invariant TSC is only warned about; use the HPET there,
 * and synchronize TSCs before vCPUs migrate or timers are added remotely. */
static inline u64 rdtsc(void)
{
    u32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static inline u32 lr(u32 off) { return *(volatile u32 *)(LAPIC_BASE + off); }
static inline void lw(u32 off, u32 v) { *(volatile u32 *)(LAPIC_BASE + off) = v; }

u32 lapic_id(void)
{
    return lr(LAPIC_ID) >> 24;
}

void lapic_enable(void)
{
    lw(LAPIC_TPR, 0);
    lw(LAPIC_SVR, SVR_ENABLE | X86_VEC_SPURIOUS);
    lw(LAPIC_TMR_DIV, TMR_DIV_16);
    lw(LAPIC_LVT_TMR, LVT_MASKED | X86_VEC_TIMER);
}

/* 100 times the reads of the longest wait (~54 ms), at ~1 us per inb. */
#define PIT_POLL_MAX   (54U * 1000U * 100U)

/* PIT channel 2, mode 0, gated through port 0x61; polls OUT2 (bit 5). At
 * most 65535 counts, i.e. ~54 ms. False without a PIT: OUT2 high right
 * after the count is loaded, or still low after PIT_POLL_MAX reads.
 * ponytail: no HPET, so a board with neither a PIT nor CPUID 15h halts at
 * calibration; add it when such a board turns up. */
static bool pit_wait_us(u32 us)
{
    u32 cnt = (u32)((u64)PIT_HZ * us / 1000000U);

    if (cnt > 0xFFFFU)
        cnt = 0xFFFFU;
    outb(0x61, (u8)((inb(0x61) & ~0x02U) | 0x01U));     /* gate on, speaker off */
    outb(0x43, 0xB0);                                   /* ch2, lo/hi, mode 0 */
    outb(0x42, (u8)cnt);
    outb(0x42, (u8)(cnt >> 8));
    /* Mode 0 holds OUT2 low until the count ends: high now is a floating
     * port 0x61 (no 8254); never high is a gated clock. */
    bool present = (inb(0x61) & 0x20U) == 0U, done = false;

    for (u32 i = 0; present && !done && i < PIT_POLL_MAX; i++) {
        done = (inb(0x61) & 0x20U) != 0U;
    }
    return done;
}

static void tsc_spin(u64 ticks)
{
    u64 t0 = rdtsc();

    while (rdtsc() - t0 < ticks) {
        __asm__ volatile("pause");
    }
}

void x86_udelay(u32 us)
{
    u64 n = tsc_delay_ticks(us, tsc_per_ms);

    if (n == 0U)
        (void)pit_wait_us(us);                          /* no TSC rate yet: no caller today */
    else
        tsc_spin(n);
}

/* The TSC rate from CPUID 15h / 16h if they give it, the LAPIC timer's
 * then over 10 ms of TSC, and the PIT only to cross-check; else both
 * against 10 ms of the PIT. Neither clock: halt (nothing could time). */
void lapic_timer_calibrate(void)
{
    u32 max, a, b, c, d, a16 = 0;

    x86_cpuid(0, 0, &max, &b, &c, &d);
    if (max >= 0x16U)
        x86_cpuid(0x16U, 0, &a16, &b, &c, &d);
    x86_cpuid(0x15U, 0, &a, &b, &c, &d);                /* above max: ignored by tsc_khz_cpuid */
    u32 khz = tsc_khz_cpuid(max, a, b, c, a16);

    lw(LAPIC_TMR_INIT, 0xFFFFFFFFU);
    u64 t0 = rdtsc();
    bool pit = true;

    if (khz != 0U)
        tsc_spin((u64)khz * 10U);
    else
        pit = pit_wait_us(10000);
    u32 elapsed = 0xFFFFFFFFU - lr(LAPIC_TMR_CUR);
    u64 t1 = rdtsc();

    lw(LAPIC_TMR_INIT, 0);
    if (!pit) {
        printk("x86: no PIT and no CPUID 15h TSC frequency\n");
        cpu_arch_halt();
    }
    tsc_per_ms = khz != 0U ? khz : (t1 - t0) / 10U;
    lapic_counts_per_ms = elapsed / 10U;
    /* A wrong CPUID rate would skew every timer unseen: the PIT, if any,
     * measures it once. shortcut: a gated 8254 clock (OUT2 stuck at 0) waits
     * out PIT_POLL_MAX here, ~5-10 s a boot; bound it by TSC time once real
     * hardware shows it. */
    if (khz != 0U) {
        t0 = rdtsc();
        if (pit_wait_us(10000)) {
            u32 pit_khz = (u32)((rdtsc() - t0) / 10U);

            if (!tsc_khz_agree(khz, pit_khz))
                printk("x86: TSC CPUID %u kHz vs PIT %u kHz\n", (unsigned)khz, (unsigned)pit_khz);
        }
    }

    x86_cpuid(0x80000000U, 0, &max, &b, &c, &d);
    d = 0;
    if (max >= 0x80000007U)
        x86_cpuid(0x80000007U, 0, &a, &b, &c, &d);
    if (!(d & (1U << 8)))
        printk("x86: TSC not invariant: hypervisor timers drift with its rate\n");
    /* 1 MHz .. 1 GHz after divide-by-16 covers every real bus clock; outside
     * it the PIT gate (port 0x61) did not work. */
    if (lapic_counts_per_ms < 1000U || lapic_counts_per_ms > 1000000U) {
        printk("x86: LAPIC timer calibration FAILED (%u counts/ms)\n",
               (unsigned)lapic_counts_per_ms);
        lapic_counts_per_ms = 0;    /* freq 0: no quantum, the timer stays off */
    } else
        printk("x86: LAPIC timer %u kHz (divide 16), TSC %u kHz (%s)\n",
               (unsigned)lapic_counts_per_ms, (unsigned)tsc_per_ms, khz != 0U ? "CPUID 15h" : "PIT");
}

static void lapic_timer_oneshot_ms(u32 ms)
{
    lw(LAPIC_LVT_TMR, X86_VEC_TIMER);                   /* one-shot, unmasked */
    lw(LAPIC_TMR_INIT, lapic_counts_per_ms * ms);
}

/* Prove the timer interrupt arrives: arm 1 ms, then poll for up to 100 ms
 * with interrupts open. */
void lapic_timer_selftest(void)
{
    u64 before = x86_ticks[0];

    lapic_timer_oneshot_ms(1);
    for (u32 i = 0; i < 1000U && x86_ticks[0] == before; i++) {
        __asm__ volatile("sti" ::: "memory");           /* each interrupt closes IF */
        x86_udelay(100);
    }
    __asm__ volatile("cli" ::: "memory");
    printk(x86_ticks[0] != before ? "x86: LAPIC timer self-test ok\n"
                                  : "x86: LAPIC timer self-test FAILED\n");
}

/* ICR is two writes; an interrupt between them that sends its own IPI
 * would retarget this one, so they run with IF clear. */
void lapic_ipi(u32 apic, u32 icr_lo)
{
    u64 flags;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    for (u32 i = 0; i < 1000000U && (lr(LAPIC_ICR_LO) & ICR_PENDING); i++)
        __asm__ volatile("pause");
    lw(LAPIC_ICR_HI, apic << 24);
    lw(LAPIC_ICR_LO, icr_lo);
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

void x86_irq(u32 vector)
{
    u32 me = cpu_arch_this_percpu()->cpu_id;

    trace_2l(TRACE_VMEXIT_EXTERNAL_INTERRUPT, vector, 0);   /* as arm64's el2_irq_handler */
    /* Only these IDT gates exist above 31 (cpu.c). */
    if (vector == X86_VEC_SPURIOUS)
        return;                                         /* no EOI for spurious */
    if (vector == X86_VEC_PI) {                         /* the next entry drains the PIR */
        x86_pi_host[me]++;
        lw(LAPIC_EOI, 0);
        return;
    }
    if (vector >= X86_VEC_GSI && vector < X86_VEC_GSI + IOAPIC_PINS_MAX) {
        int gsi = x86_ioapic_gsi(vector);

        /* A passed-through level line: masked before the EOI below, so
         * it cannot arrive again until the guest EOIs it (ptdev_eoi ->
         * vm_arch_ptdev_eoi). A pin nobody binds stays masked. */
        if (gsi >= 0) {
            x86_ioapic_mask((u32)gsi, true);
            (void)ptdev_irq((u32)gsi);
        }
        lw(LAPIC_EOI, 0);
        return;
    }
    /* an MSI is an edge, so its EOI comes now, not at the guest's.
     * A slot released meanwhile (false) drops it, as ADR-0044 says. */
    if (vector >= X86_VEC_MSI && vector < X86_VEC_MSI + X86_MSI_VECS) {
        (void)ptdev_msi_irq(vector - X86_VEC_MSI);
        lw(LAPIC_EOI, 0);
        return;
    }
    /* As arm64's irq_handler.c: the quantum tick, or a kick with a pause
     * to confirm, asks sched_loop to switch -- vcpu_arch_run returns to it
     * after every exit. In the idle window there is nothing to preempt. */
    bool idle = cpu_arch_this_percpu()->idle_window;

    if (vector == X86_VEC_TIMER) {
        x86_ticks[me]++;
        hv_timer_expire(me);            /* COM1's RX poll too (uart_16550.c) */
        if (sched_slice_take() && !idle)
            sched_preempt_request();
    } else {
        x86_kicks[me]++;
        if (!idle && sched_pause_pending(me))
            sched_preempt_request();
    }
    lw(LAPIC_EOI, 0);
}

u64 cpu_arch_now(void)
{
    return rdtsc();
}

/* 0 when calibration failed: sched_loop then arms no quantum. */
u64 cpu_arch_timer_freq(void)
{
    return lapic_counts_per_ms == 0U ? 0U : tsc_per_ms * 1000U;
}

/* One-shot LAPIC mode: TCG has no TSC-deadline. The LAPIC counts
 * at its own rate, so convert (lapic_tsc_to_count). */
void cpu_arch_timer_program(u64 deadline)
{
    if (deadline == ~0ULL || tsc_per_ms == 0U || lapic_counts_per_ms == 0U) {
        lw(LAPIC_TMR_INIT, 0);
        return;
    }
    u64 now = rdtsc();

    /* Every program writes the LVT: lapic_enable leaves it masked on each
     * AP, and only the BSP's self-test ever unmasked it. */
    lw(LAPIC_LVT_TMR, X86_VEC_TIMER);                   /* one-shot, unmasked */
    lw(LAPIC_TMR_INIT, lapic_tsc_to_count(deadline > now ? deadline - now : 0,
                                          tsc_per_ms, lapic_counts_per_ms));
}

void cpu_arch_kick(u32 pcpu)
{
    /* x86 is TSO: the caller's request stores are already ordered before
     * the ICR write; only the compiler must not sink them past it. */
    __asm__ volatile("" ::: "memory");
    lapic_ipi(x86_apic_id[pcpu], X86_VEC_KICK);         /* fixed, physical, edge */
}

void x86_pi_notify(u32 pcpu)
{
    x86_pi_sent[cpu_arch_this_percpu()->cpu_id]++;
    lapic_ipi(x86_apic_id[pcpu], X86_VEC_PI);           /* fixed, physical, edge */
}

/* sched's pCPU row: LAPIC timer interrupts taken (frozen = no tick) */
void cpu_arch_sched_dump(u32 pcpu)
{
    sched_dump_field("ticks", (s64)x86_ticks[pcpu]);
}

void x86_ipi_print(void)
{
    for (u32 c = 0; c < NR_CPUS; c++) {
        if (x86_pi)
            printk("[hv] %s: pCPU%u kicks %u ticks %u posted sent %u host %u\n", x86_virt_name,
                   (unsigned)c, (unsigned)x86_kicks[c], (unsigned)x86_ticks[c],
                   (unsigned)x86_pi_sent[c], (unsigned)x86_pi_host[c]);
        else
            printk("[hv] %s: pCPU%u kicks %u ticks %u\n", x86_virt_name, (unsigned)c,
                   (unsigned)x86_kicks[c], (unsigned)x86_ticks[c]);
    }
}

/* HLT with IF = 0 is not woken by an ordinary interrupt, so the idle wait
 * opens IF: STI's one-instruction shadow keeps the interrupt from landing
 * before HLT, so no wakeup is lost; it is handled here, which matches ARM
 * taking it at the following cpu_arch_irq_enable(). */
void cpu_arch_idle(void)
{
    __asm__ volatile("sti; hlt; cli" ::: "memory");
}

void cpu_arch_irq_enable(void)
{
    __asm__ volatile("sti; nop" ::: "memory");          /* NOP: STI's shadow ends */
}

void cpu_arch_irq_disable(void)
{
    __asm__ volatile("cli" ::: "memory");
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* arch/x86/common's private interfaces between cpu.c, lapic.c and smp.c. */
#ifndef X86_COMMON_H
#define X86_COMMON_H

#include <types.h>

/* The LAPIC hands over the highest vector pending first (SDM 10.8.3), and a
 * guest can keep its siblings' kicks pending: the kick is below the devices'
 * vectors, or it would hold back another VM's device. It carries nothing, so
 * it can wait: any interrupt makes the target leave its guest. */
#define X86_VEC_KICK      0x20U
/* ADR-0044: MSI binding slot k arrives on X86_VEC_MSI + k, k <
 * X86_MSI_VECS = PTDEV_MSI_MAX: past the I/O APIC pins' 0x30-0x47. */
#define X86_VEC_MSI       0x48U
#define X86_MSI_VECS      64U
/* VMX posted interrupts' notification vector: in a guest the CPU takes it
 * (no exit); in the host it is only counted and EOIed (lapic.c). */
#define X86_VEC_PI        0xF1U
/* It ends the time slice: before all that a guest can keep pending. */
#define X86_VEC_TIMER     0xF2U
#define X86_VEC_SPURIOUS  0xFFU
#define X86_TRAMP_BASE    0x8000UL       /* the AP trampoline's page: head.S's TRAMP_BASE */

#define EFER_SCE  (1ULL << 0)
#define EFER_LME  (1ULL << 8)
#define EFER_LMA  (1ULL << 10)
#define EFER_NXE  (1ULL << 11)

#define RFLAGS_IF (1ULL << 9)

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

static inline void outw(u16 p, u16 v)
{
    __asm__ volatile("outw %0, %1" :: "a"(v), "Nd"(p));
}

static inline u16 inw(u16 p)
{
    u16 v;

    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}

static inline void outl(u16 p, u32 v)
{
    __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(p));
}

static inline u32 inl(u16 p)
{
    u32 v;

    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}

static inline void x86_cpuid(u32 leaf, u32 sub, u32 *a, u32 *b, u32 *c, u32 *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

static inline u64 x86_rdmsr(u32 msr)
{
    u32 lo, hi;

    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (u64)hi << 32 | lo;
}

static inline void x86_wrmsr(u32 msr, u64 v)
{
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((u32)v), "d"((u32)(v >> 32)) : "memory");
}

/* The virtualization backend (X86=svm: svm/svm.c): enable it on this
 * pCPU, after its GS base is bound. */
void x86_virt_cpu_init(u32 pcpu);

/* lapic.c */
extern u8 x86_apic_id[];                 /* pCPU -> LAPIC ID, from the MADT */
extern volatile u32 x86_kicks[];         /* kick IPIs taken, per pCPU */
extern volatile u64 x86_ticks[];         /* LAPIC timer interrupts, per pCPU */
extern volatile u32 x86_pi_sent[];       /* posted-interrupt notifications sent, per pCPU */
extern volatile u32 x86_pi_host[];       /* ... taken in the host, per pCPU */
void x86_pi_notify(u32 pcpu);            /* the notification vector to `pcpu` */
void x86_ipi_print(void);                /* every pCPU's counters above (the gates read them) */
void lapic_enable(void);                 /* this pCPU's LAPIC */
u32  lapic_id(void);
void lapic_timer_calibrate(void);        /* BSP, once */
void lapic_timer_selftest(void);         /* BSP, once */
void lapic_ipi(u32 apic, u32 icr_lo);
void x86_udelay(u32 us);                 /* busy wait: TSC once calibrated */
void x86_irq(u32 vector);

/* smp.c */
void smp_init(void);                     /* BSP: ACPI discovery, pCPU numbering */
void x86_secondary_main(u32 id);         /* AP entry from head.S */

/* mmu.c */
void x86_mmu_init(void);                 /* BSP, first thing: W^X, guest RAM unmapped */
void x86_mmu_cpu_init(void);             /* every pCPU: EFER.NXE, CR0.WP, CR4.SMEP/SMAP */

/* cpu.c */
void x86_idt_load(void);
void x86_percpu_bind(u32 pcpu);          /* GS base -> this pCPU's slot */

/* TSC counts until a deadline -> LAPIC timer initial count (lapic.c's
 * cpu_arch_timer_program; pure, host-tested). Clamped to [1, 2^32 - 1]:
 * 0 stops the timer, and a delta beyond 32 bits fires early (hv_timer
 * then finds nothing due and reprograms). Checking delta first keeps the
 * product below 2^32 * tsc_per_ms. Both rates nonzero, tsc_per_ms < 2^32
 * (the caller checks); rounds down, so it may fire a count early. */
static inline u32 lapic_tsc_to_count(u64 delta, u64 tsc_per_ms, u32 lapic_per_ms)
{
    if (delta > (u64)0xFFFFFFFFU * tsc_per_ms / lapic_per_ms)
        return 0xFFFFFFFFU;

    u64 n = delta * lapic_per_ms / tsc_per_ms;

    return n == 0 ? 1U : (u32)n;
}

/* The TSC rate from CPUID, in kHz, 0 if it gives none (lapic.c's
 * calibration; pure, host-tested). max: leaf 0's EAX; a15/b15/c15: leaf
 * 15h's denominator, numerator and crystal Hz; a16: leaf 16h's EAX (base
 * MHz in 15:0). Without the crystal the TSC runs at the base frequency
 * (SDM; Linux's native_calibrate_tsc). Leaves above max are not read (CPUs
 * answer them with another leaf's words). At 2^32 kHz and up: none, as
 * lapic_tsc_to_count needs tsc_per_ms below 2^32.
 * ponytail: no per-model crystal table (pre-16h CPUs with ECX 0); add it
 * when such a board turns up without a PIT. */
static inline u32 tsc_khz_cpuid(u32 max, u32 a15, u32 b15, u32 c15, u32 a16)
{
    u64 khz = 0;

    if (max >= 0x15U && a15 != 0U && b15 != 0U) {
        if (c15 != 0U) {
            khz = (u64)c15 * b15 / a15 / 1000U;         /* < 2^64: both factors < 2^32 */
        } else if (max >= 0x16U) {
            khz = (u64)(a16 & 0xFFFFU) * 1000U;
        } else {
            khz = 0;                                    /* no crystal, no 16h */
        }
    }
    return khz > 0xFFFFFFFFULL ? 0U : (u32)khz;
}

/* CPUID's rate and the PIT's measure of it agree to 1 % of CPUID's. */
static inline bool tsc_khz_agree(u32 cpuid_khz, u32 pit_khz)
{
    u64 d = cpuid_khz > pit_khz ? cpuid_khz - pit_khz : pit_khz - cpuid_khz;

    return d * 100U <= cpuid_khz;
}

/* x86_udelay's TSC ticks for `us`, rounded up so never 0 with a rate;
 * 0 without one (tsc_khz 0): it then waits on the PIT. */
static inline u64 tsc_delay_ticks(u32 us, u64 tsc_khz)
{
    return tsc_khz == 0U ? 0U : tsc_khz * us / 1000U + 1U;
}

#endif /* X86_COMMON_H */

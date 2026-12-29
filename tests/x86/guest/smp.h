/* SPDX-License-Identifier: BSD-3-Clause */
/* What the x86 test guests with more than one vCPU share (kick.c, storm.c):
 * the clock, the x2APIC, starting the others, HC_VM_QUERY, the console. */
#ifndef X86_GUEST_SMP_H
#define X86_GUEST_SMP_H

#include <stdbool.h>

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#define MS          3000000UL       /* TSC cycles, at a nominal 3 GHz */
#define AP_PAGE     0x8000UL        /* below 1 MB, for the SIPI's vector */
#define ICR_INIT    0x4500U
#define ICR_SIPI    (0x4600U | (u32)(AP_PAGE >> 12))
#define HC_VM_QUERY 0x100UL
#define STR_(x)     #x
#define STR(x)      STR_(x)
#define HYPERCALL   STR(vmmcall)    /* VMX: built with -Dvmmcall=vmcall */

extern const u8 ap16[], ap16_end[];

static inline u64 now(void)
{
    u32 a, d;

    __asm__ volatile("lfence; rdtsc" : "=a"(a), "=d"(d));
    return (u64)d << 32 | a;
}
static inline void wrmsr(u32 m, u64 v)
{
    __asm__ volatile("wrmsr" :: "c"(m), "a"((u32)v), "d"((u32)(v >> 32)) : "memory");
}
static inline u64 rdmsr(u32 m)
{
    u32 a, d;

    __asm__ volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m));
    return (u64)d << 32 | a;
}
static inline void outb(unsigned short port, u8 v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(port)); }
static u64 query(u64 id, u64 *val)              /* HC_VM_QUERY */
{
    u64 rc;

    __asm__ volatile(HYPERCALL : "=a"(rc), "+D"(id) : "a"(HC_VM_QUERY), "S"(0UL) : "rcx", "rdx", "memory");
    *val = id;
    return rc;
}
static void power_off(void) { outb(0x600, (5U << 2) | (1U << 5)); }     /* sysoff.S */

static void icr(u32 dst, u32 lo) { wrmsr(0x830U, (u64)dst << 32 | lo); }
static void x2apic_on(void)
{
    wrmsr(0x1BU, rdmsr(0x1BU) | 0x400U);
    wrmsr(0x80FU, 0x1FFU);
}
static void wait_until(u64 t)
{
    while (now() < t)
        __asm__ volatile("pause");
}
static void puts_(const char *s)
{
    while (*s != '\0')
        outb(0x3F8, (u8)*s++);
}
static void put(const char *s, u64 v)
{
    char b[21];
    u32 i = sizeof(b) - 1U;

    b[i] = '\0';
    do {
        b[--i] = (char)('0' + v % 10U);
        v /= 10U;
    } while (v != 0U);
    puts_(s);
    puts_(&b[i]);
}
static void start_aps(u32 n)
{
    volatile u8 *d = (volatile u8 *)AP_PAGE;

    for (const u8 *p = ap16; p < ap16_end; )
        *d++ = *p++;
    for (u32 i = 1; i < n; i++) {
        icr(i, ICR_INIT);
        icr(i, ICR_SIPI);
    }
}

#endif

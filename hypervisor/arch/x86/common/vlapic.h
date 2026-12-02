/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Virtual local APIC register model (HV-042/AMD slice B1): the xAPIC
 * register page of one vCPU, priority (TPR / PPR / ISR / IRR) and the
 * self-IPI subset of the ICR. No hardware access: svm.c owns injection,
 * and the host tests compile this file directly. After ACRN vlapic.c and
 * SDM vol. 3 ch. 10.
 */
#ifndef X86_VLAPIC_H
#define X86_VLAPIC_H

#include <types.h>

#define VLAPIC_GPA   0xFEE00000ULL   /* xAPIC page; fixed until IA32_APIC_BASE */
#define VLAPIC_SIZE  0x1000U
#define VLAPIC_NLVT  6U              /* timer, thermal, perf, LINT0, LINT1, error */

/* TMR reads 0: only level-triggered lines set it (slice D). */
struct x86_vlapic {
    u32 id, tpr, ldr, dfr, svr, icr_lo, icr_hi;
    u32 lvt[VLAPIC_NLVT];
    u32 timer_init, timer_div;
    u32 irr[8];                      /* atomics only (B2 / C / D set it remotely) */
    u32 isr[8];                      /* owner pCPU only */
};

void vlapic_reset(struct x86_vlapic *l, u32 apic_id);
/* A register access at page offset `off`: anything but an aligned 4-byte
 * access to a defined register reads 0 and is dropped. */
u32  vlapic_read(const struct x86_vlapic *l, u32 off, u32 size);
/* Returns the vector of a fixed self-IPI the write sent, else -1. */
int  vlapic_write(struct x86_vlapic *l, u32 off, u32 size, u32 val);
/* Latch `vec` in IRR; false when dropped (vector < 16, APIC disabled). */
bool vlapic_accept(struct x86_vlapic *l, u32 vec);
/* The highest IRR vector above PPR's class, or -1. A software-disabled
 * APIC still delivers what it holds (SDM 10.4.7.2); it accepts nothing. */
int  vlapic_pending(const struct x86_vlapic *l);
/* The CPU takes `vec`: IRR -> ISR. */
void vlapic_ack(struct x86_vlapic *l, u32 vec);
u32  vlapic_ppr(const struct x86_vlapic *l);
/* Before entry: the vector to inject now (already acked), or -1; *window
 * says whether to request an exit once the guest can take one. `rflags_if`,
 * `shadow`: the guest's IF and STI / MOV SS shadow; `inj_busy`: an event
 * is already queued for this entry. */
int  vlapic_flush(struct x86_vlapic *l, bool rflags_if, bool shadow, bool inj_busy,
                  bool *window);

/* Whether [gpa, gpa + len) touches the APIC page (len > 0). */
static inline bool vlapic_overlaps(u64 gpa, u64 len)
{
    return gpa < VLAPIC_GPA ? VLAPIC_GPA - gpa < len : gpa - VLAPIC_GPA < VLAPIC_SIZE;
}

#endif

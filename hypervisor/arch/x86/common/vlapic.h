/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Virtual local APIC register model: the
 * xAPIC register page and x2APIC MSRs of one vCPU, priority (TPR / PPR /
 * ISR / IRR), the timer, and ICR decoding and destination matching. No hardware access: svm.c owns injection,
 * and the host tests compile this file directly. After ACRN vlapic.c and
 * SDM vol. 3 ch. 10.
 */
#ifndef X86_VLAPIC_H
#define X86_VLAPIC_H

#include <types.h>

#define VLAPIC_GPA   0xFEE00000ULL   /* xAPIC page; IA32_APIC_BASE cannot move it */
#define VLAPIC_SIZE  0x1000U
#define VLAPIC_NLVT  6U              /* timer, thermal, perf, LINT0, LINT1, error */

/* VMX's posted-interrupt descriptor (SDM 29.6), the PIR any pCPU posts
 * to. ON says a notification is on its way: senders set it (atomics),
 * the owner's entry and the CPU's posted-interrupt processing clear it.
 * NV and NDST, in the same 64-bit word, are for software senders and
 * VT-d; the CPU takes the vector from the VMCS. SVM leaves ctl 0. */
#define VLAPIC_PI_ON 1ULL
struct x86_pi_desc {
    /* ponytail: 32-bit `lock or` / `lock and` here, while SDM 8.1.2.2
     * wants one width per semaphore and the CPU's own PIR access width
     * is unstated. Move to u64 pir[4] if real hardware drops vectors. */
    u32 pir[8];
    union {
        u64 ctl;                     /* ON bit 0, SN bit 1; atomics */
        struct {
            u16 on_sn;
            u8 nv;
            u8 rsvd0;
            u32 ndst;                /* xAPIC: the APIC ID << 8 */
        };
    };
    u32 rsvd[6];
} __attribute__((aligned(64)));
_Static_assert(__builtin_offsetof(struct x86_pi_desc, ctl) == 32 &&
               __builtin_offsetof(struct x86_pi_desc, nv) == 34 &&
               __builtin_offsetof(struct x86_pi_desc, ndst) == 36 &&
               sizeof(struct x86_pi_desc) == 64, "SDM 29.6's posted-interrupt descriptor");

/* TMR reads 0: only level-triggered lines set it (slice D). */
struct x86_vlapic {
    /* pi.pir, atomics only: edge vectors accepted, not yet in IRR. Any
     * pCPU posts there; the owner moves it into IRR (vlapic_drain).
     * Remote readers see IRR | PIR | LPIR. */
    struct x86_pi_desc pi;
    u32 id, tpr, ldr, dfr, svr, icr_lo, icr_hi;
    u32 lvt[VLAPIC_NLVT];
    u32 timer_init, timer_div;
    /* Timer (slice C): it counts at the TSC rate before the divider. */
    u64 timer_dl;                    /* absolute TSC when due; 0: not armed */
    u64 timer_period;                /* TSC cycles of one count-down */
    u64 timer_min;                   /* shortest periodic re-arm, TSC cycles */
    u32 irr[8];                      /* owner pCPU only; remote readers see IRR | PIR | LPIR */
    u32 isr[8];                      /* owner pCPU only */
    u32 tmr[8];                      /* atomics only: set before PIR / LPIR */
    /* atomics only: level vectors' PIR, out of the descriptor -- the CPU
     * would merge them into VIRR before the entry sets their EOI exit. */
    u32 lpir[8];
    bool x2apic;                     /* IA32_APIC_BASE.EXTD */
};

/* The ICR as last written, decoded (slice B2). `dest` is 8 bits in xAPIC
 * mode, 32 in x2APIC mode. */
struct vlapic_ipi {
    u32 vector, mode, shorthand, dest;
    bool logical, x2apic, level;     /* level: a vIOAPIC level line (slice D) */
};

/* What a register write asks of the caller (vlapic_write, vlapic_msr). */
#define VLAPIC_SENT      1           /* the ICR low word: vlapic_icr */
#define VLAPIC_EOI_LEVEL 0x100       /* | vector: a level interrupt ended */

/* `min_period`: the shortest periodic re-arm in TSC cycles, so a guest
 * cannot storm a pCPU it shares with other VMs. */
void vlapic_reset(struct x86_vlapic *l, u32 apic_id, u64 min_period);
/* A register access at page offset `off`, at TSC `now`: anything but an
 * aligned 4-byte access to a defined register reads 0 and is dropped. */
u32  vlapic_read(const struct x86_vlapic *l, u32 off, u32 size, u64 now);
/* Returns VLAPIC_SENT, VLAPIC_EOI_LEVEL | vector, or 0. */
int  vlapic_write(struct x86_vlapic *l, u32 off, u32 size, u32 val, u64 now);
/* x2APIC MSR 0x800-0x8FF (SDM 10.12.1.2): -1 for #GP, else as
 * vlapic_write. Only in x2APIC mode. */
int  vlapic_msr(struct x86_vlapic *l, u32 msr, bool wr, u64 *val, u64 now);
/* IA32_APIC_BASE: fixed base, enabled; the only change allowed is into
 * x2APIC mode (-1 for #GP otherwise). BSP: the vCPU with ID 0. */
u64  vlapic_apic_base(const struct x86_vlapic *l);
int  vlapic_set_apic_base(struct x86_vlapic *l, u64 val);
struct vlapic_ipi vlapic_icr(const struct x86_vlapic *l);
/* ADR-0044: an MSI -- a write of `data` to `addr` (SDM 10.11):
 * false unless addr is 0xFEExxxxx (upper half 0) and the delivery mode
 * fixed or lowest priority; else `ipi` is the message as an IPI from no
 * vCPU, always edge (PCI MSIs are; the trigger bit is ignored, as Linux
 * never sets it). 8-bit destination, physical or logical (addr bit 2). */
bool vlapic_msi(u64 addr, u32 data, struct vlapic_ipi *ipi);
/* The vCPU a remapped MSI is aimed at, among the `n` vLAPICs `l` of a VM
 * whose bit is set in `on`: the one it hits, 0 when it hits several
 * (logical, lowest priority, broadcast: the slot's pCPU is then vCPU0's),
 * -1 when it hits none. */
int  vlapic_msi_target(const struct vlapic_ipi *ipi, const struct x86_vlapic *l, u32 on, u32 n);
/* Whether `dst` is a destination of `ipi`, sent by `src` (SDM 10.6.2). */
bool vlapic_ipi_hits(const struct vlapic_ipi *ipi, const struct x86_vlapic *src,
                     const struct x86_vlapic *dst);
/* Whether INIT / SIPI `ipi` from vCPU `src_idx` targets vCPU `idx`.
 * By index, not by the target's APIC ID register: an AP that never ran
 * has a vLAPIC that was never reset. Its LDR is 0 until then, so a logical
 * destination never names it. */
bool vlapic_startup_hits(const struct vlapic_ipi *ipi, u32 src_idx, u32 idx);
/* What ICR low word `icr_lo`, an INIT or SIPI hitting vCPU `idx`, does to
 * it: `off` it waits for SIPI, `pending` an INIT has not parked it yet,
 * `latched` a SIPI waits for that. INIT de-assert (level bit 0), the BSP
 * and other delivery modes: DROP. */
#define VLAPIC_SU_DROP  0U
#define VLAPIC_SU_INIT  1U          /* park it before its next entry */
#define VLAPIC_SU_START 2U          /* start it now (start_ap) */
#define VLAPIC_SU_LATCH 3U          /* keep the vector until it parks */
/* Whether the next entry injects a pending NMI: not while one is in service
 * (`blocked`: blocking by NMI, until the guest's IRET), in an STI / MOV SS
 * `shadow`, or with another event in the entry's slot (`busy`); then it
 * waits for the backend's NMI window or the next entry. */
#define VLAPIC_NMI_NONE   0U
#define VLAPIC_NMI_INJECT 1U
#define VLAPIC_NMI_WAIT   2U
u32  vlapic_nmi_act(bool pending, bool blocked, bool shadow, bool busy);
u32  vlapic_startup_act(u32 icr_lo, u32 idx, bool off, bool pending, bool latched);
/* IA32_TSC_DEADLINE: armed only in TSC-deadline mode, reads 0 otherwise
 * and once due. */
u64  vlapic_tsc_deadline(const struct x86_vlapic *l, u64 now);
void vlapic_set_tsc_deadline(struct x86_vlapic *l, u64 val);
/* The timer's deadline came: deliver its vector unless masked, and set the
 * next deadline (periodic) or stop. A stale or early call does nothing. */
void vlapic_timer_expire(struct x86_vlapic *l, u64 now);
/* Post `vec` in PIR (level: LPIR), edge or level in TMR first (SDM
 * 10.8.4); the owner drains it into IRR. False when dropped (vector < 16,
 * APIC disabled). */
bool vlapic_accept(struct x86_vlapic *l, u32 vec);
bool vlapic_accept_level(struct x86_vlapic *l, u32 vec);
/* The highest IRR | PIR vector (what a remote reader sees) above PPR's
 * class, or -1. A software-disabled APIC still delivers what it holds
 * (SDM 10.4.7.2); it accepts nothing. */
int  vlapic_pending(const struct x86_vlapic *l);
/* VMX TPR shadow (ACRN vlapic_update_tpr_threshold): the class of the
 * highest IRR vector when TPR holds it, else 0 -- the guest lowering its
 * TPR below this class exits so the vector goes in. */
u32  vlapic_tpr_threshold(const struct x86_vlapic *l);
/* Owner pCPU: what was posted (PIR, LPIR), into IRR. */
void vlapic_drain(struct x86_vlapic *l);
/* Posted interrupts, before entry: ON cleared, then the drain -- a post
 * the drain misses sets ON again and notifies. */
void vlapic_pi_drain(struct x86_vlapic *l);
/* After an accept into a vCPU running on another pCPU: kick it, or with
 * posted interrupts (`pi`) send the notification vector, only on ON's
 * 0 -> 1 (set: one is on its way, or the entry drains). A level vector
 * kicks: the EOI-exit bitmap that makes its EOI exit is set at entry. */
#define VLAPIC_NOTE_NONE 0U
#define VLAPIC_NOTE_KICK 1U
#define VLAPIC_NOTE_PI   2U
u32  vlapic_note(struct x86_vlapic *l, bool pi, bool level);
/* The CPU takes `vec`: IRR -> ISR. */
void vlapic_ack(struct x86_vlapic *l, u32 vec);
u32  vlapic_ppr(const struct x86_vlapic *l);
/* Before entry, after draining PIR: the vector to inject now (already
 * acked), or -1; *window says whether to request an exit once the guest
 * can take one. `rflags_if`, `shadow`: the guest's IF and STI / MOV SS
 * shadow; `inj_busy`: an event is already queued for this entry. */
int  vlapic_flush(struct x86_vlapic *l, bool rflags_if, bool shadow, bool inj_busy,
                  bool *window);
/* vlapic_flush after its drain: the choice from IRR alone (a vector posted
 * since waits in PIR for the next drain). */
int  vlapic_inject(struct x86_vlapic *l, bool rflags_if, bool shadow, bool inj_busy,
                   bool *window);

/* Whether [gpa, gpa + len) touches the APIC page (len > 0). */
static inline bool vlapic_overlaps(u64 gpa, u64 len)
{
    return gpa < VLAPIC_GPA ? VLAPIC_GPA - gpa < len : gpa - VLAPIC_GPA < VLAPIC_SIZE;
}

#endif

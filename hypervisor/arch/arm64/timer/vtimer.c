/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Virtual timer setup for the guest.
 *
 * CNTHCTL_EL2.EL1PCTEN (bit 0) and EL1PCEN (bit 1) let the guest read
 * CNTPCT_EL0 and access the physical timer registers without trapping to EL2
 * as EC=0x18. CNTVOFF_EL2=0 gives the guest the host timebase (single VM, no
 * migration — see spec §5.3).
 */
#include <types.h>
#include <printk.h>
#include <arch/sysreg.h>
#include <cpu.h>
#include <vtimer.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <sched.h>
#include <hv_timer.h>

/* Per-pCPU preemption quantum (M11 slice D), an hv_timer since HV-050
 * (ADR-0041): slice_fire flags it, vtimer_tick_expire consumes the flag.
 * head_dl is this pCPU's hv_timer queue head (CNTPCT; ~0ULL: empty), as
 * last programmed. Owned here, never in struct percpu: PERCPU_SIZE and the
 * asm offsets stay untouched. */
static struct hv_timer slice[NR_CPUS];
static bool slice_due[NR_CPUS];
static u64 head_dl[NR_CPUS];

static void slice_fire(struct hv_timer *t)
{
    slice_due[t - slice] = true;
}

void vtimer_init(void)
{
    /* Boot CPU, once, before any hv_timer_add (re-running it would reset a
     * queued slice timer), and must cover every pCPU: BSS zero is NOT "no
     * deadline" (a zero CVAL fires at once), and secondaries read their
     * own slot. */
    for (u32 p = 0; p < (u32)NR_CPUS; p++) {
        head_dl[p] = ~0ULL;
        slice[p] = HV_TIMER_INIT(slice_fire);
    }

    /* CNTVOFF_EL2 is per-vCPU since M11 B2 (vcpu_arch load/resume program
     * it from the shadow); only the EL1 access trap control is global. */
    SYSREG_WRITE(CNTHCTL_EL2, 0x3ULL);   /* EL1PCTEN | EL1PCEN */
    asm volatile("isb");

    printk("[hv] vtimer: CNTHCTL_EL2=0x3 (CNTVOFF per-vCPU, B2)\n");
}

/*
 * EL2 background timer (M11 C T4, gate-1 R4). A vCPU that blocks leaves its
 * CNTV live (its own wake source), but once this pCPU switches another vCPU
 * in, the live CNTV is the newcomer's: the sleeper's deadline would never
 * fire. One CNTHP per pCPU stands in for all of them, armed at the EARLIEST
 * deadline (QEMU virt/cortex-a72 is v8.0 — no CNTHV); the hv_timer queue
 * head (the preemption quantum) shares it as min(head, earliest).
 *
 * Physical deadline: CNTVCT = CNTPCT - CNTVOFF, so the virtual compare
 * cntv_cval fires at CNTPCT >= cntv_cval + cntvoff. Only timers with
 * ENABLE=1 and IMASK=0 can wake the guest. The shadows read here are
 * written only on this pCPU (block/put run on the affinity pCPU), so the
 * scan needs no lock; a state racing BLOCKED->RUNNABLE remotely costs at
 * most one spurious (no-op) wake.
 */
#define CNTV_CTL_ENABLE (1ULL << 0)
#define CNTV_CTL_IMASK  (1ULL << 1)

static bool bg_deadline(const struct vcpu *v, u64 *dl)
{
    u32 me = current_vcpu_id();

    if (v == current_vcpu() ||
        v->owner->config->vcpu_pcpu[v->vcpu_idx] != me ||
        __atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_BLOCKED)
        return false;
    if ((v->arch.cntv_ctl & (CNTV_CTL_ENABLE | CNTV_CTL_IMASK)) != CNTV_CTL_ENABLE)
        return false;
    /* ponytail: plain u64 add — exact while cntvoff == 0 (every vCPU today).
     * A nonzero cntvoff with cval near ~0 wraps to an early deadline (a
     * spurious, self-limiting wake per rearm). Saturate when per-vCPU
     * offsets become nonzero (migration / save-restore). */
    *dl = v->arch.cntv_cval + v->arch.cntvoff;
    return true;
}

void el2_timer_rearm(void)
{
    /* Start from this pCPU's hv_timer head (the quantum): min(background,
     * head) in one place, so a switch-in rearm cannot wipe the quantum (the
     * failure mode this function exists to prevent). */
    u64 earliest = head_dl[current_vcpu_id()];
    bool any = earliest != ~0ULL;

    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            u64 dl;
            if (bg_deadline(&vm[i].vcpu[j], &dl)) {
                any = true;
                if (dl < earliest)
                    earliest = dl;
            }
        }
    }
    if (any) {
        SYSREG_WRITE(CNTHP_CVAL_EL2, earliest);
        SYSREG_WRITE(CNTHP_CTL_EL2, 1ULL);      /* ENABLE, unmasked */
    } else {
        SYSREG_WRITE(CNTHP_CTL_EL2, 0ULL);
    }
    asm volatile("isb");
}

void vtimer_bg_expire(void)
{
    u64 now = SYSREG_READ(CNTPCT_EL0);

    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            struct vcpu *v = &vm[i].vcpu[j];
            u64 dl;
            if (bg_deadline(v, &dl) && dl <= now)
                sched_wake(v);   /* resume restores its expired CNTV: PPI 27 re-raises */
        }
    }
    /* No rearm: hv_timer_expire, next in the handler, programs once. */
}

bool vtimer_tick_expire(void)
{
    u32 me = current_vcpu_id();

    if (!slice_due[me])
        return false;
    slice_due[me] = false;
    return true;
}

u64 cpu_arch_now(void)
{
    return SYSREG_READ(CNTPCT_EL0);
}

u64 cpu_arch_timer_freq(void)
{
    return SYSREG_READ(CNTFRQ_EL0);
}

/* Slice 1 of ADR-0041: the background scan stays, so the queue head is
 * one input of el2_timer_rearm's min(), not CNTHP itself. */
void cpu_arch_timer_program(u64 deadline)
{
    head_dl[current_vcpu_id()] = deadline;
    el2_timer_rearm();
}

void cpu_arch_timer_tick_arm(void)
{
    u64 freq = cpu_arch_timer_freq();
    u32 me = current_vcpu_id();

    if (freq == 0)
        return;   /* no readable timebase (architecturally impossible): run unpreempted */
    /* ms -> counts at runtime; freq*MS cannot overflow (freq <= 1 GHz).
     * Re-arming also takes back a quantum still queued (a vCPU that
     * yielded before it ran out). */
    hv_timer_add(&slice[me], me, cpu_arch_now() + freq * SCHED_QUANTUM_MS / 1000u);
}

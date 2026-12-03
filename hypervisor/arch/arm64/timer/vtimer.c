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

void vtimer_init(void)
{
    /* CNTVOFF_EL2 is per-vCPU since M11 B2 (vcpu_arch load/resume program
     * it from the shadow); only the EL1 access trap control is global. */
    SYSREG_WRITE(CNTHCTL_EL2, 0x3ULL);   /* EL1PCTEN | EL1PCEN */
    asm volatile("isb");

    printk("[hv] vtimer: CNTHCTL_EL2=0x3 (CNTVOFF per-vCPU, B2)\n");
}

/*
 * Blocked vCPUs' wake-ups (ADR-0041 rule 5, HV-051). A vCPU that blocks
 * leaves its CNTV live (its own wake source), but once this pCPU switches
 * another vCPU in, the live CNTV is the newcomer's. So the block site also
 * puts the sleeper's deadline on this pCPU's hv_timer queue, which owns
 * CNTHP (QEMU virt/cortex-a72 is v8.0 -- no CNTHV). A wake by interrupt
 * leaves the timer queued: its callback is then a no-op (sched_wake only
 * moves a BLOCKED vCPU) and the next block re-arms it. A vCPU still
 * current while blocked gets both its own CNTV PPI and this; harmless.
 *
 * Physical deadline: CNTVCT = CNTPCT - CNTVOFF, so the virtual compare
 * cntv_cval fires at CNTPCT >= cntv_cval + cntvoff. Only ENABLE=1,
 * IMASK=0 can wake the guest. Never re-initialised: a timer may be queued.
 */
#define CNTV_CTL_ENABLE (1ULL << 0)
#define CNTV_CTL_IMASK  (1ULL << 1)

static void wake_fire(struct hv_timer *t);
static struct hv_timer wake[NR_VMS][VCPUS_PER_VM] = {
    [0 ... NR_VMS - 1] = { [0 ... VCPUS_PER_VM - 1] = {
        .fn = wake_fire, .pcpu = HV_TIMER_IDLE } },
};

static void wake_fire(struct hv_timer *t)
{
    u32 k = (u32)(t - &wake[0][0]);

    sched_wake(&vm[k / (u32)VCPUS_PER_VM].vcpu[k % (u32)VCPUS_PER_VM]);
}

void vtimer_wake_arm(struct vcpu *v)
{
    struct hv_timer *t = &wake[v->owner->id][v->vcpu_idx];

    if ((v->arch.cntv_ctl & (CNTV_CTL_ENABLE | CNTV_CTL_IMASK)) != CNTV_CTL_ENABLE) {
        hv_timer_del(t);
        return;
    }
    /* ponytail: plain u64 add -- exact while cntvoff == 0 (every vCPU today).
     * A nonzero cntvoff with cval near ~0 wraps to an early deadline (a
     * spurious, self-limiting wake). Saturate when per-vCPU offsets become
     * nonzero (migration / save-restore). */
    hv_timer_add(t, current_vcpu_id(), v->arch.cntv_cval + v->arch.cntvoff);
}

void vtimer_wake_del(struct vcpu *v)
{
    hv_timer_del(&wake[v->owner->id][v->vcpu_idx]);
}

u64 cpu_arch_now(void)
{
    return SYSREG_READ(CNTPCT_EL0);
}

u64 cpu_arch_timer_freq(void)
{
    return SYSREG_READ(CNTFRQ_EL0);
}

/* The hv_timer queue's head, or off (~0): CNTHP's only writer. */
void cpu_arch_timer_program(u64 deadline)
{
    if (deadline != ~0ULL) {
        SYSREG_WRITE(CNTHP_CVAL_EL2, deadline);
        SYSREG_WRITE(CNTHP_CTL_EL2, 1ULL);      /* ENABLE, unmasked */
    } else {
        SYSREG_WRITE(CNTHP_CTL_EL2, 0ULL);
    }
    asm volatile("isb");
}

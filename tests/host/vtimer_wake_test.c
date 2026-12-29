/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: which deadline wakes a blocked vCPU (vtimer_wake_arm).
 *
 * WFI ends when an interrupt is signalled to the PE, whatever PSTATE.I says.
 * The expected wake is found by counting CNTPCT up and asking, at each count,
 * whether either EL1 timer's PPI is signalled, as the Arm ARM defines it:
 *   - a timer's output is asserted while CTL.ENABLE is 1, CTL.IMASK is 0 and
 *     its counter has reached CVAL; ISTATUS is read-only and decides nothing;
 *   - the virtual timer (PPI 27) counts CNTPCT - CNTVOFF, the physical one
 *     (PPI 30) CNTPCT itself;
 *   - the redistributor signals a PPI only while it is enabled in the frame
 *     of that PE.
 * Deadlines are compared by when they wake, so any deadline already past is
 * the same. PPI 27 is enabled in every case: a vCPU whose own is disabled is
 * not looked at. The group and the distributor would let both through.
 */
#include <types.h>
#include <string.h>
#include <vm.h>
#include <vm_config.h>
#include <hv_timer.h>
#include <sched.h>
#include <percpu.h>
#include <vtimer.h>
#include "host_test.h"

#define NOW    100ULL           /* CNTPCT at the WFI */
#define END    300ULL           /* past every CVAL + CNTVOFF here */
#define NEVER  END
#define VOFF   7ULL
#define PCPU   1U
#define VMID   1U
#define VCPU   1U

int tests_run, tests_failed;

struct vm vm[NR_VMS];
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[PCPU];

/* the one timer vtimer.c has for the vCPU, as the queue would hold it */
static struct hv_timer *queued, *used;   /* used: by the last add or del */
static u64 deadline;
static u32 calls, on_pcpu;
static struct vcpu *woken;

void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 dl)
{
    queued = used = t;
    on_pcpu = pcpu;
    deadline = dl;
    calls++;
}

void hv_timer_del(struct hv_timer *t)
{
    queued = NULL;
    used = t;
    calls++;
}

void sched_wake(struct vcpu *v) { woken = v; }
int printk(const char *fmt, ...);
int printk(const char *fmt, ...) { (void)fmt; return 0; }
void life_yield(void) {}
void life_spin(void) {}
u64 life_sr_read(const char *name, u32 *slot) { (void)name; (void)slot; return 0; }
void life_sr_write(const char *name, u32 *slot, u64 v) { (void)name; (void)slot; (void)v; }

static bool asserted(u64 ctl, u64 count, u64 cval)
{
    bool enable = (ctl & 1U) != 0U, imask = (ctl & 2U) != 0U;

    return enable && !imask && count >= cval;
}

/* The count at which the WFI ends. */
static u64 want_wake(const struct vcpu_arch *a, bool ppi30)
{
    for (u64 pct = NOW; pct < END; pct++)
        if (asserted(a->cntv_ctl, pct - VOFF, a->cntv_cval) ||
            (ppi30 && asserted(a->cntp_ctl, pct, a->cntp_cval)))
            return pct;
    return NEVER;
}

/* The count at which the queue runs the timer. */
static u64 got_wake(void)
{
    if (queued == NULL || deadline >= END)
        return NEVER;
    return deadline > NOW ? deadline : NOW;
}

static void no_wake(struct hv_timer *t) { (void)t; }

int main(void)
{
    static const u64 cvals[] = { 0, NOW, 2U * NOW };
    static struct hv_timer stale = { .fn = no_wake };
    struct vcpu *v = &vm[VMID].vcpu[VCPU];
    struct vcpu_arch *a = &v->arch;
    u32 cases = 0, late = 0, early = 0;

    percpu[PCPU].cpu_id = PCPU;
    v->owner = &vm[VMID];
    v->vcpu_idx = VCPU;
    vm[VMID].id = VMID;
    a->cntvoff = VOFF;

    /* CTL: ENABLE, IMASK, ISTATUS, all eight */
    for (u32 i = 0; i < 8U * 8U * 2U * 3U * 3U; i++) {
        bool ppi30 = ((i >> 6) & 1U) != 0U;
        u32 own = ppi30 ? (1U << 27) | (1U << 30) : ~(1U << 30);

        a->cntv_ctl = i & 7U;
        a->cntp_ctl = (i >> 3) & 7U;
        a->cntv_cval = cvals[(i >> 7) % 3U];
        a->cntp_cval = cvals[(i >> 7) / 3U];
        /* every other frame has PPI 30 the other way round */
        for (u32 m = 0; m < NR_VMS; m++) {
            vm[m].arch.vgicd.ctlr = 2U;                 /* EnableGrp1 */
            for (u32 n = 0; n < VCPUS_PER_VM; n++) {
                vm[m].arch.vgicr[n].igroupr0 = ~0U;
                vm[m].arch.vgicr[n].isenabler0 = m == VMID && n == VCPU ? own : own ^ (1U << 30);
            }
        }

        queued = used = &stale;             /* left from an earlier block */
        deadline = NOW + 1U;
        woken = NULL;
        calls = 0;
        vtimer_wake_arm(v);

        u64 want = want_wake(a, ppi30), got = got_wake();

        cases++;
        if (got != want && late + early < 4U)
            printf("CNTV ctl %u cval %u, CNTP ctl %u cval %u, PPI 30 %s: wakes at %u, want %u (%u: never)\n",
                   (unsigned)a->cntv_ctl, (unsigned)a->cntv_cval, (unsigned)a->cntp_ctl,
                   (unsigned)a->cntp_cval, ppi30 ? "on" : "off", (unsigned)got, (unsigned)want,
                   (unsigned)NEVER);
        late += got > want;
        early += got < want;

        /* one add or del, of the timer that wakes this vCPU, here */
        TEST_ASSERT(calls == 1U);
        TEST_ASSERT(queued == NULL || on_pcpu == PCPU);
        used->fn(used);
        TEST_ASSERT(woken == v);
    }
    TEST_ASSERT(cases == 1152U);
    TEST_ASSERT(late == 0U);
    TEST_ASSERT(early == 0U);

    printf("vtimer_wake %s (%u cases, %u late or never, %u early)\n",
           tests_failed ? "FAIL" : "PASS", cases, late, early);
    return tests_failed != 0;
}

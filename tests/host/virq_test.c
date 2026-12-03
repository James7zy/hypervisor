/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-042/通用 host test: the generic virq core (ADR-0033). The arch hooks are
 * stubs that record every raise -- target vCPU and count -- so a delivery to
 * the wrong vCPU or a duplicate delivery cannot pass on return codes alone.
 */
#include <virq.h>
#include <vm.h>
#include <percpu.h>
#include "host_test.h"

int tests_run;
int tests_failed;

struct vm vm[NR_VMS];

/* Arch stubs: route shared lines 32..1019 to vCPU0, like arm64 today. */
static u32 raised_n;
static struct vcpu *raised_v;
static u32 raised_virq;

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    if (virq < 32U || virq > 1019U)
        return NULL;
    return &m->vcpu[0];
}

static u32 raised_flags;

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    raised_flags = flags;
    raised_n++;
    raised_v = v;
    raised_virq = virq;
}

/* HV-019/common: the PTDEV table's EOI entry, recorded. */
static u32 pt_eoi_n;
static u32 pt_eoi_virt;

void ptdev_eoi(struct vm *m, u32 virt)
{
    (void)m;
    pt_eoi_n++;
    pt_eoi_virt = virt;
}

/* HV-036: the throttle's clock and its one window timer, recorded. A case
 * closes the window by calling the timer's callback, as hv_timer_expire
 * would on the arming pCPU. */
static u64 now;
static u32 armed_n, del_n;
static struct hv_timer *armed_t;
static u64 armed_dl;

u64 cpu_arch_now(void) { return now; }
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];

void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline)
{
    TEST_ASSERT(pcpu == 0U);             /* the caller's own pCPU */
    armed_n++;
    armed_t = t;
    armed_dl = deadline;
    t->pcpu = pcpu;
}

void hv_timer_del(struct hv_timer *t)
{
    del_n++;
    t->pcpu = HV_TIMER_IDLE;
}

/* Expire the armed window at its deadline. */
static void window_end(void)
{
    struct hv_timer *t = armed_t;

    TEST_ASSERT(t != NULL && t->pcpu != HV_TIMER_IDLE);
    if (t == NULL)
        return;
    now = armed_dl;
    t->pcpu = HV_TIMER_IDLE;             /* unlinked before the callback */
    armed_t = NULL;
    t->fn(t);
}

static void reset(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i };
        virq_init(&vm[i]);
    }
    raised_n = 0;
    raised_v = NULL;
    raised_virq = 0;
    raised_flags = 0;
    pt_eoi_n = 0;
    pt_eoi_virt = 0;
    now = 1000;
    armed_n = del_n = 0;
    armed_t = NULL;
    armed_dl = 0;
}

static void test_ownership(void)
{
    struct vm *m = &vm[1];

    reset();
    /* HV-019/common: an unclaimed line is claimed, as an edge line, by the
     * first source that pulses it; from then on it has a single injector. */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 1 && raised_v == &m->vcpu[0] && raised_virq == 40);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_VUART) != 0);
    TEST_ASSERT(virq_claim(m, 40, VIRQ_SRC_PTDEV, true) != 0);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 2);

    /* A claimed line refuses every other source, and is not claimed twice. */
    TEST_ASSERT(virq_claim(m, 33, VIRQ_SRC_VUART, false) == 0);
    TEST_ASSERT(virq_claim(m, 33, VIRQ_SRC_DM, false) != 0);
    TEST_ASSERT(virq_pulse(m, 33, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(raised_n == 2);
    TEST_ASSERT(virq_pulse(m, 33, VIRQ_SRC_VUART) == 0);
    TEST_ASSERT(raised_n == 3 && raised_virq == 33);

    /* Per VM: VM0's line 33 is still free. */
    TEST_ASSERT(virq_claim(&vm[0], 33, VIRQ_SRC_DM, false) == 0);
}

static void test_route(void)
{
    struct vm *m = &vm[1];

    reset();
    /* Outside the arch's shared-line range (or the table): nothing raised. */
    TEST_ASSERT(virq_pulse(m, 15, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(virq_pulse(m, VIRQ_MAX, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(virq_claim(m, VIRQ_MAX, VIRQ_SRC_DM, false) != 0);
    /* A line the arch cannot route is not claimable, so a level line can
     * never sit asserted without a delivery. */
    TEST_ASSERT(virq_claim(m, 20, VIRQ_SRC_PTDEV, true) != 0);
    TEST_ASSERT(virq_set_level(m, 20, VIRQ_SRC_PTDEV, true) != 0);
    /* NONE is "unclaimed", not a source. */
    TEST_ASSERT(virq_claim(m, 60, VIRQ_SRC_NONE, false) != 0);
    TEST_ASSERT(virq_claim(m, 60, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(raised_n == 0);
    /* A failed pulse on an unroutable line claims nothing. */
    TEST_ASSERT(virq_pulse(m, 20, VIRQ_SRC_NONE) != 0);
    TEST_ASSERT(virq_pulse(m, 61, VIRQ_SRC_NONE) != 0);   /* NONE never injects */
    TEST_ASSERT(virq_pulse(m, 61, VIRQ_SRC_PTDEV) != 0);  /* PTDEV claims via assign */
    TEST_ASSERT(virq_claim(m, 61, VIRQ_SRC_DM, false) == 0);
    /* XL-010: an unclaimed line is claimed as a LEVEL line by the first
     * source that drives its level -- but never by PTDEV (ptdev_assign). */
    TEST_ASSERT(virq_set_level(m, 62, VIRQ_SRC_PTDEV, true) != 0);
    TEST_ASSERT(virq_set_level(m, 62, VIRQ_SRC_NONE, true) != 0);
    TEST_ASSERT(virq_set_level(m, 20, VIRQ_SRC_DM, true) != 0);  /* unroutable */
    TEST_ASSERT(virq_set_level(m, 62, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(raised_n == 1 && raised_virq == 62);
    TEST_ASSERT(virq_pulse(m, 62, VIRQ_SRC_DM) != 0);             /* level now */
    TEST_ASSERT(virq_set_level(m, 62, VIRQ_SRC_VUART, false) != 0);
    raised_n = 0;
}

static void test_edge(void)
{
    struct vm *m = &vm[1];

    reset();
    TEST_ASSERT(virq_claim(m, 41, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 2);          /* every edge is delivered */
    TEST_ASSERT(raised_flags == 0U);     /* nothing to report back */
    virq_eoi(m, 41);
    TEST_ASSERT(raised_n == 2);          /* an edge line never resamples */
    /* Level control on an edge line is a caller error. */
    TEST_ASSERT(virq_set_level(m, 41, VIRQ_SRC_DM, true) != 0);
}

static void test_level(void)
{
    struct vm *m = &vm[1];

    reset();
    /* An emulated level device (the DM): the generic resample. */
    TEST_ASSERT(virq_claim(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(virq_pulse(m, 50, VIRQ_SRC_DM) != 0);      /* level: no pulse */

    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(raised_n == 1 && raised_virq == 50);
    TEST_ASSERT(raised_flags == VIRQ_RAISE_RESAMPLE);   /* EOI comes back */
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(raised_n == 1);          /* still high: no second delivery */

    raised_flags = 0;
    virq_eoi(m, 50);                     /* guest EOI while high: resample */
    TEST_ASSERT(raised_n == 2 && raised_flags == VIRQ_RAISE_RESAMPLE);

    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, false) == 0);
    virq_eoi(m, 50);                     /* EOI after the line dropped */
    TEST_ASSERT(raised_n == 2);

    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(raised_n == 3);          /* low -> high delivers again */
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_VUART, false) != 0);  /* not its owner */
    TEST_ASSERT(pt_eoi_n == 0);          /* not a passthrough line */
}

/* HV-019/common: a passthrough level line is not resampled -- only the
 * physical line knows whether the device still asserts. EOI lowers the line
 * and hands it to the PTDEV table, which releases the physical source. */
static void test_ptdev_eoi(void)
{
    struct vm *m = &vm[1];

    reset();
    TEST_ASSERT(virq_claim(m, 52, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(virq_set_level(m, 52, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 1);
    TEST_ASSERT(raised_flags == 0U);     /* the physical link reports EOI */
    virq_eoi(m, 52);
    TEST_ASSERT(raised_n == 1);          /* no resample */
    TEST_ASSERT(pt_eoi_n == 1 && pt_eoi_virt == 52);
    /* The line is low again: the next rise is a new delivery. */
    TEST_ASSERT(virq_set_level(m, 52, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 2);

    /* virq_release: only the owner, and the line becomes unclaimed. */
    TEST_ASSERT(virq_release(m, 52, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(virq_release(m, 52, VIRQ_SRC_PTDEV) == 0);
    TEST_ASSERT(virq_set_level(m, 52, VIRQ_SRC_PTDEV, true) != 0);
    TEST_ASSERT(virq_claim(m, 52, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(virq_release(m, VIRQ_MAX, VIRQ_SRC_DM) != 0);

    /* EOI of an edge passthrough line: nothing to forward. */
    TEST_ASSERT(virq_claim(m, 53, VIRQ_SRC_PTDEV, false) == 0);
    virq_eoi(m, 53);
    TEST_ASSERT(pt_eoi_n == 1);
}

/* HV-036: a DM edge storm under a 100-count throttle. The first pulse goes
 * at once and opens a window; the rest are held and coalesced into one
 * delivery at the window's end, which opens the next window; a window that
 * held nothing closes for good. */
static void test_throttle_edge(void)
{
    struct vm *m = &vm[1];

    reset();
    virq_throttle(m, 100);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 1 && raised_virq == 40);     /* leading: now */
    TEST_ASSERT(armed_n == 1 && armed_dl == 1100);
    for (u32 i = 0; i < 50U; i++)
        TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);   /* held: rc 0 */
    TEST_ASSERT(raised_n == 1);
    TEST_ASSERT(armed_n == 1);           /* one window, one timer */

    window_end();                        /* t = 1100 */
    TEST_ASSERT(raised_n == 2 && raised_virq == 40 && raised_flags == 0U);
    TEST_ASSERT(armed_n == 2 && armed_dl == 1200);   /* that was a delivery */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 2);          /* still inside the next window */
    window_end();                        /* t = 1200 */
    TEST_ASSERT(raised_n == 3 && armed_n == 3);
    window_end();                        /* t = 1300: held nothing */
    TEST_ASSERT(raised_n == 3 && armed_n == 3 && armed_t == NULL);

    /* Closed: the next pulse goes at once and opens a new window. */
    now = 5000;
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 4 && armed_n == 4 && armed_dl == 5100);

    /* Two lines held in one window: both delivered at its end. */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 4);
    window_end();
    TEST_ASSERT(raised_n == 6 && raised_virq == 41);

    /* Other VMs, and the hypervisor's own sources, are never held. */
    TEST_ASSERT(virq_pulse(&vm[2], 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 7 && raised_v == &vm[2].vcpu[0]);
    TEST_ASSERT(virq_pulse(m, 33, VIRQ_SRC_VUART) == 0);
    TEST_ASSERT(virq_pulse(m, 34, VIRQ_SRC_HV) == 0);
    TEST_ASSERT(raised_n == 9);

    /* Off: deliveries go at once, even inside a running window, and what
     * that window held is still delivered at its end. */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 9);          /* held */
    virq_throttle(m, 0);
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 10 && raised_virq == 41);
    window_end();
    TEST_ASSERT(raised_n == 11 && raised_virq == 40);
    TEST_ASSERT(armed_t == NULL);        /* off: no next window */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 12 && armed_t == NULL);
}

/* HV-036: level lines keep their semantics under the throttle -- a held
 * rise is delivered only if the line is still high at the window's end, a
 * held resample likewise, with the resample flag for software lines. */
static void test_throttle_level(void)
{
    struct vm *m = &vm[1];

    reset();
    virq_throttle(m, 100);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);   /* opens a window */
    TEST_ASSERT(raised_n == 1);

    /* A rise and fall inside the window: nothing to deliver. */
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(raised_n == 1);
    window_end();
    TEST_ASSERT(raised_n == 1 && armed_t == NULL);

    /* A rise still high at the end: delivered once, EOI reported back. */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(raised_n == 2);
    window_end();
    TEST_ASSERT(raised_n == 3 && raised_virq == 50);
    TEST_ASSERT(raised_flags == VIRQ_RAISE_RESAMPLE);

    /* The guest EOIs it while high, inside the next window: the resample
     * waits too. */
    virq_eoi(m, 50);
    TEST_ASSERT(raised_n == 3);
    window_end();
    TEST_ASSERT(raised_n == 4 && raised_virq == 50 &&
                raised_flags == VIRQ_RAISE_RESAMPLE);

    /* A passthrough level line: held like the DM's, no resample flag. */
    TEST_ASSERT(virq_claim(m, 52, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(virq_set_level(m, 52, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 4);
    window_end();
    TEST_ASSERT(raised_n == 5 && raised_virq == 52 && raised_flags == 0U);

    /* A line released while held is not delivered. */
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 5);
    TEST_ASSERT(virq_release(m, 41, VIRQ_SRC_DM) == 0);
    window_end();
    TEST_ASSERT(raised_n == 5 && armed_t == NULL);
}

/* HV-036: reset/destroy drop the throttle and what it held. */
static void test_throttle_reset(void)
{
    struct vm *m = &vm[1];
    struct hv_timer *t;

    reset();
    virq_throttle(m, 100);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 1);
    t = armed_t;
    virq_throttle_reset(m);
    TEST_ASSERT(del_n == 1 && t->pcpu == HV_TIMER_IDLE);
    /* An expiry that had already unlinked the timer finds nothing. */
    t->fn(t);
    TEST_ASSERT(raised_n == 1 && armed_n == 1);
    /* Unthrottled again. */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 3 && armed_n == 1);
}

int main(void)
{
    test_ownership();
    test_route();
    test_edge();
    test_level();
    test_ptdev_eoi();
    test_throttle_edge();
    test_throttle_level();
    test_throttle_reset();

    printf("virq %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

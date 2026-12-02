/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-050: the per-pCPU deadline queues (ADR-0041) -- order, re-arming,
 * reprogramming only on a head change, del of another pCPU's queue,
 * expiry and callbacks that add or delete timers. Single-threaded: the
 * locking of a del racing the owner is reviewed, not tested here. */
#include <hv_timer.h>
#include "host_test.h"

int tests_run, tests_failed;

static u64 now, prog;           /* the clock, the last programmed deadline */
static int progs;               /* programming count */

u64 cpu_arch_now(void) { return now; }
void cpu_arch_timer_program(u64 dl) { prog = dl; progs++; }

static struct hv_timer *ran[8];
static int nran;
static void rec(struct hv_timer *t) { ran[nran++] = t; }

static struct hv_timer a, b, c, d;

static void reset(void)
{
    hv_timer_del(&a); hv_timer_del(&b); hv_timer_del(&c); hv_timer_del(&d);
    a = HV_TIMER_INIT(rec); b = HV_TIMER_INIT(rec);
    c = HV_TIMER_INIT(rec); d = HV_TIMER_INIT(rec);
    nran = 0; progs = 0; prog = 0; now = 0;
}

/* Periodic use: re-add itself 100 after now (hv_timer.h); and one that
 * deletes b. */
static void periodic(struct hv_timer *t) { rec(t); hv_timer_add(t, 0, cpu_arch_now() + 100); }
static void kill_b(struct hv_timer *t) { rec(t); hv_timer_del(&b); }
/* A slow callback: the clock passes b's deadline while it runs. */
static void slow(struct hv_timer *t) { rec(t); now = 100; }

int main(void)
{
    /* Out-of-order adds run in deadline order; equal deadlines first-added
     * first; only a new head reprograms. */
    reset();
    hv_timer_add(&a, 0, 30);
    TEST_ASSERT(progs == 1 && prog == 30 && a.pcpu == 0);
    hv_timer_add(&b, 0, 10);
    TEST_ASSERT(progs == 2 && prog == 10);
    hv_timer_add(&c, 0, 20);
    hv_timer_add(&d, 0, 20);
    TEST_ASSERT(progs == 2);
    now = 25;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 3 && ran[0] == &b && ran[1] == &c && ran[2] == &d);
    TEST_ASSERT(prog == 30 && b.pcpu == HV_TIMER_IDLE && d.pcpu == HV_TIMER_IDLE && a.pcpu == 0);
    /* Nothing due: reprogram the head anyway (the interrupt was early). */
    progs = 0;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 3 && progs == 1 && prog == 30);
    /* Empty: off. */
    now = 30;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 4 && ran[3] == &a && prog == ~0ULL);

    /* Re-adding moves a timer; the head moving later reprograms too. */
    reset();
    hv_timer_add(&a, 0, 10);
    hv_timer_add(&b, 0, 20);
    hv_timer_add(&a, 0, 30);            /* head: a -> b */
    TEST_ASSERT(progs == 2 && prog == 20);
    hv_timer_add(&a, 0, 40);            /* not the head: nothing to do */
    TEST_ASSERT(progs == 2);
    hv_timer_add(&b, 0, 15);            /* still the head, earlier */
    TEST_ASSERT(progs == 3 && prog == 15);
    now = 100;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 2 && ran[0] == &b && ran[1] == &a);

    /* Two queues; del from anywhere, without reprogramming; del of an idle
     * timer is a no-op. */
    reset();
    hv_timer_add(&a, 0, 10);
    hv_timer_add(&b, 1, 5);
    TEST_ASSERT(b.pcpu == 1);
    progs = 0;
    hv_timer_del(&a);
    hv_timer_del(&a);
    hv_timer_del(&c);
    TEST_ASSERT(progs == 0 && a.pcpu == HV_TIMER_IDLE);
    now = 50;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 0 && prog == ~0ULL);
    hv_timer_expire(1);
    TEST_ASSERT(nran == 1 && ran[0] == &b);
    /* A timer moved to another queue leaves the first. */
    hv_timer_add(&c, 0, 60);
    hv_timer_add(&c, 1, 70);
    now = 80;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 1);
    hv_timer_expire(1);
    TEST_ASSERT(nran == 2 && ran[1] == &c);

    /* Callbacks: a periodic one re-arms (and does not run twice in one
     * expiry); one deleting a later due timer stops it from running. */
    reset();
    a.fn = periodic;
    hv_timer_add(&a, 0, 100);
    now = 150;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 1 && a.pcpu == 0 && a.deadline == 250 && prog == 250);
    now = 450;                          /* late: runs once, not per missed period */
    hv_timer_expire(0);
    TEST_ASSERT(nran == 2 && a.deadline == 550 && prog == 550);
    reset();
    a.fn = kill_b;
    hv_timer_add(&a, 0, 10);
    hv_timer_add(&b, 0, 20);
    now = 30;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 1 && ran[0] == &a && b.pcpu == HV_TIMER_IDLE && prog == ~0ULL);
    /* One clock reading per expiry (what bounds the loop): b, due only
     * after a's callback advanced the clock, waits for the next one. */
    reset();
    a.fn = slow;
    hv_timer_add(&a, 0, 10);
    hv_timer_add(&b, 0, 50);
    now = 20;
    hv_timer_expire(0);
    TEST_ASSERT(nran == 1 && b.pcpu == 0 && prog == 50);

    printf("hv_timer %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

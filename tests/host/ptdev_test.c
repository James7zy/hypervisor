/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-019/common host test: the passthrough interrupt table (ptdev.c) on top
 * of the real virq core and ownership table. The arch hooks record every
 * raise and every physical release, so a wrong target, a duplicate delivery
 * or a missed release cannot pass on return codes alone.
 */
#include <ptdev.h>
#include <virq.h>
#include <irq_owner.h>
#include <vm.h>
#include <percpu.h>
#include "host_test.h"

int tests_run;
int tests_failed;

struct vm vm[NR_VMS];

static u32 raised_n;
static struct vcpu *raised_v;
static u32 raised_virq;
static u32 hw_eoi_n;
static u32 hw_eoi_phys;

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    if (virq < 32U || virq > 1019U)
        return NULL;
    return &m->vcpu[0];
}

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)flags;
    raised_n++;
    raised_v = v;
    raised_virq = virq;
}

/* HV-036: never throttled here (virq_test covers it); link stubs only. */
u64 cpu_arch_now(void) { return 0; }
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline)
{
    (void)t; (void)pcpu; (void)deadline;
}
void hv_timer_del(struct hv_timer *t) { (void)t; }

void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m;
    hw_eoi_n++;
    hw_eoi_phys = phys;
}

/* HV-019/ARM: the arch configures (or refuses) the physical source. */
static u32 bind_n, unbind_n, unbind_phys;
static u32 refuse_phys = 999U;  /* e.g. not a source this arch can pass through */

int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)m; (void)virt; (void)level;
    if (phys == refuse_phys)
        return -1;
    bind_n++;
    return 0;
}

void vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)virt;
    unbind_n++;
    unbind_phys = phys;
}

bool vm_is_service(const struct vm *v)
{
    return v->id == 0U;
}

static u64 owner_word(u8 owner, u8 vmid)
{
    return (u64)owner | ((u64)vmid << 8);
}

static void setup(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i };
        virq_init(&vm[i]);
    }
    irq_owner_reset();
    TEST_ASSERT(irq_owner_claim(33, IRQ_OWNER_HYP, 0) == 0);
}

static void test_assign_rejects(void)
{
    struct vm *m = &vm[1];

    TEST_ASSERT(ptdev_assign(m, IRQ_OWNER_MAX, 40, true) != 0);
    TEST_ASSERT(ptdev_assign(m, 33, 40, true) != 0);          /* EL2's own */
    /* A virq the arch cannot route: the physical claim is rolled back. */
    TEST_ASSERT(ptdev_assign(m, 100, 20, true) != 0);
    TEST_ASSERT(irq_owner_query(100) == IRQ_OWNER_UNASSIGNED);
    /* A line the device model already drives belongs to it. */
    TEST_ASSERT(virq_pulse(m, 45, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(ptdev_assign(m, 100, 45, true) != 0);
    TEST_ASSERT(irq_owner_query(100) == IRQ_OWNER_UNASSIGNED);
    /* HV-019/ARM: the arch refuses the source: both claims rolled back. */
    TEST_ASSERT(ptdev_assign(m, 999, 46, true) != 0);
    TEST_ASSERT(irq_owner_query(999) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(virq_claim(m, 46, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(bind_n == 0 && unbind_n == 0);
}

static void test_assign(void)
{
    TEST_ASSERT(ptdev_assign(&vm[1], 100, 40, true) == 0);
    TEST_ASSERT(bind_n == 1);
    TEST_ASSERT(irq_owner_query(100) == owner_word(IRQ_OWNER_USER_VM, 1));
    TEST_ASSERT(ptdev_assign(&vm[0], 101, 41, true) == 0);
    TEST_ASSERT(irq_owner_query(101) == owner_word(IRQ_OWNER_SERVICE, 0));
    /* One physical source, one binding; one virq, one source. */
    TEST_ASSERT(ptdev_assign(&vm[2], 100, 50, true) != 0);
    TEST_ASSERT(ptdev_assign(&vm[1], 102, 40, false) != 0);
    TEST_ASSERT(irq_owner_query(102) == IRQ_OWNER_UNASSIGNED);
    /* The device model may not drive a passthrough line. */
    TEST_ASSERT(virq_pulse(&vm[1], 40, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(raised_n == 1);          /* only test_assign_rejects' pulse */
}

static void test_level(void)
{
    struct vm *m = &vm[1];

    raised_n = 0;
    TEST_ASSERT(!ptdev_irq(200));        /* not passed through */
    TEST_ASSERT(raised_n == 0);

    TEST_ASSERT(ptdev_irq(100));
    TEST_ASSERT(raised_n == 1 && raised_v == &m->vcpu[0] && raised_virq == 40);
    /* The line is held asserted: driving it high again delivers nothing. */
    TEST_ASSERT(virq_set_level(m, 40, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 1);
    /* Arriving again means the guest already deactivated it through a
     * hardware link (no EOI seen): a fresh delivery, not a swallowed one. */
    TEST_ASSERT(ptdev_irq(100));
    TEST_ASSERT(raised_n == 2);

    /* A software EOI: no resample, the physical source is released. */
    virq_eoi(m, 40);
    TEST_ASSERT(raised_n == 2);
    TEST_ASSERT(hw_eoi_n == 1 && hw_eoi_phys == 100);
    virq_eoi(m, 40);                     /* nothing active: nothing to release */
    TEST_ASSERT(hw_eoi_n == 1);
    TEST_ASSERT(ptdev_irq(100));
    TEST_ASSERT(raised_n == 3);

    /* VM0's binding delivers to VM0. */
    TEST_ASSERT(ptdev_irq(101));
    TEST_ASSERT(raised_n == 4 && raised_v == &vm[0].vcpu[0] && raised_virq == 41);
}

static void test_edge(void)
{
    struct vm *m = &vm[1];

    raised_n = 0;
    hw_eoi_n = 0;
    TEST_ASSERT(ptdev_assign(m, 103, 43, false) == 0);
    TEST_ASSERT(ptdev_irq(103) && ptdev_irq(103));
    TEST_ASSERT(raised_n == 2 && raised_virq == 43);
    virq_eoi(m, 43);
    TEST_ASSERT(hw_eoi_n == 0);          /* edges hold nothing */
}

static void test_release(void)
{
    struct vm *m = &vm[1];

    hw_eoi_n = 0;
    TEST_ASSERT(ptdev_release(&vm[0], 100) != 0);   /* not VM0's binding */
    TEST_ASSERT(ptdev_release(m, 200) != 0);        /* no binding at all */

    /* 100 is active (last delivered, never EOI'd). Releasing it must NOT
     * let the source go: with no binding behind it, an unmasked level
     * source would storm (ACRN masks the pin on removal). */
    TEST_ASSERT(ptdev_release(m, 100) == 0);
    TEST_ASSERT(hw_eoi_n == 0);
    /* ...the arch quiesces it instead (HV-019/ARM). */
    TEST_ASSERT(unbind_n == 1 && unbind_phys == 100);
    TEST_ASSERT(irq_owner_query(100) == IRQ_OWNER_UNASSIGNED);
    raised_n = 0;
    TEST_ASSERT(!ptdev_irq(100));
    TEST_ASSERT(raised_n == 0);
    TEST_ASSERT(ptdev_release(m, 100) != 0);
    /* The virq line is free again, and low: a new binding delivers. */
    TEST_ASSERT(ptdev_assign(m, 104, 40, true) == 0);
    TEST_ASSERT(ptdev_irq(104));
    TEST_ASSERT(raised_n == 1 && raised_virq == 40);

    /* An edge binding released; a pulse racing the release (it copied the
     * entry before) must not re-claim the freed line for PTDEV. */
    TEST_ASSERT(ptdev_release(m, 103) == 0);
    TEST_ASSERT(virq_pulse(m, 43, VIRQ_SRC_PTDEV) != 0);
    TEST_ASSERT(virq_pulse(m, 43, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(hw_eoi_n == 0);
}

static void test_full(void)
{
    struct vm *m = &vm[2];
    u32 n = 0;

    /* Bindings now: 101 (VM0), 104 (VM1). Fill the rest of the table. */
    while (ptdev_assign(m, 300U + n, 300U + n, false) == 0)
        n++;
    TEST_ASSERT(n == PTDEV_MAX - 2U);
    /* The refused one left nothing claimed behind. */
    TEST_ASSERT(irq_owner_query(300U + n) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(virq_claim(m, 300U + n, VIRQ_SRC_DM, false) == 0);
    /* Releasing one frees its slot. */
    TEST_ASSERT(ptdev_release(m, 300) == 0);
    TEST_ASSERT(ptdev_assign(m, 300, 300, false) == 0);
}

/* HV-048: what vm_reset and vm_destroy do with a VM's bindings. Before:
 * 101 (VM0); 104 -> 40 level (VM1); 300..313 edge (VM2): all 16 slots. */
static void test_vm_teardown(void)
{
    struct vm *m = &vm[1];

    TEST_ASSERT(ptdev_release(&vm[2], 312) == 0);       /* the table is full: */
    TEST_ASSERT(ptdev_release(&vm[2], 313) == 0);       /* two free slots */
    TEST_ASSERT(ptdev_assign(m, 105, 50, true) == 0);
    TEST_ASSERT(ptdev_assign(m, 106, 51, false) == 0);
    /* 104 delivered, never EOI'd: the old guest's EOI will never come. */
    raised_n = 0;
    TEST_ASSERT(ptdev_irq(104) && raised_n == 1);

    bind_n = unbind_n = 0;
    hw_eoi_n = 0;
    ptdev_reset_vm(m);
    TEST_ASSERT(unbind_n == 3 && bind_n == 3);          /* VM1's three, quiesced and set up again */
    /* The line was lowered: driving it high is a fresh assertion... */
    raised_n = 0;
    TEST_ASSERT(virq_set_level(m, 40, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 1 && raised_virq == 40);
    TEST_ASSERT(virq_set_level(m, 40, VIRQ_SRC_PTDEV, false) == 0);
    /* ...nothing is held, so a late EOI releases nothing, and the source
     * arriving again delivers to the next guest. */
    virq_eoi(m, 40);
    TEST_ASSERT(hw_eoi_n == 0);
    raised_n = 0;
    TEST_ASSERT(ptdev_irq(104) && raised_n == 1 && raised_virq == 40);
    TEST_ASSERT(irq_owner_query(104) == owner_word(IRQ_OWNER_USER_VM, 1));

    /* A source the arch no longer accepts is released, not left half set up. */
    refuse_phys = 105U;
    ptdev_reset_vm(m);
    refuse_phys = 999U;
    TEST_ASSERT(irq_owner_query(105) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(ptdev_release(m, 105) != 0);
    TEST_ASSERT(virq_claim(m, 50, VIRQ_SRC_DM, true) == 0);
    TEST_ASSERT(irq_owner_query(104) == owner_word(IRQ_OWNER_USER_VM, 1));

    /* Destroy: every VM1 binding goes, quiesced; VM0's and VM2's stay. */
    unbind_n = 0;
    ptdev_release_vm(m);
    TEST_ASSERT(unbind_n == 2);                         /* 104, 106 */
    TEST_ASSERT(irq_owner_query(104) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(irq_owner_query(106) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(!ptdev_irq(104) && !ptdev_irq(106));
    TEST_ASSERT(irq_owner_query(101) == owner_word(IRQ_OWNER_SERVICE, 0));
    TEST_ASSERT(ptdev_irq(300));
    /* The freed lines and slots are usable again. */
    TEST_ASSERT(ptdev_assign(m, 104, 40, true) == 0);
}

int main(void)
{
    setup();
    test_assign_rejects();
    test_assign();
    test_level();
    test_edge();
    test_release();
    test_full();
    test_vm_teardown();

    printf("ptdev %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

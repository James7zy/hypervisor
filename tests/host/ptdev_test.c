/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: the passthrough interrupt table (ptdev.c) on top
 * of the real virq core and ownership table. The arch hooks record every
 * raise and every physical release, so a wrong target, a duplicate delivery
 * or a missed release cannot pass on return codes alone.
 */
#include <ptdev.h>
#include <virq.h>
#include <irq_owner.h>
#include <vm.h>
#include <percpu.h>
#include <vm_config.h>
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

/* never throttled here (virq_test covers it); link stubs only. */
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

/* the arch configures (or refuses) the physical source. */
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

/* as arm64's: a released line may still be listed HW=1 in its VM */
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)virt;
    unbind_n++;
    unbind_phys = phys;
    return true;
}

static u32 settle_n, settle_gen;
static struct vm *settle_vm;
void vm_arch_ptdev_settle(struct vm *m, u32 gen)
{
    settle_n++;
    settle_vm = m;
    settle_gen = gen;
}

/* the arch's MSI remapping, recording; it hands back a message
 * that names the slot, as each backend's does. */
static u32 mbind_n, mbind_k, munbind_n, munbind_k, mbind_data, mbind_idx;
static u64 mbind_addr;
static struct vm *mbind_vm;
static bool mrefuse;

int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    (void)bdf;
    mbind_n++;
    mbind_k = k;
    mbind_addr = addr;
    mbind_vm = m;
    mbind_idx = idx;
    mbind_data = data;
    if (mrefuse)
        return -1;
    *paddr = 0xFEE00000U;
    *pdata = 0x48U + k;
    return 0;
}

void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k)
{
    (void)bdf; (void)idx;
    munbind_n++;
    munbind_k = k;
}
void sched_wake(struct vcpu *v) { (void)v; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }

static u32 inj_n;
static struct vm *inj_vm;
static u64 inj_addr, inj_data, inj_devid;

int vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid)
{
    inj_n++;
    inj_vm = m;
    inj_addr = addr;
    inj_data = data;
    inj_devid = devid;
    return 0;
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
    /* the arch refuses the source: both claims rolled back. */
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
    /* ...the arch quiesces it instead. */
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

/* what vm_reset and vm_destroy do with a VM's bindings. Before:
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

/* the drain decision (vm_arch_ptdev_unbind true); hypercall_test drives
 * it through the hypercalls and destroy. */
static void test_drain(void)
{
    static const struct vm_config cfg = { .nr_vcpus = 2 };     /* both on pCPU 0 */
    struct vm *a = &vm[1], *b = &vm[2];
    struct vcpu *v = &a->vcpu[1];

    a->config = &cfg;
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        a->vcpu[i] = (struct vcpu){ .owner = a, .vcpu_idx = i, .state = VCPU_OFF };
    v->state = VCPU_RUNNING;
    percpu[0].cur_vcpu = v;
    settle_n = 0;
    ptdev_settle(400);
    ptdev_settle(IRQ_OWNER_MAX);
    TEST_ASSERT(settle_n == 0U);                        /* nothing released */

    TEST_ASSERT(ptdev_assign(a, 400, 400, true) == 0);
    TEST_ASSERT(ptdev_release(a, 400) == 0);
    ptdev_settle(400);
    TEST_ASSERT(settle_n == 1U && settle_vm == a && settle_gen == a->pt_gen);
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == PTDEV_EBUSY);
    /* a refused assign back to a (its line taken) leaves the record: b
     * still waits */
    TEST_ASSERT(virq_claim(a, 400, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(ptdev_assign(a, 400, 400, true) != 0);
    TEST_ASSERT(virq_release(a, 400, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == PTDEV_EBUSY);
    TEST_ASSERT(irq_owner_query(400) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(virq_claim(b, 400, VIRQ_SRC_DM, false) == 0 &&
                virq_release(b, 400, VIRQ_SRC_DM) == 0);  /* nor the line */
    v->state = VCPU_ON_PENDING;                         /* its load starts empty */
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == 0);
    TEST_ASSERT(ptdev_release(b, 400) == 0);            /* b runs nowhere */
    v->state = VCPU_RUNNING;

    /* a reset rebinds to the same VM: nothing recorded */
    TEST_ASSERT(ptdev_assign(a, 400, 400, true) == 0);
    ptdev_reset_vm(a);
    settle_n = 0;
    ptdev_settle(400);
    TEST_ASSERT(settle_n == 0U);
    TEST_ASSERT(ptdev_release(a, 400) == 0);
    v->pt_seen = a->pt_gen;
    /* checked since: a VM whose line is taken is refused, the record
     * stays and still lets the next one have it */
    TEST_ASSERT(virq_claim(&vm[0], 400, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(ptdev_assign(&vm[0], 400, 400, true) != 0);
    TEST_ASSERT(virq_release(&vm[0], 400, VIRQ_SRC_DM) == 0);
    settle_n = 0;
    ptdev_settle(400);
    TEST_ASSERT(settle_n == 1U);                        /* the record stayed */
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == 0);
    settle_n = 0;
    ptdev_settle(400);
    TEST_ASSERT(settle_n == 0U);                        /* the record went */
    TEST_ASSERT(ptdev_release(b, 400) == 0);
    percpu[0].cur_vcpu = NULL;
}

/* the stop's two stores, in its order */
const volatile void *host_load_at;
static struct vcpu *stopped;
void host_load_hook(void)
{
    stopped->leaving = 1U;
    stopped->state = VCPU_OFF;
}

/* a vCPU another's stop set OFF while it ran (`leaving`) may still run its
 * guest: no other VM gets the line till its pCPU has left. */
static void test_drain_stopped(void)
{
    struct vm *a = &vm[1], *b = &vm[2];
    struct vcpu *v = &a->vcpu[1];                       /* test_drain's fixture */

    v->state = VCPU_RUNNING;
    v->leaving = 0U;
    percpu[0].cur_vcpu = v;
    TEST_ASSERT(ptdev_assign(a, 400, 400, true) == 0);
    TEST_ASSERT(ptdev_release(a, 400) == 0);
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == PTDEV_EBUSY);   /* not checked since */

    /* the stop comes after a look at `leaving`, if that is the first one */
    stopped = v;
    host_load_at = &v->leaving;
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == PTDEV_EBUSY ||
                !"a line given away on a leaving read before the state");
    host_load_at = NULL;
    host_load_hook();
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == PTDEV_EBUSY ||
                !"a line given away while its stopped guest may still run");
    TEST_ASSERT(irq_owner_query(400) == IRQ_OWNER_UNASSIGNED);     /* nothing taken */
    TEST_ASSERT(virq_claim(b, 400, VIRQ_SRC_DM, false) == 0 &&
                virq_release(b, 400, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(ptdev_assign(a, 400, 400, true) == 0);             /* back to its own VM */
    TEST_ASSERT(ptdev_release(a, 400) == 0);
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == PTDEV_EBUSY);
    v->leaving = 0U;
    TEST_ASSERT(ptdev_assign(b, 400, 400, true) == 0 ||
                !"a line refused after its stopped guest left");
    TEST_ASSERT(ptdev_release(b, 400) == 0);
    percpu[0].cur_vcpu = NULL;
}

/* ADR-0044: the MSI bindings. */
static void test_msi(void)
{
    struct vm *m = &vm[1];
    u64 pa = 0;
    u32 pd = 0;

    /* A first binding: a free slot, the arch's message for the device. */
    TEST_ASSERT(ptdev_msi_set(m, 0x20, 0, 0xFEE01000U, 0x41, &pa, &pd) == 1);
    TEST_ASSERT(mbind_n == 1 && mbind_k == 0 && pa == 0xFEE00000U && pd == 0x48U);
    /* The guest moves it: the same slot, the device left alone. */
    TEST_ASSERT(ptdev_msi_set(m, 0x20, 0, 0xFEE02000U, 0x42, &pa, &pd) == 0);
    TEST_ASSERT(mbind_n == 2 && mbind_k == 0 && mbind_addr == 0xFEE02000U);
    /* Another vector, another VM's function: other slots. */
    TEST_ASSERT(ptdev_msi_set(m, 0x20, 1, 0xFEE01000U, 0x43, &pa, &pd) == 1 && mbind_k == 1);
    TEST_ASSERT(ptdev_msi_set(&vm[2], 0x20, 0, 0xFEE01000U, 0x44, &pa, &pd) == 1 && mbind_k == 2);
    /* Arrival: the guest's latest message, to the binding's VM, outside
     * the lock; the DeviceID is the BDF. */
    TEST_ASSERT(ptdev_msi_irq(0));
    TEST_ASSERT(inj_n == 1 && inj_vm == m && inj_addr == 0xFEE02000U && inj_data == 0x42U &&
                inj_devid == 0x20U);
    TEST_ASSERT(ptdev_msi_irq(2) && inj_vm == &vm[2]);
    TEST_ASSERT(!ptdev_msi_irq(3) && !ptdev_msi_irq(PTDEV_MSI_MAX) && inj_n == 2);

    /* Refused when new: nothing is left, nothing to unbind. */
    mrefuse = true;
    munbind_n = 0;
    TEST_ASSERT(ptdev_msi_set(m, 0x28, 0, 0x1000U, 0, &pa, &pd) == -1);
    TEST_ASSERT(munbind_n == 0 && mbind_k == 3);
    /* Refused on a rebind: the old message is not kept either. */
    TEST_ASSERT(ptdev_msi_set(m, 0x20, 1, 0x1000U, 0, &pa, &pd) == -1);
    TEST_ASSERT(munbind_n == 1 && munbind_k == 1 && !ptdev_msi_irq(1));
    mrefuse = false;
    TEST_ASSERT(ptdev_msi_set(m, 0x20, 1, 0xFEE01000U, 0x43, &pa, &pd) == 1 && mbind_k == 1);

    /* Disabled: that vector only. */
    munbind_n = 0;
    ptdev_msi_clear(m, 0x20, 1);
    TEST_ASSERT(munbind_n == 1 && munbind_k == 1 && !ptdev_msi_irq(1) && ptdev_msi_irq(0));
    ptdev_msi_clear(m, 0x20, 1);
    TEST_ASSERT(munbind_n == 1);

    /* retarget binds each live vector of that VM again, with
     * the guest's latest message and its own slot -- not the one cleared
     * just before, not another VM's -- and frees and unbinds nothing; a
     * refusal there (none is expected) leaves the binding as it was. */
    mbind_n = 0;
    ptdev_msi_retarget(m);
    TEST_ASSERT(mbind_n == 1 && mbind_vm == m && mbind_k == 0 && mbind_idx == 0 &&
                mbind_addr == 0xFEE02000U && mbind_data == 0x42U && munbind_n == 1);
    mbind_n = 0;
    ptdev_msi_retarget(&vm[2]);
    TEST_ASSERT(mbind_n == 1 && mbind_vm == &vm[2] && mbind_k == 2 && mbind_data == 0x44U);
    mrefuse = true;
    ptdev_msi_retarget(m);
    mrefuse = false;
    TEST_ASSERT(munbind_n == 1 && ptdev_msi_irq(0) && inj_data == 0x42U);
    mbind_n = 0;
    ptdev_msi_retarget(&vm[0]);
    TEST_ASSERT(mbind_n == 0);

    /* Full: 64 slots in all, the next refused before the arch is asked. */
    u32 n = 0;

    while (ptdev_msi_set(&vm[2], 0x30, n, 0xFEE00000U, n, &pa, &pd) == 1)
        n++;
    TEST_ASSERT(n == PTDEV_MSI_MAX - 2U);           /* VM1's 0x20.0, VM2's 0x20.0 */
    mbind_n = 0;
    TEST_ASSERT(ptdev_msi_set(&vm[2], 0x30, n, 0xFEE00000U, n, &pa, &pd) == -1 && mbind_n == 0);
    /* An existing binding still rebinds in a full table. */
    TEST_ASSERT(ptdev_msi_set(&vm[2], 0x30, 0, 0xFEE03000U, 0, &pa, &pd) == 0);

    /* Deassign: every vector of that function of that VM, no other. */
    munbind_n = 0;
    ptdev_msi_release_dev(&vm[2], 0x30);
    TEST_ASSERT(munbind_n == n && ptdev_msi_irq(0) && ptdev_msi_irq(2));
    TEST_ASSERT(ptdev_msi_set(&vm[2], 0x30, 0, 0xFEE00000U, 0, &pa, &pd) == 1 && mbind_k == 1);

    /* Reset and destroy: all of the VM's MSI bindings, INTx as before. */
    munbind_n = 0;
    ptdev_reset_vm(m);
    TEST_ASSERT(munbind_n == 1 && !ptdev_msi_irq(0) && ptdev_msi_irq(2));
    TEST_ASSERT(ptdev_msi_set(m, 0x20, 0, 0xFEE01000U, 0x41, &pa, &pd) == 1);
    munbind_n = 0;
    ptdev_release_vm(&vm[2]);
    TEST_ASSERT(munbind_n == 2 && !ptdev_msi_irq(1) && !ptdev_msi_irq(2));
    TEST_ASSERT(ptdev_msi_irq(mbind_k));            /* VM1's is untouched */
    ptdev_release_vm(m);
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
    test_drain();
    test_drain_stopped();
    test_msi();

    printf("ptdev %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

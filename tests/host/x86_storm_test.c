/* SPDX-License-Identifier: BSD-3-Clause */
/* A passed-through device that interrupts without end takes no time of the
 * VM that shares its pCPU, and none of its interrupts is lost: the real
 * ptdev.c, virq.c, vm_x86.c, vintr.c, ioapic.c and vLAPICs on a model of the
 * hardware between them.
 *
 * The model: each pCPU's LAPIC has an IRR and a TPR and hands over the
 * highest vector the TPR lets through. The device's INTx line is a level; a
 * pin that is open fires while it is high, at the LAPIC its last route
 * (x86_iommu_rte) names.
 *
 * VM0 has a vCPU on pCPU0 and 1, VM1 on pCPU0 and 2, VM2 two on pCPU2. Each
 * case counts the interrupts a pCPU takes while a vCPU of another VM than the
 * device's is current there (`foreign`). A guest that takes a vector looks at
 * its devices: what they raised so far is handled. An event that is not when
 * nothing is left to do was lost.
 * argv[1]: run only the cases whose name begins with it. */
#include <stdio.h>
#include <string.h>
#include "host_test.h"
#include <cpu.h>
#include <irq_owner.h>
#include <iommu.h>
#include <pci.h>
#include <percpu.h>
#include <ptdev.h>
#include <sched.h>
#include <virq.h>
#include <vm.h>
#include <vm_config.h>
#include "../../hypervisor/arch/x86/common/ioapic.h"
#include "../../hypervisor/arch/x86/common/vendor.h"
#include "../../hypervisor/arch/x86/common/vintr.h"
#include "../../hypervisor/arch/x86/common/vlapic.h"
#include "../../hypervisor/arch/x86/common/x86.h"

int tests_run, tests_failed;

#ifndef X86_TPR
#define X86_TPR 0U              /* what lapic_enable writes without one */
#endif

#define A   PCI_BDF(0, 4, 0)    /* VM1's */
#define B   PCI_BDF(0, 6, 0)    /* VM1's */
#define C   PCI_BDF(0, 5, 0)    /* VM0's */
#define GSI_A 20U               /* A's INTx at the host, pin PIN of VM1 */
#define GSI_C 21U
#define PIN   16U
#define PIN_C 17U

const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .nr_vcpus = 2, .vcpu_pcpu = { 0, 1 }, .arch.pt = { { C, PIN_C, GSI_C } } },
    [1] = { .nr_vcpus = 2, .vcpu_pcpu = { 0, 2 }, .arch.pt = { { A, PIN, GSI_A }, { B, 0, 0 } } },
    [2] = { .nr_vcpus = 2, .vcpu_pcpu = { 2, 2 } },
};
struct vm vm[NR_VMS];
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
u8 x86_apic_id[NR_CPUS] = { 7, 3, 9, 1 };       /* no pCPU's own number */
bool x86_pi;
const char x86_virt_name[] = "FAKE";
struct pci_pdev pci_pdevs[PCI_PDEV_MAX] = { { .bdf = A }, { .bdf = B }, { .bdf = C } };
u32 pci_n_pdevs = 3;

#define V(m, i) (&vm[m].vcpu[i])
static bool guest_if[NR_VMS][VCPUS_PER_VM];     /* its IF */

/* ---- the rest of the hypervisor --------------------------------------- */
u64  x86_guest_rflags(const struct vcpu *v) { return guest_if[v->owner->id][v->vcpu_idx] ? RFLAGS_IF : 0U; }
void x86_guest_sipi(struct vcpu *v, u32 vec) { (void)v; (void)vec; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *c) { x86_vcpu_reset(v, c); }
void cpu_arch_kick(u32 p) { (void)p; }          /* no one waits in a guest here */
void x86_pi_notify(u32 p) { (void)p; }
void hv_timer_add(struct hv_timer *t, u32 p, u64 d) { (void)t; (void)p; (void)d; }
void hv_timer_del(struct hv_timer *t) { (void)t; }
int  printk(const char *f, ...) { (void)f; return 0; }
u64  cpu_arch_now(void) { return 0; }
u64  cpu_arch_timer_freq(void) { return 1000000000ULL; }
bool vm_is_service(const struct vm *m) { return m->id == 0U; }
int  iommu_assign(struct vm *m, u32 dev) { (void)m; (void)dev; return 0; }
void iommu_vm_release(struct vm *m) { (void)m; }
int  pci_pt_vbdf_free(const struct pci_vdev *h, u32 n, const struct pci_pdev *p, u32 r)
{ (void)h; (void)n; (void)r; return p->bdf; }
int  pci_vdev_assign(struct pci_vdev *v, struct vm *m, const struct pci_pdev *p)
{ *v = (struct pci_vdev){ .p = p, .m = m, .vbdf = p->bdf }; return 0; }
void pci_vdev_drop(struct pci_vdev *v) { *v = (struct pci_vdev){ 0 }; }

/* ---- the hardware ----------------------------------------------------- */
static u32 irr[NR_CPUS][8];
static u32 owner[256];                          /* the VM whose device sent the vector last */
static u32 taken[NR_CPUS], foreign[NR_CPUS];
static u32 ioapic_win[8] __attribute__((aligned(16)));
static u8  pin_apic[IOAPIC_PINS_MAX];
static u32 routes;
static bool line[2];                            /* GSI_A's, GSI_C's */

static u32 pcpu_of(u32 apic)
{
    for (u32 p = 0; p < NR_CPUS; p++)
        if (x86_apic_id[p] == apic)
            return p;
    TEST_ASSERT(!"an interrupt to no LAPIC");
    return 0;
}
static void lapic_set(u32 apic, u32 vec, u32 vmid)
{
    irr[pcpu_of(apic)][vec / 32U] |= 1U << (vec % 32U);
    owner[vec] = vmid;
}
u64 x86_iommu_rte(u32 pin, u64 rte)
{
    pin_apic[pin] = (u8)(rte >> 56);
    routes++;
    return rte;
}
void x86_iommu_msi_clear(u16 bdf, u32 idx, u32 k) { (void)bdf; (void)idx; (void)k; }
static void lines(void)                         /* the open pins whose line is high */
{
    for (u32 i = 0; i < 2U; i++)
        if (line[i] && !x86_ioapic_masked(GSI_A + i))
            lapic_set(pin_apic[GSI_A + i], X86_VEC_GSI + GSI_A + i, i == 0U ? 1U : 0U);
}
static int highest(u32 p)                       /* the vector p's LAPIC hands over, or -1 */
{
    for (u32 v = 255U; v / 16U > X86_TPR / 16U; v--)
        if ((irr[p][v / 32U] >> (v % 32U) & 1U) != 0U)
            return (int)v;
    return -1;
}
static bool take(u32 p)                         /* x86_irq on p, for one interrupt */
{
    int v;

    lines();
    v = highest(p);
    if (v < 0)
        return false;
    irr[p][v / 32] &= ~(1U << (v % 32));
    taken[p]++;
    if (percpu[p].cur_vcpu != NULL && percpu[p].cur_vcpu->owner->id != owner[v])
        foreign[p]++;
    x86_this_percpu = &percpu[p];
    if (v >= (int)X86_VEC_GSI && v < (int)(X86_VEC_GSI + IOAPIC_PINS_MAX)) {
        x86_ioapic_mask((u32)x86_ioapic_gsi((u32)v), true);
        TEST_ASSERT(ptdev_irq((u32)x86_ioapic_gsi((u32)v)));
    } else {
        TEST_ASSERT(!"a vector without a handler");
    }
    return true;
}
static void take_all(void)
{
    for (u32 n = 0, p = 0; p < NR_CPUS && n < 1000U; n++)
        p = take(p) ? 0U : p + 1U;
}

/* ---- the VMs ---------------------------------------------------------- */
/* What a device of a VM raised, and up to where the guest has looked. */
struct src { u32 vm, vec; u32 ev, handled; };
static struct src intx[2];
static u32 got[NR_VMS][256];

static void on(u32 p, struct vcpu *v)           /* v is current on p: sched_loop's part */
{
    struct vcpu *was = percpu[p].cur_vcpu;

    x86_this_percpu = &percpu[p];
    if (was != NULL && was != v && was->state == VCPU_RUNNING)
        was->state = VCPU_RUNNABLE;
    percpu[p].cur_vcpu = v;
    foreign[p] = 0;
    if (v != NULL)
        v->state = VCPU_RUNNING;
}
static void rte(struct vcpu *v, u32 pin, u32 lo)        /* v writes the low half of an RTE */
{
    struct mmio_access a = { .offset = 0, .size = 4, .is_write = true, .data = 0x10U + 2U * pin };

    x86_this_percpu = &percpu[v->owner->config->vcpu_pcpu[v->vcpu_idx]];
    (void)x86_ioapic_mmio(&a, v->owner);
    a = (struct mmio_access){ .offset = 0x10, .size = 4, .is_write = true, .data = lo };
    (void)x86_ioapic_mmio(&a, v->owner);
}
static void looked(struct src *s, u32 m, u32 vec)
{
    if (s->vm == m && s->vec == vec)
        s->handled = s->ev;
}
static void run(struct vcpu *v)                 /* v, current, takes all it can */
{
    struct x86_vlapic *l = x86_vlapic(v);
    u32 m = v->owner->id;
    bool win;
    int vec;

    x86_this_percpu = &percpu[v->owner->config->vcpu_pcpu[v->vcpu_idx]];
    TEST_ASSERT(current_vcpu() == v);
    while ((vec = vlapic_flush(l, guest_if[m][v->vcpu_idx], false, false, &win)) >= 0) {
        got[m][vec]++;
        for (u32 i = 0; i < 2U; i++)
            if (intx[i].vec == (u32)vec && intx[i].vm == m) {
                looked(&intx[i], m, (u32)vec);
                line[i] = false;                /* the driver quiets its device */
            }
        x86_apic_result(v, vlapic_write(l, 0xB0U, 4, 0, 0));
    }
}
static void reset(void)
{
    irq_owner_reset();
    memset(irr, 0, sizeof(irr));
    memset(taken, 0, sizeof(taken));
    memset(foreign, 0, sizeof(foreign));
    memset(got, 0, sizeof(got));
    memset(line, 0, sizeof(line));
    ioapic_win[4] = 0x00170011U;                /* its version: 24 pins */
    x86_ioapic_init((u64)(uintptr_t)ioapic_win, 0);
    for (u32 p = 0; p < NR_CPUS; p++)
        percpu[p] = (struct percpu){ .cpu_id = p, .online = 1 };
    for (u32 i = 0; i < NR_VMS; i++) {
        ptdev_release_vm(&vm[i]);               /* the last case's */
        memset(&vm[i], 0, sizeof(vm[i]));
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
        for (u32 k = 0; k < VCPUS_PER_VM; k++) {
            vm[i].vcpu[k].owner = &vm[i];
            vm[i].vcpu[k].vcpu_idx = k;
            x86_vcpu_destroy(V(i, k));
        }
        for (u32 k = 0; k < vm_configs[i].nr_vcpus; k++) {
            x86_vcpu_reset(V(i, k), &vm_configs[i]);
            (void)vlapic_write(x86_vlapic(V(i, k)), 0xF0U, 4, 0x1FFU, 0);
            V(i, k)->state = VCPU_RUNNABLE;
            guest_if[i][k] = true;
        }
    }
    sched_init();
    for (u32 i = 0; i < NR_VMS; i++)
        TEST_ASSERT(x86_vm_pt_assign(&vm[i]) == 0);
    intx[0] = (struct src){ .vm = 1, .vec = 0x52 };
    intx[1] = (struct src){ .vm = 0, .vec = 0x42 };
    on(0, V(0, 0));
    on(1, V(0, 1));
    on(2, V(1, 1));
    rte(V(1, 1), PIN, 0xA052);                  /* level, low, to vCPU 0 */
    rte(V(0, 0), PIN_C, 0xA042);
    routes = 0;
}

/* ---- INTx -------------------------------------------------------------- */
static void raise_line(u32 i)
{
    intx[i].ev++;
    line[i] = true;
}
/* VM1's vCPU 1 on pCPU2 writes the pin's entry edge and back, which ends the
 * interrupt as an EOI does, and the line is still high. pCPU0 is VM0's. */
static void rewrite(u32 n)
{
    raise_line(0);
    for (u32 i = 0; i < n; i++) {
        take_all();
        rte(V(1, 1), PIN, 0x2052);
        rte(V(1, 1), PIN, 0xA052);
    }
    take_all();
}
static void intx_sibling(void)
{
    rewrite(1000);
    if (foreign[0] > 1U)
        printf("x86_storm: 1000 rewrites of the RTE on pCPU2: %u interrupts in VM0's time on pCPU0\n", foreign[0]);
    TEST_ASSERT(foreign[0] <= 1U);
    TEST_ASSERT(taken[2] >= 999U && foreign[1] == 0U);
    on(0, V(1, 0));                             /* and vCPU 0 still gets it */
    run(V(1, 0));
    TEST_ASSERT(intx[0].handled == 1U);
}
static void intx_asleep(void)
{
    guest_if[1][0] = false;                     /* it halts with IF = 0 */
    V(1, 0)->state = VCPU_BLOCKED;
    rewrite(1000);
    TEST_ASSERT(foreign[0] <= 1U && V(1, 0)->state == VCPU_BLOCKED);
}
/* An EOI on the pCPU the pin goes to: nothing to route again (VT-d would
 * write its entry and invalidate), and every interrupt arrives. */
static void intx_own(void)
{
    on(0, V(1, 0));
    for (u32 i = 1; i <= 100U; i++) {
        raise_line(0);
        take_all();
        run(V(1, 0));
        TEST_ASSERT(intx[0].handled == i);
    }
    TEST_ASSERT(routes == 0U && taken[0] == 100U && !x86_ioapic_masked(GSI_A));
}
/* Single interrupts while the pin wanders: vCPU 1 ends each second one. */
static void intx_single(void)
{
    on(0, V(1, 0));
    for (u32 i = 1; i <= 100U; i++) {
        raise_line(0);
        take_all();
        if (i % 2U == 0U) {
            rte(V(1, 1), PIN, 0x2052);
            rte(V(1, 1), PIN, 0xA052);
            take_all();
        }
        run(V(1, 0));
        TEST_ASSERT(intx[0].handled == i);
    }
}
/* Another VM's pin stays where it is, and a reset brings A's back. */
static void intx_others(void)
{
    rewrite(3);
    raise_line(1);
    take_all();
    run(V(0, 0));
    TEST_ASSERT(intx[1].handled == 1U && pin_apic[GSI_C] == x86_apic_id[0]);
    on(2, NULL);
    line[0] = false;
    ptdev_reset_vm(&vm[1]);
    TEST_ASSERT(pin_apic[GSI_A] == x86_apic_id[0] && !x86_ioapic_masked(GSI_A));
    ptdev_release_vm(&vm[1]);
    TEST_ASSERT(x86_ioapic_masked(GSI_A) && !x86_ioapic_masked(GSI_C));
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    { "intx-sibling", intx_sibling },
    { "intx-asleep", intx_asleep },
    { "intx-own", intx_own },
    { "intx-single", intx_single },
    { "intx-others", intx_others },
};

int main(int argc, char **argv)
{
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int was = tests_failed;

        if (argc > 1 && strncmp(cases[i].name, argv[1], strlen(argv[1])) != 0)
            continue;
        reset();
        cases[i].fn();
        printf("x86_storm %s: %s\n", cases[i].name, tests_failed != was ? "FAIL" : "PASS");
    }
    printf("x86_storm %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

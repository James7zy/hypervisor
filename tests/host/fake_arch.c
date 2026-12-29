/* SPDX-License-Identifier: BSD-3-Clause */
/* see fake_arch.h. The asserts here are the hook-call contract of
 * docs/reference/arch-hook-contract.md as the generic loop must honour it,
 * whatever the test drives. */
#include <stdlib.h>
#include <cpu.h>
#include <vm.h>
#include <pci.h>
#include <sched.h>     /* sched_dump_field */
#include "fake_arch.h"
#include "host_test.h"

struct fake_call fake_log[FAKE_LOG_MAX];
unsigned fake_n;
u64 fake_now;
struct vcpu *fake_resident;
struct fake_arch_ops fake_ops;

static void record(enum fake_hook hook, const struct vcpu *v)
{
    if (fake_n < FAKE_LOG_MAX)
        fake_log[fake_n] = (struct fake_call){ hook, v };
    fake_n++;
}

void fake_reset(void)
{
    fake_n = 0;
    fake_now = 0;
    fake_resident = NULL;
}

void fake_clear_log(void)
{
    fake_n = 0;
}

unsigned fake_count(enum fake_hook hook, const struct vcpu *v)
{
    unsigned n = 0;

    TEST_ASSERT(fake_n <= FAKE_LOG_MAX);    /* else every count reads low */
    for (unsigned i = 0; i < fake_n && i < FAKE_LOG_MAX; i++)
        if (fake_log[i].hook == hook && (v == NULL || fake_log[i].v == v))
            n++;
    return n;
}

/* First entry since CPU_ON is a load (fresh state), every later one a
 * resume (saved state): the loop sets launched after the load. */
void vcpu_arch_load(struct vcpu *v)
{
    record(F_LOAD, v);
    TEST_ASSERT(!v->launched);
    fake_resident = v;
    if (fake_ops.load)
        fake_ops.load(v);
}

void vcpu_arch_resume(struct vcpu *v)
{
    record(F_RESUME, v);
    TEST_ASSERT(v->launched);
    fake_resident = v;
    if (fake_ops.resume)
        fake_ops.resume(v);
    else if (fake_ops.load)
        fake_ops.load(v);
}

/* Only the resident is saved, and only a vCPU that left the hardware still
 * holding its state: RUNNABLE (switch-away, pause exclusion) or BLOCKED_IO
 * (whose block site does not save). BLOCKED was saved by the arch's
 * own block path, OFF is not saved at all: put on either is a bug. */
void vcpu_arch_put(struct vcpu *v)
{
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);

    record(F_PUT, v);
    TEST_ASSERT(v == fake_resident);
    TEST_ASSERT(st == VCPU_RUNNABLE || st == VCPU_BLOCKED_IO);
    if (fake_ops.put)
        fake_ops.put(v);
}

/* Only the resident runs, and only as RUNNING: the second half holds in
 * these single-threaded tests only -- on hardware a remote CPU_OFF can land
 * between the pick and the run. */
void vcpu_arch_run(struct vcpu *v)
{
    record(F_RUN, v);
    TEST_ASSERT(v == fake_resident);
    TEST_ASSERT(__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) == VCPU_RUNNING);
    if (fake_ops.run)
        fake_ops.run(v);
}

/* The completion lands while the vCPU still waits for it: it becomes
 * runnable only after (sched_wake_io). */
void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    record(F_IO_COMPLETE, v);
    TEST_ASSERT(__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) == VCPU_BLOCKED_IO);
    TEST_ASSERT(v->io_wait.active);
    v->io_wait.active = false;      /* as both backends do */
    if (fake_ops.io_complete)
        fake_ops.io_complete(v, value);
}

u64 cpu_arch_now(void) { return fake_now; }
u64 cpu_arch_timer_freq(void) { return 1000; }
void cpu_arch_timer_program(u64 deadline) { (void)deadline; record(F_TIMER_PROGRAM, NULL); }
void cpu_arch_dcache_clean(const void *p, size_t len) { (void)p; (void)len; }
u64 fake_map_ticks;
void *cpu_arch_map_ram(uintptr_t pa, size_t len) { (void)len; fake_now += fake_map_ticks; return (void *)pa; }
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }

/* no case here powers every VM off. */
void cpu_arch_system_off(void)
{
    TEST_ASSERT(!"platform powered off");
    abort();
}

void cpu_arch_sched_dump(u32 pcpu) { (void)pcpu; }
/* a negative field, as x86's "pending -1" */
void vcpu_arch_sched_dump(const struct vcpu *v) { (void)v; sched_dump_field("pending", -1); }

void cpu_arch_kick(u32 pcpu)
{
    record(F_KICK, NULL);
    if (fake_ops.kick)
        fake_ops.kick(pcpu);
}

/* Without an idle op a test did not expect this pCPU to sleep. */
void cpu_arch_idle(void)
{
    record(F_IDLE, NULL);
    TEST_ASSERT(fake_ops.idle != NULL);
    if (fake_ops.idle)
        fake_ops.idle();
}

void cpu_arch_irq_enable(void)
{
    if (fake_ops.irq_enable)
        fake_ops.irq_enable();
}

void cpu_arch_irq_disable(void)
{
    if (fake_ops.irq_disable)
        fake_ops.irq_disable();
}

/* The hypercall side's arch hooks, inert: the scheduling tests never drive
 * a region op, a virq or a passthrough line, so fail closed if one does. */
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len,
                       u32 prot)
{
    (void)m; (void)op; (void)ipa; (void)pa; (void)len; (void)prot;
    return VM_MEM_EINVAL;
}

bool pci_vdev_bar_hit(const struct vm *m, u64 ipa, u64 len)
{
    (void)m; (void)ipa; (void)len;
    return true;        /* fail closed: every range counts as a passed-through BAR */
}

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    (void)m; (void)gpa; (void)pa;
    return VM_MEM_EINVAL;
}

int vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid)
{
    (void)m; (void)addr; (void)data; (void)devid;
    return VM_MSI_ENOSYS;
}

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    (void)m; (void)virq;
    return NULL;
}

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)v; (void)virq; (void)flags;
}

void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m; (void)phys;
}

int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)m; (void)phys; (void)virt; (void)level;
    return 0;
}

bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)phys; (void)virt;
    return false;
}

void vm_arch_ptdev_settle(struct vm *m, u32 gen)
{
    (void)m; (void)gen;
}

/* no MSI is remapped here. */
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)paddr; (void)pdata;
    return -1;
}

void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k)
{
    (void)bdf; (void)idx; (void)k;
}
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }

/* no device to give or quiet in the scheduling tests. */
int vm_arch_dev_assign(struct vm *m, u64 dev)
{
    (void)m; (void)dev;
    return VM_DEV_ENODEV;
}

int vm_arch_dev_deassign(struct vm *m, u64 dev)
{
    (void)m; (void)dev;
    return VM_DEV_ENODEV;
}

int vm_arch_dev_intx(struct vm *m, u64 dev)
{
    (void)m; (void)dev;
    return VM_DEV_EINVAL;
}

void vm_arch_dev_quiesce(struct vm *m)
{
    (void)m;
}

void vm_arch_reset(struct vm *m)
{
    (void)m;
}

bool vm_arch_pmu_ok(void)
{
    return true;
}

/* no TEE behind this fake: a TEE client is refused */
int vm_arch_tee(struct vm *m, bool on)
{
    (void)m;
    return on ? VM_LC_EINVAL : VM_LC_OK;
}

bool vm_tee_client(const struct vm *m)
{
    (void)m;
    return false;
}

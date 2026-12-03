/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-045/common (ADR-0037): VM lifecycle state machine (see vm.h). */
#include <vm.h>
#include <vm_config.h>
#include <vcpu_state.h>
#include <percpu.h>
#include <cpu.h>
#include <io_req.h>
#include <vuart.h>
#include <virq.h>
#include <iommu.h>
#include <ptdev.h>

void vm_lc_lock(struct vm *m)
{
    spin_lock(&m->lc_lock);
}

void vm_lc_unlock(struct vm *m)
{
    spin_unlock(&m->lc_lock);
}

/* A STARTED VM may be torn down only while none of its vCPUs runs. */
static bool stopped(const struct vm *m)
{
    bool paused, quiesced;

    vm_pause_query(m, &paused, &quiesced);
    return paused && quiesced;
}

/* Every vCPU OFF and never launched: the next entry must load it fresh
 * (vcpu_arch_load), not resume the CPU state it had before a reset. An
 * MMIO access it was waiting on is dropped with it: its slot is freed, and
 * a completion that comes later finds no waiter (HC_IO_REQ_DONE: EBUSY,
 * serialised with this by the lifecycle lock). The device model drains a
 * VM's requests before reset: a request it completes after this leaves
 * its slot COMPLETE with no waiter, which the next access cannot use. */
static void vcpus_off(struct vm *m)
{
    struct io_req_page *page = io_req_page_get(m->id);

    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        m->vcpu[i].owner    = m;
        m->vcpu[i].vcpu_idx = i;
        m->vcpu[i].launched = false;
        m->vcpu[i].io_wait.active = false;
        if (page != NULL)
            io_req_release(&page->slot[i]);
        /* Wake paths CAS this field; at run time (reset) publish it like them. */
        __atomic_store_n(&m->vcpu[i].state, VCPU_OFF, __ATOMIC_RELEASE);
    }
}

/* DM-006/AMD: the device model's lines go with the guest. A level line
 * left high -- the guest reset, or the DM died, before lowering it -- would
 * fire again at every EOI of the next guest on this slot. */
static void dm_lines_off(struct vm *m)
{
    for (u32 i = 0; i < (u32)VIRQ_MAX; i++)
        (void)virq_release(m, i, VIRQ_SRC_DM);
}

int vm_create(struct vm *m, const struct vm_config *cfg)
{
    int rc = VM_LC_EINVAL;

    vm_lc_lock(m);
    if (m->lc == VM_LC_EMPTY) {
        m->config = cfg;
        vcpus_off(m);
        /* Any arch failure is one answer: its own codes may equal
         * VM_LC_EINVAL (stage2_init's S2_EINVAL is -1). */
        if (vm_arch_create(m) != 0) {
            rc = VM_LC_ENOMEM;
        } else {
            vcpu_arch_reset(&m->vcpu[0], cfg);
            vuart_reset(m);         /* DM-011: nothing typed while EMPTY */
            dm_lines_off(m);
            m->lc = VM_LC_CREATED;
            rc = VM_LC_OK;
        }
    }
    vm_lc_unlock(m);
    return rc;
}

int vm_start(struct vm *m)
{
    int rc = VM_LC_EINVAL;

    vm_lc_lock(m);
    if (m->lc == VM_LC_CREATED) {
        /* Init-time authorization, not a vcpu_state_step event: nothing
         * runs this vCPU before it is queued (same as the boot path). */
        m->vcpu[0].state = VCPU_RUNNABLE;
        m->lc = VM_LC_STARTED;
        rc = VM_LC_OK;
    }
    vm_lc_unlock(m);
    return rc;
}

/* Common front of reset/destroy: who may, and from where. */
static int teardown_check(struct vm *m)
{
    if (vm_is_service(m))
        return VM_LC_EPERM;
    if (m->lc == VM_LC_EMPTY)
        return VM_LC_EINVAL;
    if (m->lc == VM_LC_STARTED && !stopped(m))
        return VM_LC_EBUSY;
    return VM_LC_OK;
}

int vm_reset(struct vm *m)
{
    int rc;

    vm_lc_lock(m);
    rc = teardown_check(m);
    if (rc == VM_LC_OK && m->lc != VM_LC_STARTED)
        rc = VM_LC_EINVAL;              /* only a started VM resets */
    if (rc == VM_LC_OK) {
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        vcpu_arch_reset(&m->vcpu[0], m->config);
        vuart_reset(m);                 /* the rebooted guest starts clean */
        dm_lines_off(m);
        ptdev_reset_vm(m);              /* HV-048: bindings kept, re-armed */
        (void)vm_resume(m);             /* pause bit only: nothing is queued */
        m->lc = VM_LC_CREATED;
    }
    vm_lc_unlock(m);
    return rc;
}

int vm_destroy(struct vm *m)
{
    int rc;

    vm_lc_lock(m);
    rc = teardown_check(m);
    if (rc == VM_LC_OK)
        rc = vm_arch_destroy(m);        /* first: on failure nothing changed */
    if (rc == VM_LC_OK) {
        iommu_vm_release(m);            /* its devices stop reaching its RAM */
        ptdev_release_vm(m);            /* HV-048: and their lines it */
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        vuart_reset(m);                 /* no stale mask to pulse an EMPTY VM */
        dm_lines_off(m);
        (void)vm_resume(m);
        m->lc = VM_LC_EMPTY;
    }
    vm_lc_unlock(m);
    return rc;
}

/*
 * The guest stops itself (arm64 PSCI SYSTEM_OFF / RESET, x86 port 0xCF9):
 * every vCPU (ON_PENDING included) goes OFF; only the siblings RUNNING in
 * their guest on another pCPU get kicked. Parked siblings are already
 * stopped, and on arm64 a kick to a pCPU parked at EL2 (IRQs masked) pends
 * forever and makes its wfi return at once: an unbounded busy-spin (gate-1
 * R5). The caller's own pCPU sees its vCPU OFF back in its run loop.
 * shortcut: a CPU_ON / SIPI already past its OFF check can start a vCPU
 * just stopped here -- it runs in a VM the Service VM was told stopped,
 * harming only that guest; a per-VM "stopping" flag closes it if needed.
 */
void vm_guest_stop(struct vm *m, u32 event)
{
    u32 here = current_vcpu_id();

    for (u32 idx = 0; idx < (u32)VCPUS_PER_VM; idx++) {
        u32 pcpu = m->config->vcpu_pcpu[idx];

        if (vcpu_state_stop(&m->vcpu[idx].state) == VCPU_RUNNING && pcpu != here)
            cpu_arch_kick(pcpu);   /* orders the OFF store before the IPI */
    }
    vm_lifeline_post(m, event);   /* the Service VM decides what follows */
}

void vm_lifeline_post(struct vm *m, u32 event)
{
    u32 old = __atomic_load_n(&m->lifeline, __ATOMIC_RELAXED);
    u32 next;

    do {
        next = ((((old >> 8) + 1U) & 0xFFU) << 8) | (event & 0xFFU);
    } while (!__atomic_compare_exchange_n(&m->lifeline, &old, next, false,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    vm_service_upcall();
}

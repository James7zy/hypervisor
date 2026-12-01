/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-045/common (ADR-0037): VM lifecycle state machine (see vm.h). */
#include <vm.h>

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
 * (vcpu_arch_load), not resume the CPU state it had before a reset. */
static void vcpus_off(struct vm *m)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        m->vcpu[i].owner    = m;
        m->vcpu[i].vcpu_idx = i;
        m->vcpu[i].launched = false;
        /* Wake paths CAS this field; at run time (reset) publish it like them. */
        __atomic_store_n(&m->vcpu[i].state, VCPU_OFF, __ATOMIC_RELEASE);
    }
}

int vm_create(struct vm *m, const struct vm_config *cfg)
{
    int rc = VM_LC_EINVAL;

    vm_lc_lock(m);
    if (m->lc == VM_LC_EMPTY) {
        m->config = cfg;
        vcpus_off(m);
        /* The arch's error is passed up as is; it may share a value with
         * VM_LC_EINVAL (stage2_init's S2_EINVAL is -1). Slice B's hypercall
         * maps any create failure to one answer. */
        rc = vm_arch_create(m);
        if (rc == 0) {
            vcpu_arch_reset(&m->vcpu[0], cfg);
            m->lc = VM_LC_CREATED;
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
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        (void)vm_resume(m);
        m->lc = VM_LC_EMPTY;
    }
    vm_lc_unlock(m);
    return rc;
}

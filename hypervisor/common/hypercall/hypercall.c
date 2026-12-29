/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hypercall dispatch. One table, one permission model, generic only
 * (no arch header) so the host tests build it and a second arch reuses it.
 */
#include <types.h>
#include <vm.h>
#include <sched.h>
#include <io_req.h>
#include <irq_owner.h>
#include <ptdev.h>
#include <iommu.h>
#include <hypercall.h>
#include <printk.h>
#include <vm_config.h>
#include <cpu.h>
#include <sbuf.h>
#include <trace.h>
#include <pci.h>

/* The ABI version this build implements. v1 is frozen (ADR-0035): within a
 * major, numbers, argument and return encodings and error codes never
 * change; a new call bumps the minor. */
#define HC_VERSION_MAJOR 1U
#define HC_VERSION_MINOR 15U  /* 1.1: peer RAM window (ADR-0036); 1.2: VM lifecycle (ADR-0037);
                                 1.3: port I/O io_reqs;
                                 1.4: interrupt injection throttle;
                                 1.5: trace and log buffers;
                                 1.6: no new call -- the HSM's ioeventfd and
                                      irqfd ioctls;
                                 1.7: device assignment;
                                 1.8: vCPU affinity, real-time VMs;
                                 1.9: a post-launched VM's PCI MMIO window
                                      for MAP (ADR-0038 amendment);
                                 1.10: INJECT_MSI dispatched;
                                 1.11: no new call -- INJECT_MSI delivers on
                                       x86 too;
                                 1.12: VM_SET_AFFINITY's PMU flag;
                                 1.13: VM_SET_AFFINITY's TEE flag;
                                 1.14: ENOSPC, the TEE without room;
                                 1.15: SETUP_SBUF's HC_SBUF_REGISTERED */

/*
 * Caller classes a table entry can require. Every VM is HC_ROLE_ANY; the
 * Service VM additionally belongs to HC_ROLE_SERVICE (E3: VM0 is the Service
 * VM by static topology, so there is no role field in vm_config yet).
 */
#define HC_ROLE_ANY     0x1U
#define HC_ROLE_SERVICE 0x2U

struct hypercall {
    u32 id;
    u8  roles;   /* HC_ROLE_* classes allowed to call it */
    s64 (*fn)(struct vm *caller, const u64 a[5], u64 *ret);
};

/* The VM whose id is `vmid`, or NULL when no VM has that id. */
static struct vm *vm_by_id(u32 vmid)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm[i].id == vmid)
            return &vm[i];
    return NULL;
}

/*
 * x1 as the vmid the pause/resume pair acts on: the target VM, or NULL with
 * *err set. Targeting the caller is refused rather than allowed: a VM that
 * suspends itself never answers the call that did it.
 */
static struct vm *vm_arg_target(struct vm *caller, u64 a1, s64 *err)
{
    struct vm *target;

    if (a1 >> HC_VMID_BITS != 0U) {   /* same width rule as the query answer */
        *err = HC_ENODEV;
        return NULL;
    }
    target = vm_by_id((u32)a1);
    if (target == NULL) {
        *err = HC_ENODEV;
        return NULL;
    }
    if (target == caller) {
        *err = HC_EINVAL;
        return NULL;
    }
    *err = HC_OK;
    return target;
}

static s64 hc_version(struct vm *caller, const u64 a[5], u64 *ret)
{
    (void)caller;
    (void)a;

    *ret = ((u64)HC_VERSION_MAJOR << 16) | (u64)HC_VERSION_MINOR;
    return HC_OK;
}

/*
 * State word: vmid | is-service << 16 | online vCPUs << 17 | paused << 32 | exec_quiesced << 33
 * | lifecycle << 34 | lifeline event << 36 | its sequence << 40 (ABI 1.2)
 * | real-time << 48 (ABI 1.8).
 * Derived state only: fields are added to this word, never moved.
 */
static s64 hc_vm_query(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    (void)a;

    if (a[0] >> HC_VMID_BITS != 0U)   /* vmid occupies bits[15:0] of the answer */
        return HC_ENODEV;
    target = vm_by_id((u32)a[0]);
    if (target == NULL)
        return HC_ENODEV;

    /* Argument-checked privilege, so it cannot live in the table's roles:
     * any VM may query itself, only the Service VM may query another. */
    if (target != caller && !vm_is_service(caller))
        return HC_EPERM;

    bool paused, quiesced;
    vm_pause_query(target, &paused, &quiesced);

    *ret = (u64)target->id
           | ((vm_is_service(target) ? 1ULL : 0ULL) << 16)
           | ((u64)vm_online_vcpus(target) << 17)
           | (paused ? HC_VM_QUERY_PAUSED : 0)
           | (quiesced ? HC_VM_QUERY_EXEC_QUIESCED : 0);
    /* Samples, like the rest of the word (a create may publish the config). */
    u32 lifeline = __atomic_load_n(&target->lifeline, __ATOMIC_ACQUIRE);
    const struct vm_config *c = __atomic_load_n(&target->config, __ATOMIC_ACQUIRE);

    *ret |= ((u64)(__atomic_load_n(&target->lc, __ATOMIC_RELAXED) & 0x3U) << 34)
            | ((u64)(lifeline & 0xFU) << 36)
            | ((u64)((lifeline >> 8) & 0xFFU) << 40)
            | (__atomic_load_n(&c->rt, __ATOMIC_RELAXED) ? HC_VM_QUERY_RT : 0);
    return HC_OK;
}

/* VM_LC_* -> HC_*: same meanings (hypercall.h, HC_VM_CREATE). */
static s64 lc_to_hc(int rc)
{
    switch (rc) {
    case VM_LC_OK:     return HC_OK;
    case VM_LC_EINVAL: return HC_EINVAL;
    case VM_LC_EPERM:  return HC_EPERM;
    case VM_LC_ENOSYS: return HC_ENOSYS;
    case VM_LC_ENOSPC: return HC_ENOSPC;
    default:           return HC_EBUSY;     /* EBUSY, ENOMEM */
    }
}

/*
 * Lifecycle (ADR-0037, ABI 1.2). Service VM only (table roles), never on the
 * caller itself (vm_arg_target). CREATE takes the slot's static
 * configuration. ponytail: a configuration supplied at run time (by the
 * device model) is not supported yet; until then a slot can only be rebuilt as it
 * was configured, and its boot registers come from that configuration.
 */
static s64 hc_vm_create(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    return lc_to_hc(vm_create(target, &vm_configs[target->id]));
}

static s64 hc_vm_start(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    return lc_to_hc(sched_vm_start(target));
}

static s64 hc_vm_reset(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    return lc_to_hc(vm_reset(target));
}

static s64 hc_vm_destroy(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    return lc_to_hc(vm_destroy(target));
}

/* Service VM only (table roles): the device model's vCPU
 * affinity for a CREATED post-launched VM (hypercall.h). */
_Static_assert(VCPUS_PER_VM < 8, "a2 holds one byte per vCPU");
static s64 hc_vm_set_affinity(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    u8 pcpu[VCPUS_PER_VM];
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    if (a[2] > (u64)VCPUS_PER_VM ||
        (a[3] & ~(HC_AFFINITY_RT | HC_AFFINITY_PMU | HC_AFFINITY_TEE)) != 0U ||
        (a[1] >> (8U * a[2])) != 0U)
        return HC_EINVAL;
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        pcpu[i] = (u8)(a[1] >> (8U * i));
    return lc_to_hc(vm_set_affinity(target, pcpu, (u32)a[2],
                                    (a[3] & HC_AFFINITY_RT) != 0U,
                                    (a[3] & HC_AFFINITY_PMU) != 0U,
                                    (a[3] & HC_AFFINITY_TEE) != 0U));
}

/* ADR-0038 amendment (Service VM only, table roles): where MAP may put
 * memory BARs the device model backs (hypercall.h). */
static s64 hc_vm_set_mmio_window(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    if (((a[1] | a[2]) & (HC_MEM_PAGE - 1ULL)) != 0U || a[1] + a[2] < a[1])
        return HC_EINVAL;
    return lc_to_hc(vm_set_mmio_window(target, a[1], a[2]));
}

/*
 * Suspend/resume. Both are Service-VM-only (table roles) and
 * asynchronous: the answer reports the state transition, not a stopped VM.
 * EBUSY also covers CAS contention and exhausted pause epochs.
 */
static s64 hc_vm_pause(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)a;
    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    /* ADR-0037: pause and resume are lifecycle operations on a STARTED VM. */
    vm_lc_lock(target);
    err = target->lc != VM_LC_STARTED ? HC_EINVAL :
          sched_vm_pause(target) == 0 ? HC_OK : HC_EBUSY;
    vm_lc_unlock(target);
    return err;
}

static s64 hc_vm_resume(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)a;
    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    /* Under the lifecycle lock: a second-stage edit in progress (it holds
     * the same lock) finishes, flush included, before the VM runs again. */
    vm_lc_lock(target);
    err = target->lc != VM_LC_STARTED ? HC_EINVAL :
          sched_vm_resume(target) == 0 ? HC_OK : HC_EBUSY;
    vm_lc_unlock(target);
    return err;
}

/*
 * where is `target`'s io_req page in the caller's address space? The
 * page is hypervisor memory mapped only into the Service VM's Stage-2, so the
 * answer is meaningful only to the Service VM (the table role enforces that).
 */
static s64 hc_io_req_page(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;

    (void)a;

    if (a[0] >> HC_VMID_BITS != 0U)
        return HC_ENODEV;
    target = vm_by_id((u32)a[0]);
    if (target == NULL || caller->io_req_base_ipa == 0U ||
        io_req_page_get(target->id) == NULL)
        return HC_ENODEV;
    *ret = caller->io_req_base_ipa + (u64)target->id * IO_REQ_PAGE_SIZE;
    return HC_OK;
}

/*
 * the Service VM completed a forwarded request. Check the slot and
 * the target's wait state, consume the result into the saved frame, release
 * the slot and wake the vCPU. EBUSY is the documented retry: the request is
 * published before the target's BLOCK_IO CAS commits.
 */
static s64 hc_io_req_done(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    struct vcpu *v;
    struct io_req_page *page;
    struct acrn_io_request *slot;

    (void)ret;

    if (a[0] >> HC_VMID_BITS != 0U)
        return HC_ENODEV;
    target = vm_by_id((u32)a[0]);
    if (target == NULL || target == caller)
        return HC_ENODEV;
    /* ADR-0037: under the lifecycle lock, so a reset cannot land between
     * the waiter check and the register write (the restarted vCPU would
     * boot with a completion applied to it); a create or an affinity
     * change, which set the vCPU count, cannot either. */
    vm_lc_lock(target);
    page = io_req_page_get(target->id);
    s64 err = a[1] >= (u64)target->config->nr_vcpus ? HC_EINVAL :
              page == NULL ? HC_ENODEV : HC_OK;
    if (err != HC_OK) {
        vm_lc_unlock(target);
        return err;
    }

    v = &target->vcpu[(u32)a[1]];
    slot = &page->slot[(u32)a[1]];
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);

    /* no waiter, and not between publishing and blocking (that
     * window runs RUNNING): the vCPU was reset or rebooted under the
     * request. Retire it instead of an EBUSY the consumer would retry
     * forever. State first: BLOCKED_IO's acquire orders `active`; on
     * another state the vCPU may be writing it meanwhile (atomic). */
    bool active = __atomic_load_n(&v->io_wait.active, __ATOMIC_RELAXED);

    if (st != VCPU_RUNNING && !active) {
        if (io_req_state(slot) == ACRN_IOREQ_STATE_COMPLETE)
            io_req_release(slot);
        vm_lc_unlock(target);
        return HC_ENODEV;
    }
    if (st != VCPU_BLOCKED_IO || !active ||
        io_req_state(slot) != ACRN_IOREQ_STATE_COMPLETE) {
        vm_lc_unlock(target);
        return HC_EBUSY;
    }
    vcpu_arch_io_complete(v, io_req_value(slot));
    io_req_release(slot);
    sched_wake_io(v);
    vm_lc_unlock(target);
    return HC_OK;
}

/*
 * Service VM only (table role): change a user VM's Stage-2. The
 * target must be stopped between its vCPUs' accesses — paused — so the
 * table edit and the one-PE flush are race-free.
 */
static s64 mem_region_locked(struct vm *caller, struct vm *target,
                             const u64 a[5]);

static s64 hc_vm_mem_region(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 rc;

    (void)ret;
    if (a[0] >> HC_VMID_BITS != 0U ||
        (a[1] & ~(0x3ULL | ((u64)VM_MEM_PROT_MASK << 2))) != 0U)
        return HC_EINVAL;
    target = vm_by_id((u32)a[0]);
    if (target == NULL)
        return HC_ENODEV;
    if (target == caller)
        return HC_EINVAL;      /* cannot edit the running caller's own tables */
    /* ADR-0037: the pause check, the table edit and its flush all happen
     * under the target's lifecycle lock, so nothing resumes it meanwhile. */
    vm_lc_lock(target);
    rc = mem_region_locked(caller, target, a);
    vm_lc_unlock(target);
    return rc;
}

/* [ipa, ipa + len) inside [base, base + size), without wrapping; an
 * empty window holds nothing. */
static bool in_window(u64 ipa, u64 len, u64 base, u64 size)
{
    return size != 0U && ipa >= base && len <= size && ipa - base <= size - len;
}

/* [ipa, ipa + len) and [base, base + size) share a byte, wrap-safe. */
static bool overlaps(u64 ipa, u64 len, u64 base, u64 size)
{
    return len != 0U && size != 0U && (ipa - base < size || base - ipa < len);
}

static s64 mem_region_locked(struct vm *caller, struct vm *target,
                             const u64 a[5])
{
    u64 op, ipa, pa, len;
    u32 prot;
    bool ro;
    int rc;

    /* ADR-0038: a CREATED VM has never run, so its tables can be edited
     * as they are (create already flushed its VMID); a STARTED one must be
     * paused AND quiesced; an EMPTY slot has no tables. */
    if (target->lc == VM_LC_EMPTY)
        return HC_EINVAL;
    if (target->lc == VM_LC_STARTED) {
        bool paused, quiesced;

        vm_pause_query(target, &paused, &quiesced);
        if (!paused || !quiesced)
            return HC_EBUSY;   /* pause is a request: wait for EXEC_QUIESCED */
    }

    op = a[1] & 0x3ULL;
    prot = (u32)(a[1] >> 2);    /* the VM_MEM_* word (ADR-0034) */
    ipa = a[2];
    len = a[4];
    if (op > HC_MEM_OP_PROTECT)
        return HC_EINVAL;
    /* MAP/PROTECT need R and a known type; UNMAP takes no attributes. */
    if (op == HC_MEM_OP_UNMAP ? prot != 0U :
        ((prot & VM_MEM_R) == 0U ||
         (prot & VM_MEM_TYPE_MASK) > VM_MEM_WC))
        return HC_EINVAL;

    /* An OP-TEE client that ran since it registered may have handed OP-TEE
     * PAs of its RAM, which OP-TEE uses until VM_DESTROYED: no op may take
     * a RAM page back or change it meanwhile. A CREATED one has not run
     * since OP-TEE last forgot it (create, reset). Any client: the device
     * model's (vm_config.tee) or one its board makes static. */
    if (vm_tee_client(target) && target->lc == VM_LC_STARTED &&
        overlaps(ipa, len, target->config->mem_base, target->config->mem_size))
        return HC_EBUSY;

    /* ADR-0038: a post-launched VM's MAP, UNMAP and PROTECT go only inside
     * its RAM window or (amendment, ABI 1.9) inside the PCI MMIO window its
     * device model declared -- never over the rest of its device region.
     * Static VMs keep their freedom (the memory-region gate maps VM1
     * outside its RAM). */
    if (target->config->load_order == VM_LOAD_POST_LAUNCHED &&
        !in_window(ipa, len, target->config->mem_base, target->config->mem_size) &&
        !in_window(ipa, len, target->config->mmio_base, target->config->mmio_size))
        return HC_EINVAL;
    /* A passed-through function's BARs, GPA = HPA, are the hypervisor's
     * mapping, whose release undoes them whole: no op may punch, re-protect
     * or fill one, in a window or not, static VM or not. MAP too: the
     * MSI-X pages in a BAR are unmapped, trapped on the MMIO bus. */
    if (pci_vdev_bar_hit(target, ipa, len))
        return HC_EINVAL;
    /* A device of the target writes all of its RAM, so a page there that
     * its vCPUs may only read -- maybe the caller's own or another VM's
     * too -- and a device exclude each other. */
    ro = op != HC_MEM_OP_UNMAP && (prot & VM_MEM_W) == 0U &&
         overlaps(ipa, len, target->config->mem_base, target->config->mem_size);
    if (ro && iommu_vm_owns(target))
        return HC_EBUSY;

    if (op != HC_MEM_OP_MAP) {
        rc = vm_arch_mem_region(target, (u32)op, ipa, 0, len, prot);
        /* Before we return: the caller may hand the pages to someone else
         * then, and a device of the target must not reach them any more. */
        if (rc == 0 && op == HC_MEM_OP_UNMAP)
            iommu_vm_unmap(target, ipa, len);
        if (rc == 0 && ro)
            iommu_vm_ram_ro(target);
        return rc == 0 ? HC_OK : (rc == VM_MEM_EBUSY ? HC_EBUSY : HC_EINVAL);
    }

    /* MAP: a4 is a GPA in the CALLER's address space. EVERY page is
     * translated with the caller's own Stage-2 -- a mapping there is what
     * makes the page the caller's to give. The PAs need not be contiguous:
     * each run of contiguous ones is one arch call, which may then map it
     * with large leaves. Alignment is checked here: a run is whole pages. */
    if (len == 0U || ((ipa | a[3] | len) & (HC_MEM_PAGE - 1ULL)) != 0U ||
        a[3] + len < a[3])
        return HC_EINVAL;
    /* Only the caller's configured RAM is its to give. Its Stage-2 also maps
     * EL2's io_req pages (another VM could read and forge a third VM's
     * requests) and its authorized device windows. The ISV=0
     * instruction fetch for post-launched VMs relies on this bound
     * (guest_insn_fetch, data_abort.c); change both together. */
    if (a[3] < caller->config->mem_base ||
        a[3] + len > caller->config->mem_base + caller->config->mem_size)
        return HC_EINVAL;
    for (u64 off = 0; off < len; ) {
        u64 run = HC_MEM_PAGE, next = 0;

        rc = vm_arch_gpa2hpa(caller, a[3] + off, &pa) != 0 ? VM_MEM_EINVAL : 0;
        /* A run also ends at each 2 MB of IPA: one call then holds the
         * target's table lock for at most one block's worth of entries. */
        while (rc == 0 && off + run < len && ((ipa + off + run) & (0x200000ULL - 1ULL)) != 0U &&
               vm_arch_gpa2hpa(caller, a[3] + off + run, &next) == 0 && next == pa + run) {
            run += HC_MEM_PAGE;
        }
        if (rc == 0)
            rc = vm_arch_mem_region(target, (u32)HC_MEM_OP_MAP, ipa + off, pa, run, prot);
        if (rc == 0) {
            off += run;
            continue;
        }
        /* Atomic: undo the prefix this call mapped. */
        if (off != 0U &&
            vm_arch_mem_region(target, (u32)HC_MEM_OP_UNMAP, ipa, 0, off,
                               0) != 0)
            printk("[hv] mem_region: VM%u rollback 0x%lx+0x%lx failed\n",
                   (unsigned)target->id, (unsigned long)ipa,
                   (unsigned long)off);
        return rc == VM_MEM_EBUSY ? HC_EBUSY : HC_EINVAL;
    }
    if (ro)
        iommu_vm_ram_ro(target);
    iommu_vm_map(target, ipa, len);     /* after: the whole range is mapped */
    return HC_OK;
}

/* read-only Stage-2 walk; safe while the target runs: the arch
 * walks under its table lock, which every table change -- region edits,
 * destroy -- also holds. */
static s64 hc_vm_gpa2hpa(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    u64 pa = 0;

    (void)caller;
    if (a[0] >> HC_VMID_BITS != 0U)
        return HC_EINVAL;
    target = vm_by_id((u32)a[0]);
    if (target == NULL)
        return HC_ENODEV;
    if (vm_arch_gpa2hpa(target, a[1], &pa) != 0)
        return HC_EINVAL;
    *ret = pa;
    return HC_OK;
}

/* Service VM only: drive a virq line of another VM as the device
 * model -- level low/high or one edge (ACRN set_irqline). The target must
 * have a vCPU on. A line another source owns (the target's console), one
 * the arch cannot route, or the wrong op for the line's trigger is refused.
 * Level lines are sampled again at the guest's EOI: arm64 through the
 * vGIC's EOI maintenance, x86 through the vIOAPIC,
 * where HIGH means asserted whatever the RTE's polarity. */
static s64 hc_vm_irqline(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 rc;

    (void)caller;
    (void)ret;
    if (a[0] >> HC_VMID_BITS != 0U)
        return HC_EINVAL;
    target = vm_by_id((u32)a[0]);
    if (target == NULL)
        return HC_ENODEV;
    spin_lock(&target->irq_lock);       /* not torn down meanwhile (vm.h) */
    if (target->irq_shut || !vm_any_vcpu_on(target))
        rc = HC_ENODEV;
    else if (a[1] >= VIRQ_MAX || a[2] > HC_IRQLINE_PULSE)
        rc = HC_EINVAL;
    else if (a[2] == HC_IRQLINE_PULSE)
        rc = virq_pulse(target, (u32)a[1], VIRQ_SRC_DM) == 0 ? HC_OK : HC_EINVAL;
    else
        rc = virq_set_level(target, (u32)a[1], VIRQ_SRC_DM,
                            a[2] == HC_IRQLINE_HIGH) == 0 ? HC_OK : HC_EINVAL;
    spin_unlock(&target->irq_lock);
    return rc;
}

/* Service VM only: an MSI from one of the target's emulated
 * devices; the arch translates it (arm64: the vITS). */
static s64 hc_vm_inject_msi(struct vm *caller, const u64 a[5], u64 *ret)
{
    s64 rc;
    struct vm *target = vm_arg_target(caller, a[0], &rc);
    int r;

    (void)ret;
    if (target == NULL)
        return rc;
    spin_lock(&target->irq_lock);       /* not torn down meanwhile (vm.h) */
    r = target->irq_shut || !vm_any_vcpu_on(target) ? VM_MSI_ENODEV :
        vm_arch_inject_msi(target, a[1], a[2], a[3]);
    spin_unlock(&target->irq_lock);
    switch (r) {
    case 0:             return HC_OK;
    case VM_MSI_ENODEV: return HC_ENODEV;
    case VM_MSI_ENOSYS: return HC_ENOSYS;
    default:            return HC_EINVAL;
    }
}

/* Service VM only: bind / unbind a passthrough interrupt. The
 * PTDEV table claims both sides and asks the arch to configure the source;
 * any refusal there (taken, not passthrough-able, table full) is EINVAL. */
static struct vm *ptdev_target(const u64 a[5], u64 max, s64 *rc)
{
    struct vm *t;

    if (a[0] >> HC_VMID_BITS != 0U || a[1] >= max) {
        *rc = HC_EINVAL;
        return NULL;
    }
    t = vm_by_id((u32)a[0]);
    *rc = t == NULL ? HC_ENODEV : HC_OK;
    return t;
}

/* ponytail: device assignment records which VM a device belongs to, not which
 * interrupt it is wired to (x86 would need the ACPI _PRT): the Service VM
 * may bind any SPI (x86: GSI 16 and up) the hypervisor does not claim,
 * including one wired to another VM's device. Refuse those once the board
 * describes each assignable device's interrupt. */
static s64 hc_ptdev_assign(struct vm *caller, const u64 a[5], u64 *ret)
{
    s64 rc;
    /* with PCI, a2 is a device id (HC_DEV_ASSIGN's), not a line */
    struct vm *t = ptdev_target(a, (a[3] & HC_PTDEV_PCI) != 0U ? 0x10000U : (u64)IRQ_OWNER_MAX, &rc);

    (void)caller;
    (void)ret;
    if (t == NULL)
        return rc;
    if ((a[3] & ~(HC_PTDEV_LEVEL | HC_PTDEV_PCI)) != 0U ||
        ((a[3] & HC_PTDEV_PCI) != 0U ? a[2] != 0U || (a[3] & HC_PTDEV_LEVEL) == 0U : a[2] >= VIRQ_MAX))
        return HC_EINVAL;
    /* the line's last VM checks first, the caller's own vCPU now (it may
     * be that VM's, and nothing else would make it check while it loops
     * on HC_EBUSY), so a retry finds it drained */
    if ((a[3] & HC_PTDEV_PCI) == 0U)
        ptdev_settle((u32)a[1]);
    /* under the target's lifecycle lock, so a binding cannot land
     * in a VM that a destroy or reset is tearing down, nor in an EMPTY slot
     * (no configuration to route to; destroy would never release it). */
    vm_lc_lock(t);
    if (t->lc == VM_LC_EMPTY)
        rc = HC_EINVAL;
    else if ((a[3] & HC_PTDEV_PCI) != 0U) {
        int e = vm_arch_dev_intx(t, a[1]);

        rc = e == 0 ? HC_OK : e == VM_DEV_ENODEV ? HC_ENODEV : HC_EINVAL;
    } else {
        int e = ptdev_assign(t, (u32)a[1], (u32)a[2], (a[3] & HC_PTDEV_LEVEL) != 0U);

        rc = e == 0 ? HC_OK : e == PTDEV_EBUSY ? HC_EBUSY : HC_EINVAL;
    }
    vm_lc_unlock(t);
    return rc;
}

static s64 hc_ptdev_release(struct vm *caller, const u64 a[5], u64 *ret)
{
    s64 rc;
    struct vm *t = ptdev_target(a, (u64)IRQ_OWNER_MAX, &rc);

    (void)caller;
    (void)ret;
    if (t == NULL)
        return rc;
    vm_lc_lock(t);
    rc = ptdev_release(t, (u32)a[1]) == 0 ? HC_OK : HC_EINVAL;
    vm_lc_unlock(t);
    if (rc == HC_OK)
        ptdev_settle((u32)a[1]);        /* no lock held: may check the caller's own list */
    return rc;
}

/* Service VM only (ACRN intr_monitor DELAY_INT): rate-limit the
 * target's interrupt injection. Under the lifecycle lock: a reset or destroy
 * (which clears the throttle) does not race it, and an EMPTY slot cannot
 * keep a throttle for its next guest. */
static s64 hc_vm_irq_throttle(struct vm *caller, const u64 a[5], u64 *ret)
{
    struct vm *target;
    s64 err;

    (void)ret;
    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    if (a[1] > HC_IRQ_THROTTLE_MAX_US)
        return HC_EINVAL;
    vm_lc_lock(target);
    err = target->lc == VM_LC_EMPTY ? HC_EINVAL : HC_OK;
    if (err == HC_OK)
        virq_throttle(target, a[1] * cpu_arch_timer_freq() / 1000000U);
    vm_lc_unlock(target);
    return err;
}

/* Service VM only (ACRN assign/deassign_pcidev): a device moves
 * only while its VM has not booted -- CREATED, under the lifecycle lock,
 * so no create or destroy of the target crosses it. What the device is,
 * and who owns it, is the arch's (hypercall.h HC_DEV_ASSIGN). */
static s64 dev_call(struct vm *caller, const u64 a[5], bool assign)
{
    struct vm *target;
    s64 err;
    int rc;

    target = vm_arg_target(caller, a[0], &err);
    if (target == NULL)
        return err;
    vm_lc_lock(target);
    rc = target->lc != VM_LC_CREATED ? VM_DEV_EINVAL :
         assign ? vm_arch_dev_assign(target, a[1]) : vm_arch_dev_deassign(target, a[1]);
    vm_lc_unlock(target);
    switch (rc) {
    case 0:             return HC_OK;
    case VM_DEV_ENODEV: return HC_ENODEV;
    case VM_DEV_EPERM:  return HC_EPERM;
    case VM_DEV_EBUSY:  return HC_EBUSY;
    default:            return HC_EINVAL;
    }
}

static s64 hc_dev_assign(struct vm *caller, const u64 a[5], u64 *ret)
{
    (void)ret;
    return dev_call(caller, a, true);
}

static s64 hc_dev_deassign(struct vm *caller, const u64 a[5], u64 *ret)
{
    (void)ret;
    return dev_call(caller, a, false);
}

#ifdef CONFIG_DEBUG_UART
/* Service VM only (ACRN hcall_setup_sbuf): register, replace or
 * drop (GPA 0) the buffer a pCPU's trace or log goes to. */
static s64 hc_setup_sbuf(struct vm *caller, const u64 a[5], u64 *ret)
{
    return sbuf_setup(caller, a[0], a[1], a[2], ret) == 0 ? HC_OK : HC_EINVAL;
}
#endif

/* the single source of truth for physical interrupt ownership. */
static s64 hc_irq_owner_query(struct vm *caller, const u64 a[5], u64 *ret)
{
    u64 word;

    (void)caller;
    if (a[0] >= (u64)IRQ_OWNER_MAX)
        return HC_EINVAL;
    word = irq_owner_query((u32)a[0]);
    if (word == ~0ULL)
        return HC_EINVAL;
    *ret = word;
    return HC_OK;
}

/* Ascending id order; dispatch is a linear scan over the few entries. */
static const struct hypercall hypercalls[] = {
    { HC_VERSION,   HC_ROLE_ANY,     hc_version   },
    { HC_VM_QUERY,  HC_ROLE_ANY,     hc_vm_query  },
    { HC_VM_PAUSE,  HC_ROLE_SERVICE, hc_vm_pause  },
    { HC_VM_RESUME, HC_ROLE_SERVICE, hc_vm_resume },
    { HC_VM_CREATE, HC_ROLE_SERVICE, hc_vm_create },
    { HC_VM_START,  HC_ROLE_SERVICE, hc_vm_start  },
    { HC_VM_RESET,  HC_ROLE_SERVICE, hc_vm_reset  },
    { HC_VM_DESTROY, HC_ROLE_SERVICE, hc_vm_destroy },
    { HC_VM_SET_AFFINITY, HC_ROLE_SERVICE, hc_vm_set_affinity },
    { HC_VM_SET_MMIO_WINDOW, HC_ROLE_SERVICE, hc_vm_set_mmio_window },
    { HC_IO_REQ_PAGE, HC_ROLE_SERVICE, hc_io_req_page },
    { HC_IO_REQ_DONE, HC_ROLE_SERVICE, hc_io_req_done },
    { HC_VM_MEM_REGION, HC_ROLE_SERVICE, hc_vm_mem_region },
    { HC_VM_GPA2HPA,  HC_ROLE_SERVICE, hc_vm_gpa2hpa },
#ifdef CONFIG_DEBUG_UART
    { HC_SETUP_SBUF,  HC_ROLE_SERVICE, hc_setup_sbuf },   /* release: ENOSYS */
#endif
    { HC_IRQ_OWNER_QUERY, HC_ROLE_SERVICE, hc_irq_owner_query },
    { HC_VM_IRQLINE,  HC_ROLE_SERVICE, hc_vm_irqline },
    { HC_VM_INJECT_MSI, HC_ROLE_SERVICE, hc_vm_inject_msi },
    { HC_PTDEV_ASSIGN,  HC_ROLE_SERVICE, hc_ptdev_assign },
    { HC_PTDEV_RELEASE, HC_ROLE_SERVICE, hc_ptdev_release },
    { HC_VM_IRQ_THROTTLE, HC_ROLE_SERVICE, hc_vm_irq_throttle },
    { HC_DEV_ASSIGN,    HC_ROLE_SERVICE, hc_dev_assign },
    { HC_DEV_DEASSIGN,  HC_ROLE_SERVICE, hc_dev_deassign },
};

s64 hypercall_dispatch(struct vm *caller, u32 nr, const u64 a[5], u64 *ret)
{
    u8 caller_roles = HC_ROLE_ANY
                      | (vm_is_service(caller) ? HC_ROLE_SERVICE : 0U);

    trace_2l(TRACE_VMEXIT_VMCALL, caller->id, nr);

    for (u32 i = 0; i < (u32)(sizeof(hypercalls) / sizeof(hypercalls[0])); i++) {
        if (hypercalls[i].id != nr)
            continue;
        if ((hypercalls[i].roles & caller_roles) == 0U)
            return HC_EPERM;
        return hypercalls[i].fn(caller, a, ret);
    }
    return HC_ENOSYS;
}

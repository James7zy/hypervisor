/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-045/common (ADR-0037): VM lifecycle state machine (see vm.h). */
#include <vm.h>
#include <vm_config.h>
#include <vcpu_state.h>
#include <percpu.h>
#include <cpu.h>
#include <io_req.h>
#include <vuart.h>
#include <vwdt.h>
#include <virq.h>
#include <iommu.h>
#include <ptdev.h>
#include <printk.h>

/* HSM-003: a post-launched VM runs on a copy of its slot's static entry,
 * taken at create, so the device model can set its affinity before it
 * starts; every reader keeps reading m->config. */
static struct vm_config launch_cfg[NR_VMS];
/* Affinity changes and post-launched starts check every VM's pCPUs and
 * then change one: one at a time, so two VMs cannot both claim a pCPU.
 * Taken before any VM's lifecycle lock. */
static struct spinlock affinity_lock = SPINLOCK_INIT;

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
 * a completion that comes later finds no waiter (HC_IO_REQ_DONE: ENODEV,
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
 * fire again at every EOI of the next guest on this slot. HV-036: so does
 * the Service VM's throttle and what it held: the next guest starts
 * unthrottled. */
static void dm_lines_off(struct vm *m)
{
    for (u32 i = 0; i < (u32)VIRQ_MAX; i++)
        (void)virq_release(m, i, VIRQ_SRC_DM);
    virq_throttle_reset(m);
}

/* vm_create's body, lock held: from EMPTY only. */
static int create_locked(struct vm *m, const struct vm_config *cfg)
{
    if (m->lc != VM_LC_EMPTY)
        return VM_LC_EINVAL;
    if (cfg->load_order == VM_LOAD_POST_LAUNCHED && cfg != &launch_cfg[m->id]) {
        launch_cfg[m->id] = *cfg;       /* the board's affinity, not the last DM's */
        cfg = &launch_cfg[m->id];
    }
    m->config = cfg;
    vcpus_off(m);
    /* Any arch failure is one answer: its own codes may equal
     * VM_LC_EINVAL (stage2_init's S2_EINVAL is -1). */
    if (vm_arch_create(m) != 0)
        return VM_LC_ENOMEM;
    vcpu_arch_reset(&m->vcpu[0], cfg);
    vuart_reset(m);         /* DM-011: nothing typed while EMPTY */
    vwdt_reset(m);          /* DM-017: nor counted */
    dm_lines_off(m);
    m->lc = VM_LC_CREATED;
    return VM_LC_OK;
}

int vm_create(struct vm *m, const struct vm_config *cfg)
{
    vm_lc_lock(m);
    int rc = create_locked(m, cfg);
    vm_lc_unlock(m);
    return rc;
}

/*
 * HSM-003: may m's vCPUs run on pcpu[] (and, rt, own them)? Every other VM
 * counts -- a static one always (its pinning is the board's, whether it
 * runs or not), a post-launched one unless EMPTY. The Service VM's pCPUs
 * and a real-time VM's are nobody else's; a real-time VM shares with
 * nothing, not even itself. Under affinity_lock.
 */
static int affinity_check(const struct vm *m, const u8 pcpu[VCPUS_PER_VM], bool rt)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        if (pcpu[i] >= (u8)NR_CPUS)
            return VM_LC_EINVAL;
        for (u32 j = 0; rt && j < i; j++)
            if (pcpu[j] == pcpu[i])
                return VM_LC_EINVAL;
    }
    for (u32 k = 0; k < (u32)NR_VMS; k++) {
        const struct vm *o = &vm[k];

        if (o == m || (o->config->load_order == VM_LOAD_POST_LAUNCHED &&
                       __atomic_load_n(&o->lc, __ATOMIC_ACQUIRE) == VM_LC_EMPTY))
            continue;
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            if (vm_has_pcpu(o, pcpu[i]) && (rt || o->config->rt || vm_is_service(o)))
                return VM_LC_EBUSY;
    }
    return VM_LC_OK;
}

int vm_set_affinity(struct vm *m, const u8 pcpu[VCPUS_PER_VM], bool rt)
{
    int rc;

    if (m->config->load_order != VM_LOAD_POST_LAUNCHED)
        return VM_LC_EPERM;
    spin_lock(&affinity_lock);
    vm_lc_lock(m);
    rc = m->lc != VM_LC_CREATED ? VM_LC_EINVAL : affinity_check(m, pcpu, rt);
    if (rc == VM_LC_OK) {
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            launch_cfg[m->id].vcpu_pcpu[i] = pcpu[i];
        launch_cfg[m->id].rt = rt;
        ptdev_reset_vm(m);      /* its passthrough lines follow it (HV-048) */
    }
    vm_lc_unlock(m);
    spin_unlock(&affinity_lock);
    return rc;
}

int vm_set_mmio_window(struct vm *m, u64 base, u64 size)
{
    int rc;

    if (m->config->load_order != VM_LOAD_POST_LAUNCHED)
        return VM_LC_EPERM;
    vm_lc_lock(m);      /* MEM_REGION reads the window under this lock */
    rc = m->lc != VM_LC_CREATED ? VM_LC_EINVAL : VM_LC_OK;
    if (rc == VM_LC_OK) {
        launch_cfg[m->id].mmio_base = (uintptr_t)base;
        launch_cfg[m->id].mmio_size = (size_t)size;
    }
    vm_lc_unlock(m);
    return rc;
}

int vm_start(struct vm *m)
{
    int rc = VM_LC_EINVAL;

    spin_lock(&affinity_lock);
    vm_lc_lock(m);
    if (m->lc == VM_LC_CREATED) {
        /* HSM-003: once more at start -- a VM created since the device
         * model set this one's affinity runs where the board put it. */
        rc = m->config->load_order != VM_LOAD_POST_LAUNCHED ? VM_LC_OK :
             affinity_check(m, m->config->vcpu_pcpu, m->config->rt);
    }
    if (rc == VM_LC_OK) {
        /* Init-time authorization, not a vcpu_state_step event: nothing
         * runs this vCPU before it is queued (same as the boot path). */
        m->vcpu[0].state = VCPU_RUNNABLE;
        m->lc = VM_LC_STARTED;
    }
    vm_lc_unlock(m);
    spin_unlock(&affinity_lock);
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
        __atomic_store_n(&m->restart, 0, __ATOMIC_RELEASE);   /* the Service VM's call wins */
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        vcpu_arch_reset(&m->vcpu[0], m->config);
        vuart_reset(m);                 /* the rebooted guest starts clean */
        vwdt_reset(m);
        dm_lines_off(m);
        vm_arch_dev_quiesce(m);         /* HSM-009: devices kept, quiet */
        ptdev_reset_vm(m);              /* HV-048: bindings kept, re-armed */
        (void)vm_resume(m);             /* pause bit only: nothing is queued */
        m->lc = VM_LC_CREATED;
    }
    vm_lc_unlock(m);
    return rc;
}

/* vm_destroy's body, lock held. */
static int destroy_locked(struct vm *m)
{
    int rc = teardown_check(m);

    if (rc == VM_LC_OK)
        rc = vm_arch_destroy(m);        /* first: on failure nothing changed */
    if (rc == VM_LC_OK) {
        __atomic_store_n(&m->restart, 0, __ATOMIC_RELEASE);   /* the Service VM's call wins */
        vm_arch_dev_quiesce(m);         /* HSM-009: its devices stop first */
        iommu_vm_release(m);            /* its devices stop reaching its RAM */
        ptdev_release_vm(m);            /* HV-048: and their lines it */
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        vuart_reset(m);                 /* no stale mask to pulse an EMPTY VM */
        vwdt_reset(m);
        dm_lines_off(m);
        (void)vm_resume(m);
        m->lc = VM_LC_EMPTY;
    }
    return rc;
}

int vm_destroy(struct vm *m)
{
    vm_lc_lock(m);
    int rc = destroy_locked(m);
    vm_lc_unlock(m);
    return rc;
}

bool vm_boot_image_ok(const struct vm_config *cfg)
{
    if (cfg->boot_len == 0U)
        return true;
    if (cfg->load_order != VM_LOAD_STATIC || cfg->boot_off > cfg->mem_size ||
        cfg->boot_len > cfg->mem_size - cfg->boot_off ||
        cfg->boot_copy_pa + cfg->boot_len < cfg->boot_copy_pa)
        return false;
    /* Post-launched VMs' RAM comes from the Service VM's: static RAM covers
     * every VM's, and the peer window maps a static VM's. */
    for (u32 i = 0; i < NR_VMS; i++) {
        const struct vm_config *o = &vm_configs[i];

        if (o->load_order == VM_LOAD_STATIC && o->mem_size != 0U &&
            cfg->boot_copy_pa < o->ram_pa + o->mem_size &&
            o->ram_pa < cfg->boot_copy_pa + cfg->boot_len)
            return false;
    }
    return true;
}

int vm_restart(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    int rc;

    vm_lc_lock(m);
    u64 want = __atomic_load_n(&m->restart, __ATOMIC_ACQUIRE);

    if (want == 0U) {
        rc = VM_LC_EINVAL;              /* overruled before we got here */
    } else if (m->lc != VM_LC_STARTED ||
               __atomic_load_n(&m->pause_state, __ATOMIC_ACQUIRE) != want) {
        rc = VM_LC_EINVAL;              /* the Service VM resumed it (and maybe
                                         * paused it again): its call */
    } else if (!stopped(m)) {
        vm_lc_unlock(m);
        return VM_LC_EBUSY;             /* a pCPU has yet to confirm */
    } else if ((rc = destroy_locked(m)) == VM_LC_OK) {
        u8 *ram = cpu_arch_map_ram(cfg->ram_pa, cfg->mem_size);
        size_t end = cfg->boot_off + cfg->boot_len;

        /* Nothing of the last boot survives (H-186's static half): the
         * window is overwritten, the rest zeroed.
         * shortcut: done in one go with IRQs masked (about 1 s for 256 MB
         * on TCG), stalling this pCPU's other vCPUs; split it into chunks
         * that yield once a latency-bound VM shares the pCPU. */
        if (ram != NULL) {
            __builtin_memcpy(ram + cfg->boot_off,
                             (const void *)cfg->boot_copy_pa, cfg->boot_len);
            __builtin_memset(ram, 0, cfg->boot_off);
            __builtin_memset(ram + end, 0, cfg->mem_size - end);
            cpu_arch_dcache_clean(ram, cfg->mem_size);   /* it boots MMU off */
            cpu_arch_unmap_ram(ram, cfg->mem_size);
        }
        /* Unmappable: left off, as a failed create leaves it. */
        rc = ram == NULL ? VM_LC_EINVAL : create_locked(m, cfg);
        if (rc == VM_LC_OK) {
            m->vcpu[0].state = VCPU_RUNNABLE;        /* as vm_start */
            m->lc = VM_LC_STARTED;
        }
    }
    __atomic_store_n(&m->restart, 0, __ATOMIC_RELEASE);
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
/* Every VM off: no vCPU on and no restart pending. The fence pairs with
 * another VM's own stop: of two last VMs stopping at once, at least one
 * sees both off.
 * shortcut: vm_guest_stop stores a restart only after its vCPUs are OFF,
 * so a static VM rebooting in that window counts as off; only when every
 * other VM powers off at that moment. Store the request first if a reboot
 * must never be cut short. A failed vm_restart leaves its VM off without a
 * new check: the platform then idles instead of powering off. */
static bool vm_all_off(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        if (__atomic_load_n(&vm[i].restart, __ATOMIC_ACQUIRE) != 0U)
            return false;
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            if (__atomic_load_n(&vm[i].vcpu[j].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
                return false;
    }
    return true;
}

void vm_guest_stop(struct vm *m, u32 event)
{
    u32 here = current_vcpu_id();

    for (u32 idx = 0; idx < (u32)VCPUS_PER_VM; idx++) {
        u32 pcpu = m->config->vcpu_pcpu[idx];

        if (vcpu_state_stop(&m->vcpu[idx].state) == VCPU_RUNNING && pcpu != here)
            cpu_arch_kick(pcpu);   /* orders the OFF store before the IPI */
    }
    /* HV-047: a static VM that kept its boot image is rebooted by the
     * hypervisor. Paused, so each of its pCPUs confirms at its safe point
     * (the kick wakes an idle one); vCPU0's pCPU then runs vm_restart. Not
     * under a pause the Service VM holds (a second-stage edit): its resume
     * would fail and its edit land on the new boot. The request is the
     * pause word itself, so a resume (and any later pause) cancels it; a
     * resume racing the read below leaves an unpaused word: no request.
     * Every pCPU of m is kicked, as sched_vm_pause does: none of them is
     * parked for good (the busy-spin case above).
     * shortcut: a pCPU of m that never confirms (it failed to power on)
     * keeps vCPU0's pCPU polling out of WFI until the Service VM resumes or
     * destroys m; check the pCPUs are online once one can be missing. */
    u64 word;

    if (event == VM_LIFELINE_GUEST_RESET && m->config->boot_len != 0U &&
        vm_pause(m) == 0 &&
        ((word = __atomic_load_n(&m->pause_state, __ATOMIC_ACQUIRE)) & 1ULL)) {
        __atomic_store_n(&m->restart, word, __ATOMIC_RELEASE);
        for (u32 p = 0; p < NR_CPUS; p++)
            if (p != here && vm_has_pcpu(m, p))
                cpu_arch_kick(p);
    }
    vm_lifeline_post(m, event);   /* the Service VM still sees the reset */

    /* HV-033 (ACRN's shutdown_vm -> shutdown_system): the last VM to power
     * off powers the platform off, whichever it is. */
    if (event == VM_LIFELINE_GUEST_OFF && vm_all_off()) {
        printk("[hv] platform: every VM is off - system off\n");
        cpu_arch_system_off();
    }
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

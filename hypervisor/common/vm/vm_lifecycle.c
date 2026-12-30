/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0037: VM lifecycle state machine (see vm.h). */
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

/* a post-launched VM runs on a copy of its slot's static entry,
 * taken at create, so the device model can set its affinity before it
 * starts; every reader keeps reading m->config. */
static struct vm_config launch_cfg[NR_VMS];
/* Affinity changes and post-launched starts check every VM's pCPUs and
 * then change one: one at a time, so two VMs cannot both claim a pCPU.
 * Taken before any VM's lifecycle lock. */
static struct spinlock affinity_lock = SPINLOCK_INIT;
/* A post-launched VM holds its pCPUs from its SET_AFFINITY or start to its
 * destroy, first come: pcpus_held, set under affinity_lock with the check, is
 * the creation that took them; the next (VM's own lock) leaves it behind. */
static u32 creations[NR_VMS], pcpus_held[NR_VMS];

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
        __atomic_store_n(&m->vcpu[i].leaving, 0U, __ATOMIC_RELEASE);
        m->vcpu[i].io_wait.active = false;
        if (page != NULL)
            io_req_release(&page->slot[i]);
        /* Wake paths CAS this field; at run time (reset) publish it like them. */
        __atomic_store_n(&m->vcpu[i].state, VCPU_OFF, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&m->stopping, 0U, __ATOMIC_RELEASE);
}

/* the device model's lines go with the guest. A level line
 * left high -- the guest reset, or the DM died, before lowering it -- would
 * fire again at every EOI of the next guest on this slot. So does
 * the Service VM's throttle and what it held: the next guest starts
 * unthrottled. */
static void dm_lines_off(struct vm *m)
{
    for (u32 i = 0; i < (u32)VIRQ_MAX; i++)
        (void)virq_release(m, i, VIRQ_SRC_DM);
    virq_throttle_reset(m);
}

/* Shut the device model's line and MSI calls out of m (or let them back
 * in); shutting waits for one under way (vm.h, irq_lock). */
static void dm_irq_shut(struct vm *m, bool shut)
{
    spin_lock(&m->irq_lock);
    m->irq_shut = shut;
    spin_unlock(&m->irq_lock);
}

/* The device model's choice of pCPUs, rt and pmu, a field at a time: the
 * scheduler (vm_has_pcpu), arm64's PMU interrupt, VM_QUERY and other VMs'
 * affinity checks read them without this VM's lock. */
static void launch_affinity(struct vm_config *l, const u8 pcpu[VCPUS_PER_VM], u32 n,
                            bool rt, bool pmu, bool tee)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        __atomic_store_n(&l->vcpu_pcpu[i], pcpu[i], __ATOMIC_RELAXED);
    __atomic_store_n(&l->nr_vcpus, (u8)n, __ATOMIC_RELAXED);
    __atomic_store_n(&l->rt, rt, __ATOMIC_RELAXED);
    __atomic_store_n(&l->pmu, pmu, __ATOMIC_RELAXED);
    l->tee = tee;
}

/* vm_create's body, lock held: from EMPTY only. */
static int create_locked(struct vm *m, const struct vm_config *cfg)
{
    if (m->lc != VM_LC_EMPTY)
        return VM_LC_EINVAL;
    __atomic_store_n(&creations[m->id], creations[m->id] + 1U, __ATOMIC_RELAXED);
    if (cfg->load_order == VM_LOAD_POST_LAUNCHED && cfg != &launch_cfg[m->id]) {
        struct vm_config *l = &launch_cfg[m->id];

        /* the board's affinity, not the last DM's. Whole while nothing
         * reads the copy (m->config is not on it yet); then only what
         * the device model sets, since the rest is the board's (const). */
        if (m->config != l) {
            *l = *cfg;
        } else {
            launch_affinity(l, cfg->vcpu_pcpu, cfg->nr_vcpus, cfg->rt, cfg->pmu, cfg->tee);
            l->mmio_base = cfg->mmio_base;
            l->mmio_size = cfg->mmio_size;
        }
        cfg = l;
    }
    if (m->config != cfg)       /* filled first: lock-free readers acquire it */
        __atomic_store_n(&m->config, cfg, __ATOMIC_RELEASE);
    vcpus_off(m);
    /* Any arch failure is one answer: its own codes may equal
     * VM_LC_EINVAL (stage2_init's S2_EINVAL is -1). */
    if (vm_arch_create(m) != 0)
        return VM_LC_ENOMEM;
    vcpu_arch_reset(&m->vcpu[0], cfg);
    vuart_reset(m);         /* nothing typed while EMPTY */
    vwdt_reset(m);          /* nor counted */
    dm_lines_off(m);
    dm_irq_shut(m, false);  /* a destroy left it shut (vm.h) */
    /* release: affinity_check reads the fields above once it sees this */
    __atomic_store_n(&m->lc, VM_LC_CREATED, __ATOMIC_RELEASE);
    return VM_LC_OK;
}

int vm_create(struct vm *m, const struct vm_config *cfg)
{
    vm_lc_lock(m);
    /* EMPTY while vm_restart puts its RAM back: not the Service VM's yet */
    int rc = m->scrub_left != 0U ? VM_LC_EBUSY : create_locked(m, cfg);
    if (rc == VM_LC_OK) {               /* vm_restart's create keeps them */
        __atomic_store_n(&m->fault_reports, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&m->fault_parks, 0U, __ATOMIC_RELAXED);
        for (u32 k = 0U; k < VM_LOG_KINDS; k++)
            __atomic_store_n(&m->log_count[k], 0U, __ATOMIC_RELAXED);
    }
    vm_lc_unlock(m);
    return rc;
}

/*
 * may m's vCPUs run on pcpu[] (and, rt, own them)? Every other VM
 * counts -- a static one always (its pinning is the board's, whether it
 * runs or not), a post-launched one while it holds them. The Service VM's
 * pCPUs and a real-time VM's are nobody else's; a real-time VM shares with
 * nothing, not even itself. Under affinity_lock.
 */
static int affinity_check(const struct vm *m, const u8 pcpu[VCPUS_PER_VM], u32 n,
                          bool rt)
{
    if (n == 0U || n > (u32)VCPUS_PER_VM)
        return VM_LC_EINVAL;
    for (u32 i = 0; i < n; i++) {
        if (pcpu[i] >= (u8)NR_CPUS)
            return VM_LC_EINVAL;
        for (u32 j = 0; rt && j < i; j++)
            if (pcpu[j] == pcpu[i])
                return VM_LC_EINVAL;
    }
    for (u32 k = 0; k < (u32)NR_VMS; k++) {
        const struct vm *o = &vm[k];
        /* o's own lock is not held: it may be created meanwhile */
        const struct vm_config *c = __atomic_load_n(&o->config, __ATOMIC_ACQUIRE);
        /* lc first: a create counts itself before it is CREATED */
        bool held = __atomic_load_n(&o->lc, __ATOMIC_ACQUIRE) != VM_LC_EMPTY &&
                    __atomic_load_n(&creations[k], __ATOMIC_RELAXED) == pcpus_held[k];

        if (o == m || (c->load_order == VM_LOAD_POST_LAUNCHED && !held))
            continue;
        for (u32 i = 0; i < n; i++)
            if (vm_has_pcpu(o, pcpu[i]) &&
                (rt || __atomic_load_n(&c->rt, __ATOMIC_RELAXED) || vm_is_service(o)))
                return VM_LC_EBUSY;
    }
    return VM_LC_OK;
}

int vm_set_affinity(struct vm *m, const u8 pcpu[VCPUS_PER_VM], u32 n, bool rt, bool pmu, bool tee)
{
    int rc;

    /* before the lock: a create may publish m->config meanwhile */
    if (__atomic_load_n(&m->config, __ATOMIC_ACQUIRE)->load_order != VM_LOAD_POST_LAUNCHED)
        return VM_LC_EPERM;
    spin_lock(&affinity_lock);
    vm_lc_lock(m);
    rc = (m->lc != VM_LC_CREATED || (pmu && (!rt || !vm_arch_pmu_ok()))) ? VM_LC_EINVAL :
         affinity_check(m, pcpu, n, rt);
    /* last: a TEE that took the client must not be left with it by a
     * refusal of ours; asked only of a change, so a client set again is
     * not registered (nor reported) twice */
    if (rc == VM_LC_OK && tee != m->config->tee)
        rc = vm_arch_tee(m, tee);
    if (rc == VM_LC_OK) {
        launch_affinity(&launch_cfg[m->id], pcpu, n, rt, pmu, tee);
        pcpus_held[m->id] = creations[m->id];
        ptdev_reset_vm(m);      /* its passthrough lines follow it */
    }
    vm_lc_unlock(m);
    spin_unlock(&affinity_lock);
    return rc;
}

int vm_set_mmio_window(struct vm *m, u64 base, u64 size)
{
    int rc;

    if (__atomic_load_n(&m->config, __ATOMIC_ACQUIRE)->load_order != VM_LOAD_POST_LAUNCHED)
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
        /* one whose affinity was never set claims the board's now */
        rc = m->config->load_order != VM_LOAD_POST_LAUNCHED ? VM_LC_OK :
             affinity_check(m, m->config->vcpu_pcpu, m->config->nr_vcpus,
                            m->config->rt);
    }
    if (rc == VM_LC_OK) {
        /* Init-time authorization, not a vcpu_state_step event: nothing
         * runs this vCPU before it is queued (same as the boot path). */
        __atomic_store_n(&m->vcpu[0].state, VCPU_RUNNABLE, __ATOMIC_RELEASE);
        __atomic_store_n(&m->lc, VM_LC_STARTED, __ATOMIC_RELAXED);
        pcpus_held[m->id] = creations[m->id];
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
    if (m->lc == VM_LC_EMPTY)           /* or rebooting: retry, then it is back */
        return m->scrub_left != 0U ? VM_LC_EBUSY : VM_LC_EINVAL;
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
        dm_irq_shut(m, true);
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        vcpu_arch_reset(&m->vcpu[0], m->config);
        vuart_reset(m);                 /* the rebooted guest starts clean */
        vwdt_reset(m);
        dm_lines_off(m);
        vm_arch_dev_quiesce(m);         /* devices kept, quiet */
        vm_arch_reset(m);               /* the firmware forgets the last guest */
        /* Before the rebind: a source asserted then is the next guest's
         * and must not be dropped. The device model's calls stay refused
         * (every vCPU OFF) till start. */
        dm_irq_shut(m, false);
        ptdev_reset_vm(m);              /* bindings kept, re-armed */
        (void)vm_resume(m);             /* pause bit only: nothing is queued */
        __atomic_store_n(&m->lc, VM_LC_CREATED, __ATOMIC_RELAXED);
    }
    vm_lc_unlock(m);
    return rc;
}

/* vm_destroy's body, lock held. */
static int destroy_locked(struct vm *m)
{
    int rc = teardown_check(m);

    if (rc == VM_LC_OK) {
        dm_irq_shut(m, true);           /* before its tables go: the vITS walks them */
        rc = vm_arch_destroy(m);        /* first: on failure nothing changed */
        if (rc != VM_LC_OK)
            dm_irq_shut(m, false);
    }
    if (rc == VM_LC_OK) {
        __atomic_store_n(&m->restart, 0, __ATOMIC_RELEASE);   /* the Service VM's call wins */
        vm_arch_dev_quiesce(m);         /* its devices stop first */
        iommu_vm_release(m);            /* its devices stop reaching its RAM */
        ptdev_release_vm(m);            /* and their lines it */
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vcpu_arch_destroy(&m->vcpu[i]);
        vcpus_off(m);
        vuart_reset(m);                 /* no stale mask to pulse an EMPTY VM */
        vwdt_reset(m);
        dm_lines_off(m);
        (void)vm_resume(m);
        __atomic_store_n(&m->lc, VM_LC_EMPTY, __ATOMIC_RELAXED);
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

/* The RAM as it booted, in VM_SCRUB_CHUNK steps: the window copied back
 * from the kept image, the rest zeroed, cleaned (it boots MMU off). One
 * call does steps for up to VM_SCRUB_BUDGET_US, then returns to the
 * scheduler: a step's cost is not fixed -- on TCG a store to a page the
 * guest ran code from is slow, 2 MB of kernel text took about 1 s. */
#ifndef VM_SCRUB_CHUNK
#define VM_SCRUB_CHUNK (64UL << 10)
#endif
#define VM_SCRUB_BUDGET_US 2000U

/* [at, at + n) of the RAM; false: it cannot be mapped.
 * shortcut: a map and unmap (a broadcast TLBI on arm64) per 64 KB step;
 * map the budget's span once if that shows on hardware. */
static bool scrub_chunk(const struct vm_config *cfg, u64 at, u64 n)
{
    u64 b0 = cfg->boot_off, b1 = cfg->boot_off + cfg->boot_len;
    u8 *ram = cpu_arch_map_ram(cfg->ram_pa + at, n);

    if (ram == NULL)
        return false;
    for (u64 o = at; o < at + n;) {     /* split at the window's edges */
        u64 e = o < b0 ? b0 : o < b1 ? b1 : at + n;

        if (e > at + n)
            e = at + n;
        if (o >= b0 && o < b1)
            __builtin_memcpy(ram + (o - at),
                             (const void *)(cfg->boot_copy_pa + (o - b0)), e - o);
        else
            __builtin_memset(ram + (o - at), 0, e - o);
        o = e;
    }
    cpu_arch_dcache_clean(ram, n);
    cpu_arch_unmap_ram(ram, n);
    return true;
}

/* Steps for up to the budget (one step when the timer frequency is
 * unknown, 0); the VM is created before scrub_left drops to 0, so
 * vm_all_off sees it on throughout. */
static int scrub_step(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    u64 t0 = cpu_arch_now();
    u64 budget = cpu_arch_timer_freq() * VM_SCRUB_BUDGET_US / 1000000U;
    u64 left = m->scrub_left;
    int rc;

    do {
        u64 n = left < VM_SCRUB_CHUNK ? left : VM_SCRUB_CHUNK;

        if (!scrub_chunk(cfg, cfg->mem_size - left, n)) {
            /* unmappable: left off, as a failed create leaves it */
            __atomic_store_n(&m->scrub_left, 0, __ATOMIC_RELEASE);
            return VM_LC_EINVAL;
        }
        left -= n;
    } while (left != 0U && cpu_arch_now() - t0 < budget);
    if (left != 0U) {
        __atomic_store_n(&m->scrub_left, left, __ATOMIC_RELEASE);
        return VM_LC_EBUSY;
    }
    rc = create_locked(m, cfg);
    if (rc == VM_LC_OK) {
        /* as vm_start; before scrub_left drops, for vm_all_off */
        __atomic_store_n(&m->vcpu[0].state, VCPU_RUNNABLE, __ATOMIC_RELEASE);
        __atomic_store_n(&m->lc, VM_LC_STARTED, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&m->scrub_left, 0, __ATOMIC_RELEASE);
    return rc;
}

int vm_restart(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    int rc;

    vm_lc_lock(m);
    if (m->scrub_left != 0U) {
        rc = scrub_step(m);
        vm_lc_unlock(m);
        return rc;
    }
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
    } else {
        /* Nothing of the last boot survives (the static half): the
         * window is overwritten, the rest zeroed -- a budget's worth now,
         * the rest on later calls, each from this pCPU's scheduler loop
         * with IRQs masked (256 MB at once held it seconds on TCG).
         * Destroyed first, so its devices are quiet; EMPTY until the RAM
         * is back. scrub_left is set before destroy clears the request
         * and cleared after create, so vm_all_off never sees it off. */
        __atomic_store_n(&m->scrub_left, cfg->mem_size, __ATOMIC_RELEASE);
        if ((rc = destroy_locked(m)) == VM_LC_OK)
            rc = scrub_step(m);
        else
            __atomic_store_n(&m->scrub_left, 0, __ATOMIC_RELEASE);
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
 * A sibling's CPU_ON / SIPI cannot start a vCPU behind the stop: each
 * vCPU is stopped under its start claim, after m->stopping is set, so a
 * start already under way finishes first and is stopped with the rest,
 * and a later one sees the flag once it has the claim.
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
        if (__atomic_load_n(&vm[i].restart, __ATOMIC_ACQUIRE) != 0U ||
            __atomic_load_n(&vm[i].scrub_left, __ATOMIC_ACQUIRE) != 0U)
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

    /* published by each claim's release below */
    __atomic_store_n(&m->stopping, 1U, __ATOMIC_RELAXED);
    for (u32 idx = 0; idx < (u32)VCPUS_PER_VM; idx++) {
        struct vcpu *v = &m->vcpu[idx];
        u32 pcpu = m->config->vcpu_pcpu[idx];
        u32 unclaimed = 0U;

        /* a start holds the claim across leaf locks only (x86: its vLAPIC's,
         * the timer queue's, printk's): call this holding none of them
         * (vwdt_fire holds m's irq_lock, which no start takes) */
        while (!__atomic_compare_exchange_n(&v->on_claim, &unclaimed, 1U, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            unclaimed = 0U;
            cpu_arch_relax();
        }
        /* leaving before OFF, for ptdev.c's drained; one OFF already keeps
         * the mark an earlier stop may have left. */
        if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_OFF) {
            __atomic_store_n(&v->leaving, 1U, __ATOMIC_RELAXED);
            if (vcpu_state_stop(&v->state) != VCPU_RUNNING)
                __atomic_store_n(&v->leaving, 0U, __ATOMIC_RELEASE);   /* in no guest */
            else if (pcpu != here)
                cpu_arch_kick(pcpu);   /* orders the OFF store before the IPI */
        }
        __atomic_store_n(&v->on_claim, 0U, __ATOMIC_RELEASE);
    }
    /* a static VM that kept its boot image is rebooted by the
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

    /* ACRN's shutdown_vm -> shutdown_system: the last VM to power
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

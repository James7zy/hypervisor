/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <printk.h>
#include <vm.h>
#include <percpu.h>
#include <uart.h>
#include <vuart.h>
#include <vwdt.h>
#include <cpu.h>
#include <vm_config.h>
#include <sched.h>
#include <io_req.h>

struct vm vm[NR_VMS];

_Static_assert(NR_VMS <= IO_REQ_MAX_PAGES,
               "io_req page registry must cover every VM");

void vm_init(void)
{
    io_req_pages_init(NR_VMS);
    board_irq_owners_init();   /* the EL2 INTID claims */

    for (u32 vmi = 0; vmi < (u32)NR_VMS; vmi++) {
        struct vm *m = &vm[vmi];

        m->id     = vmi;
        m->config = &vm_configs[vmi];   /* read below; vm_create sets it too */
        m->lc     = VM_LC_EMPTY;
        m->pause_state = 0;
        m->io_req_base_ipa = 0;
        virq_init(m);
        for (u32 p = 0; p < NR_CPUS; p++)
            m->pause_ack[p] = 0;

        const struct vm_config *cfg = m->config;

        /*
         * Per-vCPU affinity bounds (M11 slice A, D6): every affinity entry
         * must name a pCPU that exists, or later code indexes percpu[] / arch
         * per-pCPU arrays out of bounds. The old compile-time
         * NR_VMS*VCPUS_PER_VM<=NR_CPUS assert could not express 1:N data.
         * Duplicates (vCPUs sharing a pCPU) are legal: slice A runs the
         * lowest-(vmi,idx) one, sharing executes from slice B.
         */
        if (cfg->nr_vcpus == 0U || cfg->nr_vcpus > (u8)VCPUS_PER_VM) {
            printk("[hv] BUG: vm[%u].config->nr_vcpus=%u not 1..%u\n",
                   (unsigned)vmi, (unsigned)cfg->nr_vcpus, (unsigned)VCPUS_PER_VM);
            cpu_arch_halt();
        }
        /* every entry, used or not: some per-vCPU loops index percpu[]
         * with an OFF slot's too (vgic_lr_clear_vcpu) */
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
            if (cfg->vcpu_pcpu[i] >= (u8)NR_CPUS) {
                printk("[hv] BUG: vm[%u].config->vcpu_pcpu[%u]=%u >= NR_CPUS=%u\n",
                       (unsigned)vmi, (unsigned)i,
                       (unsigned)cfg->vcpu_pcpu[i], (unsigned)NR_CPUS);
                cpu_arch_halt();
            }
        }
        if (vm_rt_pcpu_shared(vm_configs, vmi)) {
            printk("[hv] BUG: real-time vm[%u] shares a pCPU with a static VM\n",
                   (unsigned)vmi);
            cpu_arch_halt();
        }

        /* The Service VM's reset is the whole system's. */
        if (!vm_boot_image_ok(cfg) || (vmi == 0U && cfg->boot_len != 0U)) {
            printk("[hv] BUG: vm[%u] boot image window or copy overlaps\n", (unsigned)vmi);
            cpu_arch_halt();
        }

        /* the io_req upcall line is the hypervisor's own, so neither
         * the device model nor a passthrough binding can take it over. */
        if (cfg->upcall_irq != 0U &&
            virq_claim(m, cfg->upcall_irq, VIRQ_SRC_HV, false) != 0) {
            printk("[hv] BUG: vm[%u] upcall line %u not claimable\n",
                   (unsigned)vmi, (unsigned)cfg->upcall_irq);
            cpu_arch_halt();
        }

        /* ADR-0038: a post-launched slot is the device model's to create
         * and to give RAM. Only what does not depend on its resources is set
         * up here: its vCPUs know their VM and index, and stay OFF (an idle
         * pCPU's cur_vcpu may name one). */
        if (cfg->load_order == VM_LOAD_POST_LAUNCHED) {
            for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
                m->vcpu[i].owner    = m;
                m->vcpu[i].vcpu_idx = i;
                m->vcpu[i].state    = VCPU_OFF;
            }
            continue;
        }

        /* ADR-0037: every static slot is created and
         * started. create leaves every vCPU OFF with vcpu[0] reset (and the
         * launch line logged); start authors vcpu[0] RUNNABLE -- init-time,
         * not a vcpu_state_step event -- which sched_init then queues.
         * vcpu[1+]'s regs are authored when the guest powers them on
         * (arm64: PSCI CPU_ON). */
        /* keep the boot image as the loader left it, before the
         * guest runs on it; vm_restart puts it back. */
        if (cfg->boot_len != 0U) {
            const void *img = cpu_arch_map_ram(cfg->ram_pa + cfg->boot_off,
                                               cfg->boot_len);

            if (img == NULL) {
                printk("[hv] BUG: vm[%u] boot image not mappable\n", (unsigned)vmi);
                cpu_arch_halt();
            }
            __builtin_memcpy((void *)cfg->boot_copy_pa, img, cfg->boot_len);
            cpu_arch_unmap_ram((void *)(uintptr_t)img, cfg->boot_len);
        }
        if (vm_create(m, cfg) != VM_LC_OK) {
            /* Its second-stage tables could not be built (pool exhausted or
             * the equivalence self-check failed): the slot stays EMPTY and
             * every vCPU OFF, so the VM never runs. One bad VM must not
             * stop the others or the pCPU. */
            printk("[hv] BUG: VM%u arch init failed; VM left OFF\n",
                   (unsigned)vmi);
            continue;
        }
        (void)vm_start(m);
    }

    /* MMIO devices, once at boot, on every VM's own bus. */
    vm_arch_devices_init();
    vuart_bus_init();
    vwdt_init();

    sched_init();   /* queues filled from the authored states (M11 B1) */
}

struct vcpu *vcpu_for_pcpu(u32 pcpu)
{
    for (u32 vmi = 0; vmi < (u32)NR_VMS; vmi++) {
        for (u32 i = 0; i < (u32)vm[vmi].config->nr_vcpus; i++) {
            if ((u32)vm[vmi].config->vcpu_pcpu[i] == pcpu)
                return &vm[vmi].vcpu[i];
        }
    }
    return NULL;
}

/*
 * ACQUIRE: a vCPU's state is published by another pCPU (or by an interrupt on
 * this one), and these counts are only ever read as a sample.
 */
u32 vm_online_vcpus(const struct vm *v)
{
    u32 n = 0;

    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        if (__atomic_load_n(&v->vcpu[i].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            n++;
    return n;
}

bool vm_any_vcpu_on(const struct vm *v)
{
    return vm_online_vcpus(v) != 0U;
}

/* tell the Service VM a new io_req is waiting -- one edge on its
 * upcall line (ACRN's upcall vector). */
void vm_service_upcall(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm_is_service(&vm[i]) && vm[i].config->upcall_irq != 0U)
            (void)virq_pulse(&vm[i], vm[i].config->upcall_irq, VIRQ_SRC_HV);
}

bool vm_is_service(const struct vm *v)
{
    return v->id == 0U;
}

void vm_run(void)
{
    /*
     * Make this pCPU's percpu slot (arm64: TPIDR_EL2) the single source of
     * truth for "current vCPU on this core" before the first guest entry.
     * The arch's exception-entry asm reads the guest frame through
     * &percpu[id]->cur_vcpu (PERCPU_CUR_VCPU) instead of the address of a
     * single global VM (M3.5 Slice 1; supersedes the ADR-0003 trick). CPU0
     * is always VM0 vCPU0.
     */
    percpu[0].cpu_id   = 0;
    percpu[0].cur_vcpu = &vm[0].vcpu[0];
    /* The boot pCPU is online too: secondary.c publishes .online for the
     * PSCI-brought-up cores, and AFFINITY_INFO's ON mapping reads run state;
     * .online stays the physical-online fact. */
    percpu[0].online   = 1;
    cpu_arch_set_this_percpu(&percpu[0]);

    /* Boot identity: CPU0 IS VM0's vCPU0 by construction below (both loops
     * hardcode it). A config affining it elsewhere would silently double-run
     * one vCPU on two pCPUs — catch it here (gate-2 Minor 5). */
    if (vcpu_for_pcpu(0) != &vm[0].vcpu[0]) {
        printk("[hv] BUG: pCPU0 must host VM0 vCPU0 (vm_config.vcpu_pcpu)\n");
        cpu_arch_halt();
    }

    /*
     * CPU0 owns the physical console UART's RX interrupt, matching the
     * existing routing. Enable RX + receive-timeout interrupts once, before
     * the guest-entry loop: from here the hypervisor drains the physical FIFO
     * itself on every RX interrupt and feeds bytes to the vuart model
     * (M5 slice 2).
     */
#ifdef CONFIG_DEBUG_UART
    uart_rx_irq_enable();   /* release: the Service VM's UART */
#endif

    /*
     * M11 slice A boot flow: the hypervisor brings up EVERY physical pCPU.
     * Each secondary finds its statically affined vCPU (secondary_main ->
     * vcpu_for_pcpu) or idles; boot vCPUs were authored RUNNABLE by vm_init,
     * so their pCPUs enter them right away. This replaces the old "power on
     * only each VM's boot pCPU" loop and turns guest CPU_ON into a kick (the
     * pCPU is already online), not a firmware power-on.
     */
    for (u32 p = 1; p < (u32)NR_CPUS; p++) {
        s64 r = cpu_arch_power_on(p);
        if (r != 0)
            printk("[hv] pCPU%u power-on failed (%d)\n",
                   (unsigned)p, (int)r);
    }

    /* The scheduler loop (M11 B2 hoist) — see common/sched/sched.c. */
    sched_loop(0);
}

bool vm_rt_pcpu_shared(const struct vm_config *cfgs, u32 vmi)
{
    const struct vm_config *c = &cfgs[vmi];

    if (!c->rt || c->load_order == VM_LOAD_POST_LAUNCHED)
        return false;
    for (u32 i = 0; i < c->nr_vcpus; i++) {
        for (u32 k = 0; k < (u32)NR_VMS; k++) {
            const struct vm_config *o = &cfgs[k];

            if (o->load_order == VM_LOAD_POST_LAUNCHED)
                continue;
            for (u32 j = 0; j < o->nr_vcpus && j < (u32)VCPUS_PER_VM; j++)
                if (o->vcpu_pcpu[j] == c->vcpu_pcpu[i] && (k != vmi || j != i))
                    return true;
        }
    }
    return false;
}

/* Without v's lock (the scheduler's every pass): a create may publish
 * v->config, and it or an affinity change rewrite the fields, meanwhile. */
bool vm_has_pcpu(const struct vm *v, u32 pcpu)
{
    const struct vm_config *c = __atomic_load_n(&v->config, __ATOMIC_ACQUIRE);
    u32 n = __atomic_load_n(&c->nr_vcpus, __ATOMIC_RELAXED);

    for (u32 i = 0; i < n; i++)
        if (__atomic_load_n(&c->vcpu_pcpu[i], __ATOMIC_RELAXED) == pcpu)
            return true;
    return false;
}

void vm_pause_query(const struct vm *v, bool *paused, bool *quiesced)
{
    u64 first = __atomic_load_n(&v->pause_state, __ATOMIC_ACQUIRE);
    bool complete = true;

    for (u32 p = 0; p < NR_CPUS; p++)
        if (vm_has_pcpu(v, p) &&
            __atomic_load_n(&v->pause_ack[p], __ATOMIC_ACQUIRE) != first)
            complete = false;
    VM_PAUSE_TEST_POINT(QUERY_AFTER_ACKS, v);
    u64 last = __atomic_load_n(&v->pause_state, __ATOMIC_ACQUIRE);
    *paused = (last & 1ULL) != 0;
    *quiesced = *paused && first == last && complete;
}

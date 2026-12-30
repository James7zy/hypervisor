/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VM_H
#define HV_VM_H

#ifndef __ASSEMBLER__
#include <vm_mem.h>
#include <types.h>
#include <spinlock.h>
#include <vcpu_state.h>
#include <vcpu_stats.h>
#include <virq.h>
#include <mmio.h>
#include <percpu.h>   /* NR_CPUS (percpu.h forward-declares struct vcpu) */
/* Compile-time VM count. 1 until M5 slice 3; the Makefile overrides it
 * per guest profile (-DCONFIG_NR_VMS=N). */
#ifndef CONFIG_NR_VMS
#define CONFIG_NR_VMS 1
#endif
#define NR_VMS       CONFIG_NR_VMS
#define VCPUS_PER_VM 4   /* vCPU slots per VM; how many a VM uses is its
                            vm_config.nr_vcpus. Affinity must fit NR_CPUS
                            (validated per entry at boot in vm_init — the
                            compile-time NR_VMS*VCPUS_PER_VM assert was
                            replaced by that check, M11 slice A D6) */

#include <arch/vm.h>  /* struct arch_regs, struct vcpu_arch, struct vm_arch */


struct vm;

struct vcpu {
    struct arch_regs regs;   /* MUST be first: guest GPR frame (asm offset 0) */
    struct vcpu_arch arch;   /* arch-private vCPU state; asm-visible fields are
                                laid out in <arch/vm.h> */
    /* Generic fields below are NOT read by the exception-entry asm. */
    struct vm *owner;        /* back-pointer: trap handlers navigate via
                                current_vcpu()->owner instead of globals */
    u32        vcpu_idx;     /* VM-local vCPU index (the guest's CPU number) */
    enum vcpu_state state;   /* per-vCPU run state (M11 slice A); appended
                                after the asm-visible prefix — existing
                                VCPU_* offsets unchanged (pinned in
                                tests/checks/check_offsets_target.c) */
    bool       launched;     /* has run at least once since its latest CPU_ON
                                authorization (M11 B1): false → next entry is
                                a FRESH boot (vcpu_arch_load: interrupt state
                                blanked, guest CPU state neutralized); true →
                                resume (saved interrupt state restored only) */
    /* the forwarded MMIO access this vCPU is waiting on. Only valid
     * while state == VCPU_BLOCKED_IO; the arch completion hook consumes it. */
    struct {
        bool active;
        bool is_write;
        u8   rt;             /* arch handle of the destination register */
    } io_wait;
    /* diagnostic counters (appended; asm offsets unchanged). */
    struct vcpu_stats stats;
    /* 1 while a CPU_ON or SIPI authors this OFF vCPU, or vm_guest_stop
     * stops it: two siblings asking at once must not both write its
     * registers, and a stop waits for a start already under way. */
    u32 on_claim;
    /* 1 from a stop that finds this vCPU RUNNING (vm_guest_stop) until its
     * own pCPU is back in the run loop: OFF, yet its guest may still run. */
    u32 leaving;
    /* the owner's pt_gen this vCPU's interrupt state was last checked
     * against: written by the arch on the vCPU's own pCPU (arm64:
     * vgic_flush), read by ptdev_assign. */
    u32 pt_seen;
};

_Static_assert(__builtin_offsetof(struct vcpu, stats) % 4 == 0,
               "vcpu stats must be 4-byte aligned for relaxed sampling");

struct vm_config;

/* the lines a guest can make EL2 print at will (vm_log_ok); a register
 * it is given an UNDEF for has its own, apart from read-as-zero probes */
enum vm_log_kind {
    VM_LOG_HVC, VM_LOG_SMC, VM_LOG_PSCI, VM_LOG_SYSREG, VM_LOG_UNDEF, VM_LOG_IDREG,
    VM_LOG_DONE, VM_LOG_KINDS
};

struct vm {
    struct vcpu            vcpu[VCPUS_PER_VM];
    u32                    id;        /* index into vm[]; keys the per-VM
                                         file-static state in arch code
                                         and in dm/vuart.c */
    const struct vm_config *config;
    u64                    pause_state; /* low bit: paused; high 63: epoch */
    u64                    pause_ack[NR_CPUS]; /* only affinity pCPU writes its slot */
    /* Service VM only — base IPA at which every VM's io_req page is
     * visible in the Service VM's address space; 0 elsewhere. */
    u64                    io_req_base_ipa;
    /* this VM's shared interrupt lines (ADR-0033). */
    struct virq_table      virq;
    /* ADR-0037: lifecycle state (VM_LC_*) and the lock that
     * every transition and every edit of the VM's second stage holds. */
    u32                    lc;
    struct spinlock        lc_lock;
    /* The device model's line and MSI calls (HC_VM_IRQLINE,
     * HC_VM_INJECT_MSI), a passed-through device's interrupts
     * (ptdev_irq, ptdev_msi_irq), the throttle's window end, the vUART's
     * input (vuart_rx) and the watchdog's expiry (vwdt_fire, which also
     * counts it and asks for the guest's reset, vm_guest_stop, under the
     * lock) check irq_shut and deliver under irq_lock. A reset or destroy
     * sets it first, which waits out a delivery under way, so none reaches a
     * vCPU after its pending state is cleared. A destroy leaves it set
     * till the next create is done: a passed-through interrupt that read
     * its binding before the release may take irq_lock after the destroy,
     * and must not reach the EMPTY VM or its vGIC being zeroed (it would
     * have to wait out a create too to get in). Not lc_lock: a teardown
     * holds that through a function reset (up to about 2 s), on which an
     * irqfd's IRQLINE or a device's interrupt would spin at EL2. Order:
     * lc_lock, then irq_lock, then the watchdog's lock (vwdt.c), the
     * virq, vITS, vGIC, Stage-2 (s2_op_lock, the vITS's table walk), timer
     * and run-queue locks; ptdev_lock is released before it. Under it
     * vm_guest_stop also spins on m's vCPU start claims (no start takes
     * irq_lock; x86's prints one line in its claim) and pulses the Service VM's upcall line (its virq and
     * interrupt-controller locks, which take no irq_lock). */
    struct spinlock        irq_lock;
    bool                   irq_shut;
    /* Lifeline (ADR-0037): seq << 8 | the last VM_LIFELINE_* the guest
     * itself caused; seq counts every post, so a reader sees a new one. */
    u32                    lifeline;
    /* the guest asked for a reset and the hypervisor reboots it
     * from its boot image (vm_restart): the pause word that request made
     * (never 0); cleared when done or overruled. */
    u64                    restart;
    /* bytes of RAM vm_restart has still to put back: it does one
     * time budget per call, the slot EMPTY in between. 0: none. */
    u64                    scrub_left;
    /* 1 from the guest's own stop (vm_guest_stop) until its vCPUs are
     * reset: a CPU_ON or SIPI that claims a vCPU after the stop refuses. */
    u32                    stopping;
    /* the guest faults the arch has reported, its throttle's counts (arm64
     * data_abort_report): those the guest is given an abort for, and those
     * that park a vCPU. Kept across the guest's own reboot (vm_restart,
     * vm_reset), so a reboot loop cannot reopen the flood; 0 for a new
     * guest (vm_create), whose first faults print. */
    u32                    fault_reports;
    u32                    fault_parks;
    u32                    log_count[VM_LOG_KINDS];   /* the same, for vm_log_ok */
    /* counts the passthrough lines released from this VM while it may
     * hold a hardware-linked copy of them (vm_arch_ptdev_unbind true);
     * never reset, so an older count never reads as current. */
    u32                    pt_gen;
    /* this VM's MMIO trap-and-emulate bus; its port I/O
     * bus, the same region table keyed by port (x86 only fills it). */
    struct mmio_bus        mmio;
    struct mmio_bus        pio;
    /* arch-private per-VM state (<arch/vm.h>), built by
     * vm_arch_create and released by vm_arch_destroy. */
    struct vm_arch         arch;
};

_Static_assert(_Alignof(struct vm) >= 8 &&
               __builtin_offsetof(struct vm, pause_state) % 8 == 0 &&
               __builtin_offsetof(struct vm, pause_ack) % 8 == 0,
               "pause atomics must be naturally aligned");

extern struct vm vm[NR_VMS];

/* Whether a line its count throttles prints, one more on the count: the
 * first 8, then one in 1024 (a count wrapping to 0 too), so one line a
 * guest repeats cannot bury EL2's other lines. Log hygiene only: the
 * guest's own vUART can fill the console just as well. */
static inline bool log_count_prints(u32 *count)
{
    u32 n = __atomic_add_fetch(count, 1U, __ATOMIC_RELAXED);

    return (n <= 8U) || ((n % 1024U) == 0U);
}

/* the same, on VM `m`'s count of `kind`: no other VM or kind is silenced */
static inline bool vm_log_ok(struct vm *m, enum vm_log_kind kind)
{
    return log_count_prints(&m->log_count[kind]);
}

void vm_init(void);
void vm_run(void);

/*
 * The vCPU statically affined to pCPU `pcpu` (vm_config.vcpu_pcpu[]), or NULL
 * if none. With 1:1 tables this is the pCPU's only vCPU. Since B1 the run
 * loops pick through the per-pCPU RR queues instead; this is now the boot
 * identity check. (Shared-affinity identity per vCPU is
 * the queue's job, not a "lowest" pick anymore.)
 */
struct vcpu *vcpu_for_pcpu(u32 pcpu);

/*
 * Derived per-VM state: a VM is "on" while any of its vCPUs is not OFF. There
 * is no VM-level state machine yet, so the EL2 shell's vm_list and
 * HC_VM_QUERY both read this -- one implementation, one answer.
 */
bool vm_any_vcpu_on(const struct vm *v);
u32  vm_online_vcpus(const struct vm *v);
/* Service VM = VM0: static topology (ADR-0014), not a config field (E3). */
bool vm_is_service(const struct vm *v);
/* pulse the Service VM's io_req upcall line, if it has one. */
void vm_service_upcall(void);

/* Host-only deterministic interleavings; no hook or argument evaluation in
 * production builds. The host test force-includes its private declaration. */
#ifndef VM_PAUSE_TEST_POINT
#define VM_PAUSE_TEST_POINT(point, v) ((void)0)
#endif

/* Pausing is an asynchronous execution request, never permission to free RAM. */
#define VM_EALREADY (-1)

bool vm_has_pcpu(const struct vm *v, u32 pcpu);
/* static real-time VM vmi shares a pCPU with a static VM (itself
 * included); post-launched VMs are vm_set_affinity's to keep off */
bool vm_rt_pcpu_shared(const struct vm_config *cfgs, u32 vmi);

static inline bool vm_is_paused(const struct vm *v)
{
    return (__atomic_load_n(&v->pause_state, __ATOMIC_ACQUIRE) & 1ULL) != 0;
}

static inline int vm_pause(struct vm *v)
{
    u64 s = __atomic_load_n(&v->pause_state, __ATOMIC_ACQUIRE);

    if ((s & 1ULL) || (s >> 1) == (~0ULL >> 1))
        return VM_EALREADY;
    VM_PAUSE_TEST_POINT(PAUSE_BEFORE_CAS, v);
    return __atomic_compare_exchange_n(&v->pause_state, &s, s + 3, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
           ? 0 : VM_EALREADY;
}

static inline int vm_resume(struct vm *v)
{
    u64 s = __atomic_load_n(&v->pause_state, __ATOMIC_ACQUIRE);

    if (!(s & 1ULL))
        return VM_EALREADY;
    VM_PAUSE_TEST_POINT(RESUME_BEFORE_CAS, v);
    return __atomic_compare_exchange_n(&v->pause_state, &s, s & ~1ULL, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
           ? 0 : VM_EALREADY;
}

void vm_pause_query(const struct vm *v, bool *paused, bool *quiesced);

/*
 * ADR-0037: the VM lifecycle. A slot is EMPTY, CREATED
 * (resources built, every vCPU OFF, vCPU0 reset) or STARTED; "paused" is
 * the pause word on a STARTED VM. Each call takes m->lc_lock; reset and
 * destroy of a STARTED VM need it paused and quiesced, and never apply to
 * the Service VM.
 */
#define VM_LC_EMPTY    0U
#define VM_LC_CREATED  1U
#define VM_LC_STARTED  2U

#define VM_LC_OK       0
#define VM_LC_EINVAL  (-1)    /* not legal from the current state */
#define VM_LC_EBUSY   (-2)    /* not paused, or not quiesced yet */
#define VM_LC_EPERM   (-3)    /* the Service VM */
#define VM_LC_ENOSYS  (-4)    /* the arch cannot do it (yet) */
#define VM_LC_ENOMEM  (-5)    /* the arch could not build it (pages, ids) */
#define VM_LC_ENOSPC  (-6)    /* the TEE has no room for another client */

/* Lifeline events: what the guest did to its own lifecycle. */
#define VM_LIFELINE_NONE        0U
#define VM_LIFELINE_GUEST_OFF   1U    /* powered itself off */
#define VM_LIFELINE_GUEST_RESET 2U    /* asked to be reset */

int  vm_create(struct vm *m, const struct vm_config *cfg);
/* vCPU0 becomes RUNNABLE. At boot sched_init queues it; a run-time start
 * also queues it and kicks its pCPU (the hypercall does). A post-launched
 * VM holds its pCPUs from vm_set_affinity or its start, across resets, to
 * its destroy; VM_LC_EBUSY where another VM's hold excludes it. */
int  vm_start(struct vm *m);
/* the device model's affinity for a CREATED post-launched VM --
 * its n vCPUs (1..VCPUS_PER_VM, its nr_vcpus from now), vCPU i on pCPU
 * pcpu[i] -- whether it is real-time (vm_config.rt), and whether it has the
 * PMU passed through (vm_config.pmu, real-time only); create puts back
 * the board's. VM_LC_EPERM: not post-launched; VM_LC_EINVAL: not CREATED,
 * n out of range, a pCPU out of range, real-time naming one pCPU twice, or
 * the PMU without real-time or without a PMU (vm_arch_pmu_ok); VM_LC_EBUSY: a pCPU of the Service VM or of a real-time VM,
 * or (real-time) one any other VM holds. tee (vm_config.tee): the
 * VM a TEE client, asked of vm_arch_tee last and only when it changes,
 * whose refusal is the call's; a refused call changes nothing. */
int  vm_set_affinity(struct vm *m, const u8 pcpu[VCPUS_PER_VM], u32 n, bool rt, bool pmu, bool tee);
/* m (CREATED, post-launched) becomes a TEE client (on) or stops being one,
 * under m->lc_lock. on: VM_LC_OK, VM_LC_EINVAL (no TEE) or VM_LC_ENOSPC (the
 * TEE has no room); off lets the client go and answers VM_LC_OK. */
int  vm_arch_tee(struct vm *m, bool on);
/* ADR-0038 amendment: the device model's PCI MMIO window for a CREATED
 * post-launched VM (vm_config.mmio_base / mmio_size; size 0 drops it);
 * create puts back the board's, none. The caller checked alignment and
 * wrap. VM_LC_EPERM: not post-launched; VM_LC_EINVAL: not CREATED. */
int  vm_set_mmio_window(struct vm *m, u64 base, u64 size);
int  vm_reset(struct vm *m);
int  vm_destroy(struct vm *m);
/* For callers that must hold the lifecycle across their own work (the
 * hypercall layer: pause, resume, second-stage edits). Order: lc_lock
 * before any arch table lock. */
void vm_lc_lock(struct vm *m);
void vm_lc_unlock(struct vm *m);
/* Record a guest-caused lifeline event on m and notify the Service VM (its
 * upcall line); it reads the event with HC_VM_QUERY. Any context. */
void vm_lifeline_post(struct vm *m, u32 event);
/* A guest stops itself: every vCPU of m OFF, the running ones kicked out
 * of their guest, then vm_lifeline_post(m, event). From one of m's own
 * vCPUs' exits; the caller leaves its guest afterwards. */
void vm_guest_stop(struct vm *m, u32 event);
/* once every pCPU of m confirmed its pause, put a VM whose reset
 * request is pending back to how it booted -- destroy, zero its RAM,
 * restore its boot image, create, start -- and clear the request.
 * The RAM comes back about 2 ms of work per call, so the caller's pCPU
 * runs its other vCPUs in between.
 * VM_LC_OK: restarted, vCPU0 RUNNABLE (the caller queues it); EBUSY: not
 * confirmed yet, or RAM still to put back (call again); else the request
 * was dropped (the Service VM paused it no longer, reset or destroyed it)
 * or the rebuild failed. */
int  vm_restart(struct vm *m);
/* A boot window inside the VM's own RAM, kept where no static VM's RAM is:
 * vm_init refuses to boot otherwise. */
bool vm_boot_image_ok(const struct vm_config *cfg);

/*
 * VM/vCPU hooks every arch implements (ADR-0015); no weak defaults.
 */
/* Per-VM arch setup (second-stage translation tables and their identifier),
 * under m->lc_lock. Non-zero means the VM cannot run: it stays EMPTY and
 * every vCPU OFF (never halts the pCPU). */
int vm_arch_create(struct vm *m);
/* Undo vm_arch_create (tables freed; the identifier's TLB entries gone, or
 * unusable until the vCPUs' next fresh load -- AMD, ADR-0037), under
 * m->lc_lock with no vCPU of m running. 0, or VM_LC_ENOSYS / another error
 * with nothing changed. */
int vm_arch_destroy(struct vm *m);
/* What the arch keeps for m outside its RAM, vCPUs and devices -- the
 * firmware's state for it -- back to a fresh boot's: vm_reset only (destroy
 * is vm_arch_destroy's), under m->lc_lock with no vCPU of m running. */
void vm_arch_reset(struct vm *m);
/* The CPU has a PMU a real-time VM may be given (vm_config.pmu). */
bool vm_arch_pmu_ok(void);
/* m's Trusted OS calls go to the firmware: the Service VM, a device-model
 * client (vm_config.tee) or one its board makes a client (arch). */
bool vm_tee_client(const struct vm *m);
/* Drop a vCPU's arch state so it can be reset again (registers, timers,
 * FP; the arch may defer the rest to the vCPU's next fresh load), under
 * m->lc_lock with the vCPU not running. */
void vcpu_arch_destroy(struct vcpu *v);
/* Register the arch's emulated platform devices (e.g. the interrupt
 * controller) on the MMIO bus, once for all VMs. */
void vm_arch_devices_init(void);
/* Put a VM's boot vCPU in its architectural reset/boot state for `cfg`
 * (boot-protocol registers, virtualization controls, virtual interrupt
 * interface). */
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg);
/* Load `v` onto this pCPU's virtualization hardware (CPU identity,
 * second-stage tables, virtual interrupt state) and neutralize the live guest
 * CPU state left by the previous resident for a fresh boot (guest paging off,
 * guest TLB and instruction cache flushed). Not a full warm reset: some
 * residual guest state survives (the arch documents which; revisit on the
 * first non-Linux guest or real hardware). */
void vcpu_arch_load(struct vcpu *v);
/* ADR-0033: a vCPU of `m` that shared line `virq` can reach (on
 * arm64 the one it targets now), or NULL when the number is not a shared
 * line on this arch. The arch may deliver to others per its controller
 * (x86: the I/O APIC's RTE, possibly several vCPUs). */
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq);
/* Make line `virq` pending in `v`'s VM -- in v's interrupt controller on
 * arm64, in the vCPUs the RTE names on x86; callable from any pCPU without
 * the virq lock (kicks a remote target's pCPU). `flags`: VIRQ_RAISE_RESAMPLE
 * asks for virq_eoi at the guest's EOI (x86 reports every level RTE's EOI
 * anyway). A passthrough line's physical side is known to the arch from
 * vm_arch_ptdev_bind. */
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags);
/* The hv shell's `sched` (sched_dump): append `v`'s arch fields to its row
 * with sched_dump_field. Any pCPU, v anywhere; lock-free reads only. */
void vcpu_arch_sched_dump(const struct vcpu *v);
/* make physical source `phys` deliver to `m`'s line `virt`
 * (configure, route to the line's vCPU, enable); -1 if this arch cannot pass
 * it through. unbind quiesces the source; true if `m` may still hold a copy
 * linked to `phys` in hardware (arm64: a HW=1 list register), so
 * ptdev_assign keeps another VM off the line until each vCPU of m current
 * on its pCPU has checked (pt_seen := m's pt_gen). True is a promise
 * ptdev.c's drained relies on: a vCPU checks before its guest runs after
 * each load, behind a SEQ_CST fence after its pCPU's cur_vcpu store (arm64:
 * vgic_restore); a vCPU OFF (and not `leaving`) or ON_PENDING holds no
 * copy at its next load;
 * and EL2 acts on the line for a saved copy only while the binding still is
 * that line (vgicd_spi_hw). Called under the PTDEV lock. */
int  vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level);
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt);
/* No lock held: have `m`'s vCPUs that have not seen pt_gen `gen` check
 * soon -- the caller's own vCPU now, if it is one of them, the others
 * current elsewhere by a kick. */
void vm_arch_ptdev_settle(struct vm *m, u32 gen);
/* `m`'s guest has EOI'd its passthrough level line from
 * physical source `phys`: let the source interrupt again. */
void vm_arch_ptdev_eoi(struct vm *m, u32 phys);
/* an MSI the device model's device `devid` sends `m` -- a write of
 * `data` to guest-physical `addr`. arm64: through the VM's vITS (devid is
 * the ITS DeviceID, the PCI BDF); x86: to the vCPUs the message
 * names, devid unused. 0, or VM_MSI_*. Any pCPU, no lock held; also from a
 * passed-through MSI's interrupt handler (ptdev_msi_irq). */
#define VM_MSI_EINVAL (-1)   /* not an address this VM takes MSIs at */
#define VM_MSI_ENODEV (-2)   /* the guest's tables do not translate it: dropped */
#define VM_MSI_ENOSYS (-3)   /* the arch delivers no MSIs */
int  vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid);
/* ADR-0044: MSI slot k (ptdev.h: the arch's physical handle)
 * delivers to `m` as the guest's message (addr, data) from vector `idx`
 * of passed-through function `bdf`: check the message can be delivered,
 * then write the remapping entry k (target: the pCPU of the destination
 * vCPU) and give the message the device must send (*paddr, *pdata; the
 * same for the life of the binding). Called again for a bound slot when
 * the guest's message changes: only the entry changes -- and with the same
 * message when the guest's routing of it may have (ptdev_msi_retarget,
 * arm64 moves the target). -1 if the message
 * cannot be delivered or the arch remaps no MSIs; nothing is left in
 * entry k. unbind clears entry k (invalidated on return). Under
 * ptdev_lock, any pCPU, never in an interrupt handler. */
int  vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                      u64 *paddr, u32 *pdata);
void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k);
/* After binds of `m`'s vectors, when slot k of it arrived (`slots`: bit k),
 * and at a switch-in of `m` (ptdev_msi_unhold): keep the slots that go to a
 * pCPU where no vCPU of `m` is current from interrupting there again before
 * one is, losing none, and let the others; a slot that arrived in another
 * VM's time takes all of `m`'s on that pCPU along. Returns the vCPUs (bit i: vCPU i)
 * to wake, or a held slot would wait for a vCPU that sleeps. Under
 * ptdev_lock, any pCPU, also in an interrupt handler. */
u32  vm_arch_msi_settle(struct vm *m, u64 slots);
/* consume a completed io_req for a BLOCKED_IO vCPU — write the
 * result into the saved frame (reads only) and advance the guest past the
 * faulting instruction. The completion hypercall calls this before sched_wake_io. */
void vcpu_arch_io_complete(struct vcpu *v, u64 value);
/* apply a second-stage region operation to `m` (map/unmap/protect,
 * 4 KB granular, atomic) or translate a GPA. The generic hypercall layer
 * maps these codes onto HC_EINVAL/HC_EBUSY. */
#define VM_MEM_EINVAL (-1)
#define VM_MEM_EBUSY  (-2)
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len,
                       u32 prot);   /* VM_MEM_* (<vm_mem.h>); 0 for UNMAP */
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa);
/* the second-stage table pages in use, of *total in the pool every VM's
 * tables draw from: the EL2 shell's view of how full it is. */
u32 vm_arch_table_pages(u32 *total);
/* give device `dev` (HC_DEV_ASSIGN says what it names per arch)
 * to `m`, or take it back; under m->lc_lock with m CREATED. The generic
 * hypercall layer maps these codes onto HC_*. */
#define VM_DEV_ENODEV (-1)   /* no such device; deassign: m does not hold it */
#define VM_DEV_EPERM  (-2)   /* the hypervisor's own */
#define VM_DEV_EBUSY  (-3)   /* a VM holds it, or no room */
#define VM_DEV_EINVAL (-4)   /* m cannot take it */
int  vm_arch_dev_assign(struct vm *m, u64 dev);
int  vm_arch_dev_deassign(struct vm *m, u64 dev);
/* HC_PTDEV_ASSIGN with PCI: bind the INTx of the device `dev` that m holds
 * to m, both lines the arch's; under m->lc_lock. VM_DEV_ENODEV: it has
 * none; VM_DEV_EINVAL: m does not hold it, or the arch cannot. */
int  vm_arch_dev_intx(struct vm *m, u64 dev);
/* Every device m holds back to a quiet state -- reset, where the arch can
 * -- so nothing the last guest started reaches the next: vm_reset (the
 * devices stay m's) and vm_destroy (then given up), lifecycle lock held,
 * no vCPU of m running. */
void vm_arch_dev_quiesce(struct vm *m);
/* Enter the guest on this pCPU; returns on an exit that needs the caller. */
void vcpu_arch_run(struct vcpu *v);
/* Save `v`'s arch state as it leaves this pCPU in a real switch (interrupt
 * state and guest CPU state; called by the run loops ONLY on switch-away,
 * never on the yield/same-vCPU re-entry path). */
void vcpu_arch_put(struct vcpu *v);
/* Re-enter an ALREADY-launched vCPU on this pCPU: restore its saved state
 * only — NO interrupt-state blanking, NO guest CPU neutralize (that would
 * wipe a live guest). */
void vcpu_arch_resume(struct vcpu *v);
/* Block-site save: leaves the CPU without a switch (M11 B2 R1) — same
 * shadows as put; the physical timer stays armed (block's wake source). */
void vcpu_arch_block(struct vcpu *v);
#endif /* !__ASSEMBLER__ */

#ifdef __ASSEMBLER__
#include <arch/vm.h>   /* asm offset macros into struct vcpu / struct hv_ctx */
#endif

#endif /* HV_VM_H */

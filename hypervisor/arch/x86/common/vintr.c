/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * A VM's interrupt plumbing (ACRN arch/x86/guest/vlapic.c's
 * delivery side, vioapic.c, virq.c): each vCPU's vLAPIC and LAPIC timer,
 * each VM's I/O APIC, IPIs and SIPI, and the virq core's hooks. The models
 * themselves are vlapic.c and vioapic.c (host-tested); injection at entry
 * is the backend's (EVENTINJ / VM-entry interruption info).
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <sched.h>
#include <vm.h>
#include <vm_config.h>
#include <vcpu_state.h>
#include <spinlock.h>
#include <mmio.h>
#include <hv_timer.h>
#include <virq.h>
#include "vlapic.h"
#include "vioapic.h"
#include "vintr.h"
#include "vendor.h"
#include "x86.h"

static struct x86_vlapic vlapic[NR_VMS][VCPUS_PER_VM];
/* One I/O APIC per VM; the lock guards its RTEs against
 * raises from any pCPU and the guest's own accesses. Taken only with host
 * interrupts masked (exits, interrupt context), and never across a virq
 * call or a wake / kick. */
/* INIT / SIPI per vCPU: INIT_PEND (an INIT its pCPU has not taken),
 * SIPI_LATCH | vector (a SIPI that came before it did). One word: the
 * taker's exchange and a sender's CAS cannot lose a SIPI between them. */
#define INIT_PEND   (1U << 31)
#define SIPI_LATCH  (1U << 30)
#define SIPI_VECTOR 0xFFU
#define IPI_DM_NMI  4U          /* ICR / MSI delivery mode */
static u32 init_sipi[NR_VMS][VCPUS_PER_VM];
/* An NMI IPI not yet injected: one, as the hardware's single pending NMI. */
static u32 nmi_pending[NR_VMS][VCPUS_PER_VM];
static struct vioapic vioapic[NR_VMS];
static struct spinlock vioapic_lock[NR_VMS] = { [0 ... NR_VMS - 1] = SPINLOCK_INIT };
/* Each vCPU's LAPIC timer on its affinity pCPU's hv_timer queue; never
 * re-initialised (it may be queued). `lock`: the callback changes the
 * vLAPIC on that pCPU while a paused VM is reset or destroyed from another
 * (pausing stops vCPUs, not their pCPU's timer interrupt). Its own exits
 * need no lock: same pCPU, interrupts masked, never during a reset. */
struct lapic_timer {
    struct hv_timer t;
    struct spinlock lock;
};
#define LAPIC_MIN_PERIOD_US 500U        /* ACRN MIN_TIMER_PERIOD_US */

static void lapic_timer_fire(struct hv_timer *t);
static struct lapic_timer lapic_timer[NR_VMS][VCPUS_PER_VM] = {
    [0 ... NR_VMS - 1] = { [0 ... VCPUS_PER_VM - 1] = {
        .t = { .fn = lapic_timer_fire, .pcpu = HV_TIMER_IDLE },
        .lock = SPINLOCK_INIT } },
};

struct x86_vlapic *x86_vlapic(const struct vcpu *v)
{
    return &vlapic[v->owner->id][v->vcpu_idx];
}

/* A halted v leaves HLT for an interrupt it can take now: one its vLAPIC
 * would deliver, with guest IF = 1 (no wake for a masked one, as on
 * hardware). Stable while v is BLOCKED; a remote reader racing a wake of
 * v at worst calls sched_wake on a vCPU no longer BLOCKED (a no-op) or
 * skips one whose flush after LOAD drains the PIR bit: harmless. */
bool x86_irq_wakeable(struct vcpu *v)
{
    u32 w = __atomic_load_n(&init_sipi[v->owner->id][v->vcpu_idx], __ATOMIC_ACQUIRE);

    /* An INIT or an NMI wakes a HLT whatever IF is (Linux's play_dead
     * halts with IF = 0). Against startup_ipi's and deliver_ipi's stores,
     * as against the PIR's: x86 locked RMWs are full fences (x86_exit_hlt). */
    return (vlapic_pending(x86_vlapic(v)) >= 0 && (x86_guest_rflags(v) & RFLAGS_IF) != 0U) ||
           (w & INIT_PEND) != 0U ||
           __atomic_load_n(&nmi_pending[v->owner->id][v->vcpu_idx], __ATOMIC_ACQUIRE) != 0U;
}

/* sched's vCPU row: x86_irq_wakeable's inputs, read as it reads them
 * from any pCPU -- the vector its vLAPIC would deliver (-1 none), guest
 * IF, NMIs pending, an INIT pending and a latched SIPI's vector (-1 none). */
void vcpu_arch_sched_dump(const struct vcpu *v)
{
    u32 w = __atomic_load_n(&init_sipi[v->owner->id][v->vcpu_idx], __ATOMIC_RELAXED);

    sched_dump_field("pending", vlapic_pending(x86_vlapic(v)));
    sched_dump_field("if", (x86_guest_rflags(v) & RFLAGS_IF) != 0U);
    sched_dump_field("nmi", __atomic_load_n(&nmi_pending[v->owner->id][v->vcpu_idx], __ATOMIC_RELAXED));
    sched_dump_field("init", (w & INIT_PEND) != 0U);
    sched_dump_field("sipi", (w & SIPI_LATCH) != 0U ? (s64)(w & SIPI_VECTOR) : -1);
}

u32 x86_nmi_flush(struct vcpu *v, bool blocked, bool shadow, bool busy)
{
    u32 *p = &nmi_pending[v->owner->id][v->vcpu_idx];
    u32 a = vlapic_nmi_act(__atomic_load_n(p, __ATOMIC_ACQUIRE) != 0U, blocked, shadow, busy);

    if (a == VLAPIC_NMI_INJECT) {
        /* Senders only set it: one more before this entry merges, as on hardware. */
        __atomic_store_n(p, 0U, __ATOMIC_RELEASE);
    }
    return a;
}

/* The vendor-neutral half of vcpu_arch_reset: registers, the vLAPIC and its
 * timer, the VM's I/O APIC with its boot vCPU, the FPU image. */
void x86_vcpu_reset(struct vcpu *v, const struct vm_config *cfg)
{
    __builtin_memset(&v->regs, 0, sizeof(v->regs));
    v->regs.gpr[X86_RSI] = cfg->arch.bootinfo_ipa;
    struct lapic_timer *lt = &lapic_timer[v->owner->id][v->vcpu_idx];

    spin_lock(&lt->lock);
    hv_timer_del(&lt->t);
    vlapic_reset(x86_vlapic(v), v->vcpu_idx,
                 cpu_arch_timer_freq() * LAPIC_MIN_PERIOD_US / 1000000U);
    spin_unlock(&lt->lock);
    /* The VM's I/O APIC resets with its boot vCPU (vm_create, vm_reset). */
    if (v->vcpu_idx == 0U) {
        spin_lock(&vioapic_lock[v->owner->id]);
        vioapic_reset(&vioapic[v->owner->id]);
        spin_unlock(&vioapic_lock[v->owner->id]);
    }
    __builtin_memset(v->arch.fx, 0, sizeof(v->arch.fx));
    __atomic_store_n(&nmi_pending[v->owner->id][v->vcpu_idx], 0U, __ATOMIC_RELEASE);
    *(u16 *)&v->arch.fx[0] = 0x037F;                    /* FCW */
    *(u32 *)&v->arch.fx[24] = 0x1F80;                   /* MXCSR */
    __builtin_memset(v->arch.dr, 0, sizeof(v->arch.dr));
    v->arch.dr[X86_DR6] = X86_DR6_RESET;
    if (v->vcpu_idx == 0U)                              /* an AP prints its SIPI */
        printk("%s: launching VMID=%u entry=0x%lx\n", x86_virt_name,
               (unsigned)cfg->arch.vmid, cfg->entry);
}

void x86_vcpu_destroy(struct vcpu *v)
{
    struct lapic_timer *lt = &lapic_timer[v->owner->id][v->vcpu_idx];

    spin_lock(&lt->lock);                   /* see struct lapic_timer */
    hv_timer_del(&lt->t);
    __builtin_memset(x86_vlapic(v), 0, sizeof(struct x86_vlapic));
    spin_unlock(&lt->lock);
    __builtin_memset(&v->regs, 0, sizeof(v->regs));
    __builtin_memset(v->arch.fx, 0, sizeof(v->arch.fx));
    __builtin_memset(v->arch.dr, 0, sizeof(v->arch.dr));
    __atomic_store_n(&init_sipi[v->owner->id][v->vcpu_idx], 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&nmi_pending[v->owner->id][v->vcpu_idx], 0U, __ATOMIC_RELEASE);
}

/* On the vCPU's own pCPU: its exits and its timer callback. */
void x86_lapic_timer_sync(struct vcpu *v)
{
    struct lapic_timer *lt = &lapic_timer[v->owner->id][v->vcpu_idx];
    u64 dl = x86_vlapic(v)->timer_dl;

    if (dl != 0U)
        hv_timer_add(&lt->t, v->owner->config->vcpu_pcpu[v->vcpu_idx], dl);
    else
        hv_timer_del(&lt->t);
}

/* Timer interrupt, on the vCPU's pCPU: raise the vector, re-arm a periodic
 * timer, wake a vCPU halted waiting for it with IF set (x86_exit_hlt's
 * rule; the next entry injects). Its HLT path runs with interrupts masked
 * on this pCPU, so it cannot lose this wake. */
static void lapic_timer_fire(struct hv_timer *t)
{
    struct lapic_timer *lt = (struct lapic_timer *)((u8 *)t - __builtin_offsetof(struct lapic_timer, t));
    u32 i = (u32)(lt - &lapic_timer[0][0]);
    struct vcpu *v = &vm[i / VCPUS_PER_VM].vcpu[i % VCPUS_PER_VM];

    spin_lock(&lt->lock);
    vlapic_timer_expire(x86_vlapic(v), cpu_arch_now());
    x86_lapic_timer_sync(v);
    bool wake = x86_irq_wakeable(v);
    spin_unlock(&lt->lock);
    if (wake)
        sched_wake(v);
}

/*
 * SIPI: an OFF vCPU is waiting for one; it starts in real mode
 * at vector << 12, the shape of arm64's PSCI CPU_ON -- author its state,
 * publish ON_PENDING, queue, kick. A vCPU that is not OFF ignores it (Linux
 * sends two). A sender that sees OFF skips its vLAPIC (deliver_ipi), so the
 * reset races none of them; the window left is in the x86 Linux boot spec (L2, 3).
 * With more than two vCPUs two siblings can start one target at once: the
 * target is claimed first (vcpu.on_claim, as PSCI CPU_ON), the loser drops
 * its SIPI; so does a SIPI into a VM that is stopping itself.
 */
static void start_ap(struct vcpu *t, u32 vector)
{
    /* shortcut: never vCPU0 -- vcpu_arch_reset would reset the VM's I/O
     * APIC with it; a parked BSP restarts only with the VM (vm_reset). */
    u32 unclaimed = 0U;

    if (t->vcpu_idx == 0U ||
        !__atomic_compare_exchange_n(&t->on_claim, &unclaimed, 1U, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    if (__atomic_load_n(&t->owner->stopping, __ATOMIC_RELAXED) != 0U ||
        __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != VCPU_OFF) {
        __atomic_store_n(&t->on_claim, 0U, __ATOMIC_RELEASE);
        return;
    }
    vcpu_arch_reset(t, t->owner->config);
    x86_guest_sipi(t, vector);
    t->regs.gpr[X86_RSI] = 0;
    t->launched = false;
    printk("[hv] %s: VM%u SIPI vCPU%u at 0x%x\n", x86_virt_name, (unsigned)t->owner->id,
           (unsigned)t->vcpu_idx, (unsigned)(vector << 12));
    (void)vcpu_state_step(&t->state, VCPU_EV_CPU_ON);   /* a locked op: orders the above */
    __atomic_store_n(&t->on_claim, 0U, __ATOMIC_RELEASE);
    sched_enqueue(t);
    cpu_arch_kick(t->owner->config->vcpu_pcpu[t->vcpu_idx]);
}

/* Empty the word; a SIPI latched in it starts t (start_ap claims it, so
 * once even when the target and a sender both take). */
static void startup_word_take(struct vcpu *t, u32 *w)
{
    u32 old = __atomic_exchange_n(w, 0U, __ATOMIC_ACQ_REL);

    if ((old & SIPI_LATCH) != 0U) {
        start_ap(t, old & SIPI_VECTOR);
    }
}

bool x86_init_take(struct vcpu *v)
{
    u32 *w = &init_sipi[v->owner->id][v->vcpu_idx];
    bool taken = (__atomic_load_n(w, __ATOMIC_ACQUIRE) & INIT_PEND) != 0U;

    if (taken) {
        /* Printed before OFF: a sender's SIPI line cannot precede it. OFF
         * before the exchange: a SIPI from here on either latches
         * (INIT_PEND still set) or, once the word is clear, starts it. */
        printk("[hv] %s: VM%u INIT vCPU%u: waiting for SIPI\n", x86_virt_name,
               (unsigned)v->owner->id, (unsigned)v->vcpu_idx);
        (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
        startup_word_take(v, w);
    }
    return taken;
}

/* An ICR's INIT or SIPI to vCPU i of m (vlapic_startup_act decides). No
 * waiting for the target: two vCPUs INITing each other would deadlock.
 * The loop repeats only when the latch's CAS loses to a change of the
 * word (the target's take, another sender), deciding again on it.
 * A sender that finds the target OFF after publishing takes the word
 * itself: the target may have parked and taken it already, and an OFF
 * vCPU never takes it again, so a stale INIT_PEND would latch every
 * later SIPI and the AP would never start. */
static void startup_ipi(struct vm *m, u32 i, u32 icr_lo, u32 vector)
{
    struct vcpu *t = &m->vcpu[i];
    u32 *w = &init_sipi[m->id][i];
    u32 old = __atomic_load_n(w, __ATOMIC_ACQUIRE);
    bool again = true;

    while (again) {
        u32 st = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
        bool off = st == VCPU_OFF;

        again = false;
        switch (vlapic_startup_act(icr_lo, i, off, (old & INIT_PEND) != 0U,
                                   (old & SIPI_LATCH) != 0U)) {
        case VLAPIC_SU_INIT:
            /* A new INIT drops a latched SIPI. Stored before the state is
             * read, as deliver_ipi's accept: x86_exit_hlt pairs with it,
             * relying on x86 locked RMWs being full fences. */
            __atomic_store_n(w, INIT_PEND, __ATOMIC_SEQ_CST);
            st = __atomic_load_n(&t->state, __ATOMIC_SEQ_CST);
            if (st == VCPU_BLOCKED) {
                sched_wake(t);
            } else if (st == VCPU_OFF) {
                startup_word_take(t, w);            /* parked since `off` was read */
            } else if (st == VCPU_RUNNING && t != current_vcpu()) {
                cpu_arch_kick(m->config->vcpu_pcpu[i]);
            } else {
                /* its next entry takes it; its pCPU may be running another VM */
            }
            break;
        case VLAPIC_SU_LATCH:
            again = !__atomic_compare_exchange_n(w, &old, old | SIPI_LATCH | vector, false,
                                                 __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE);
            if (!again && __atomic_load_n(&t->state, __ATOMIC_SEQ_CST) == VCPU_OFF)
                startup_word_take(t, w);
            break;
        case VLAPIC_SU_START:
            start_ap(t, vector);
            break;
        default:                                    /* VLAPIC_SU_DROP */
            break;
        }
    }
}

/* An interrupt message -- an IPI from `src`'s ICR, or an I/O APIC RTE
 * (src NULL) -- to every vCPU of m it hits. Fixed and lowest priority
 * only: a vCPU that is OFF (waiting for SIPI) ignores them. A target's
 * state is read after the PIR `lock or`: BLOCKED is woken when it can take
 * the interrupt (x86_exit_hlt pairs with this), RUNNING is kicked out of
 * its guest to the flush unless it is this pCPU's own vCPU (then this is
 * its exit or a host interrupt, and the flush comes before it re-enters)
 * -- with posted interrupts an edge vector notifies instead (vlapic_note);
 * any other state passes the flush before it next enters. No kick
 * otherwise: the pCPU may be running another VM. ponytail: dest is decoded
 * in the sender's mode and matched against each target's own ID / LDR /
 * DFR; mixed xAPIC / x2APIC VMs only arise during AP start.
 * ponytail: lowest priority goes to the first hit that accepts, not by
 * arbitration (SDM 10.6.2.4), broadcasts included; arbitrate when a guest
 * spreads device or IPI load by it (MSI with AMD-DM). INIT and SIPI come
 * only from an ICR (vioapic_raise drops modes above 1) and go to
 * startup_ipi by vCPU index. An NMI IPI sets the target's pending NMI
 * (x86_nmi_flush). Still dropped: SMI, ExtINT, and an NMI from the I/O
 * APIC, a LINT pin or an MSI (no src). */
static void deliver_ipi(struct vm *m, const struct x86_vlapic *src, const struct vlapic_ipi *ipi)
{
    /* INIT to an AP that is on: it parks itself OFF before its next entry
     * (x86_init_take); a SIPI before that is latched (startup_ipi).
     * shortcut: vCPU0 takes no INIT (start_ap's shortcut) and INIT
     * de-assert is dropped, as ACRN; lift with a BSP that goes offline. */
    if ((ipi->mode == 5U || ipi->mode == 6U) && src != NULL) {
        u32 self = (u32)(src - vlapic[m->id]);

        for (u32 i = 0; i < (u32)m->config->nr_vcpus; i++) {
            if (vlapic_startup_hits(ipi, self, i))
                startup_ipi(m, i, src->icr_lo, ipi->vector);
        }
        return;
    }
    /* NMI: no IRR, no TPR or IF, no EOI; several merge into one. The
     * store before the state read, as INIT's (x86_exit_hlt pairs). */
    if (ipi->mode == IPI_DM_NMI && src != NULL) {
        for (u32 i = 0; i < VCPUS_PER_VM; i++) {
            struct vcpu *t = &m->vcpu[i];

            if (!vlapic_ipi_hits(ipi, src, &vlapic[m->id][i]) ||
                __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == VCPU_OFF) {
                continue;
            }
            __atomic_store_n(&nmi_pending[m->id][i], 1U, __ATOMIC_SEQ_CST);
            u32 st = __atomic_load_n(&t->state, __ATOMIC_SEQ_CST);

            if (st == VCPU_BLOCKED) {
                sched_wake(t);              /* wakeable whatever IF is */
            } else if (st == VCPU_RUNNING && t != current_vcpu()) {
                cpu_arch_kick(m->config->vcpu_pcpu[i]);
            } else {
                /* it passes x86_nmi_flush before it next enters */
            }
        }
        return;
    }
    if (ipi->mode > 1U)
        return;
    for (u32 i = 0; i < VCPUS_PER_VM; i++) {
        struct vcpu *t = &m->vcpu[i];
        struct x86_vlapic *l = &vlapic[m->id][i];

        if (!vlapic_ipi_hits(ipi, src, l) ||
            __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == VCPU_OFF)
            continue;
        if (!(ipi->level ? vlapic_accept_level(l, ipi->vector) : vlapic_accept(l, ipi->vector)))
            continue;
        u32 st = __atomic_load_n(&t->state, __ATOMIC_SEQ_CST);

        if (st == VCPU_BLOCKED && x86_irq_wakeable(t))
            sched_wake(t);
        else if (st == VCPU_RUNNING && t != current_vcpu()) {
            u32 n = vlapic_note(l, x86_pi, ipi->level);

            if (n == VLAPIC_NOTE_KICK)
                cpu_arch_kick(m->config->vcpu_pcpu[i]);
            else if (n == VLAPIC_NOTE_PI)
                x86_pi_notify(m->config->vcpu_pcpu[i]);
        }
        if (ipi->mode == 1U)
            break;
    }
}

static void send_ipi(struct vcpu *v)
{
    struct x86_vlapic *src = x86_vlapic(v);
    struct vlapic_ipi ipi = vlapic_icr(src);

    deliver_ipi(v->owner, src, &ipi);
}

/* ADR-0044: an MSI -- the device model's (HC_VM_INJECT_MSI) or a
 * passed-through function's (ptdev_msi_irq, in its interrupt handler) --
 * goes to the vCPUs it names as an IPI from no vCPU would. `devid` means
 * nothing on x86: the message names its targets itself. */
int vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid)
{
    struct vlapic_ipi ipi;

    (void)devid;
    if (data > 0xFFFFFFFFU || !vlapic_msi(addr, (u32)data, &ipi))
        return VM_MSI_EINVAL;
    deliver_ipi(m, NULL, &ipi);
    return 0;
}

int x86_msi_pcpu(struct vm *m, u64 addr, u32 data)
{
    struct vlapic_ipi ipi;
    u32 on = 0;
    int t = -1;

    /* As deliver_ipi: a vCPU that is OFF takes no interrupt. */
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        if (__atomic_load_n(&m->vcpu[i].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            on |= 1U << i;
    if (vlapic_msi(addr, data, &ipi))
        t = vlapic_msi_target(&ipi, vlapic[m->id], on, VCPUS_PER_VM);
    return t < 0 ? -1 : (int)m->config->vcpu_pcpu[t];
}

/* ADR-0033 on x86: the shared lines are the I/O APIC's pins. The vCPU is
 * only the core's handle on the VM: vcpu_arch_virq_raise reads the
 * targets from the RTE (a logical one may name several). */
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    return m != NULL && virq < VIOAPIC_PINS ? &m->vcpu[0] : NULL;
}

/* A line rose (or is high): its RTE decides whether and where it goes --
 * `v` is only the core's hint, a logical RTE may name several vCPUs.
 * Delivery outside the lock: it may wake or kick. */
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    struct vm *m = v->owner;
    struct vlapic_ipi ipi;
    bool go;

    (void)flags;
    if (virq >= VIOAPIC_PINS)
        return;
    spin_lock(&vioapic_lock[m->id]);
    go = vioapic_raise(&vioapic[m->id], virq, &ipi);
    spin_unlock(&vioapic_lock[m->id]);
    if (go)
        deliver_ipi(m, NULL, &ipi);
}

void x86_apic_access(struct vcpu *v, struct mmio_access *a)
{
    struct x86_vlapic *l = x86_vlapic(v);
    u32 off = (u32)(a->addr - VLAPIC_GPA);

    u64 dl = l->timer_dl;

    if (!a->is_write) {
        a->data = vlapic_read(l, off, a->size, cpu_arch_now());
        return;
    }
    x86_apic_result(v, vlapic_write(l, off, a->size, (u32)a->data, cpu_arch_now()));
    if (l->timer_dl != dl)
        x86_lapic_timer_sync(v);
}

/* An RTE left level and unmasked with remote IRR clear takes its line now
 * if it is high: virq_eoi samples it again (outside the lock). For a
 * passthrough line virq_eoi lowers it and releases the physical source
 * instead (vm_arch_ptdev_eoi unmasks the host pin): if the
 * device still asserts, the pin fires again and raises the line. */
int x86_ioapic_mmio(struct mmio_access *a, void *ctx)
{
    struct vm *m = ctx;
    int pin;

    spin_lock(&vioapic_lock[m->id]);
    if (!a->is_write) {
        a->data = vioapic_read(&vioapic[m->id], (u32)a->offset, a->size);
        spin_unlock(&vioapic_lock[m->id]);
        return 0;
    }
    pin = vioapic_write(&vioapic[m->id], (u32)a->offset, a->size, (u32)a->data);
    spin_unlock(&vioapic_lock[m->id]);
    if (pin >= 0)
        virq_eoi(m, (u32)pin);
    return 0;
}

/* Lines still high after a level EOI are delivered again (virq_eoi,
 * outside the lock). */
void x86_apic_result(struct vcpu *v, int rc)
{
    struct vm *m = v->owner;

    if (rc == VLAPIC_SENT) {
        send_ipi(v);
    } else if (rc > 0 && (rc & VLAPIC_EOI_LEVEL) != 0) {
        spin_lock(&vioapic_lock[m->id]);
        u32 pins = vioapic_eoi(&vioapic[m->id], (u32)rc & 0xFFU);

        spin_unlock(&vioapic_lock[m->id]);
        for (u32 i = 0; pins != 0U; i++, pins >>= 1)
            if ((pins & 1U) != 0U)
                virq_eoi(m, i);
    }
}

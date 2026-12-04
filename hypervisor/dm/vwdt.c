/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * DM-017: the per-VM virtual watchdog. Emulated here, not in the device
 * model, so a real-time VM keeps it while its device model is stopped
 * (DM-013) and a kick never leaves the hypervisor.
 *
 * Backend: a two-stage countdown on the hypervisor's timer queue
 * (hv_timer, ADR-0041). The first time the counter reaches zero it raises
 * the VM's line and counts again; reaching zero a second time before the
 * guest clears the interrupt resets the VM if resets are enabled, else it
 * counts on. Reset is the guest's own (vm_guest_stop, as PSCI
 * SYSTEM_RESET): the hypervisor reboots a static VM from its boot image
 * (HV-047), the device model a post-launched one on the lifeline event
 * (DM-003).
 *
 * Front end: an ARM SP805 (PrimeCell 0x141805, Linux sp805_wdt) at the VM's
 * vwdt_base, on its own MMIO bus; the page is never mapped in the second
 * stage, so every access traps here, as the vuart's. WDOGCLK is the guest
 * tree's apb-clk. Not modelled: the integration test registers (RAZ/WI).
 * The line is an edge on each rise of WDOGINT (the vuart's rule): the
 * guest's handler clears it with WDOGIntClr, nothing needs a resample.
 * x86's i6300ESB would be a second front end over the same backend.
 */
#include <types.h>
#include <printk.h>
#include <spinlock.h>
#include <percpu.h>
#include <cpu.h>
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <virq.h>
#include <hv_timer.h>
#include <vwdt.h>

/* The guest tree's apb-clk (guest/qemu_virt.dts, the DM's fdt.c): Linux
 * programs WDOGLoad in its ticks. */
#define VWDT_CLK_HZ 24000000ULL

#define WDT_LOAD    0x000U
#define WDT_VALUE   0x004U
#define WDT_CTRL    0x008U
#define WDT_INTCLR  0x00CU
#define WDT_RIS     0x010U
#define WDT_MIS     0x014U
#define WDT_LOCK    0xC00U
#define WDT_INTEN   (1U << 0)       /* counter and interrupt on */
#define WDT_RESEN   (1U << 1)       /* the second timeout resets */
#define WDT_UNLOCK  0x1ACCE551U     /* any other WDOGLock write locks */

/* PeriphID0-3 (part 0x805, ARM, revision 1) and PCellID0-3: Linux's amba
 * bus reads them before it binds sp805_wdt. */
static const u8 vwdt_amba_id[8] = {
    0x05, 0x18, 0x14, 0x00, 0x0D, 0xF0, 0x05, 0xB1,
};

struct vwdt {
    struct spinlock lock;   /* everything below, and across vwdt_fire */
    u32  load, ctrl;
    bool ris;               /* WDOGRIS: timed out once, not cleared */
    bool locked;            /* WDOGLock: other writes ignored */
    u32  frozen;            /* WDOGValue while the counter is stopped */
    u64  start;             /* cpu_arch_now() at the last reload */
    struct hv_timer timer;  /* the counter's next zero */
};

static void vwdt_fire(struct hv_timer *t);
/* Per VM, keyed by vm->id (the vuart's idiom). Initialized statically, as
 * vtimer's: re-initializing a queued timer would corrupt its queue. */
static struct vwdt vwdts[NR_VMS] = {
    [0 ... NR_VMS - 1] = { .load = ~0U, .frozen = ~0U,
                           .timer = { .fn = vwdt_fire, .pcpu = HV_TIMER_IDLE } },
};

/* WDOGCLK ticks as cpu_arch_now() counts. ticks <= 2^32 and a timer
 * frequency below 2^31 Hz: no overflow. */
static u64 vwdt_counts(u64 ticks)
{
    return ticks * cpu_arch_timer_freq() / VWDT_CLK_HZ;
}

/* Under w->lock: the counter starts again from WDOGLoad, if it runs. */
static void vwdt_reload(struct vwdt *w)
{
    if ((w->ctrl & WDT_INTEN) == 0U)
        return;
    w->start = cpu_arch_now();
    hv_timer_add(&w->timer, current_vcpu_id(), w->start + vwdt_counts((u64)w->load + 1U));
}

static u32 vwdt_value(const struct vwdt *w)
{
    if ((w->ctrl & WDT_INTEN) == 0U)
        return w->frozen;

    u64 gone = (cpu_arch_now() - w->start) * VWDT_CLK_HZ / cpu_arch_timer_freq();

    return gone >= w->load ? 0U : w->load - (u32)gone;
}

static bool vwdt_int(const struct vwdt *w)
{
    return w->ris && (w->ctrl & WDT_INTEN) != 0U;          /* WDOGMIS */
}

/*
 * The counter reached zero. Runs on one of m's pCPUs: the timer is armed
 * where m's vCPU wrote the register, and re-armed here. So m cannot be
 * quiesced -- let alone reset or destroyed -- before this returns, and its
 * reset can be asked for outside the lock (no lock across a kick).
 */
static void vwdt_fire(struct hv_timer *t)
{
    struct vwdt *w = (struct vwdt *)((char *)t - __builtin_offsetof(struct vwdt, timer));
    struct vm *m = &vm[w - vwdts];
    bool raise = false, reset = false;

    spin_lock(&w->lock);
    /* Stopped, reloaded or re-armed since this expiry left the queue, or
     * the guest is off already: nothing to count. */
    if ((w->ctrl & WDT_INTEN) != 0U &&
        __atomic_load_n(&t->pcpu, __ATOMIC_ACQUIRE) == HV_TIMER_IDLE &&
        cpu_arch_now() >= t->deadline && vm_any_vcpu_on(m)) {
        if (!w->ris) {
            w->ris = raise = true;
            vwdt_reload(w);
        } else if ((w->ctrl & WDT_RESEN) != 0U) {
            w->ctrl &= ~WDT_INTEN;          /* WDOGRES: the counter stops */
            w->frozen = 0;
            reset = true;
        } else {
            vwdt_reload(w);                 /* interrupt only: counts on */
        }
    }
    spin_unlock(&w->lock);

    if (raise)
        (void)virq_pulse(m, m->config->vwdt_irq, VIRQ_SRC_HV);
    if (reset) {
        printk("[hv] vwdt: VM%u timed out twice - reset\n", (unsigned)m->id);
        vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
        /* vm_guest_stop leaves the caller's own vCPU to its exit path, and
         * a timer interrupt is not one: make this pCPU take the kick a
         * remote one would, which unwinds it or confirms the pause. */
        cpu_arch_kick(current_vcpu_id());
    }
}

static u32 vwdt_read(const struct vwdt *w, u64 off)
{
    switch (off) {
    case WDT_LOAD:  return w->load;
    case WDT_VALUE: return vwdt_value(w);
    case WDT_CTRL:  return w->ctrl;
    case WDT_RIS:   return w->ris ? 1U : 0U;
    case WDT_MIS:   return vwdt_int(w) ? 1U : 0U;
    case WDT_LOCK:  return w->locked ? 1U : 0U;
    default:        return 0U;      /* RAZ, WDOGIntClr included */
    }
}

/* Under w->lock; true if WDOGINT rose. */
static bool vwdt_write(struct vwdt *w, u64 off, u32 val)
{
    bool was = vwdt_int(w);

    switch (off) {
    case WDT_LOAD:
        w->load = val;
        vwdt_reload(w);
        break;
    case WDT_CTRL: {
        bool on = (w->ctrl & WDT_INTEN) != 0U;

        if (on && (val & WDT_INTEN) == 0U) {
            w->frozen = vwdt_value(w);
            hv_timer_del(&w->timer);
        }
        w->ctrl = val & (WDT_INTEN | WDT_RESEN);
        if (!on)
            vwdt_reload(w);                 /* enabled now: from WDOGLoad */
        break;
    }
    case WDT_INTCLR:
        w->ris = false;
        vwdt_reload(w);
        break;
    default:
        break;                              /* WI: the read-only ones */
    }
    return !was && vwdt_int(w);
}

static int vwdt_mmio_handler(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;
    struct vwdt *w = &vwdts[m->id];
    u64 off = acc->offset;
    bool raise = false;

    if (!acc->is_write && off >= 0xFE0U && off <= 0xFFCU) {
        acc->data = (off & 3U) == 0U ? vwdt_amba_id[(off - 0xFE0U) >> 2] : 0U;
        return 0;
    }
    spin_lock(&w->lock);
    if (!acc->is_write)
        acc->data = vwdt_read(w, off);
    else if (off == WDT_LOCK)
        w->locked = (u32)acc->data != WDT_UNLOCK;
    else if (!w->locked)
        raise = vwdt_write(w, off, (u32)acc->data);
    spin_unlock(&w->lock);
    if (raise)
        (void)virq_pulse(m, m->config->vwdt_irq, VIRQ_SRC_HV);
    return 0;
}

void vwdt_reset(struct vm *m)
{
    struct vwdt *w = &vwdts[m->id];

    spin_lock(&w->lock);
    hv_timer_del(&w->timer);    /* an expiry already out finds INTEN clear */
    w->load = w->frozen = ~0U;
    w->ctrl = 0;
    w->ris = w->locked = false;
    spin_unlock(&w->lock);
}

void vwdt_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        const struct vm_config *c = vm[i].config;

        if (c->vwdt_base == 0U)
            continue;
        if (virq_claim(&vm[i], c->vwdt_irq, VIRQ_SRC_HV, false) != 0 ||
            mmio_bus_register(&vm[i], c->vwdt_base, 0x1000ULL, vwdt_mmio_handler,
                              &vm[i]) != 0)
            printk("[hv] BUG: vwdt: VM%u not registered\n", (unsigned)i);
        else
            printk("[hv] vwdt: VM%u SP805 0x%lx/0x1000, line %u\n", (unsigned)i,
                   (unsigned long)c->vwdt_base, (unsigned)c->vwdt_irq);
    }
}

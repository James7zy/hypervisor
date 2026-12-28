/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * the per-VM virtual watchdog. Emulated here, not in the device
 * model, so a real-time VM keeps it while its device model is stopped
 * and a kick never leaves the hypervisor.
 *
 * Backend: a two-stage countdown on the hypervisor's timer queue
 * (hv_timer, ADR-0041). The first time the counter reaches zero it raises
 * the VM's line and counts again; reaching zero a second time before the
 * guest kicks resets the VM if resets are enabled, else it counts on.
 * Reset is the guest's own (vm_guest_stop, as PSCI SYSTEM_RESET): the
 * hypervisor reboots a static VM from its boot image, the device
 * model a post-launched one on the lifeline event.
 *
 * Two front ends (Adapters) over that backend, one per build, as the
 * vuart's PL011 / 16550: an ARM SP805 (arm64), or with CONFIG_VWDT_I6300ESB
 * an Intel 6300ESB watchdog PCI function (x86). Each owns its
 * registers and, at each zero, says what happens (vwdt_expire) and arms
 * the next one (vwdt_arm); the backend owns the timer, the line and the
 * reset.
 *
 * SP805: PrimeCell 0x141805 (Linux sp805_wdt) at the VM's vwdt_base, on
 * its own MMIO bus; the page is never mapped in the second stage, so every
 * access traps here, as the vuart's. WDOGCLK is the guest tree's apb-clk.
 * Not modelled: the integration test registers (RAZ/WI). The line is an
 * edge on each rise of WDOGINT (the vuart's rule): the guest's handler
 * clears it with WDOGIntClr, nothing needs a resample.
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

/* vwdt_expire's verdict, acted on outside the lock. */
#define VWDT_RAISE  1U
#define VWDT_RESET  2U

#ifndef CONFIG_VWDT_I6300ESB
/* The guest tree's apb-clk (guest/arm64/qemu_virt.dts, the DM's fdt.c): Linux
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
#define VWDT_RESET_REGS .load = ~0U, .frozen = ~0U
#else
/* i6300ESB (Intel 6300ESB datasheet; QEMU's and ACRN's models; Linux
 * i6300esb). Configuration space: 0x60 the WDT configuration word, 0x68
 * the lock byte. BAR0, 16 bytes: Timer1 / Timer2 preload, GINTSR, the
 * reload register. */
#define ESB_ID        0x25AB8086U   /* device << 16 | vendor */
#define ESB_CLASS     0x08800000U   /* 0880: other system peripheral, rev 0 */
#define ESB_CONFIG    0x60U
#define ESB_LOCKREG   0x68U
#define ESB_REBOOT    (1U << 5)     /* config: set = WDT_OUTPUT (the reset) off */
#define ESB_FREQ      (1U << 2)     /* config: 1 MHz scale instead of 1 kHz */
#define ESB_INTTYPE   3U            /* config: 0 = IRQ at stage 1, 3 = none */
#define ESB_FUNC      (1U << 2)     /* lock: free-running mode (stored only) */
#define ESB_ENABLE    (1U << 1)
#define ESB_LOCK      (1U << 0)     /* lock: ENABLE and FUNC frozen to reset */
#define ESB_TIMER1    0x00U
#define ESB_TIMER2    0x04U
#define ESB_GINTSR    0x08U
#define ESB_RELOAD    0x0CU
#define ESB_KICK      (1U << 8)     /* reload: back to stage 1 */
#define ESB_TIMEOUT   (1U << 9)     /* reload: the last reset was ours; write 1 clears */
#define ESB_UNLOCK1   0x80U
#define ESB_UNLOCK2   0x86U
#define ESB_PRELOAD   0xFFFFFU
#define ESB_CMD       0x0406U       /* Memory Space, Bus Master, INTx Disable */
#define ESB_INTX_OFF  0x0400U
#define VWDT_RESET_REGS .preload = { ESB_PRELOAD, ESB_PRELOAD }, .stage = 1
#endif

struct vwdt {
    struct spinlock lock;   /* everything below, and across vwdt_fire */
#ifndef CONFIG_VWDT_I6300ESB
    u32  load, ctrl;
    bool ris;               /* WDOGRIS: timed out once, not cleared */
    bool locked;            /* WDOGLock: other writes ignored */
    u32  frozen;            /* WDOGValue while the counter is stopped */
#else
    u32  preload[2];        /* Timer1 / Timer2 preload, 20 bits */
    u16  config;            /* ESB_CONFIG */
    u16  cmd;               /* the command register's ESB_CMD bits */
    u8   lockreg;           /* ESB_LOCKREG */
    u8   unlock;            /* the reload register's sequence: 1 after 0x80, 2 after 0x86 */
    u8   stage;             /* 1: counting Timer1, 2: Timer2 */
    u8   intline;           /* 0x3C: the guest's own byte */
    bool gint;              /* GINTSR: stage 1 timed out, not cleared */
    bool timeout;           /* ESB_TIMEOUT: kept across the reset it caused */
    bool sizing;            /* BAR0 last written all ones */
#endif
    u64  start;             /* cpu_arch_now() at the last (re)start */
    struct hv_timer timer;  /* the counter's next zero */
};

static void vwdt_fire(struct hv_timer *t);
/* Per VM, keyed by vm->id (the vuart's idiom). Initialized statically, as
 * vtimer's: re-initializing a queued timer would corrupt its queue. */
static struct vwdt vwdts[NR_VMS] = {
    [0 ... NR_VMS - 1] = { VWDT_RESET_REGS,
                           .timer = { .fn = vwdt_fire, .pcpu = HV_TIMER_IDLE } },
};

/* Backend, under w->lock: the next zero `counts` cpu_arch_now() counts
 * from now, on this pCPU (one of the VM's: an MMIO write's, or the expiry's
 * own). At least 500 us, as LAPIC_MIN_PERIOD_US: a guest's zero period must
 * not keep the pCPU in its timer interrupt. */
static void vwdt_arm(struct vwdt *w, u64 counts)
{
    const u64 min = cpu_arch_timer_freq() / 2000U;

    if (counts < min)
        counts = min;
    w->start = cpu_arch_now();
    hv_timer_add(&w->timer, current_vcpu_id(), w->start + counts);
}

#ifndef CONFIG_VWDT_I6300ESB
/* WDOGCLK ticks as cpu_arch_now() counts. ticks <= 2^32 and a timer
 * frequency below 2^31 Hz: no overflow. */
static u64 vwdt_counts(u64 ticks)
{
    return ticks * cpu_arch_timer_freq() / VWDT_CLK_HZ;
}

/* Under w->lock: the counter starts again from WDOGLoad, if it runs. */
static void vwdt_reload(struct vwdt *w)
{
    if ((w->ctrl & WDT_INTEN) != 0U)
        vwdt_arm(w, vwdt_counts((u64)w->load + 1U));
}

static bool vwdt_on(const struct vwdt *w)
{
    return (w->ctrl & WDT_INTEN) != 0U;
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

/* Under w->lock, the counter running: it reached zero. */
static u32 vwdt_expire(struct vwdt *w)
{
    if (!w->ris) {
        w->ris = true;
        vwdt_reload(w);
        return VWDT_RAISE;
    }
    if ((w->ctrl & WDT_RESEN) != 0U) {
        w->ctrl &= ~WDT_INTEN;          /* WDOGRES: the counter stops */
        w->frozen = 0;
        return VWDT_RESET;
    }
    vwdt_reload(w);                     /* interrupt only: counts on */
    return 0;
}

static void vwdt_regs_reset(struct vwdt *w)
{
    w->load = w->frozen = ~0U;
    w->ctrl = 0;
    w->ris = w->locked = false;
}
#else
/* Under w->lock: count the current stage's preload, if enabled. A tick is
 * 2^15 (1 kHz scale) or 2^5 (1 MHz) PCI clocks of 30 ns, QEMU's figure:
 * Linux's heartbeat << 9 a stage is half the heartbeat. In whole
 * microseconds first: preload * 2^15 * 30 ns < 2^40, times a kHz rate
 * below 2^23 (8 GHz) stays in 64 bits. */
static void vwdt_reload(struct vwdt *w)
{
    u64 ns = (u64)w->preload[w->stage - 1U] * ((w->config & ESB_FREQ) != 0U ? 960U : 983040U);

    if ((w->lockreg & ESB_ENABLE) != 0U)
        vwdt_arm(w, ns / 1000U * (cpu_arch_timer_freq() / 1000U) / 1000U);
}

static bool vwdt_on(const struct vwdt *w)
{
    return (w->lockreg & ESB_ENABLE) != 0U;
}

/* Under w->lock, the counter running: the stage's count reached zero.
 * Stage 1 raises the line (INTTYPE IRQ), stage 2 resets the VM unless
 * WDT_OUTPUT is off; then it counts stage 1 again (ACRN's choice: the
 * datasheet's free-running mode is not modelled). */
static u32 vwdt_expire(struct vwdt *w)
{
    u32 act = 0;

    if (w->stage == 1U) {
        if ((w->config & ESB_INTTYPE) == 0U && (w->cmd & ESB_INTX_OFF) == 0U && !w->gint)
            act = VWDT_RAISE;
        w->gint = w->gint || (w->config & ESB_INTTYPE) == 0U;
        w->stage = 2;
    } else if ((w->config & ESB_REBOOT) == 0U) {
        w->lockreg &= (u8)~ESB_ENABLE;  /* stops: a late duplicate finds it off */
        w->stage = 1;
        w->timeout = true;
        return VWDT_RESET;
    } else {
        w->stage = 1;
    }
    vwdt_reload(w);
    return act;
}

static void vwdt_regs_reset(struct vwdt *w)
{
    /* Not timeout: the guest reads it after the reset. */
    w->preload[0] = w->preload[1] = ESB_PRELOAD;
    w->config = w->cmd = 0;
    w->lockreg = w->unlock = w->intline = 0;
    w->stage = 1;
    w->gint = w->sizing = false;
}
#endif

/*
 * The counter reached zero. Runs in the timer interrupt of one of m's
 * pCPUs: the timer is armed where m's vCPU wrote the register, and
 * re-armed here. A pause waits for this to return (the pCPU answers only
 * after it), but a quiesced pCPU idles and still takes the interrupt, so
 * m may be under reset or destroy meanwhile. So the expiry is counted, and
 * its pulse and reset made, in one irq_lock section, only while irq_shut
 * is clear (vm.h): a teardown's dm_irq_shut waits it out, and one counted
 * before the teardown cannot act after it. An expiry during a teardown is
 * not counted: the teardown's vwdt_reset starts the watchdog over.
 */
static void vwdt_fire(struct hv_timer *t)
{
    struct vwdt *w = (struct vwdt *)((char *)t - __builtin_offsetof(struct vwdt, timer));
    struct vm *m = &vm[w - vwdts];
    u32 act = 0;

    spin_lock(&m->irq_lock);
    spin_lock(&w->lock);
    /* Stopped, reloaded or re-armed since this expiry left the queue, or
     * the guest is off already or torn down: nothing to count. */
    if (!m->irq_shut && vwdt_on(w) &&
        __atomic_load_n(&t->pcpu, __ATOMIC_ACQUIRE) == HV_TIMER_IDLE &&
        cpu_arch_now() >= t->deadline && vm_any_vcpu_on(m))
        act = vwdt_expire(w);
    spin_unlock(&w->lock);
    if ((act & VWDT_RAISE) != 0U)
        (void)virq_pulse(m, m->config->vwdt_irq, VIRQ_SRC_HV);
    if ((act & VWDT_RESET) != 0U)
        vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    spin_unlock(&m->irq_lock);
    if ((act & VWDT_RESET) != 0U) {
        printk("[hv] vwdt: VM%u timed out twice - reset\n", (unsigned)m->id);
        /* vm_guest_stop leaves the caller's own vCPU to its exit path, and
         * a timer interrupt is not one: make this pCPU take the kick a
         * remote one would, which unwinds it or confirms the pause. */
        cpu_arch_kick(current_vcpu_id());
    }
}

#ifndef CONFIG_VWDT_I6300ESB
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
#define VWDT_NAME "SP805"
#define VWDT_SIZE 0x1000U
#else
/* BAR0. Writes to the preloads and the reload register take effect only
 * right after the unlock sequence, 0x80 then 0x86 at the reload register
 * (QEMU's and ACRN's reading: the sequence survives other writes until it
 * is used); GINTSR is write-one-to-clear at any time. */
static int vwdt_mmio_handler(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;
    struct vwdt *w = &vwdts[m->id];
    u64 off = acc->offset;
    u32 val = (u32)acc->data;

    spin_lock(&w->lock);
    if (!acc->is_write) {
        acc->data = off == ESB_GINTSR ? (w->gint ? 1U : 0U) :
                    off == ESB_RELOAD && w->timeout ? ESB_TIMEOUT : 0U;
    } else if (off == ESB_RELOAD && val == ESB_UNLOCK1) {
        w->unlock = 1;
    } else if (off == ESB_RELOAD && val == ESB_UNLOCK2 && w->unlock == 1U) {
        w->unlock = 2;
    } else if (off == ESB_GINTSR) {
        w->gint = w->gint && (val & 1U) == 0U;
    } else if (w->unlock == 2U && (off == ESB_TIMER1 || off == ESB_TIMER2)) {
        w->preload[off / 4U] = val & ESB_PRELOAD;
        w->unlock = 0;
    } else if (w->unlock == 2U && off == ESB_RELOAD) {
        if ((val & ESB_TIMEOUT) != 0U)
            w->timeout = false;
        if ((val & ESB_KICK) != 0U) {
            w->stage = 1;
            vwdt_reload(w);
        }
        w->unlock = 0;
    }
    spin_unlock(&w->lock);
    return 0;
}

/* The function's configuration header (type 0, no capabilities): the dword
 * at `dw`, as it reads. */
static u32 vwdt_cfg_dword(const struct vm *m, const struct vwdt *w, u32 dw)
{
    switch (dw) {
    case 0x00: return ESB_ID;
    case 0x04: return w->cmd;
    case 0x08: return ESB_CLASS;
    case 0x10: return w->sizing ? ~0xFU : (u32)m->config->vwdt_base;     /* 32-bit memory */
    case 0x3C: return 1U << 8 | w->intline;                              /* INTA */
    case ESB_CONFIG:  return w->config;
    case ESB_LOCKREG: return w->lockreg;
    default:   return 0;
    }
}

u32 vwdt_cfg_read(struct vm *m, u32 off, u32 size)
{
    struct vwdt *w = &vwdts[m->id];

    spin_lock(&w->lock);
    u32 d = vwdt_cfg_dword(m, w, off & 0xFCU) >> (8U * (off & 3U));
    spin_unlock(&w->lock);
    return size == 4U ? d : d & ((1U << (8U * size)) - 1U);
}

/* The registers the guest may change; the configuration word and the lock
 * byte only at their own width, as QEMU and ACRN take them. BAR0 never
 * moves (the passthrough rule, pci_vdev.c): it reads its size mask after
 * all ones, its address otherwise. */
void vwdt_cfg_write(struct vm *m, u32 off, u32 size, u32 val)
{
    struct vwdt *w = &vwdts[m->id];

    spin_lock(&w->lock);
    if (off == 0x04U && size >= 2U) {
        w->cmd = (u16)(val & ESB_CMD);
    } else if (off == 0x10U && size == 4U) {
        w->sizing = val == ~0U;
    } else if (off == 0x3CU) {
        w->intline = (u8)val;
    } else if (off == ESB_CONFIG && size == 2U) {
        w->config = (u16)(val & (ESB_REBOOT | ESB_FREQ | ESB_INTTYPE));
    } else if (off == ESB_LOCKREG && size == 1U && (w->lockreg & ESB_LOCK) == 0U) {
        bool was = vwdt_on(w);

        w->lockreg = (u8)(val & (ESB_FUNC | ESB_ENABLE | ESB_LOCK));
        if (!vwdt_on(w)) {
            hv_timer_del(&w->timer);
        } else if (!was) {
            w->stage = 1;                   /* enabled now: from Timer1 */
            vwdt_reload(w);
        }
    }
    spin_unlock(&w->lock);
}
#define VWDT_NAME "i6300ESB"
#define VWDT_SIZE 0x1000U       /* BAR0 is 16 bytes; the rest of its page is RAZ/WI */
#endif

void vwdt_reset(struct vm *m)
{
    struct vwdt *w = &vwdts[m->id];

    spin_lock(&w->lock);
    hv_timer_del(&w->timer);    /* an expiry already out finds it stopped */
    vwdt_regs_reset(w);
    spin_unlock(&w->lock);
}

void vwdt_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        const struct vm_config *c = vm[i].config;

        if (c->vwdt_base == 0U)
            continue;
        if (virq_claim(&vm[i], c->vwdt_irq, VIRQ_SRC_HV, false) != 0 ||
            mmio_bus_register(&vm[i], c->vwdt_base, VWDT_SIZE, vwdt_mmio_handler,
                              &vm[i]) != 0)
            printk("[hv] BUG: vwdt: VM%u not registered\n", (unsigned)i);
        else
            printk("[hv] vwdt: VM%u " VWDT_NAME " 0x%lx/0x%x, line %u\n", (unsigned)i,
                   (unsigned long)c->vwdt_base, (unsigned)VWDT_SIZE, (unsigned)c->vwdt_irq);
    }
}

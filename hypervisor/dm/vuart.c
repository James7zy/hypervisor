/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The "vuart": per-VM trap-and-emulate console. One backend -- the RX ring,
 * whole-line TX for VMs without the console's focus, focus and reset -- and
 * a register front end per board (two compile-time Adapters over the
 * one backend): PL011 on
 * the MMIO bus (arm64), or, with CONFIG_VUART_NS16550, a 16550 on the port
 * I/O bus (x86, COM1). The PL011 description:
 *
 * The hypervisor owns the physical console UART exclusively (see drivers/uart/pl011.c / print.c);
 * the guest's window at config->vuart_base is left unmapped in the
 * second-stage tables (arm64: punched out of Stage-2 in stage2.c) so every
 * guest access traps here instead of touching hardware.
 * TX: the console's focused VM goes straight to the physical UART via
 * console_putc (serialized with printk under the same lock); every other
 * VM's output is gathered into whole lines printed as "[vmN] line".
 * RX is filled by the hypervisor's IRQ handler draining the physical FIFO
 * and calling vuart_rx() (console_rx_drain, dm/console.c); a full ring
 * drops and counts the byte instead of stopping the drain.
 *
 * Registered once at boot on every VM's own MMIO bus, at that VM's
 * vuart_base; the handler resolves the faulting VM per-access via
 * current_vcpu()->owner, matching the arch's
 * interrupt-controller emulation (arm64: vgic_v3_mmio.c). The guest's own
 * routing (arm64: GICD_IROUTER) picks the vCPU; the arch's virtual interrupt
 * controller owns delivery.
 */
#include <types.h>
#include <printk.h>
#include <spinlock.h>
#include <percpu.h>
#include <vm.h>
#include <mmio.h>
#include <vm_config.h>   /* vuart_base / vuart_irq */
#include <vuart.h>
#include <console.h>   /* console_focus */
#include <hv_shell.h> /* shell_active */

/*
 * Buffer depth for the emulated RX ring. One drain can hand it far more than
 * a UART FIFO: QEMU refills its 16550 / PL011 FIFO while console_rx_drain()
 * reads, so a drain takes everything typed since the last one, and x86's
 * drain is a 10 ms poll that runs late under load (a passing x86 Linux gate
 * took 124 bytes in one drain, all queued for the focused VM at once). The
 * ring holds a whole typed line -- the gates' longest is about 700 bytes and
 * they type nothing more before its reply -- so its depth, not the drain's
 * timing or the guest's, bounds what is lost. Past it the byte is dropped and
 * counted (vuart_rx).
 */
#define VUART_RX_FIFO 4096U
#define VUART_TX_LINE 128U      /* a background VM's line, NUL included */

struct vuart {
    struct spinlock lock;       /* BSS-zeroed; all mutable device state */
    u8  rx_buf[VUART_RX_FIFO];
    u32 rx_head, rx_tail;        /* head==tail -> empty */
    u32 imsc, ris;               /* interrupt mask / raw status      */
    u32 ibrd, fbrd, lcr_h, cr, ifls;  /* stored, no modelled effect  */
    u8  ier, lcr, mcr, scr, dll, dlm, fcr; /* 16550 front end */
    bool thri;                   /* 16550: THR-empty interrupt latched */
    u64 rx_dropped;              /* typed while the ring was full */
    /* output while this VM is not the console's focus, one line at
     * a time. Its own lock: the RX interrupt never waits behind a line.
     * Lock order: tx_lock -> print_lock. */
    struct spinlock tx_lock;
    char tx_buf[VUART_TX_LINE];
    u32 tx_len;
};

/* ── PL011 register offsets this model implements ── */
#define VUART_DR     0x000U
#define VUART_IBRD   0x024U
#define VUART_FBRD   0x028U
#define VUART_LCR_H  0x02CU
#define VUART_CR     0x030U
#define VUART_IFLS   0x034U
#define VUART_IMSC   0x038U
#define VUART_RIS    0x03CU
#define VUART_MIS    0x040U
#define VUART_ICR    0x044U
#define VUART_FR     0x018U

#define VUART_FR_RXFE  (1U << 4)
#define VUART_FR_TXFF  (1U << 5)

/* UARTRIS/UARTIMSC/UARTICR bit positions (ARM PL011 TRM): receive (RXIS,
 * bit 4) and receive-timeout (RTIS, bit 6). This model raises both together
 * on any RX push -- Linux's pl011 driver treats either as "data available"
 * without distinguishing the trigger, so collapsing them is safe. */
#define VUART_RIS_RXIS  (1U << 4)
#define VUART_RIS_RTIS  (1U << 6)
#define VUART_RIS_RX_MASK (VUART_RIS_RXIS | VUART_RIS_RTIS)

#ifndef CONFIG_VUART_NS16550
/* AMBA PrimeCell identification block at 0xFE0..0xFFC (PeriphID0-3, then
 * PCellID0-3, 4 bytes apart). Linux's amba bus driver reads these BEFORE
 * binding the pl011 driver -- wrong values here mean ttyAMA0 never probes. */
static const u8 vuart_amba_id[8] = {
    0x11, 0x10, 0x14, 0x00, 0x0D, 0xF0, 0x05, 0xB1,
};
#endif


/* Per-VM device state lives here, keyed by vm->id (the same idiom as stage2.c /
 * vgic_v3_mmio.c), so struct vm stays free of device-model types. BSS-zeroed. */
static struct vuart vuarts[NR_VMS];

static inline struct vuart *vuart_of(const struct vm *m)
{
    return &vuarts[m->id];
}

static bool vuart_rx_empty(const struct vuart *u)
{
    return u->rx_head == u->rx_tail;
}

static bool vuart_rx_full(const struct vuart *u)
{
    return ((u->rx_head + 1U) % VUART_RX_FIFO) == u->rx_tail;
}

static u8 vuart_rx_pop(struct vuart *u)
{
    u8 c = u->rx_buf[u->rx_tail];
    u->rx_tail = (u->rx_tail + 1U) % VUART_RX_FIFO;
    return c;
}

#ifndef CONFIG_VUART_NS16550
static u32 vuart_read(struct vuart *u, u64 off)
{
    if (off >= 0xFE0U && off <= 0xFFCU && ((off & 0x3U) == 0U)) {
        u32 idx = (u32)((off - 0xFE0U) >> 2);
        return (idx < 8U) ? (u32)vuart_amba_id[idx] : 0U;
    }

    switch (off) {
    case VUART_DR: {
        if (vuart_rx_empty(u))
            return 0U;
        u8 c = vuart_rx_pop(u);
        if (vuart_rx_empty(u))
            u->ris &= ~VUART_RIS_RX_MASK;
        return (u32)c;
    }
    case VUART_FR:
        return vuart_rx_empty(u) ? VUART_FR_RXFE : 0U;   /* TXFF never set */
    case VUART_RIS:
        return u->ris;
    case VUART_MIS:
        return u->ris & u->imsc;
    case VUART_IBRD:  return u->ibrd;
    case VUART_FBRD:  return u->fbrd;
    case VUART_LCR_H: return u->lcr_h;
    case VUART_CR:    return u->cr;
    case VUART_IFLS:  return u->ifls;
    case VUART_IMSC:  return u->imsc;
    default:
        return 0U;   /* RAZ */
    }
}

/* True if the write unmasked RX with bytes waiting: the line must rise. */
static bool vuart_write(struct vuart *u, u64 off, u32 val)
{
    bool rx_on = false;

    switch (off) {
    case VUART_IMSC:
        rx_on = (u->imsc & VUART_RIS_RX_MASK) == 0U && (val & VUART_RIS_RX_MASK) != 0U &&
                !vuart_rx_empty(u);
        u->imsc = val;
        break;
    case VUART_ICR:
        u->ris &= ~val;
        break;
    case VUART_IBRD:  u->ibrd  = val; break;
    case VUART_FBRD:  u->fbrd  = val; break;
    case VUART_LCR_H: u->lcr_h = val; break;
    case VUART_CR:    u->cr    = val; break;
    case VUART_IFLS:  u->ifls  = val; break;
    default:
        break;   /* WI, incl. DMACR */
    }
    return rx_on;
}
#endif

/* The guest wants an interrupt for received bytes. */
static bool vuart_rx_irq_on(const struct vuart *u)
{
#ifdef CONFIG_VUART_NS16550
    return (u->ier & 0x01U) != 0U;                   /* IER.ERBFI */
#else
    return (u->imsc & VUART_RIS_RX_MASK) != 0U;
#endif
}

/* the console's focus -- this VM, with the EL2 shell not up. */
static bool vuart_focused(const struct vm *m)
{
#ifdef CONFIG_DEBUG_UART
    return m->id == console_focus && !shell_active;
#else
    (void)m;
    return false;   /* release build: no console; printk drops the line */
#endif
}

/* Out with a background VM's line: the prefix and the line in one printk,
 * so it is never torn by another VM's bytes. Caller holds u->tx_lock. */
static void vuart_tx_emit(const struct vm *m, struct vuart *u)
{
    u->tx_buf[u->tx_len] = '\0';
    printk("[vm%u] %s\n", (unsigned)m->id, u->tx_buf);
    u->tx_len = 0;
}

/* The focused VM's bytes go straight out (interactive); the others are
 * gathered into whole lines with a "[vmN] " prefix. A full buffer ends its
 * line early, so a later hv line still starts at column 0. A whole line
 * that comes while the focused VM's line is unfinished goes on a line of
 * its own, and that line is written out again (print.c). */
static void vuart_tx(const struct vm *m, struct vuart *u, char c)
{
    spin_lock(&u->tx_lock);
    if (vuart_focused(m)) {
        console_putc(c);
    } else if (c == '\n') {
        vuart_tx_emit(m, u);
    } else if (c != '\r') {            /* printk ends the line itself */
        u->tx_buf[u->tx_len++] = c;
        if (u->tx_len == VUART_TX_LINE - 1U)
            vuart_tx_emit(m, u);
    }
    spin_unlock(&u->tx_lock);
}

#ifndef CONFIG_VUART_NS16550
static int vuart_mmio_handler(struct mmio_access *acc, void *ctx)
{
    (void)ctx;

    struct vm *m = current_vcpu()->owner;
    struct vuart *u = vuart_of(m);

    /* TX can wait on hardware and takes the print lock, never the device lock. */
    if (acc->is_write && acc->offset == VUART_DR) {
        vuart_tx(m, u, (char)(u8)acc->data);
        return 0;
    }
    bool pulse = false;

    spin_lock(&u->lock);
    if (acc->is_write)
        pulse = vuart_write(u, acc->offset, (u32)acc->data);
    else
        acc->data = vuart_read(u, acc->offset);
    spin_unlock(&u->lock);
    if (pulse)
        (void)virq_pulse(m, m->config->vuart_irq, VIRQ_SRC_VUART);

    return 0;
}
#else
/*
 * 16550 front end: eight ports from vuart_base. Modelled: RBR / THR,
 * IER, IIR / FCR (FIFO-enabled bits, FCR bit 1 empties RX), LCR with DLAB over
 * DLL / DLM, MCR, LSR (THR always empty, DR from the RX ring), MSR (carrier,
 * DSR, CTS up), SCR. Any access width is one byte at its offset. Not
 * modelled: loopback (Linux skips the probe for legacy COM ports), FIFO
 * trigger levels, line status errors; the divisor is stored only. IIR:
 * received data before THR empty, FIFO bits from FCR.
 * THR empty is the 16550's one-shot: latched when IER.ETBEI turns
 * on and after each THR write (TX is instant), cleared by the IIR read that
 * reports it; the line pulses as the latch sets with ETBEI on. Linux's 8250
 * driver transmits from that interrupt, so without it output stalls.
 */
#define NS_DLAB  0x80U
#define NS_LSR_DR    0x01U
#define NS_LSR_THRE  0x20U
#define NS_LSR_TEMT  0x40U

static u8 ns_read(struct vuart *u, u64 off)
{
    bool dlab = (u->lcr & NS_DLAB) != 0U;

    switch (off) {
    case 0:
        if (dlab)
            return u->dll;
        return vuart_rx_empty(u) ? 0U : vuart_rx_pop(u);
    case 1:
        return dlab ? u->dlm : u->ier;
    case 2: {                                       /* IIR */
        u8 fifo = (u->fcr & 0x01U) != 0U ? 0xC0U : 0U;

        if ((u->ier & 0x01U) != 0U && !vuart_rx_empty(u))
            return fifo | 0x04U;                    /* received data */
        if ((u->ier & 0x02U) != 0U && u->thri) {
            u->thri = false;
            return fifo | 0x02U;                    /* THR empty */
        }
        return fifo | 0x01U;                        /* none */
    }
    case 3: return u->lcr;
    case 4: return u->mcr;
    case 5:
        return (u8)(NS_LSR_THRE | NS_LSR_TEMT | (vuart_rx_empty(u) ? 0U : NS_LSR_DR));
    case 6: return 0xB0U;                           /* DCD DSR CTS */
    default: return u->scr;                         /* 7 */
    }
}

/* Latch THR empty; true if that should pulse the line. */
static bool ns_thr_empty(struct vuart *u)
{
    bool rise = !u->thri && (u->ier & 0x02U) != 0U;

    u->thri = true;
    return rise;
}

/* True if the write turned ETBEI on (THR empty is then pending), or ERBFI
 * on with received bytes waiting: the line rises as a 16550's would. */
static bool ns_write(struct vuart *u, u64 off, u8 val)
{
    bool dlab = (u->lcr & NS_DLAB) != 0U;
    bool pulse = false;

    switch (off) {
    case 0: u->dll = val; break;                    /* THR is handled by the caller */
    case 1:
        if (dlab) {
            u->dlm = val;
        } else {
            bool on = (u->ier & 0x02U) == 0U && (val & 0x02U) != 0U;

            /* Linux's console write clears IER and puts it back: a byte
             * that came in between rang no bell (vuart_rx), so ring now. */
            pulse = (u->ier & 0x01U) == 0U && (val & 0x01U) != 0U && !vuart_rx_empty(u);
            u->ier = val & 0x0FU;
            if (on) {
                u->thri = false;
                pulse = ns_thr_empty(u) || pulse;
            }
        }
        break;
    case 2:
        u->fcr = val & 0xC9U;
        if ((val & 0x02U) != 0U)
            u->rx_head = u->rx_tail = 0;            /* clear RX FIFO */
        break;
    case 3: u->lcr = val; break;
    case 4: u->mcr = val & 0x1FU; break;
    case 7: u->scr = val; break;
    default: break;                                 /* LSR, MSR: read-only */
    }
    return pulse;
}

static int vuart_pio_handler(struct mmio_access *acc, void *ctx)
{
    (void)ctx;

    struct vm *m = current_vcpu()->owner;
    struct vuart *u = vuart_of(m);

    bool pulse = false;

    spin_lock(&u->lock);
    if (acc->is_write && acc->offset == 0U && (u->lcr & NS_DLAB) == 0U) {
        /* The write clears THR empty and the byte leaves at once: it sets
         * again, an edge only if the guest had already read it. */
        pulse = ns_thr_empty(u);
        spin_unlock(&u->lock);
        /* TX can wait on hardware and takes the print lock, never the device lock. */
        vuart_tx(m, u, (char)(u8)acc->data);
    } else {
        if (acc->is_write)
            pulse = ns_write(u, acc->offset, (u8)acc->data);
        else
            acc->data = ns_read(u, acc->offset);
        spin_unlock(&u->lock);
    }
    if (pulse)
        (void)virq_pulse(m, m->config->vuart_irq, VIRQ_SRC_VUART);
    return 0;
}
#endif

#ifdef CONFIG_DEBUG_UART
void vuart_take_focus(struct vm *m)
{
    struct vuart *u = vuart_of(m);

    spin_lock(&u->tx_lock);
    shell_active = false;               /* now it is the focus... */
    for (u32 i = 0; i < u->tx_len; i++)
        console_putc(u->tx_buf[i]);     /* ...so its half line goes out as is */
    u->tx_len = 0;
    spin_unlock(&u->tx_lock);
}
#endif

void vuart_reset(struct vm *m)
{
    struct vuart *u = vuart_of(m);

    spin_lock(&u->tx_lock);
    u->tx_len = 0;
#ifdef CONFIG_DEBUG_UART
    if (vuart_focused(m)) {
        console_line_drop();    /* its half line is the old guest's */
    }
#endif
    spin_unlock(&u->tx_lock);
    spin_lock(&u->lock);
    u->rx_head = u->rx_tail = 0;
    u->imsc = u->ris = 0;
    u->ibrd = u->fbrd = u->lcr_h = u->cr = u->ifls = 0;
    u->ier = u->lcr = u->mcr = u->scr = u->dll = u->dlm = u->fcr = 0;
    u->thri = false;
    spin_unlock(&u->lock);
}

u64 vuart_rx_dropped(const struct vm *m)
{
    return __atomic_load_n(&vuart_of(m)->rx_dropped, __ATOMIC_RELAXED);
}

void vuart_bus_init(void)
{
    /* each VM's console line is the vuart's alone (edge, as the
     * console has always been delivered). vuart_base 0: the VM has no vuart
     * (release build: the Service VM drives the physical UART). */
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm[i].config->vuart_base != 0U && virq_claim(&vm[i], vm[i].config->vuart_irq, VIRQ_SRC_VUART,
                       false) != 0)
            printk("[hv] BUG: vuart: VM%u line %u not claimable\n",
                   (unsigned)i, (unsigned)vm[i].config->vuart_irq);

    int r = 0;

#ifdef CONFIG_VUART_NS16550
    /* each VM's 16550 at its configured port, on its PIO bus. */
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm[i].config->vuart_base != 0U)
            r |= pio_bus_register(&vm[i], vm[i].config->vuart_base, 8ULL,
                                  vuart_pio_handler, NULL);
    if (r != 0)
        printk("[hv] vuart: bus full, registration failed\n");
    else
        printk("[hv] vuart: 16550 port 0x%lx/8 registered\n",
               (unsigned long)vm[0].config->vuart_base);
#else
    /* each VM's PL011 at its own configured base, on its own bus
     * (the handler still resolves the VM per access). */
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vm[i].config->vuart_base != 0U)
            r |= mmio_bus_register(&vm[i], vm[i].config->vuart_base, 0x1000ULL,
                                   vuart_mmio_handler, NULL);
    /* ponytail: the line names VM0's base only (every config shares
     * BOARD_UART_BASE today), and a per-VM base is not checked against the
     * fixed Stage-2 PL011 hole; both change with the first config whose
     * VMs differ. */
    if (r != 0)
        printk("[hv] vuart: bus full, registration failed\n");
    else
        printk("[hv] vuart: PL011 0x%lx/0x1000 registered\n",
               (unsigned long)vm[0].config->vuart_base);
#endif
}

void vuart_rx(struct vm *m, u8 ch)
{
    struct vuart *u = vuart_of(m);

    spin_lock(&u->lock);
    if (vuart_rx_full(u)) {
        /* a VM that does not read its input (EMPTY, off, a
         * test guest) must not stop the console: drop and count. */
        u->rx_dropped++;
        spin_unlock(&u->lock);
        return;
    }
    u->rx_buf[u->rx_head] = ch;
    u->rx_head = (u->rx_head + 1U) % VUART_RX_FIFO;

    u->ris |= VUART_RIS_RX_MASK;
    bool notify = vuart_rx_irq_on(u);
    spin_unlock(&u->lock);
    /* Masked now: the unmask raises the line for what is waiting (ns_write,
     * vuart_write), as the level-triggered UARTs this models do. None while m
     * is torn down (vm.h): its vuart_reset drops the byte, or one that came
     * after waits in the FIFO for the next guest's unmask. */
    if (notify) {
        spin_lock(&m->irq_lock);
        if (!m->irq_shut && vm_any_vcpu_on(m))
            (void)virq_pulse(m, m->config->vuart_irq, VIRQ_SRC_VUART);
        spin_unlock(&m->irq_lock);
    }
}

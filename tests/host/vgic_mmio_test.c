/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtual distributor and redistributors (vgic_v3_mmio.c) under
 * random guest accesses, built with ASan and UBSan: whatever a guest
 * writes, the model must not index past its own arrays (an overrun by one
 * element through a pointer, inside struct vm, is not seen), and what it hands
 * the physical GIC, the scheduler and the rest of the vGIC must name an
 * INTID, a vCPU and a pCPU that exist. The rest of the vGIC is stubbed;
 * each stub checks its arguments. */
#include <stdio.h>
#include <string.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <board.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "vgic_its.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include "host_test.h"

int tests_run, tests_failed;

struct vm vm[NR_VMS];
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];

static mmio_handler_t gicd, gicr;
static u32 bad, calls;
static u64 seed = 0x2545F4914F6CDD1DULL;

static u64 rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static bool vcpu_ok(const struct vcpu *v)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            if (v == &vm[i].vcpu[j])
                return true;
    return false;
}

static void check(bool ok)
{
    calls++;
    if (!ok)
        bad++;
}

int printk(const char *fmt, ...) { (void)fmt; return 0; }

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)len; (void)ctx;
    if (base == BOARD_GIC_DIST_BASE)
        gicd = h;
    else if (base == BOARD_GIC_RDIST_BASE)
        gicr = h;
    return 0;
}

static u32 kicks, wakes;

void gic_kick_pcpu(u32 cpu) { kicks++; check(cpu < (u32)NR_CPUS); }
void gic_ppi_set_enable(u32 cpu, u32 intid, bool enable)
{
    (void)enable;
    check(cpu < (u32)NR_CPUS && intid >= 16U && intid < 32U);
}
void gic_spi_clear_active(u32 intid) { check(intid >= 32U && intid < 1020U); }
void gic_spi_clear_pending(u32 intid) { check(intid >= 32U && intid < 1020U); }
void gic_spi_set_pending(u32 intid) { check(intid >= 32U && intid < 1020U); }
void gic_spi_route(u32 intid, u32 pcpu) { check(intid >= 32U && intid < 1020U && pcpu < (u32)NR_CPUS); }
void sched_wake(struct vcpu *v) { wakes++; check(vcpu_ok(v)); }
void vgic_activate(u32 base, u32 mask) { (void)mask; check(base < 1024U && (base % 32U) == 0U); }
void vgic_vtimer_set_pending(struct vcpu *v, bool pending) { (void)v; (void)pending; }
/* [0] unmasks (ISENABLER0 bit 27), [1] masks (ICENABLER0 bit 27): a mask
 * only for the writer's own frame, on its own pCPU -- the frame's pCPU may
 * run another VM's vCPU */
static u32 vt_masks[2];
void vgic_vtimer_mask(struct vcpu *v, u32 pcpu, bool mask)
{
    check(vcpu_ok(v) && pcpu < (u32)NR_CPUS &&
          (!mask || (v == current_vcpu() && pcpu == current_vcpu_id())));
    vt_masks[mask ? 1 : 0]++;
}
/* it writes this pCPU's live list registers: only ever the current vCPU */
void vgic_flush(struct vcpu *v) { check(v == current_vcpu()); }
void vgic_inject_spi(struct vcpu *t, u32 intid) { check(vcpu_ok(t) && intid >= 32U && intid < 1020U); }
void vgic_sgi_clear_pending(struct vcpu *v, u32 mask) { (void)mask; check(vcpu_ok(v)); }
void vgic_sgi_putback(struct vcpu *v, u32 bits) { (void)bits; check(vcpu_ok(v)); }
bool vgic_spi_any(struct vcpu *v) { check(vcpu_ok(v)); return (rnd() & 1U) != 0U; }
/* any INTID its pending set has bits for: ICPENDR0 clears 0..31, never set */
bool vgic_spi_clear(struct vcpu *v, u32 intid)
{
    check(vcpu_ok(v) && intid < VGIC_SPI_WORDS * 64U);
    return (rnd() & 1U) != 0U;
}
u32 vgic_spi_state(struct vm *m, u32 idx, bool active)
{
    (void)active;
    check(m >= &vm[0] && m < &vm[NR_VMS] && idx < 32U);
    return (u32)rnd();
}
u32 vgic_ppi_state(struct vcpu *v, bool active) { (void)active; check(vcpu_ok(v)); return (u32)rnd(); }
void virq_eoi(struct vm *m, u32 virq) { check(m >= &vm[0] && m < &vm[NR_VMS] && virq >= 32U && virq < 1020U); }

/* up to three completed level lines from the SPIs asked about, as the
 * real one reports them (at most one per list register) */
u32 vgic_lr_clear_vcpu(struct vcpu *v, u32 base, u32 mask, bool active, u32 *done, bool *freed,
                       bool *asked)
{
    u32 n = 0U;

    (void)active;
    check(vcpu_ok(v) && base < 1024U && (base % 32U) == 0U);
    if ((rnd() & 7U) == 0U) {          /* running on another pCPU: asked */
        *asked = true;
        return 0U;
    }
    for (u32 b = 0; b < 32U && n < 3U; b++)
        if ((mask & (1U << b)) != 0U && base + b >= 32U && base + b < 1020U && (rnd() & 3U) == 0U)
            done[n++] = base + b;
    *freed = n != 0U;
    return n;
}

bool vits_present(const struct vm *m) { return m == &vm[1]; }
void vits_mmio_init(void) { }
void vits_vm_init(struct vm *m) { (void)m; }
static u64 propbaser;
u64 vits_propbaser(struct vm *m) { (void)m; return propbaser; }
void vits_set_propbaser(struct vm *m, u64 val) { (void)m; propbaser = val; }
void vits_lpis_enabled(struct vm *m) { check(m == &vm[1]); }

static u64 access(mmio_handler_t h, u64 off, u8 size, bool write, u64 data)
{
    struct mmio_access a = { .offset = off, .size = size, .is_write = write, .data = data };

    TEST_ASSERT(h(&a, NULL) == 0);
    return a.data;
}

/* a GICD offset: one in two in the registers' first 4 KB, one in four
 * in IROUTER, else anywhere in the 64 KB */
static u64 gicd_off(u64 o, u8 size)
{
    u64 off = ((o & 1U) != 0U) ? ((o >> 8) % 0x1000U) :
              ((o & 2U) != 0U) ? (0x6100U + (o >> 8) % (988U * 8U)) : ((o >> 8) % VGICD_SIZE);

    return off & ~(u64)(size - 1U);
}

/* a GICR offset: a frame (one in eight from all NR_CPUS frames, so some
 * past the VM's vCPUs), then one in two among the RD or SGI page's
 * registers, else anywhere in the frame */
static u64 gicr_off(u64 o, u8 size)
{
    u64 frames = ((o & 7U) != 0U) ? VCPUS_PER_VM : (VGICR_SIZE / VGICR_STRIDE);
    u64 page = (((o >> 8) & 1U) != 0U) ? VGICR_SGI_OFFSET : 0U;
    /* the registers: the RD page's first 0x80 bytes, the SGI page's first 0xC10 */
    u64 regs = (page != 0U) ? 0xC10U : 0x80U;
    u64 in = ((o & 8U) != 0U) ? (page + (o >> 12) % regs) : ((o >> 12) % VGICR_STRIDE);
    u64 frame = (o >> 4) % frames;

    return (frame * VGICR_STRIDE + in) & ~(u64)(size - 1U);
}

int main(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &cfg[i];
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            vm[i].vcpu[j] = (struct vcpu){ .owner = &vm[i], .vcpu_idx = j };
        vgic_vm_init(&vm[i]);
    }
    for (u32 c = 0; c < (u32)NR_CPUS; c++)
        percpu[c].cpu_id = c;
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            vm[i].vcpu[j].state = VCPU_RUNNING;
    vgicv3_mmio_init();
    TEST_ASSERT(gicd != NULL && gicr != NULL);

    /* the handlers act on the current vCPU's VM: VM1's vCPU1 on pCPU3 */
    host_this_percpu = &percpu[3];
    percpu[3].cur_vcpu = &vm[1].vcpu[1];
    TEST_ASSERT((access(gicd, 0x0, 4, false, 0) & 0x50U) == 0x50U);        /* ARE, DS */
    access(gicd, 0x6100U + 8U * 3U, 8, true, 1U);                          /* SPI 35 -> vCPU1 */
    TEST_ASSERT(vgicd_spi_target(&vm[1], 35U) == 1U && vgicd_spi_target(&vm[0], 35U) == 0U);
    TEST_ASSERT((access(gicr, VGICR_STRIDE + 0x8U, 8, false, 0) >> 32) == 1U);   /* TYPER Aff0 */
    TEST_ASSERT(access(gicr, 2U * VGICR_STRIDE + 0x8U, 8, false, 0) == 0U);      /* no frame 2 */
    TEST_ASSERT((access(gicr, VGICR_STRIDE + 0x8U, 8, false, 0) & 0x10U) != 0U); /* Last */

    /* a 1-vCPU VM: one redistributor, the Last; no route to slot 1 */
    static const struct vm_config one = { .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 1 };
    vm[1].config = &one;
    percpu[3].cur_vcpu = &vm[1].vcpu[0];
    TEST_ASSERT((access(gicr, 0x8U, 8, false, 0) & 0x10U) != 0U);
    TEST_ASSERT(access(gicr, VGICR_STRIDE + 0x8U, 8, false, 0) == 0U);
    access(gicd, 0x6100U + 8U * 3U, 8, true, 1U);
    TEST_ASSERT(vgicd_spi_target(&vm[1], 35U) == 0U);
    vm[1].config = &cfg[1];
    percpu[3].cur_vcpu = &vm[1].vcpu[1];

    /* passthrough SPIs, so the physical side is reached too */
    vgicd_spi_set_phys(&vm[1], 40U, 72U);
    vgicd_spi_set_phys(&vm[0], 41U, 73U);
    for (u32 i = 0; i < 400000U; i++) {
        u64 r = rnd(), v = rnd(), o = rnd();
        u8 size = (u8)(1U << ((r >> 14) & 3U));                 /* 1, 2, 4 or 8 bytes */
        u32 c = (u32)(r >> 60) % (u32)NR_CPUS;

        host_this_percpu = &percpu[c];
        percpu[c].cur_vcpu = &vm[c / 2U].vcpu[c % 2U];
        /* some vCPU OFF or BLOCKED, with SGIs waiting: kicks, flushes, wakes */
        if ((r & 0xF0000U) == 0U) {
            struct vcpu *x = &vm[(r >> 20) & 1U].vcpu[(r >> 21) & 1U];

            x->state = (enum vcpu_state)((v >> 56) % (VCPU_BLOCKED_IO + 1U));
            x->arch.sgi_pending = (u32)(v >> 40) & 0xFFFFU;
        }
        /* a value naming a vCPU (IROUTER Aff0, IRM) one GICD write in two:
         * a random 64-bit route names one once in 2^33 */
        if ((r & 0x3000U) != 0U)
            (void)access(gicd, gicd_off(o, size), size, (r & 0x800U) != 0U,
                         ((r & 0x400U) != 0U) ? (v & 0x80000003ULL) : v);
        else
            (void)access(gicr, gicr_off(o, size), size, (r & 0x800U) != 0U, v);
        if ((r & 0xFFFFU) == 0U)
            vgic_vm_reset(&vm[c / 2U]);
        /* advisory, any arguments: it bounds them itself */
        (void)vgicv3_irq_enabled((u32)(v >> 40) & 3U, (u32)(v >> 44) & 3U, (u32)(v >> 48) & 0x7FFU);
        if (vgicd_spi_target(&vm[c / 2U], 32U + (u32)(v >> 52) % 988U) >= (u32)VCPUS_PER_VM)
            bad++;
    }
    TEST_ASSERT(bad == 0U && calls > 100000U && kicks > 100U && wakes > 10U);
    TEST_ASSERT(vt_masks[0] != 0U && vt_masks[1] != 0U);   /* both bit-27 writes reached */

    printf("vgic_mmio %s (%d assertions, %u checked calls)\n", tests_failed ? "FAIL" : "PASS",
           tests_run, calls);
    return tests_failed != 0;
}

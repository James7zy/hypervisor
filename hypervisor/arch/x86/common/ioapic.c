/* SPDX-License-Identifier: BSD-3-Clause */
/* the host's I/O APIC (see ioapic.h). Each pin's entry is kept
 * here too, so a mask or unmask rewrites what the pin holds, never a value
 * read back mid-change from another pCPU. */
#include <spinlock.h>
#include "ioapic.h"
#include "vendor.h"

#define RTE_MASKED  (1ULL << 16)
#define RTE_LEVEL   (1ULL << 15)
#define RTE_LOW     (1ULL << 13)

static volatile u32 *io;        /* IOREGSEL at 0x00, IOWIN at 0x10 */
static u32 base, npins;
static u64 rte[IOAPIC_PINS_MAX];
static u8 dest[IOAPIC_PINS_MAX];        /* its LAPIC: VT-d's format of rte[] has none */
static struct spinlock lock = SPINLOCK_INIT;

u64 x86_ioapic_rte(u32 pin, u8 apic_id, bool masked)
{
    return (u64)(X86_VEC_GSI + pin) | RTE_LEVEL | RTE_LOW | (masked ? RTE_MASKED : 0U) |
           ((u64)apic_id << 56);          /* fixed delivery, physical destination */
}

/* High half first: the pin is masked, or keeps its old destination, until
 * the low half lands. */
static void put(u32 pin)
{
    io[0] = 0x11U + 2U * pin;
    io[4] = (u32)(rte[pin] >> 32);
    io[0] = 0x10U + 2U * pin;
    io[4] = (u32)rte[pin];
}

static int pin_of(u32 gsi)
{
    return io != NULL && gsi >= base && gsi - base < npins ? (int)(gsi - base) : -1;
}

/* shortcut: the first I/O APIC's first 24 pins only. A second I/O APIC,
 * or pins past 24, keep what the firmware left, and their vectors have no
 * IDT gate: mask and number them when a board has them. */
void x86_ioapic_init(u64 pa, u32 gsi_base)
{
    if (pa == 0U)
        return;
    io = (volatile u32 *)(uintptr_t)pa;
    base = gsi_base;
    io[0] = 0x01U;                          /* version: maximum entry in 23:16 */
    npins = ((io[4] >> 16) & 0xFFU) + 1U;
    if (npins > IOAPIC_PINS_MAX)
        npins = IOAPIC_PINS_MAX;
    for (u32 p = 0; p < npins; p++) {
        rte[p] = x86_ioapic_rte(p, 0, true);
        put(p);
    }
}

int x86_ioapic_route(u32 gsi, u8 apic_id)
{
    int pin = pin_of(gsi);
    u64 e;

    if (pin < 0)
        return -1;
    /* Through the IOMMU first (VT-d: the pin's IRTE, then the remappable
     * entry); a mask or unmask later flips bit 16 of either format. */
    e = x86_iommu_rte((u32)pin, x86_ioapic_rte((u32)pin, apic_id, false));
    spin_lock(&lock);
    rte[pin] = e;
    dest[pin] = apic_id;
    put((u32)pin);
    spin_unlock(&lock);
    return 0;
}

void x86_ioapic_mask(u32 gsi, bool masked)
{
    int pin = pin_of(gsi);

    if (pin < 0)
        return;
    spin_lock(&lock);
    rte[pin] = (rte[pin] & ~RTE_MASKED) | (masked ? RTE_MASKED : 0U);
    put((u32)pin);
    spin_unlock(&lock);
}

void x86_ioapic_unmask_to(u32 gsi, u8 apic_id)
{
    int pin = pin_of(gsi);

    if (pin >= 0 && dest[pin] == apic_id)
        x86_ioapic_mask(gsi, false);
    else
        (void)x86_ioapic_route(gsi, apic_id);
}

bool x86_ioapic_masked(u32 gsi)
{
    int pin = pin_of(gsi);

    return pin < 0 || (rte[pin] & RTE_MASKED) != 0U;
}

int x86_ioapic_gsi(u32 vector)
{
    return vector >= X86_VEC_GSI && vector - X86_VEC_GSI < npins ?
           (int)(base + vector - X86_VEC_GSI) : -1;
}

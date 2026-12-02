/* SPDX-License-Identifier: BSD-3-Clause */
/* Virtual I/O APIC register model: see vioapic.h. */
#include "vioapic.h"

#define RTE_LEVEL    (1ULL << 15)
#define RTE_RIRR     (1ULL << 14)
#define RTE_MASKED   (1ULL << 16)
#define RTE_RO       ((1ULL << 12) | RTE_RIRR)   /* delivery status, remote IRR */
#define RTE_BITS     (0xFF00000000000000ULL | 0x1FFFFULL)

void vioapic_reset(struct vioapic *io)
{
    __builtin_memset(io, 0, sizeof(*io));
    for (u32 i = 0; i < VIOAPIC_PINS; i++)
        io->rte[i] = RTE_MASKED;
}

static int rte_index(u32 sel, u32 *pin, bool *hi)
{
    if (sel < 0x10U || sel >= 0x10U + 2U * VIOAPIC_PINS)
        return -1;
    *pin = (sel - 0x10U) >> 1;
    *hi = (sel & 1U) != 0U;
    return 0;
}

u32 vioapic_read(const struct vioapic *io, u32 off, u32 size)
{
    u32 pin;
    bool hi;

    if (size != 4U || (off != 0x00U && off != 0x10U))
        return 0;
    if (off == 0x00U)
        return io->sel;
    switch (io->sel) {
    case 0x00: return io->id;
    case 0x01: return ((VIOAPIC_PINS - 1U) << 16) | 0x11U;
    case 0x02: return io->id;                 /* arbitration ID */
    default:
        if (rte_index(io->sel, &pin, &hi) != 0)
            return 0;
        return hi ? (u32)(io->rte[pin] >> 32) : (u32)io->rte[pin];
    }
}

int vioapic_write(struct vioapic *io, u32 off, u32 size, u32 val)
{
    u32 pin;
    bool hi;

    if (size != 4U || (off != 0x00U && off != 0x10U))
        return -1;
    if (off == 0x00U) {
        io->sel = val & 0xFFU;
        return -1;
    }
    if (io->sel == 0x00U) {
        io->id = val & 0x0F000000U;
        return -1;
    }
    if (rte_index(io->sel, &pin, &hi) != 0)
        return -1;                            /* VER, ARB: read-only */
    u64 old = io->rte[pin];
    u64 rte = hi ? (old & 0xFFFFFFFFULL) | ((u64)val << 32)
                 : (old & ~0xFFFFFFFFULL) | val;

    rte = (rte & RTE_BITS & ~RTE_RO) | (old & RTE_RO);
    /* An edge pin has no remote IRR: Linux unsticks a level pin by writing
     * it edge (masked) and back (__eoi_ioapic_pin; ACRN, KVM do the same). */
    if ((rte & RTE_LEVEL) == 0U)
        rte &= ~RTE_RIRR;
    io->rte[pin] = rte;
    /* A level pin that can take its line now: the caller samples the line
     * (a no-op when it is low). */
    if ((rte & (RTE_MASKED | RTE_LEVEL | RTE_RIRR)) == RTE_LEVEL)
        return (int)pin;
    return -1;
}

static struct vlapic_ipi rte_ipi(u64 rte)
{
    return (struct vlapic_ipi){
        .vector = (u32)rte & 0xFFU, .mode = ((u32)rte >> 8) & 7U, .shorthand = 0,
        .dest = (u32)(rte >> 56), .logical = (rte & (1ULL << 11)) != 0U,
        .x2apic = false, .level = (rte & RTE_LEVEL) != 0U,
    };
}

bool vioapic_raise(struct vioapic *io, u32 pin, struct vlapic_ipi *ipi)
{
    if (pin >= VIOAPIC_PINS)
        return false;
    u64 rte = io->rte[pin];

    /* ponytail: only fixed and lowest priority are delivered; NMI, SMI,
     * INIT and ExtINT are dropped here, before a remote IRR no EOI would
     * clear (a guest using them needs the vLAPIC's NMI / INIT paths). */
    if ((rte & RTE_MASKED) != 0U || (rte & (RTE_LEVEL | RTE_RIRR)) == (RTE_LEVEL | RTE_RIRR) ||
        ((rte >> 8) & 7U) > 1U)
        return false;
    if ((rte & RTE_LEVEL) != 0U)
        io->rte[pin] |= RTE_RIRR;
    *ipi = rte_ipi(rte);
    return true;
}

u32 vioapic_eoi(struct vioapic *io, u32 vec)
{
    u32 pins = 0;

    for (u32 i = 0; i < VIOAPIC_PINS; i++) {
        u64 rte = io->rte[i];

        if ((rte & (RTE_LEVEL | RTE_RIRR)) == (RTE_LEVEL | RTE_RIRR) && (rte & 0xFFU) == vec) {
            io->rte[i] = rte & ~RTE_RIRR;
            pins |= 1U << i;
        }
    }
    return pins;
}

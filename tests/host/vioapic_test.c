/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-042/AMD slice D: the vIOAPIC register model (arch/x86/common/vioapic.c). */
#include "../../hypervisor/arch/x86/common/vioapic.h"
#include "host_test.h"

int tests_run, tests_failed;

static u32 reg(struct vioapic *io, u32 r)
{
    vioapic_write(io, 0x00, 4, r);
    return vioapic_read(io, 0x10, 4);
}

static int set(struct vioapic *io, u32 r, u32 v)
{
    vioapic_write(io, 0x00, 4, r);
    return vioapic_write(io, 0x10, 4, v);
}

static void regs_case(void)
{
    struct vioapic io;

    vioapic_reset(&io);
    TEST_ASSERT(reg(&io, 0x01) == 0x00170011U);        /* 24 pins, version 0x11 */
    TEST_ASSERT(vioapic_read(&io, 0x00, 4) == 0x01U);  /* IOREGSEL reads back */
    for (u32 p = 0; p < VIOAPIC_PINS; p++)
        TEST_ASSERT(reg(&io, 0x10 + 2 * p) == 0x10000U && reg(&io, 0x11 + 2 * p) == 0);
    set(&io, 0x00, 0xFFFFFFFFU);
    TEST_ASSERT(reg(&io, 0x00) == 0x0F000000U && reg(&io, 0x02) == 0x0F000000U);
    set(&io, 0x01, 0);
    TEST_ASSERT(reg(&io, 0x01) == 0x00170011U);        /* VER read-only */
    /* RTE: delivery status and remote IRR are read-only, bits 55:17 reserved. */
    set(&io, 0x10 + 2 * 3, 0xFFFFFFFFU);
    TEST_ASSERT(reg(&io, 0x10 + 2 * 3) == 0x1AFFFU);
    set(&io, 0x11 + 2 * 3, 0xFFFFFFFFU);
    TEST_ASSERT(reg(&io, 0x11 + 2 * 3) == 0xFF000000U);
    TEST_ASSERT(reg(&io, 0x10 + 2 * 24) == 0 && reg(&io, 0x03) == 0);   /* absent */
    /* Only aligned 4-byte IOREGSEL / IOWIN. */
    TEST_ASSERT(vioapic_read(&io, 0x10, 2) == 0 && vioapic_read(&io, 0x20, 4) == 0);
    vioapic_write(&io, 0x00, 1, 0x12);
    TEST_ASSERT(vioapic_read(&io, 0x00, 4) == 0x03U);  /* the last 4-byte select */
}

static void edge_case(void)
{
    struct vioapic io;
    struct vlapic_ipi ipi;

    vioapic_reset(&io);
    TEST_ASSERT(!vioapic_raise(&io, 6, &ipi));         /* masked */
    TEST_ASSERT(set(&io, 0x10 + 2 * 6, 0x0962) == -1); /* lowest priority, logical */
    set(&io, 0x11 + 2 * 6, 0x03000000U);
    TEST_ASSERT(vioapic_raise(&io, 6, &ipi));
    TEST_ASSERT(ipi.vector == 0x62 && ipi.mode == 1 && ipi.logical && ipi.dest == 3);
    TEST_ASSERT(!ipi.level && ipi.shorthand == 0 && !ipi.x2apic);
    TEST_ASSERT(vioapic_raise(&io, 6, &ipi));          /* edge: every rise */
    TEST_ASSERT(reg(&io, 0x10 + 2 * 6) == 0x0962U);    /* no remote IRR */
    TEST_ASSERT(vioapic_eoi(&io, 0x62) == 0);
    TEST_ASSERT(!vioapic_raise(&io, 24, &ipi));
}

static void level_case(void)
{
    struct vioapic io;
    struct vlapic_ipi ipi;

    vioapic_reset(&io);
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0x18063) == -1);   /* masked level */
    TEST_ASSERT(!vioapic_raise(&io, 5, &ipi));
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0x8063) == 5);      /* unmasked: sample */
    TEST_ASSERT(set(&io, 0x11 + 2 * 5, 0) == 5);           /* any write that leaves it so */
    TEST_ASSERT(vioapic_raise(&io, 5, &ipi) && ipi.level && ipi.vector == 0x63);
    TEST_ASSERT(reg(&io, 0x10 + 2 * 5) == 0xC063U);        /* remote IRR */
    TEST_ASSERT(!vioapic_raise(&io, 5, &ipi));             /* until the EOI */
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0xC063) == -1);     /* RIRR is read-only */
    TEST_ASSERT(reg(&io, 0x10 + 2 * 5) == 0xC063U);
    /* Linux's unstick: masked edge clears remote IRR, level again samples. */
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0x10063) == -1 && reg(&io, 0x10 + 2 * 5) == 0x10063U);
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0x8063) == 5);
    TEST_ASSERT(vioapic_raise(&io, 5, &ipi));              /* in service again */
    /* Two level pins on one vector, one on another: EOI by vector. */
    set(&io, 0x10 + 2 * 9, 0x8063);
    set(&io, 0x10 + 2 * 10, 0x8064);
    TEST_ASSERT(vioapic_raise(&io, 9, &ipi) && vioapic_raise(&io, 10, &ipi));
    TEST_ASSERT(vioapic_eoi(&io, 0x64) == 1U << 10);
    TEST_ASSERT(vioapic_eoi(&io, 0x63) == ((1U << 5) | (1U << 9)));
    TEST_ASSERT(vioapic_eoi(&io, 0x63) == 0);
    TEST_ASSERT(reg(&io, 0x10 + 2 * 5) == 0x8063U && vioapic_raise(&io, 5, &ipi));
    /* Masking a pin in service and unmasking it: no sample while remote IRR is set. */
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0x18063) == -1);
    TEST_ASSERT(set(&io, 0x10 + 2 * 5, 0x8063) == -1);
    /* NMI, SMI, INIT, ExtINT: dropped, and no remote IRR to stick. */
    TEST_ASSERT(set(&io, 0x10 + 2 * 7, 0x8402) == 7);
    TEST_ASSERT(!vioapic_raise(&io, 7, &ipi) && reg(&io, 0x10 + 2 * 7) == 0x8402U);
    set(&io, 0x10 + 2 * 7, 0x0700);
    TEST_ASSERT(!vioapic_raise(&io, 7, &ipi));
    /* DM-005/AMD: a PCI line, level and active low, as Linux programs it:
     * a raised line is asserted whatever the polarity. */
    TEST_ASSERT(set(&io, 0x10 + 2 * 16, 0xA065) == 16);
    TEST_ASSERT(vioapic_raise(&io, 16, &ipi) && ipi.level && ipi.vector == 0x65);
    TEST_ASSERT(vioapic_eoi(&io, 0x65) == 1U << 16);
}

static void overlap_case(void)
{
    TEST_ASSERT(vioapic_overlaps(0xFEC00000ULL, 1) && vioapic_overlaps(0xFEC00FFFULL, 1));
    TEST_ASSERT(!vioapic_overlaps(0xFEC01000ULL, 1) && !vioapic_overlaps(0xFEBFF000ULL, 0x1000));
    TEST_ASSERT(vioapic_overlaps(0xFEBFF000ULL, 0x1001) && vioapic_overlaps(0, 0x100000000ULL));
}

int main(void)
{
    regs_case();
    edge_case();
    level_case();
    overlap_case();
    printf("vioapic %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

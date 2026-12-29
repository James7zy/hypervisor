/* SPDX-License-Identifier: BSD-3-Clause */
/* the host I/O APIC driver against a fake register window --
 * the redirection entry's encoding, every pin masked at init, a route
 * unmasked, the mask on arrival and the unmask on the guest's EOI keeping
 * the route, or moving it to the pCPU that ends the interrupt, and the
 * GSI <-> vector mapping. A route is
 * what the IOMMU backend makes of the entry (x86_iommu_rte). */
#include "host_test.h"
#include "../../hypervisor/arch/x86/common/ioapic.h"

int tests_run;
int tests_failed;

/* The backend's hook: VT-d-like when `remap` (format bit 48, the pin as
 * the handle, and bit 11 -- handle bit 15 -- set so the low half shows
 * whose entry it is), AMD-Vi's identity otherwise. */
static bool remap;
static u32 rte_calls;
static u64 rte_last;
/* weak: a driver without it fails its check, not the link */
void x86_ioapic_unmask_to(u32 gsi, u8 apic_id) __attribute__((weak));
u64 x86_iommu_rte(u32 pin, u64 rte)
{
    rte_calls++;
    rte_last = rte;
    return remap ? ((rte & 0x1A0FFULL) | (1ULL << 48) | ((u64)pin << 49) | 0x800U) : rte;
}

/* IOREGSEL at [0], IOWIN at [4]: the fake keeps the last write to each. */
static u32 win[8] __attribute__((aligned(16)));

static void test_none(void)
{
    /* No I/O APIC: nothing routes, every GSI reads masked. */
    x86_ioapic_init(0, 0);
    TEST_ASSERT(x86_ioapic_route(20, 0) == -1);
    TEST_ASSERT(x86_ioapic_masked(20));
    TEST_ASSERT(x86_ioapic_gsi(0x30) == -1);
}

static void test_rte(void)
{
    /* Fixed, physical, level, active low; vector 0x30 + pin. */
    TEST_ASSERT(x86_ioapic_rte(4, 2, false) == (0x34ULL | 0xA000U | (2ULL << 56)));
    TEST_ASSERT(x86_ioapic_rte(20, 0, true) == (0x44ULL | 0xA000U | 0x10000U));
}

static void test_route(void)
{
    win[4] = 0x00170011U;                       /* version: 24 entries */
    x86_ioapic_init((u64)(uintptr_t)win, 0);
    TEST_ASSERT(x86_ioapic_masked(0) && x86_ioapic_masked(23));
    TEST_ASSERT(win[0] == 0x10U + 2U * 23U && (win[4] & 0x10000U) != 0U);   /* last pin, masked */
    TEST_ASSERT(x86_ioapic_route(24, 0) == -1);                             /* past its pins */

    /* Bound: unmasked to the target's LAPIC; low half written last. */
    TEST_ASSERT(x86_ioapic_route(20, 3) == 0 && !x86_ioapic_masked(20));
    TEST_ASSERT(win[0] == 0x10U + 40U && win[4] == 0xA044U);
    /* Arrival masks it; the guest's EOI unmasks it with the same route. */
    x86_ioapic_mask(20, true);
    TEST_ASSERT(x86_ioapic_masked(20) && win[4] == 0x1A044U);
    x86_ioapic_mask(20, false);
    TEST_ASSERT(!x86_ioapic_masked(20) && win[0] == 0x10U + 40U && win[4] == 0xA044U);
    TEST_ASSERT(x86_ioapic_masked(21));                                     /* its neighbour untouched */

    /* VT-d: the route goes through the IOMMU once and the pin holds its
     * entry; a mask or unmask flips bit 16 of it without asking again. */
    remap = true;
    rte_calls = 0U;
    TEST_ASSERT(x86_ioapic_route(20, 3) == 0 && rte_calls == 1U);
    TEST_ASSERT(win[0] == 0x10U + 40U && win[4] == 0xA844U);
    x86_ioapic_mask(20, true);
    TEST_ASSERT(x86_ioapic_masked(20) && win[4] == 0x1A844U);
    x86_ioapic_mask(20, false);
    TEST_ASSERT(!x86_ioapic_masked(20) && win[4] == 0xA844U && rte_calls == 1U);
    remap = false;

    TEST_ASSERT(x86_ioapic_gsi(0x44) == 20 && x86_ioapic_gsi(0x30) == 0);
    TEST_ASSERT(x86_ioapic_gsi(0x48) == -1 && x86_ioapic_gsi(0x2F) == -1 && x86_ioapic_gsi(0xF0) == -1);

    /* A second I/O APIC's numbering: GSIs 24-47 on its pins 0-23. */
    win[4] = 0x00170011U;
    x86_ioapic_init((u64)(uintptr_t)win, 24);
    TEST_ASSERT(x86_ioapic_route(20, 0) == -1 && x86_ioapic_route(44, 0) == 0);
    TEST_ASSERT(x86_ioapic_gsi(0x44) == 44);
}

/* Unmasked for the LAPIC that ends the interrupt: a new target is a new
 * route (VT-d: the destination is in the pin's entry), the same one is not. */
static void test_unmask_to(void)
{
    win[4] = 0x00170011U;
    x86_ioapic_init((u64)(uintptr_t)win, 0);
    TEST_ASSERT(x86_ioapic_unmask_to != NULL);
    if (x86_ioapic_unmask_to == NULL)
        return;
    for (u32 r = 0; r < 2U; r++) {
        remap = r != 0U;
        TEST_ASSERT(x86_ioapic_route(20, 3) == 0);
        rte_calls = 0U;
        x86_ioapic_mask(20, true);
        x86_ioapic_unmask_to(20, 3);
        TEST_ASSERT(rte_calls == 0U && !x86_ioapic_masked(20));
        TEST_ASSERT(win[0] == 0x10U + 40U && win[4] == (remap ? 0xA844U : 0xA044U));
        x86_ioapic_mask(20, true);
        x86_ioapic_unmask_to(20, 7);
        TEST_ASSERT(rte_calls == 1U && rte_last == (0xA044ULL | (7ULL << 56)) && !x86_ioapic_masked(20));
        x86_ioapic_mask(20, true);              /* and it is the new target's from now on */
        x86_ioapic_unmask_to(20, 7);
        TEST_ASSERT(rte_calls == 1U && !x86_ioapic_masked(20));
        TEST_ASSERT(x86_ioapic_route(20, 3) == 0 && rte_calls == 2U);
        x86_ioapic_mask(20, true);              /* a bind moves it back */
        x86_ioapic_unmask_to(20, 7);
        TEST_ASSERT(rte_calls == 3U && rte_last >> 56 == 7U);
    }
    remap = false;
    x86_ioapic_unmask_to(24, 0);                /* past its pins */
    TEST_ASSERT(x86_ioapic_masked(24) && x86_ioapic_masked(21));
}

int main(void)
{
    test_none();
    test_rte();
    test_route();
    test_unmask_to();
    printf("x86_ioapic %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

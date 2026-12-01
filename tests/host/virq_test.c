/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-042/通用 host test: the generic virq core (ADR-0033). The arch hooks are
 * stubs that record every raise -- target vCPU and count -- so a delivery to
 * the wrong vCPU or a duplicate delivery cannot pass on return codes alone.
 */
#include <virq.h>
#include <vm.h>
#include "host_test.h"

int tests_run;
int tests_failed;

struct vm vm[NR_VMS];

/* Arch stubs: route shared lines 32..1019 to vCPU0, like arm64 today. */
static u32 raised_n;
static struct vcpu *raised_v;
static u32 raised_virq;

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    if (virq < 32U || virq > 1019U)
        return NULL;
    return &m->vcpu[0];
}

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)flags;
    raised_n++;
    raised_v = v;
    raised_virq = virq;
}

static void reset(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i };
        virq_init(&vm[i]);
    }
    raised_n = 0;
    raised_v = NULL;
    raised_virq = 0;
}

static void test_ownership(void)
{
    struct vm *m = &vm[1];

    reset();
    /* An unclaimed line takes any source. */
    TEST_ASSERT(virq_pulse(m, 40, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 1 && raised_v == &m->vcpu[0] && raised_virq == 40);

    /* A claimed line refuses every other source, and is not claimed twice. */
    TEST_ASSERT(virq_claim(m, 33, VIRQ_SRC_VUART, false) == 0);
    TEST_ASSERT(virq_claim(m, 33, VIRQ_SRC_DM, false) != 0);
    TEST_ASSERT(virq_pulse(m, 33, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(raised_n == 1);
    TEST_ASSERT(virq_pulse(m, 33, VIRQ_SRC_VUART) == 0);
    TEST_ASSERT(raised_n == 2 && raised_virq == 33);

    /* Per VM: VM0's line 33 is still free. */
    TEST_ASSERT(virq_claim(&vm[0], 33, VIRQ_SRC_DM, false) == 0);
}

static void test_route(void)
{
    struct vm *m = &vm[1];

    reset();
    /* Outside the arch's shared-line range (or the table): nothing raised. */
    TEST_ASSERT(virq_pulse(m, 15, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(virq_pulse(m, VIRQ_MAX, VIRQ_SRC_DM) != 0);
    TEST_ASSERT(virq_claim(m, VIRQ_MAX, VIRQ_SRC_DM, false) != 0);
    /* A line the arch cannot route is not claimable, so a level line can
     * never sit asserted without a delivery. */
    TEST_ASSERT(virq_claim(m, 20, VIRQ_SRC_PTDEV, true) != 0);
    TEST_ASSERT(virq_set_level(m, 20, VIRQ_SRC_PTDEV, true) != 0);
    /* NONE is "unclaimed", not a source. */
    TEST_ASSERT(virq_claim(m, 60, VIRQ_SRC_NONE, false) != 0);
    TEST_ASSERT(virq_claim(m, 60, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(raised_n == 0);
}

static void test_edge(void)
{
    struct vm *m = &vm[1];

    reset();
    TEST_ASSERT(virq_claim(m, 41, VIRQ_SRC_DM, false) == 0);
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(virq_pulse(m, 41, VIRQ_SRC_DM) == 0);
    TEST_ASSERT(raised_n == 2);          /* every edge is delivered */
    virq_eoi(m, 41);
    TEST_ASSERT(raised_n == 2);          /* an edge line never resamples */
    /* Level control on an edge line is a caller error. */
    TEST_ASSERT(virq_set_level(m, 41, VIRQ_SRC_DM, true) != 0);
}

static void test_level(void)
{
    struct vm *m = &vm[1];

    reset();
    TEST_ASSERT(virq_claim(m, 50, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(virq_pulse(m, 50, VIRQ_SRC_PTDEV) != 0);   /* level: no pulse */

    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 1 && raised_virq == 50);
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 1);          /* still high: no second delivery */

    virq_eoi(m, 50);                     /* guest EOI while high: resample */
    TEST_ASSERT(raised_n == 2);

    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_PTDEV, false) == 0);
    virq_eoi(m, 50);                     /* EOI after the line dropped */
    TEST_ASSERT(raised_n == 2);

    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_PTDEV, true) == 0);
    TEST_ASSERT(raised_n == 3);          /* low -> high delivers again */
    TEST_ASSERT(virq_set_level(m, 50, VIRQ_SRC_DM, false) != 0);  /* not its owner */
}

int main(void)
{
    test_ownership();
    test_route();
    test_edge();
    test_level();

    printf("virq %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-012/AMD: x86 port I/O forwarding (vendor-neutral, arch/x86/common) --
 * only a DM-launched VM forwards, only CF8-CFF; a busy slot or a lost state race undoes
 * everything; the width comes back once; an IN merges into RAX by width. */
#include <stdio.h>
#include "host_test.h"
#include <io_req.h>
#include <vcpu_state.h>
#include <vm_config.h>
#include "../../hypervisor/arch/x86/common/pio_fwd.h"

int tests_run;
int tests_failed;

static int upcalls;
void vm_service_upcall(void) { upcalls++; }

static struct vm_config cfg[2] = {
    { .load_order = VM_LOAD_STATIC }, { .load_order = VM_LOAD_POST_LAUNCHED },
};
static struct vm vms[2];

static void test_forward(void)
{
    struct vcpu *s = &vms[0].vcpu[0], *v = &vms[1].vcpu[1];
    struct mmio_access out = { .addr = 0xCF8, .size = 4, .is_write = true, .data = 0x80000008 };
    struct mmio_access in = { .addr = 0xCFE, .size = 2, .is_write = false, .data = 0xDEAD };
    struct acrn_io_request *slot;

    io_req_pages_init(2);
    slot = &io_req_page_get(1)->slot[1];
    for (u32 i = 0; i < 2; i++) {
        vms[i].id = i;
        vms[i].config = &cfg[i];
        for (u32 j = 0; j < VCPUS_PER_VM; j++)
            vms[i].vcpu[j] = (struct vcpu){ .owner = &vms[i], .vcpu_idx = j,
                                            .state = VCPU_RUNNING };
    }

    /* A static VM has no device model: nothing happens. */
    TEST_ASSERT(!x86_pio_forward(s, &out));
    TEST_ASSERT(io_req_state(&io_req_page_get(0)->slot[0]) == ACRN_IOREQ_STATE_FREE);
    TEST_ASSERT(s->state == VCPU_RUNNING && !s->io_wait.active && upcalls == 0);

    /* Only CF8-CFF goes to the DM: the PIT, a straddle or the next port do not. */
    struct mmio_access pit = { .addr = 0x42, .size = 1 }, lo = { .addr = 0xCF6, .size = 4 },
                       hi = { .addr = 0xCFE, .size = 4 }, past = { .addr = 0xD00, .size = 1 };
    TEST_ASSERT(!x86_pio_forward(v, &pit) && !x86_pio_forward(v, &lo) &&
                !x86_pio_forward(v, &hi) && !x86_pio_forward(v, &past));
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_FREE && v->state == VCPU_RUNNING && upcalls == 0);

    /* OUT: published as PORTIO with the value, v blocked, one upcall. */
    TEST_ASSERT(x86_pio_forward(v, &out));
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_PENDING && slot->type == ACRN_IOREQ_TYPE_PORTIO);
    TEST_ASSERT(slot->reqs.pio.direction == ACRN_IOREQ_DIR_WRITE && slot->reqs.pio.address == 0xCF8 &&
                slot->reqs.pio.size == 4 && slot->reqs.pio.value == 0x80000008U);
    TEST_ASSERT(v->state == VCPU_BLOCKED_IO && v->io_wait.active && v->io_wait.is_write);
    TEST_ASSERT(upcalls == 1 && v->stats.mmio == 1);
    /* The width comes back once, then reads as an MMIO wait. */
    TEST_ASSERT(x86_pio_take(v) == 4 && x86_pio_take(v) == 0);

    /* A busy slot: false, v untouched (still blocked from above). */
    v->io_wait.active = false;
    TEST_ASSERT(!x86_pio_forward(v, &in) && x86_pio_take(v) == 0 && !v->io_wait.active);
    io_req_release(slot);

    /* A lost state race (v is not RUNNING): the slot is freed again. */
    TEST_ASSERT(!x86_pio_forward(v, &in));
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_FREE && !v->io_wait.active &&
                x86_pio_take(v) == 0 && upcalls == 1);

    /* IN: no value goes out; the width is kept for the answer. */
    v->state = VCPU_RUNNING;
    TEST_ASSERT(x86_pio_forward(v, &in));
    TEST_ASSERT(slot->reqs.pio.direction == ACRN_IOREQ_DIR_READ && slot->reqs.pio.value == 0 &&
                !v->io_wait.is_write && x86_pio_take(v) == 2);
}

static void test_in_rax(void)
{
    u64 rax = 0x1122334455667788ULL;

    TEST_ASSERT(x86_pio_in_rax(rax, 1, 0xFFFFFFAB) == 0x11223344556677ABULL);
    TEST_ASSERT(x86_pio_in_rax(rax, 2, 0xFFFFABCD) == 0x112233445566ABCDULL);
    TEST_ASSERT(x86_pio_in_rax(rax, 4, 0xFFFFFFFF89ABCDEFULL) == 0x89ABCDEFULL);
}

int main(void)
{
    test_forward();
    test_in_rax();
    printf("x86_pio_fwd %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

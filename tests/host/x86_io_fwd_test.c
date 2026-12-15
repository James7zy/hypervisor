/* SPDX-License-Identifier: BSD-3-Clause */
/* x86 port and MMIO forwarding (vendor-neutral) --
 * only a DM-launched VM forwards, only CF8-CFF and the RTC's 70-71; a
 * busy slot or a lost state race undoes everything; the width comes back
 * once; an IN merges into RAX by width. */
#include <stdio.h>
#include "host_test.h"
#include <io_req.h>
#include <vcpu_state.h>
#include <vm_config.h>
#include "../../hypervisor/arch/x86/common/io_fwd.h"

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

/* MMIO goes out at any GPA, typed MMIO with the full 64-bit
 * value, and resets a stale port width so its answer is not taken for an IN. */
static void test_mmio_fwd(void)
{
    struct vcpu *s = &vms[0].vcpu[1], *v = &vms[1].vcpu[0];
    struct mmio_access st = { .addr = 0xC0001000ULL, .size = 8, .is_write = true,
                              .data = 0x1122334455667788ULL };
    struct mmio_access ld = { .addr = 0xC0001014ULL, .size = 2, .is_write = false, .data = 9 };
    struct acrn_io_request *slot;
    int up;

    io_req_pages_init(2);
    slot = &io_req_page_get(1)->slot[0];
    TEST_ASSERT(x86_io_forwards(v) && !x86_io_forwards(s));
    s->state = VCPU_RUNNING;
    TEST_ASSERT(!x86_mmio_forward(s, &st) && s->state == VCPU_RUNNING);

    /* A port wait a reset dropped: its width must not survive the next publish. */
    v->state = VCPU_RUNNING;
    TEST_ASSERT(x86_pio_forward(v, &(struct mmio_access){ .addr = 0xCFC, .size = 4 }));
    io_req_release(slot);
    v->state = VCPU_RUNNING;
    v->io_wait.active = false;

    up = upcalls;
    TEST_ASSERT(x86_mmio_forward(v, &st));
    TEST_ASSERT(slot->type == ACRN_IOREQ_TYPE_MMIO && slot->reqs.mmio.direction == ACRN_IOREQ_DIR_WRITE &&
                slot->reqs.mmio.address == 0xC0001000ULL && slot->reqs.mmio.size == 8 &&
                slot->reqs.mmio.value == 0x1122334455667788ULL);
    TEST_ASSERT(v->state == VCPU_BLOCKED_IO && v->io_wait.active && v->io_wait.is_write &&
                upcalls == up + 1 && x86_pio_take(v) == 0);

    /* A load carries no value; a busy slot refuses and changes nothing. */
    io_req_release(slot);
    v->state = VCPU_RUNNING;
    TEST_ASSERT(x86_mmio_forward(v, &ld) && slot->reqs.mmio.value == 0 &&
                slot->reqs.mmio.direction == ACRN_IOREQ_DIR_READ && !v->io_wait.is_write);
    v->state = VCPU_RUNNING;
    v->io_wait.active = false;
    TEST_ASSERT(!x86_mmio_forward(v, &ld) && v->state == VCPU_RUNNING && !v->io_wait.active);
}

/* a real-time VM has no device model at run time -- a port or an
 * MMIO access stays here, as a static VM's does. */
static void test_rt(void)
{
    struct vcpu *v = &vms[1].vcpu[0];
    struct mmio_access out = { .addr = 0xCF8, .size = 4, .is_write = true, .data = 0x80000000 };
    int up = upcalls;

    io_req_pages_init(2);
    cfg[1].rt = true;
    v->state = VCPU_RUNNING;
    v->io_wait.active = false;
    TEST_ASSERT(!x86_io_forwards(v) && !x86_pio_forward(v, &out) && !x86_mmio_forward(v, &out));
    TEST_ASSERT(io_req_state(&io_req_page_get(1)->slot[0]) == ACRN_IOREQ_STATE_FREE &&
                v->state == VCPU_RUNNING && !v->io_wait.active && upcalls == up);
    cfg[1].rt = false;
    TEST_ASSERT(x86_io_forwards(v));
}

/* the CMOS RTC's index and data ports go to the DM too, one byte
 * at a time; their neighbours and a static VM's stay here. */
static void test_rtc(void)
{
    struct vcpu *s = &vms[0].vcpu[0], *v = &vms[1].vcpu[0];
    struct mmio_access idx = { .addr = 0x70, .size = 1, .is_write = true, .data = 0x8B },
                       data = { .addr = 0x71, .size = 1 }, below = { .addr = 0x6F, .size = 1 },
                       above = { .addr = 0x72, .size = 1 }, wide = { .addr = 0x71, .size = 2 };
    struct acrn_io_request *slot;

    io_req_pages_init(2);
    slot = &io_req_page_get(1)->slot[0];
    v->state = s->state = VCPU_RUNNING;
    v->io_wait.active = false;
    TEST_ASSERT(!x86_pio_forward(s, &idx) && !x86_pio_forward(v, &below) &&
                !x86_pio_forward(v, &above) && !x86_pio_forward(v, &wide));
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_FREE && v->state == VCPU_RUNNING);
    TEST_ASSERT(x86_pio_forward(v, &idx));
    TEST_ASSERT(slot->type == ACRN_IOREQ_TYPE_PORTIO && slot->reqs.pio.address == 0x70 &&
                slot->reqs.pio.size == 1 && slot->reqs.pio.value == 0x8B && x86_pio_take(v) == 1);
    io_req_release(slot);
    v->state = VCPU_RUNNING;
    v->io_wait.active = false;
    TEST_ASSERT(x86_pio_forward(v, &data));
    TEST_ASSERT(slot->reqs.pio.address == 0x71 && slot->reqs.pio.direction == ACRN_IOREQ_DIR_READ &&
                x86_pio_take(v) == 1);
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
    test_mmio_fwd();
    test_rt();
    test_rtc();
    test_in_rax();
    printf("x86_io_fwd %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

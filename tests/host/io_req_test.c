/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-025a host test: ACRN-compatible io_req page layout and slot state
 * machine. The page is the guest-visible ABI, so offsets are pinned here as
 * well as in the header.
 */
#include <io_req.h>
#include "host_test.h"

int tests_run;
int tests_failed;

static struct io_req_page page;

static void test_abi(void)
{
    TEST_ASSERT(__builtin_offsetof(struct acrn_io_request, type) == 0);
    TEST_ASSERT(__builtin_offsetof(struct acrn_io_request, completion_polling) == 4);
    TEST_ASSERT(__builtin_offsetof(struct acrn_io_request, reqs) == 64);
    TEST_ASSERT(__builtin_offsetof(struct acrn_io_request, reserved1) == 128);
    TEST_ASSERT(__builtin_offsetof(struct acrn_io_request, kernel_handled) == 132);
    TEST_ASSERT(__builtin_offsetof(struct acrn_io_request, processed) == 136);
    TEST_ASSERT(sizeof(struct acrn_mmio_request) == 32);
    TEST_ASSERT(sizeof(struct acrn_io_request) == 256);
    TEST_ASSERT(sizeof(struct io_req_page) == 4096);
    TEST_ASSERT(ACRN_IO_REQUEST_MAX == 16);

    TEST_ASSERT(ACRN_IOREQ_STATE_PENDING == 0);
    TEST_ASSERT(ACRN_IOREQ_STATE_COMPLETE == 1);
    TEST_ASSERT(ACRN_IOREQ_STATE_PROCESSING == 2);
    TEST_ASSERT(ACRN_IOREQ_STATE_FREE == 3);
    TEST_ASSERT(ACRN_IOREQ_TYPE_MMIO == 1);
    TEST_ASSERT(ACRN_IOREQ_TYPE_PORTIO == 0);     /* XL-012: reserved */
    TEST_ASSERT(ACRN_IOREQ_TYPE_PCICFG == 2);
    TEST_ASSERT(ACRN_IOREQ_DIR_READ == 0);
    TEST_ASSERT(ACRN_IOREQ_DIR_WRITE == 1);
}

static void test_init_and_publish(void)
{
    struct acrn_mmio_request req = {
        .direction = ACRN_IOREQ_DIR_WRITE,
        .address = 0x9000034,
        .size = 4,
        .value = 0x12,
    };
    struct acrn_io_request *s;

    io_req_page_init(&page);
    for (u32 i = 0; i < ACRN_IO_REQUEST_MAX; i++)
        TEST_ASSERT(io_req_state(&page.slot[i]) == ACRN_IOREQ_STATE_FREE);

    s = io_req_publish(&page, 0, &req, 1);
    TEST_ASSERT(s != NULL);
    if (!s)
        return;
    TEST_ASSERT(s == &page.slot[0]);
    TEST_ASSERT(io_req_state(s) == ACRN_IOREQ_STATE_PENDING);
    TEST_ASSERT(s->type == ACRN_IOREQ_TYPE_MMIO);
    TEST_ASSERT(s->completion_polling == 1);
    TEST_ASSERT(s->reqs.mmio.direction == ACRN_IOREQ_DIR_WRITE);
    TEST_ASSERT(s->reqs.mmio.address == 0x9000034);
    TEST_ASSERT(s->reqs.mmio.size == 4);
    TEST_ASSERT(s->reqs.mmio.value == 0x12);

    /* An outstanding request is never overwritten; indexes are 16-wide. */
    TEST_ASSERT(io_req_publish(&page, 0, &req, 0) == NULL);
    TEST_ASSERT(io_req_publish(&page, ACRN_IO_REQUEST_MAX, &req, 0) == NULL);
    TEST_ASSERT(io_req_publish(&page, 0xffffffffU, &req, 0) == NULL);
    TEST_ASSERT(io_req_state(&page.slot[0]) == ACRN_IOREQ_STATE_PENDING);
}

static void test_completion_and_reuse(void)
{
    struct acrn_mmio_request req = {
        .direction = ACRN_IOREQ_DIR_READ,
        .address = 0x9000034,
        .size = 4,
    };
    struct acrn_io_request *s;

    io_req_page_init(&page);
    s = io_req_publish(&page, 1, &req, 0);
    TEST_ASSERT(s != NULL);
    if (!s)
        return;

    /* Simulate the Service VM handler: PENDING -> PROCESSING -> COMPLETE. */
    __atomic_store_n(&s->processed, ACRN_IOREQ_STATE_PROCESSING, __ATOMIC_RELEASE);
    TEST_ASSERT(io_req_state(s) == ACRN_IOREQ_STATE_PROCESSING);
    s->reqs.mmio.value = 0xabcdef;
    s->kernel_handled = 1;
    __atomic_store_n(&s->processed, ACRN_IOREQ_STATE_COMPLETE, __ATOMIC_RELEASE);

    TEST_ASSERT(io_req_state(s) == ACRN_IOREQ_STATE_COMPLETE);
    TEST_ASSERT(io_req_value(s) == 0xabcdef);
    TEST_ASSERT(io_req_kernel_handled(s));

    io_req_release(s);
    TEST_ASSERT(io_req_state(s) == ACRN_IOREQ_STATE_FREE);

    /* The released slot can be reused. */
    req.address = 0x9000038;
    s = io_req_publish(&page, 1, &req, 0);
    TEST_ASSERT(s == &page.slot[1]);
    TEST_ASSERT(io_req_state(s) == ACRN_IOREQ_STATE_PENDING);
    TEST_ASSERT(s->reqs.mmio.address == 0x9000038);
    io_req_release(s);
}

static void test_all_slots(void)
{
    struct acrn_mmio_request req = {
        .direction = ACRN_IOREQ_DIR_WRITE,
        .size = 4,
        .value = 0,
    };

    io_req_page_init(&page);
    for (u32 i = 0; i < ACRN_IO_REQUEST_MAX; i++) {
        struct acrn_io_request *s;

        req.address = 0x1000 + i * 4;
        s = io_req_publish(&page, i, &req, 0);
        TEST_ASSERT(s == &page.slot[i]);
        if (!s)
            return;
    }
    for (u32 i = 0; i < ACRN_IO_REQUEST_MAX; i++) {
        TEST_ASSERT(io_req_state(&page.slot[i]) == ACRN_IOREQ_STATE_PENDING);
        TEST_ASSERT(page.slot[i].reqs.mmio.address == 0x1000 + i * 4);
        io_req_release(&page.slot[i]);
        TEST_ASSERT(io_req_state(&page.slot[i]) == ACRN_IOREQ_STATE_FREE);
    }
}

static void test_page_registry(void)
{
    struct io_req_page *p0, *p1;

    TEST_ASSERT(IO_REQ_MAX_PAGES >= 2U);
    TEST_ASSERT(IO_REQ_PAGE_SIZE == 4096ULL);

    io_req_pages_init(2);
    p0 = io_req_page_get(0);
    p1 = io_req_page_get(1);
    TEST_ASSERT(p0 != NULL);
    TEST_ASSERT(p1 != NULL);
    TEST_ASSERT(p0 != p1);
    if (p0 == NULL || p1 == NULL)
        return;

    for (u32 i = 0; i < ACRN_IO_REQUEST_MAX; i++) {
        TEST_ASSERT(io_req_state(&p0->slot[i]) == ACRN_IOREQ_STATE_FREE);
        TEST_ASSERT(io_req_state(&p1->slot[i]) == ACRN_IOREQ_STATE_FREE);
    }

    /* Only the initialized count is registered. */
    TEST_ASSERT(io_req_page_get(2) == NULL);
    TEST_ASSERT(io_req_page_get(IO_REQ_MAX_PAGES) == NULL);
}

/* DM-012/AMD: a port I/O request -- type PORTIO, the port and width where
 * the DM reads an MMIO request's address and size, the upper half of the
 * 64-bit value word zero (a dirty slot must not leak into it). */
static void test_pio(void)
{
    struct acrn_pio_request req = {
        .direction = ACRN_IOREQ_DIR_READ, .address = 0xCFC, .size = 2, .value = 0,
    };
    struct acrn_io_request *s;

    io_req_page_init(&page);
    page.slot[1].reqs.data[3] = ~0ULL;
    s = io_req_publish_pio(&page, 1, &req);
    TEST_ASSERT(s == &page.slot[1] && io_req_state(s) == ACRN_IOREQ_STATE_PENDING);
    TEST_ASSERT(s->type == ACRN_IOREQ_TYPE_PORTIO && s->completion_polling == 0);
    TEST_ASSERT(s->reqs.mmio.direction == ACRN_IOREQ_DIR_READ && s->reqs.mmio.address == 0xCFC &&
                s->reqs.mmio.size == 2 && s->reqs.mmio.value == 0);
    TEST_ASSERT(io_req_publish_pio(&page, 1, &req) == NULL);          /* outstanding */
    TEST_ASSERT(io_req_publish_pio(&page, ACRN_IO_REQUEST_MAX, &req) == NULL);
    TEST_ASSERT(io_req_publish_pio(&page, 2, NULL) == NULL);
    TEST_ASSERT(io_req_publish_pio(NULL, 2, &req) == NULL);
    /* The MMIO publisher still says MMIO after a port request used a slot. */
    io_req_release(s);
    struct acrn_mmio_request m = { .direction = ACRN_IOREQ_DIR_WRITE, .address = 0x1000, .size = 4, .value = 7 };
    s = io_req_publish(&page, 1, &m, 0);
    TEST_ASSERT(s != NULL && s->type == ACRN_IOREQ_TYPE_MMIO && s->reqs.mmio.value == 7);
}

int main(void)
{
    test_pio();
    test_abi();
    test_init_and_publish();
    test_completion_and_reuse();
    test_all_slots();
    test_page_registry();

    printf("io_req %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

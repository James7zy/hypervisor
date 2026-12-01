/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-010: the device model's MMIO range table (ACRN mem.c interface). */
#include <errno.h>
#include <string.h>
#include "host_test.h"
#include "mem.h"

int tests_run;
int tests_failed;

struct call {
    int n, vcpu, dir, size;
    uint64_t addr, val;
    void *arg1;
    long arg2;
};

static struct call last;
static int handler_rc;

static int handler(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                   int size, uint64_t *val, void *arg1, long arg2)
{
    (void)ctx;
    last = (struct call){ last.n + 1, vcpu, dir, size, addr, *val, arg1, arg2 };
    if (dir == MEM_F_READ)
        *val = 0x1122334455667788ULL;
    return handler_rc;
}

static struct hv_hsm_io_req req(unsigned int slot, unsigned int dir,
                                unsigned long long addr, unsigned long long size)
{
    return (struct hv_hsm_io_req){ .slot = slot, .dir = dir, .addr = addr,
                                   .size = size, .value = 0xAB };
}

int main(void)
{
    static int cookie;
    struct mem_range a = { .name = "a", .handler = handler, .arg1 = &cookie, .arg2 = 7, .base = 0x1000, .size = 0x100 };
    struct mem_range b = { .name = "b", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x2000, .size = 0x10 };
    struct hv_hsm_io_req r;

    /* Registration: empty, wrapping and overlapping ranges are refused. */
    TEST_ASSERT(register_mem(&a) == 0);
    TEST_ASSERT(register_mem(&b) == 0);
    TEST_ASSERT(register_mem(&(struct mem_range){ .name = "z", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x3000, .size = 0 }) == -EINVAL);
    TEST_ASSERT(register_mem(&(struct mem_range){ .name = "w", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = ~0ULL - 7, .size = 0x10 }) == -EINVAL);
    TEST_ASSERT(register_mem(&(struct mem_range){ .name = "n", .handler = NULL, .arg1 = NULL, .arg2 = 0, .base = 0x4000, .size = 0x10 }) == -EINVAL);
    TEST_ASSERT(register_mem(&(struct mem_range){ .name = "o1", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x10FF, .size = 0x10 }) == -EEXIST);
    TEST_ASSERT(register_mem(&(struct mem_range){ .name = "o2", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x0F00, .size = 0x101 }) == -EEXIST);
    TEST_ASSERT(register_mem(&(struct mem_range){ .name = "o3", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x0F00, .size = 0x1000 }) == -EEXIST);
    /* Adjacent on both sides is fine. */
    struct mem_range lo = { .name = "lo", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x0F00, .size = 0x100 };
    struct mem_range hi = { .name = "hi", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x1100, .size = 0x100 };
    TEST_ASSERT(register_mem(&lo) == 0);
    TEST_ASSERT(register_mem(&hi) == 0);

    /* A read inside a range reaches its handler with the request's slot as
     * the vCPU and the range's arguments; the value comes back. */
    r = req(1, HV_HSM_IO_DIR_READ, 0x10F8, 8);
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    TEST_ASSERT(last.n == 1 && last.vcpu == 1 && last.dir == MEM_F_READ);
    TEST_ASSERT(last.addr == 0x10F8 && last.size == 8);
    TEST_ASSERT(last.arg1 == &cookie && last.arg2 == 7);
    TEST_ASSERT(r.value == 0x1122334455667788ULL);

    /* A write passes its value in. */
    r = req(0, HV_HSM_IO_DIR_WRITE, 0x2000, 4);
    r.value = 0xDEADBEEF;
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    TEST_ASSERT(last.n == 2 && last.dir == MEM_F_WRITE && last.val == 0xDEADBEEF);

    /* The whole access must lie in one range: straddling the end of a
     * range, or no range at all, is -ESRCH and calls nobody. */
    r = req(0, HV_HSM_IO_DIR_READ, 0x200C, 8);
    TEST_ASSERT(emulate_mem(NULL, &r) == -ESRCH);
    r = req(0, HV_HSM_IO_DIR_READ, 0x5000, 4);
    TEST_ASSERT(emulate_mem(NULL, &r) == -ESRCH);
    r = req(0, HV_HSM_IO_DIR_READ, ~0ULL - 1, 4);    /* wraps */
    TEST_ASSERT(emulate_mem(NULL, &r) == -ESRCH);
    TEST_ASSERT(last.n == 2);

    /* A handler's failure is passed up, and a failed read leaves the value
     * as it was (the handler did write it). */
    handler_rc = -EIO;
    r = req(0, HV_HSM_IO_DIR_READ, 0x1000, 4);
    TEST_ASSERT(emulate_mem(NULL, &r) == -EIO);
    TEST_ASSERT(r.value == 0xAB);
    handler_rc = 0;

    /* A range may end at the very top of the address space. */
    struct mem_range top = { .name = "top", .flags = MEM_F_RW, .handler = handler,
                             .base = ~0ULL - 0xF, .size = 0x10 };
    TEST_ASSERT(register_mem(&top) == 0);
    r = req(0, HV_HSM_IO_DIR_READ, ~0ULL, 1);
    TEST_ASSERT(emulate_mem(NULL, &r) == 0 && last.addr == ~0ULL);
    TEST_ASSERT(unregister_mem(&top) == 0);

    /* Unregister needs the exact range; afterwards its addresses miss. */
    TEST_ASSERT(unregister_mem(&(struct mem_range){ .name = "x", .handler = handler, .arg1 = NULL, .arg2 = 0, .base = 0x1000, .size = 0x10 }) == -ENOENT);
    TEST_ASSERT(unregister_mem(&a) == 0);
    TEST_ASSERT(unregister_mem(&a) == -ENOENT);
    r = req(0, HV_HSM_IO_DIR_READ, 0x1000, 4);
    TEST_ASSERT(emulate_mem(NULL, &r) == -ESRCH);
    TEST_ASSERT(register_mem(&a) == 0);               /* slot reusable */

    /* The table is finite: filling it answers -ENOSPC, not corruption. */
    int added = 0, rc = 0;
    static struct mem_range many[64];
    for (int i = 0; i < 64 && rc == 0; i++) {
        many[i] = (struct mem_range){ .name = "m", .handler = handler,
                                      .base = 0x100000ULL + (uint64_t)i * 0x10,
                                      .size = 0x10 };
        rc = register_mem(&many[i]);
        added += rc == 0;
    }
    TEST_ASSERT(rc == -ENOSPC && added == MEM_RANGES_MAX - 4);
    r = req(0, HV_HSM_IO_DIR_READ, 0x2000, 4);
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);          /* older entries intact */

    printf("mem %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

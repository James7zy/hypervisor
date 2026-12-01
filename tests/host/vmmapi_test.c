/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-017: paddr_guest2host bounds. Guest-controlled (gpa, len) pairs from
 * virtqueues must never resolve outside the mapped guest RAM. */
#include <stdint.h>
#include "host_test.h"
#include "vmmapi.h"

int tests_run;
int tests_failed;

static uint8_t ram[0x4000];

int main(void)
{
    struct vmctx ctx = { .fd = -1, .vmid = 1 };

    /* Nothing mapped: every lookup fails. */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40000000ULL, 4) == NULL);

    ctx.ram = ram;
    ctx.ram_gpa = 0x40000000ULL;
    ctx.ram_size = sizeof(ram);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40000000ULL, 4) == ram);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40001000ULL, 0x3000) == ram + 0x1000);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40003FFFULL, 1) == ram + 0x3FFF);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40003FFFULL, 2) == NULL);    /* past end */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x3FFFFFFFULL, 2) == NULL);    /* before */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40004000ULL, 0) == NULL);    /* at end */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40000000ULL, SIZE_MAX) == NULL);
    TEST_ASSERT(paddr_guest2host(&ctx, UINT64_MAX - 1, 4) == NULL);   /* wraps */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40001000ULL, (size_t)-0x1000) == NULL);

    printf("vmmapi %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-017: paddr_guest2host bounds. Guest-controlled (gpa, len) pairs from
 * virtqueues must never resolve outside the mapped guest RAM. */
#include <stdint.h>
#include "host_test.h"
#include "vmmapi.h"
#include "launch.h"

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

    /* ADR-0038: the launched VM's stub, checked word for word against what
     * the GNU assembler emits for the same instructions. */
    {
        uint32_t w[LAUNCH_STUB_WORDS];
        size_t n = launch_stub(w, 0x47FFFFF8ULL, 0x4B4F4D454D2D4D44ULL);

        TEST_ASSERT(n == 9);
        TEST_ASSERT(w[0] == 0xD29FFF01U);   /* movz x1, #0xfff8 */
        TEST_ASSERT(w[1] == 0xF2A8FFE1U);   /* movk x1, #0x47ff, lsl #16 */
        TEST_ASSERT(w[2] == 0xD289A880U);   /* movz x0, #0x4d44 */
        TEST_ASSERT(w[3] == 0xF2A9A5A0U);   /* movk x0, #0x4d2d, lsl #16 */
        TEST_ASSERT(w[4] == 0xF2C9A8A0U);   /* movk x0, #0x4d45, lsl #32 */
        TEST_ASSERT(w[5] == 0xF2E969E0U);   /* movk x0, #0x4b4f, lsl #48 */
        TEST_ASSERT(w[6] == 0xF9000020U && w[7] == 0xD5033F9FU && w[8] == 0x14000000U);
        /* Zero halfwords take no movk: an address of 0x40000000 is two words. */
        TEST_ASSERT(launch_stub(w, 0x40000000ULL, 1) == 2 + 1 + 3);
    }

    printf("vmmapi %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

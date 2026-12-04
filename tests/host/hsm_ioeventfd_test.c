/* SPDX-License-Identifier: BSD-3-Clause */
/* HSM-010: the HSM's ioeventfd rules (guest/hsm/hsm_ioeventfd.h) -- which
 * registrations are valid, which collide, which guest writes match. */
#include <errno.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include "host_test.h"
#include "hsm_uapi.h"
#include "hsm_ioeventfd.h"

int tests_run;
int tests_failed;

static int check(unsigned int flags, unsigned int len, unsigned long long addr,
                 unsigned long long data)
{
    const struct hv_hsm_ioeventfd a = { .flags = flags, .len = len, .addr = addr,
                                        .data = data };

    return hsm_ioeventfd_check(&a);
}

int main(void)
{
    const unsigned int DM = HV_HSM_IOEVENTFD_FLAG_DATAMATCH;
    const unsigned int DE = HV_HSM_IOEVENTFD_FLAG_DEASSIGN;

    /* Lengths 1/2/4/8 only, the address aligned to the length. */
    TEST_ASSERT(check(0, 1, 0x0b000051ULL, 0) == 0);
    TEST_ASSERT(check(0, 2, 0x0b000052ULL, 0) == 0);
    TEST_ASSERT(check(0, 4, 0x0b000050ULL, 0) == 0);
    TEST_ASSERT(check(0, 8, 0x0b000058ULL, 0) == 0);
    TEST_ASSERT(check(0, 0, 0x0b000050ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0, 3, 0x0b000050ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0, 16, 0x0b000050ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0, 2, 0x0b000051ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0, 4, 0x0b000052ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0, 8, 0x0b000054ULL, 0) == -EINVAL);
    /* Aligned, the top of the address space does not wrap. */
    TEST_ASSERT(check(0, 8, ~7ULL, 0) == 0);
    TEST_ASSERT(check(0, 8, ~0ULL, 0) == -EINVAL);
    /* Flags: DATAMATCH and DEASSIGN; ACRN's port I/O (1) and the rest not. */
    TEST_ASSERT(check(DM | DE, 4, 0x50ULL, 0) == 0);
    TEST_ASSERT(check(0x1U, 4, 0x50ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0x8U, 4, 0x50ULL, 0) == -EINVAL);
    TEST_ASSERT(check(0x80000000U, 4, 0x50ULL, 0) == -EINVAL);
    /* Matched data fits the length; without DATAMATCH it is ignored. */
    TEST_ASSERT(check(DM, 1, 0x50ULL, 0xFFULL) == 0);
    TEST_ASSERT(check(DM, 1, 0x50ULL, 0x100ULL) == -EINVAL);
    TEST_ASSERT(check(DM, 2, 0x50ULL, 0xFFFFULL) == 0);
    TEST_ASSERT(check(DM, 2, 0x50ULL, 0x10000ULL) == -EINVAL);
    TEST_ASSERT(check(DM, 4, 0x50ULL, 0xFFFFFFFFULL) == 0);
    TEST_ASSERT(check(DM, 4, 0x50ULL, 1ULL << 32) == -EINVAL);
    TEST_ASSERT(check(DM, 8, 0x50ULL, ~0ULL) == 0);
    TEST_ASSERT(check(0, 1, 0x50ULL, ~0ULL) == 0);

    /* Collisions: one address, unless both match data and it differs. */
    const struct hsm_iofd_key q0 = { .addr = 0x50, .data = 0, .len = 4, .datamatch = true };
    const struct hsm_iofd_key q1 = { .addr = 0x50, .data = 1, .len = 4, .datamatch = true };
    const struct hsm_iofd_key any = { .addr = 0x50, .len = 4 };
    const struct hsm_iofd_key other = { .addr = 0x54, .data = 0, .len = 4, .datamatch = true };
    const struct hsm_iofd_key q0w = { .addr = 0x50, .data = 0, .len = 8, .datamatch = true };

    TEST_ASSERT(hsm_ioeventfd_conflict(&q0, &q0));
    TEST_ASSERT(!hsm_ioeventfd_conflict(&q0, &q1) && !hsm_ioeventfd_conflict(&q1, &q0));
    TEST_ASSERT(hsm_ioeventfd_conflict(&q0, &any) && hsm_ioeventfd_conflict(&any, &q1));
    TEST_ASSERT(hsm_ioeventfd_conflict(&any, &any));
    TEST_ASSERT(!hsm_ioeventfd_conflict(&q0, &other) && !hsm_ioeventfd_conflict(&any, &other));
    TEST_ASSERT(hsm_ioeventfd_conflict(&q0, &q0w));     /* the length does not part them */

    /* Matching: that address, at most the length, the data if matched. */
    TEST_ASSERT(hsm_ioeventfd_match(&q0, 0x50, 4, 0));
    TEST_ASSERT(hsm_ioeventfd_match(&q0, 0x50, 2, 0) && hsm_ioeventfd_match(&q0, 0x50, 1, 0));
    TEST_ASSERT(!hsm_ioeventfd_match(&q0, 0x50, 8, 0));
    TEST_ASSERT(!hsm_ioeventfd_match(&q0, 0x50, 4, 1));
    TEST_ASSERT(!hsm_ioeventfd_match(&q0, 0x54, 4, 0) && !hsm_ioeventfd_match(&q0, 0x4c, 4, 0));
    TEST_ASSERT(!hsm_ioeventfd_match(&q0, 0x52, 2, 0));  /* inside, not at the address */
    TEST_ASSERT(hsm_ioeventfd_match(&q1, 0x50, 4, 1) && !hsm_ioeventfd_match(&q1, 0x50, 4, 0));
    TEST_ASSERT(hsm_ioeventfd_match(&any, 0x50, 4, 0) && hsm_ioeventfd_match(&any, 0x50, 4, 7));
    TEST_ASSERT(!hsm_ioeventfd_match(&any, 0x50, 8, 7));

    printf("hsm_ioeventfd %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

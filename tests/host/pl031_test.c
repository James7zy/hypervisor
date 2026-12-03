/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-015/ARM: the PL031 register model at fixed host times, then the
 * device through the DM's MMIO range table as forwarded accesses arrive. */
#include <errno.h>
#include <time.h>
#include "host_test.h"
#include "mem.h"
#include "pl031.h"

int tests_run;
int tests_failed;

#define IPA 0x09010000ULL

static void test_registers(void)
{
    static const uint32_t id[8] = { 0x31, 0x10, 0x14, 0x00, 0x0D, 0xF0, 0x05, 0xB1 };
    struct pl031 s = { .ipa = IPA };

    for (unsigned int i = 0; i < 8; i++)
        TEST_ASSERT(pl031_read(&s, 0xFE0 + 4 * i, 7) == id[i]);
    /* Out of reset the counter is the host clock. */
    TEST_ASSERT(pl031_read(&s, 0x000, 1000) == 1000);
    TEST_ASSERT(pl031_read(&s, 0x00C, 1000) == 1);              /* RTCCR: running */
    /* RTCLR loads the counter, which then follows the host clock. */
    pl031_write(&s, 0x008, 5000, 1000);
    TEST_ASSERT(pl031_read(&s, 0x000, 1003) == 5003);
    TEST_ASSERT(pl031_read(&s, 0x008, 1003) == 5000);
    /* Loading below the host clock wraps the offset, not the counter. */
    pl031_write(&s, 0x008, 10, 1000);
    TEST_ASSERT(pl031_read(&s, 0x000, 1001) == 11);
    /* Read-only: RTCDR, RTCRIS, RTCMIS; RTCCR cannot be stopped. */
    pl031_write(&s, 0x000, 0, 2000);
    pl031_write(&s, 0x00C, 0, 2000);
    pl031_write(&s, 0x014, 1, 2000);
    pl031_write(&s, 0x018, 1, 2000);
    TEST_ASSERT(pl031_read(&s, 0x000, 2000) == 1010);
    TEST_ASSERT(pl031_read(&s, 0x00C, 2000) == 1);
    /* RTCMR and RTCIMSC (bit 0) hold what is written; no alarm: RIS and
     * MIS stay 0 even at the match time with the interrupt unmasked. */
    pl031_write(&s, 0x004, 1015, 2000);
    pl031_write(&s, 0x010, 0xFFFFFFFFU, 2000);
    TEST_ASSERT(pl031_read(&s, 0x004, 2005) == 1015);
    TEST_ASSERT(pl031_read(&s, 0x010, 2005) == 1);
    TEST_ASSERT(pl031_read(&s, 0x014, 2005) == 0 && pl031_read(&s, 0x018, 2005) == 0);
    pl031_write(&s, 0x01C, 1, 2005);                            /* RTCICR */
    TEST_ASSERT(pl031_read(&s, 0x01C, 2005) == 0);              /* write-only */
    /* Reserved offsets read 0, and writing them changes nothing. */
    pl031_write(&s, 0x020, 123, 2005);
    pl031_write(&s, 0xFDC, 123, 2005);
    TEST_ASSERT(pl031_read(&s, 0x020, 2005) == 0 && pl031_read(&s, 0xFDC, 2005) == 0);
    TEST_ASSERT(pl031_read(&s, 0x000, 2005) == 1015 && pl031_read(&s, 0x004, 2005) == 1015);
}

static int access(int dir, uint64_t addr, uint64_t size, uint64_t *val)
{
    struct hv_hsm_io_req r = { .type = HV_HSM_IO_TYPE_MMIO, .addr = addr, .size = size,
                               .dir = dir == MEM_F_READ ? HV_HSM_IO_DIR_READ
                                                        : HV_HSM_IO_DIR_WRITE,
                               .value = *val };
    int rc = emulate_mem(NULL, &r);

    *val = r.value;
    return rc;
}

static void test_window(void)
{
    uint64_t v = 0, before;

    TEST_ASSERT(pl031_init(IPA) == 0);
    TEST_ASSERT(pl031_init(IPA) == -EEXIST);
    /* RTCDR is the host's wallclock. */
    before = (uint32_t)time(NULL);
    TEST_ASSERT(access(MEM_F_READ, IPA, 4, &v) == 0);
    TEST_ASSERT(v >= before && v <= (uint32_t)time(NULL));
    /* Load a day ahead: RTCDR follows, RTCLR keeps the value. */
    v = (uint32_t)time(NULL) + 86400U;
    before = v;
    TEST_ASSERT(access(MEM_F_WRITE, IPA + 8, 4, &v) == 0);
    TEST_ASSERT(access(MEM_F_READ, IPA + 8, 4, &v) == 0 && v == before);
    TEST_ASSERT(access(MEM_F_READ, IPA, 4, &v) == 0 && v >= before && v <= before + 1);
    /* Not 32-bit or not aligned: reads 0, writes nothing -- handled. */
    v = 0xAA;
    TEST_ASSERT(access(MEM_F_READ, IPA, 1, &v) == 0 && v == 0);
    v = 0xAA;
    TEST_ASSERT(access(MEM_F_READ, IPA + 2, 4, &v) == 0 && v == 0);
    v = 0xAA;
    TEST_ASSERT(access(MEM_F_READ, IPA + 0xFE2, 4, &v) == 0 && v == 0);   /* not PeriphID0 */
    v = 0xAA;
    TEST_ASSERT(access(MEM_F_READ, IPA + 0xFE0, 8, &v) == 0 && v == 0);
    v = 1;
    TEST_ASSERT(access(MEM_F_WRITE, IPA + 8, 2, &v) == 0);
    TEST_ASSERT(access(MEM_F_WRITE, IPA + 9, 4, &v) == 0);
    TEST_ASSERT(access(MEM_F_READ, IPA + 8, 4, &v) == 0 && v == before);
    /* The last ID word is the window's last register; past it is not ours. */
    TEST_ASSERT(access(MEM_F_READ, IPA + 0xFFC, 4, &v) == 0 && v == 0xB1);
    TEST_ASSERT(access(MEM_F_READ, IPA + 0x1000, 4, &v) == -ESRCH);
}

int main(void)
{
    test_registers();
    test_window();
    printf("pl031 %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-017: paddr_guest2host bounds. Guest-controlled (gpa, len) pairs from
 * virtqueues must never resolve outside the mapped guest RAM. */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "host_test.h"
#include "vmmapi.h"
#include "launch.h"
#include "guest_layout.h"

int tests_run;
int tests_failed;

static uint8_t ram[0x4000];

/* DM-012/AMD: the HSM, faked at the ioctl call -- what was asked for and
 * how many bytes the request had (a 1.2 HSM writes only 32). */
static unsigned long last_cmd;

int ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;
    struct hv_hsm_io_req *r;

    (void)fd;
    va_start(ap, cmd);
    r = va_arg(ap, struct hv_hsm_io_req *);
    va_end(ap);
    last_cmd = cmd;
    if (cmd == HV_HSM_IOCTL_IO_REQ_WAIT_V10 || cmd == HV_HSM_IOCTL_IO_REQ_WAIT)
        memset(r, 0, _IOC_SIZE(cmd));           /* a 32-byte one leaves type alone */
    return 0;
}

/* ADR-0035 rule 1: a 1.3 DM on a 1.2 HSM uses the 32-byte calls and sees
 * MMIO requests; on a 1.3 HSM the 40-byte ones, type as the HSM wrote it. */
static void test_abi_fallback(void)
{
    struct vmctx ctx = { .fd = 3, .abi_minor = 2 };
    struct hv_hsm_io_req r;

    memset(&r, 0xA5, sizeof(r));
    TEST_ASSERT(vm_wait_ioreq(&ctx, &r) == 0 && last_cmd == HV_HSM_IOCTL_IO_REQ_WAIT_V10);
    TEST_ASSERT(r.type == HV_HSM_IO_TYPE_MMIO && r.reserved == 0 && r.addr == 0);
    TEST_ASSERT(vm_notify_request_done(&ctx, &r) == 0 &&
                last_cmd == HV_HSM_IOCTL_IO_REQ_COMPLETE_V10);
    ctx.abi_minor = 3;
    memset(&r, 0xA5, sizeof(r));
    TEST_ASSERT(vm_wait_ioreq(&ctx, &r) == 0 && last_cmd == HV_HSM_IOCTL_IO_REQ_WAIT);
    TEST_ASSERT(r.type == HV_HSM_IO_TYPE_PORTIO);
    TEST_ASSERT(vm_notify_request_done(&ctx, &r) == 0 &&
                last_cmd == HV_HSM_IOCTL_IO_REQ_COMPLETE);
    TEST_ASSERT(_IOC_SIZE(HV_HSM_IOCTL_IO_REQ_WAIT_V10) == 32 &&
                _IOC_NR(HV_HSM_IOCTL_IO_REQ_WAIT_V10) == _IOC_NR(HV_HSM_IOCTL_IO_REQ_WAIT));
}

int main(void)
{
    test_abi_fallback();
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
        size_t n = launch_stub(w, 0x47FFFFF0ULL, 0x4B4F4D454D2D4D44ULL);
        static const uint32_t as[] = {
            0xD2800684U,    /* movz x4, #0x34 */
            0xF2A12004U,    /* movk x4, #0x900, lsl #16 */
            0xB8404483U,    /* ldr  w3, [x4], #4 */
            0xB9400002U,    /* ldr  w2, [x0] */
            0xD29FFE01U,    /* movz x1, #0xfff0 */
            0xF2A8FFE1U,    /* movk x1, #0x47ff, lsl #16 */
            0xD289A880U,    /* movz x0, #0x4d44 */
            0xF2A9A5A0U,    /* movk x0, #0x4d2d, lsl #16 */
            0xF2C9A8A0U,    /* movk x0, #0x4d45, lsl #32 */
            0xF2E969E0U,    /* movk x0, #0x4b4f, lsl #48 */
            0xB9000022U,    /* str  w2, [x1] */
            0xD5033F9FU,    /* dsb  sy */
            0xF9000420U,    /* str  x0, [x1, #8] */
            0xD5033F9FU,    /* dsb  sy */
            0x14000000U,    /* b    . */
        };

        TEST_ASSERT(n == sizeof(as) / sizeof(as[0]));
        for (size_t i = 0; i < n; i++)
            TEST_ASSERT(w[i] == as[i]);
        /* Zero halfwords take no movk: an address of 0x40000000 is two words. */
        TEST_ASSERT(launch_stub(w, 0x40000000ULL, 1) == 4 + 2 + 1 + 5);
    }

    /* DM-002/ARM: the Image header (booting.rst) against this layout. */
    {
        uint8_t h[IMAGE_HDR_SIZE] = { 0 };
        uint64_t span = 0, v;
        const uint64_t room = GUEST_DTB_IPA - GUEST_KERNEL_IPA;

        memcpy(h + 56, "ARM\x64", 4);
        v = 0x510000;
        memcpy(h + 16, &v, 8);                          /* image_size */
        v = 0xA;
        memcpy(h + 24, &v, 8);                          /* LE, 4K, anywhere */
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == 0 && span == 0x510000);
        TEST_ASSERT(image_check(h, 0x600000, &span) == 0 && span == 0x600000);
        TEST_ASSERT(image_check(h, IMAGE_HDR_SIZE - 1, &span) == -EINVAL);
        v = room;                                       /* just fits */
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == 0);
        v = room + 1;                                   /* bss reaches the DTB */
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EFBIG);
        v = 0x510000;
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, room + 1, &span) == -EFBIG);     /* file too */
        v = 0;                                          /* pre-3.17 */
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
        v = 0x510000;
        memcpy(h + 16, &v, 8);
        v = 0x80000;                                    /* entry is fixed */
        memcpy(h + 8, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
        v = 0;
        memcpy(h + 8, &v, 8);
        v = 0xB;                                        /* big-endian */
        memcpy(h + 24, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
        v = 0xA;
        memcpy(h + 24, &v, 8);
        h[59] = 0x65;                                   /* not "ARM\x64" */
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
    }

    printf("vmmapi %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

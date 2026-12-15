/* SPDX-License-Identifier: BSD-3-Clause */
/* paddr_guest2host bounds. Guest-controlled (gpa, len) pairs from
 * virtqueues must never resolve outside the mapped guest RAM. */
#define _GNU_SOURCE                     /* memfd_create */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "host_test.h"
#include "vmmapi.h"
#include "launch.h"
#include "guest_layout.h"

int tests_run;
int tests_failed;

static uint8_t ram[0x4000];

/* the HSM, faked at the ioctl call -- what was asked for and
 * how many bytes the request had (a 1.2 HSM writes only 32). */
static unsigned long last_cmd;
static int destroy_rc;                          /* what VM_DESTROY answers */
static struct hv_hsm_vm_affinity last_aff;
static struct hv_hsm_memseg last_seg;
static struct hv_hsm_mmio_window last_win;
static struct hv_hsm_ptdev_intr last_intr;      /* pt INTx */
static int intr_calls, intr_rc;
static int aff_rc;                               /* the HSM's answer to SET_AFFINITY */

/* launch_create's PCI step (pci_core.c, not linked): no bus here. */
void pci_vm_created(struct vmctx *ctx) { (void)ctx; }

int ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;
    struct hv_hsm_io_req *r;

    (void)fd;
    va_start(ap, cmd);
    r = va_arg(ap, struct hv_hsm_io_req *);
    va_end(ap);
    last_cmd = cmd;
    if (cmd == HV_HSM_IOCTL_VM_SET_AFFINITY) {
        last_aff = *(struct hv_hsm_vm_affinity *)r;
        if (aff_rc != 0) {
            errno = -aff_rc;
            return -1;
        }
    }
    if (cmd == HV_HSM_IOCTL_SET_MEMSEG || cmd == HV_HSM_IOCTL_UNSET_MEMSEG)
        last_seg = *(struct hv_hsm_memseg *)r;
    if (cmd == HV_HSM_IOCTL_VM_SET_MMIO_WINDOW)
        last_win = *(struct hv_hsm_mmio_window *)r;
    if (cmd == HV_HSM_IOCTL_SET_PTDEV_INTR) {
        last_intr = *(struct hv_hsm_ptdev_intr *)r;
        intr_calls++;
        if (intr_rc != 0) {
            errno = -intr_rc;
            return -1;
        }
    }
    if (cmd == HV_HSM_IOCTL_IO_REQ_WAIT_V10 || cmd == HV_HSM_IOCTL_IO_REQ_WAIT)
        memset(r, 0, _IOC_SIZE(cmd));           /* a 32-byte one leaves type alone */
    if (cmd == HV_HSM_IOCTL_VM_DESTROY && destroy_rc != 0) {
        errno = -destroy_rc;
        return -1;
    }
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

/* a launched VM's RAM is zeroed once the VM is destroyed, before
 * the DM lets it go; never while the VM may still run on it, nor a static
 * VM's peer window (launched 0). The RAM is a
 * memfd mapped twice, so the test still sees it after launch_stop unmaps
 * the DM's view. */
static void test_scrub(void)
{
    const size_t len = 0x4000;

    for (int k = 0; k < 3; k++) {
        int fail = k == 1, keep = k != 0;       /* destroy fails / static VM */
        int fd = memfd_create("ram", 0);
        uint8_t *probe;
        struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = k != 2, .ram_size = len };
        size_t dirty = 0;

        TEST_ASSERT(fd >= 0 && ftruncate(fd, (off_t)len) == 0);
        probe = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ctx.ram = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        TEST_ASSERT(probe != MAP_FAILED && ctx.ram != MAP_FAILED);
        memset(probe, 0x5A, len);
        destroy_rc = fail ? -EBUSY : 0;
        TEST_ASSERT(launch_stop(&ctx, 0, 0) == destroy_rc && ctx.ram == NULL);
        for (size_t i = 0; i < len; i++)
            dirty += probe[i] != 0;
        TEST_ASSERT(dirty == (keep ? len : 0));  /* still in use: untouched */
        munmap(probe, len);
        close(fd);
    }
    destroy_rc = 0;
}

/* --cpu_affinity's list, one byte per vCPU in order; anything
 * malformed never reaches the HSM, nor anything to an HSM before 1.8. */
static void test_affinity(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .abi_minor = 7 };
    static const char *const bad[] = { "", ",", "3,", ",3", "3,,2", "3 ,2", "-1", "+3",
                                       "256", "3,2x", "0,1,2,3,4,5,6,7,8" };

    last_cmd = 0;
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_RT) == -ENOSYS && last_cmd == 0);
    ctx.abi_minor = 8;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        TEST_ASSERT(vm_set_affinity(&ctx, bad[i], 0) == -EINVAL && last_cmd == 0);
    aff_rc = -EBUSY;                                /* the hypervisor refuses: */
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", 0) == -EBUSY && last_cmd == HV_HSM_IOCTL_VM_SET_AFFINITY);
    aff_rc = 0;
    TEST_ASSERT(ctx.nr_vcpus == 0U);                /* refused: the configuration's count */
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_RT) == 0 && last_cmd == HV_HSM_IOCTL_VM_SET_AFFINITY);
    TEST_ASSERT(ctx.nr_vcpus == 2U);                /* the guest's tree describes two */
    TEST_ASSERT(last_aff.vmid == 2 && last_aff.nr_vcpus == 2 && last_aff.pcpus == 0x0203 &&
                last_aff.flags == HV_HSM_AFFINITY_RT && last_aff.pad == 0);
    /* the flags go through as given: the PMU with real-time (--pmu) */
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_RT | HV_HSM_AFFINITY_PMU) == 0 &&
                last_aff.flags == (HV_HSM_AFFINITY_RT | HV_HSM_AFFINITY_PMU));
    /* and the TEE (--tee) */
    TEST_ASSERT(HV_HSM_AFFINITY_TEE == 0x4U);
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_TEE) == 0 &&
                last_aff.flags == HV_HSM_AFFINITY_TEE);
    TEST_ASSERT(vm_set_affinity(&ctx, "0,1,2,3,4,5,6,255", 0) == 0 && last_aff.nr_vcpus == 8 &&
                last_aff.pcpus == 0xFF06050403020100ULL && last_aff.flags == 0 &&
                ctx.nr_vcpus == 8U);
}

/* launch_create with stdout in a file: whether it answered rc and
 * printed exactly want (else both shown). */
static int launch_says(struct vmctx *ctx, int rc, const char *want)
{
    char s[256];
    FILE *f = tmpfile();
    int saved, got;
    size_t n;

    fflush(stdout);
    saved = dup(1);
    if (f == NULL || saved < 0 || dup2(fileno(f), 1) != 1)
        return 0;
    got = launch_create(ctx);
    fflush(stdout);
    if (dup2(saved, 1) != 1 || close(saved) != 0)
        return 0;
    rewind(f);
    n = fread(s, 1, sizeof(s) - 1, f);
    s[n] = '\0';
    fclose(f);
    if (got == rc && strcmp(s, want) == 0)
        return 1;
    printf("launch_create %d \"%s\", want %d \"%s\"\n", got, s, rc, want);
    return 0;
}

/* --tee: launch_create asks for the TEE with the affinity, real-time or
 * not; the hypervisor's refusal (no OP-TEE: EINVAL, a pCPU taken: EBUSY,
 * no room in OP-TEE: ENOSPC, ABI 1.14) is the launch's, and the VM is
 * destroyed. No room is said as such, a pCPU taken as before. */
static void test_tee_launch(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .abi_minor = 13, .launched = 1, .ram_size = 0x4000,
                         .ram_gpa = 0x40000000ULL, .cpu_affinity = "3,2", .tee = 1 };

    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == HV_HSM_AFFINITY_TEE);
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
    ctx.rtvm = 1;
    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == (HV_HSM_AFFINITY_RT | HV_HSM_AFFINITY_TEE));
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
    ctx.rtvm = 0;
    ctx.tee = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == 0);
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
    ctx.tee = 1;
    aff_rc = -EBUSY;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = -EINVAL;
    TEST_ASSERT(launch_create(&ctx) == -EINVAL && last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = -EBUSY;
    TEST_ASSERT(launch_says(&ctx, -EBUSY, "dm: vm2 affinity 3,2: Device or resource busy\n") &&
                last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = -ENOSPC;
    TEST_ASSERT(launch_says(&ctx, -ENOSPC, "dm: vm2 affinity 3,2: no room in OP-TEE for another guest\n") &&
                last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == HV_HSM_AFFINITY_TEE);  /* next launch */
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
}

/* ABI 1.9: the region calls and the window as the HSM gets them;
 * an unmap names no buffer. */
static void test_memseg(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2 };

    TEST_ASSERT(vm_map_memseg_vma(&ctx, 0x100000, 0x10100000ULL, ram) == 0 &&
                last_cmd == HV_HSM_IOCTL_SET_MEMSEG && last_seg.vmid == 2 && last_seg.attr == 0 &&
                last_seg.user_vm_pa == 0x10100000ULL && last_seg.vma_base == (uintptr_t)ram &&
                last_seg.len == 0x100000);
    TEST_ASSERT(vm_unmap_memseg(&ctx, 0x10100000ULL, 0x100000) == 0 &&
                last_cmd == HV_HSM_IOCTL_UNSET_MEMSEG && last_seg.vmid == 2 &&
                last_seg.user_vm_pa == 0x10100000ULL && last_seg.vma_base == 0 &&
                last_seg.len == 0x100000 && last_seg.attr == 0);
    TEST_ASSERT(vm_set_mmio_window(&ctx, 0x10000000ULL, 0x2F000000ULL) == 0 &&
                last_cmd == HV_HSM_IOCTL_VM_SET_MMIO_WINDOW && last_win.vmid == 2 &&
                last_win.base == 0x10000000ULL && last_win.size == 0x2F000000ULL &&
                last_win.flags == 0);
}

/* pt INTx: a launched VM given a PCI function (a BDF) has its INTA bound
 * before the start -- host SPI = guest SPI (arm64) -- and a refused
 * binding destroys the VM; a platform device (an MMIO base) gets none. */
static void test_pt_intx(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = 1, .ram_size = 0x4000,
                         .ram_gpa = 0x40000000ULL, .pt_dev = 0x10 };
    uint32_t h = 0, v = 0;

    TEST_ASSERT(guest_pt_intx(0x10, &h, &v) == 0 && h == 37U && v == 37U);
    TEST_ASSERT(guest_pt_intx(0x08, &h, &v) == 0 && h == 36U && v == 36U);
    TEST_ASSERT(guest_pt_intx(0x110, &h, &v) == -ENOENT);       /* behind a root port */
    intr_calls = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 1 &&
                last_intr.vmid == 2 && last_intr.phys == 37 && last_intr.virq == 37 &&
                last_intr.flags == HV_HSM_PTDEV_LEVEL);
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0 && ctx.ram == NULL);
    intr_rc = -EBUSY;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && last_cmd == HV_HSM_IOCTL_VM_DESTROY &&
                ctx.ram == NULL);
    /* behind a root port: the hypervisor's line, asked by the BDF */
    intr_rc = 0;
    intr_calls = 0;
    ctx.pt_dev = 0x300;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 1 && last_intr.phys == 0x300 &&
                last_intr.virq == 0 && last_intr.flags == (HV_HSM_PTDEV_LEVEL | HV_HSM_PTDEV_PCI));
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
    intr_rc = -ENODEV;                                          /* none (a VF): MSI only */
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 2);
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
    intr_rc = -EINVAL;                                          /* refused: MSI only too */
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 3);
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
    intr_rc = 0;
    intr_calls = 0;
    ctx.pt_dev = 0x09030000ULL;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 0);
    TEST_ASSERT(launch_stop(&ctx, 0, 0) == 0);
}

int main(void)
{
    test_abi_fallback();
    test_affinity();
    test_memseg();
    test_pt_intx();
    test_tee_launch();
    test_scrub();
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
        size_t n = launch_stub(w, 0x47FFFFF0ULL, 0x4B4F4D454D2D4D44ULL, 0);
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
        TEST_ASSERT(launch_stub(w, 0x40000000ULL, 1, 0) == 4 + 2 + 1 + 5);
        /* the device's PeripheralID0 at addr + 4, after the FDT
         * word and before the dsb; 0x9030000 + 0xFE0 is two words. */
        n = launch_stub(w, 0x47FFFFF0ULL, 0x4B4F4D454D2D4D44ULL, 0x9030000ULL);
        static const uint32_t dev[] = {
            0xD281FC06U,    /* movz x6, #0xfe0 */
            0xF2A12066U,    /* movk x6, #0x903, lsl #16 */
            0xB94000C5U,    /* ldr  w5, [x6] */
            0xB9000425U,    /* str  w5, [x1, #4] */
        };
        TEST_ASSERT(n == sizeof(as) / sizeof(as[0]) + 4);
        for (size_t i = 0; i < 11; i++)
            TEST_ASSERT(w[i] == as[i]);
        for (size_t i = 0; i < 4; i++)
            TEST_ASSERT(w[11 + i] == dev[i]);
        for (size_t i = 11; i < sizeof(as) / sizeof(as[0]); i++)
            TEST_ASSERT(w[i + 4] == as[i]);
        TEST_ASSERT(launch_stub(w, 0xFFFFFFFFFFFFFFF0ULL, ~0ULL, 0xFFFFFFFFFFFF0000ULL) ==
                    LAUNCH_STUB_WORDS);
    }

    /* the Image header (booting.rst) against this layout. */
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

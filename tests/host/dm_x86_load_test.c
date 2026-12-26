/* SPDX-License-Identifier: BSD-3-Clause */
/* the DM's x86 loader (devicemodel/arch/x86/launch.c) on a
 * buffer standing in for VM2's RAM -- files read to the layout's places,
 * x86_boot_build run on them, its failures mapped to errnos. */
#define _GNU_SOURCE             /* memmem */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "launch.h"
#include "guest_layout.h"
#include "x86_boot.h"
#include "host_test.h"

#define PAYLOAD 0x100000U       /* the fake kernel's protected-mode part */

int tests_run;
int tests_failed;

static struct vmctx ctx;

/* launch.c's PCI steps (pci_core.c, not linked): no bus here. */
void pci_vm_created(struct vmctx *c) { (void)c; }
void pci_reset_all(void) {}
static char kpath[] = "/tmp/dm_x86_kXXXXXX", rpath[] = "/tmp/dm_x86_rXXXXXX";
static char cpath[] = "/tmp/dm_x86_cXXXXXX";

static void put(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get(uint64_t gpa, unsigned n)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)((uint8_t *)ctx.ram)[gpa + i] << (8 * i);
    return v;
}

/* A 2.15 relocatable bzImage: two setup sectors, a 1 MB payload starting
 * with "KERN", working area init_size. */
static void bzimage(int fd, uint32_t init_size, int magic)
{
    static uint8_t f[0x600 + PAYLOAD];

    memset(f, 0, sizeof(f));
    put(f + 0x1F1, 2, 1);
    put(f + 0x1F4, PAYLOAD / 16, 4);
    put(f + 0x201, 0x6A, 1);
    put(f + 0x202, magic ? 0x53726448U : 0, 4);
    put(f + 0x206, 0x020F, 2);
    put(f + 0x211, 0x01, 1);
    put(f + 0x230, 0x200000U, 4);
    put(f + 0x234, 1, 1);
    put(f + 0x238, 2048, 4);
    put(f + 0x258, GUEST_KERNEL, 8);
    put(f + 0x260, init_size, 4);
    memcpy(f + 0x600, "KERN", 4);
    TEST_ASSERT(ftruncate(fd, 0) == 0 && pwrite(fd, f, sizeof(f), 0) == (ssize_t)sizeof(f));
}

static int load(const char *ramdisk, const char *bootargs, size_t *klen, size_t *rlen,
                uint64_t *span)
{
    return guest_load(&ctx, kpath, ramdisk, bootargs, klen, rlen, span);
}

int main(void)
{
    int kfd = mkstemp(kpath), rfd = mkstemp(rpath), cfd = mkstemp(cpath);
    size_t klen, rlen;
    uint64_t span = 0;
    char *cl;

    ctx.vmid = 2;
    ctx.ram_gpa = GUEST_RAM_BASE;
    ctx.ram_size = GUEST_RAM_MAX;
    ctx.ram = calloc(1, GUEST_RAM_MAX);
    if (kfd < 0 || rfd < 0 || cfd < 0 || ctx.ram == NULL)
        return 1;
    launch_cmdline_path = cpath;

    /* The Service VM's TSC rate: a whole token, the last one. */
    TEST_ASSERT(cmdline_tsc_khz("console=ttyS0 tsc_early_khz=2504341 hv.vm=0") == 2504341);
    TEST_ASSERT(cmdline_tsc_khz("tsc_early_khz=1 x tsc_early_khz=7") == 7);
    TEST_ASSERT(cmdline_tsc_khz("xtsc_early_khz=9 quiet") == 0);
    cl = (char *)ctx.ram + GUEST_CMDLINE;

    /* The layout: RAM from GPA 0 past the initrd's start, no lines yet. */
    TEST_ASSERT(guest_check(&ctx, 0) == 0);
    ctx.ram_gpa = 0x1000;
    TEST_ASSERT(guest_check(&ctx, 0) == -EINVAL);
    ctx.ram_gpa = GUEST_RAM_BASE;
    ctx.ram_size = GUEST_INITRD;
    TEST_ASSERT(guest_check(&ctx, 1) == -EINVAL);
    ctx.ram_size = GUEST_RAM_MAX;
    ctx.irqs.used = 1;
    TEST_ASSERT(guest_check(&ctx, 1) == -EINVAL);
    ctx.irqs.used = 0;
    TEST_ASSERT(launch_test(&ctx) == -EOPNOTSUPP);

    /* Kernel and ramdisk land where the layout says, boot_params points at
     * them, the default command line has reboot=acpi and this VM's id. */
    /* No rate in the Service VM's line: the guest could not calibrate. */
    bzimage(kfd, 0x018F2000U, 1);
    TEST_ASSERT(load(NULL, NULL, &klen, &rlen, &span) == -ENODEV);
    TEST_ASSERT(pwrite(cfd, "console=ttyS0 tsc_early_khz=2504341\n", 36, 0) == 36);
    TEST_ASSERT(pwrite(rfd, "07070100", 8, 0) == 8 && ftruncate(rfd, 0x1234) == 0);
    TEST_ASSERT(load(rpath, NULL, &klen, &rlen, &span) == 0);
    TEST_ASSERT(klen == 0x600 + PAYLOAD && rlen == 0x1234 && span == 0x018F2000U);
    TEST_ASSERT(memcmp((uint8_t *)ctx.ram + GUEST_KERNEL, "KERN", 4) == 0);
    TEST_ASSERT(memcmp((uint8_t *)ctx.ram + GUEST_INITRD, "07070100", 8) == 0);
    TEST_ASSERT(get(GUEST_BOOT_PARAMS + 0x218, 4) == GUEST_INITRD &&
                get(GUEST_BOOT_PARAMS + 0x21C, 4) == 0x1234);
    TEST_ASSERT(get(GUEST_BOOT_PARAMS + 0x228, 4) == GUEST_CMDLINE);
    TEST_ASSERT(strcmp(cl, X86_BOOT_PCI_CMDLINE " tsc_early_khz=2504341 hv.vm=2") == 0);
    TEST_ASSERT(strstr(cl, " reboot=acpi ") != NULL);
    TEST_ASSERT(strstr(cl, "pci=off") == NULL);     /* PCI behind CF8 / CFC */
    /* --bootargs replaces the line; no ramdisk: none in boot_params. */
    TEST_ASSERT(load(NULL, "quiet", &klen, &rlen, &span) == 0 && rlen == 0);
    TEST_ASSERT(strncmp(cl, "quiet tsc_early_khz=", 20) == 0);
    TEST_ASSERT(get(GUEST_BOOT_PARAMS + 0x21C, 4) == 0);

    /* a real-time VM gets a static VM's tables and line -- no
     * PCI0, pci=off, no CMOS RTC (the DM serves no port at run time) --
     * unless --bootargs gives its own. */
    TEST_ASSERT(load(NULL, NULL, &klen, &rlen, &span) == 0);
    TEST_ASSERT(memmem((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0x20000, "PCI0", 4) != NULL);
    TEST_ASSERT(memmem((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0x20000, "RTC_", 4) != NULL);
    memset((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0, 0x20000);
    ctx.rtvm = 1;
    TEST_ASSERT(load(NULL, NULL, &klen, &rlen, &span) == 0);
    TEST_ASSERT(memmem((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0x20000, "PCI0", 4) == NULL);
    TEST_ASSERT(memmem((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0x20000, "RTC_", 4) == NULL);
    TEST_ASSERT(strcmp(cl, X86_BOOT_LINUX_CMDLINE " tsc_early_khz=2504341 hv.vm=2") == 0);
    TEST_ASSERT(load(NULL, "quiet", &klen, &rlen, &span) == 0);
    TEST_ASSERT(strncmp(cl, "quiet tsc_early_khz=", 20) == 0);
    /* with a passed-through function, PCI0 and the PCI line. */
    memset((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0, 0x20000);
    ctx.pt_dev[0] = 0x30;
    TEST_ASSERT(load(NULL, NULL, &klen, &rlen, &span) == 0);
    TEST_ASSERT(memmem((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0x20000, "PCI0", 4) != NULL);
    TEST_ASSERT(memmem((uint8_t *)ctx.ram + X86_BOOT_ACPI_GPA, 0x20000, "RTC_", 4) == NULL);
    TEST_ASSERT(strcmp(cl, X86_BOOT_PCI_CMDLINE " tsc_early_khz=2504341 hv.vm=2") == 0);
    ctx.pt_dev[0] = 0;
    ctx.rtvm = 0;
    /* pt INTx: 0:6.0's INTA is host GSI 22 (q35), its guest's 18 (_PRT);
     * 0:4.0's the static profile's 20 / 16; none past slot 24 or bus 0. */
    {
        uint32_t h = 0, v = 0;

        TEST_ASSERT(guest_pt_intx(0x30, &h, &v) == 0 && h == 22U && v == 18U);
        TEST_ASSERT(guest_pt_intx(0x20, &h, &v) == 0 && h == 20U && v == 16U);
        TEST_ASSERT(guest_pt_intx(0x37, &h, &v) == 0 && h == 22U && v == 18U);   /* function 7 */
        TEST_ASSERT(guest_pt_intx(25U << 3, &h, &v) == -EINVAL);
        /* behind a root port: the hypervisor's to say (x86: MSI only) */
        TEST_ASSERT(guest_pt_intx(0x130, &h, &v) == -ENOENT);
        TEST_ASSERT(guest_pt_intx(0x100, &h, &v) == -ENOENT);
    }

    /* Failures: missing, too big for its slot, not a bzImage, a working
     * area reaching the initrd, a ramdisk past RAM, a line too long. */
    TEST_ASSERT(guest_load(&ctx, "/nonexistent/bz", NULL, NULL, &klen, &rlen, &span) == -ENOENT);
    TEST_ASSERT(ftruncate(kfd, GUEST_BZIMAGE_MAX + 1) == 0);
    TEST_ASSERT(load(NULL, NULL, &klen, &rlen, &span) == -EFBIG);
    bzimage(kfd, 0x018F2000U, 0);
    TEST_ASSERT(load(NULL, NULL, &klen, &rlen, &span) == -EINVAL);
    bzimage(kfd, (uint32_t)(GUEST_INITRD - GUEST_KERNEL + 0x1000), 1);
    TEST_ASSERT(load(rpath, NULL, &klen, &rlen, &span) == -EFBIG);
    bzimage(kfd, 0x018F2000U, 1);
    TEST_ASSERT(ftruncate(rfd, GUEST_INITRD_MAX + 1) == 0);
    TEST_ASSERT(load(rpath, NULL, &klen, &rlen, &span) == -EFBIG);
    static char line[X86_BOOT_CMDLINE_MAX];
    memset(line, 'a', sizeof(line) - 1);
    TEST_ASSERT(load(NULL, line, &klen, &rlen, &span) == -E2BIG);

    unlink(kpath);
    unlink(rpath);
    unlink(cpath);
    free(ctx.ram);
    printf("dm_x86_load %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

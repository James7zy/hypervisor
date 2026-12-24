/* SPDX-License-Identifier: BSD-3-Clause */
/* the x86 side of launching -- a Linux bzImage booted per
 * Documentation/arch/x86/boot.rst, laid out by the hypervisor's own
 * builder (hypervisor/arch/x86/guest/x86_boot.c, ADR-0042), which the
 * DM compiles as it is. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "launch.h"
#include "guest_layout.h"
#include "x86_boot.h"

/* pt INTx: INTA of a bus-0 slot, host GSI by q35's wiring, guest GSI by
 * PCI0's _PRT (x86_boot.c). Behind a root port: the hypervisor's to say
 * (-ENOENT); x86's binds none, so MSI only. */
int guest_pt_intx(uint64_t bdf, uint32_t *host, uint32_t *virq)
{
    uint32_t slot = (uint32_t)(bdf >> 3) & 0x1FU;

    if ((bdf >> 8) != 0U)
        return -ENOENT;
    if (slot >= HOST_PCI_INTX_SLOTS)
        return -EINVAL;
    *host = HOST_PCI_INTX_GSI + slot % 4U;
    *virq = GUEST_PCI_GSI + slot % GUEST_PCI_GSIS;
    return 0;
}

int launch_test(struct vmctx *ctx)
{
    printf("dm: vm%u launch test: an arm64 guest (ADR-0038)\n", ctx->vmid);
    return -EOPNOTSUPP;
}

const char *launch_cmdline_path = "/proc/cmdline";

uint64_t cmdline_tsc_khz(const char *line)
{
    uint64_t khz = 0;

    for (const char *p = line; (p = strstr(p, "tsc_early_khz=")) != NULL; p++)
        if (p == line || p[-1] == ' ')
            khz = strtoull(p + 14, NULL, 10);   /* the last one wins, as in Linux */
    return khz;
}

/* The TSC rate the hypervisor gave the Service VM, or 0. shortcut: every
 * VM shares the host's TSC rate today; ask the hypervisor (a hypercall or
 * a CPUID leaf) once a VM's rate can differ. */
static uint64_t tsc_khz(void)
{
    char line[4096];            /* x86's COMMAND_LINE_SIZE is 2048 */
    FILE *f = fopen(launch_cmdline_path, "r");
    size_t n = f != NULL ? fread(line, 1, sizeof(line) - 1, f) : 0;

    if (f != NULL)
        fclose(f);
    line[n] = '\0';
    return cmdline_tsc_khz(line);
}

int guest_check(const struct vmctx *ctx, int serving)
{
    (void)serving;
    /* x86_boot_build lays out GPA 0 up. PCI INTx lines come by slot from
     * x86_boot_intx_gsi and are shared, so the line table stays empty. */
    if (ctx->ram_gpa != GUEST_RAM_BASE || ctx->ram_size <= GUEST_INITRD - GUEST_RAM_BASE ||
        ctx->irqs.used != 0)
        return -EINVAL;
    return 0;
}

int guest_load(struct vmctx *ctx, const char *kernel, const char *ramdisk,
               const char *bootargs, size_t *klen, size_t *rlen, uint64_t *span)
{
    struct x86_boot_cfg bc = {
        .ram_size = ctx->ram_size, .bzimage_gpa = GUEST_BZIMAGE, .initrd_gpa = GUEST_INITRD,
        .ncpus = ctx->nr_vcpus != 0U ? ctx->nr_vcpus : GUEST_NR_VCPUS,
        .tsc_khz = tsc_khz(), .vm_id = ctx->vmid,
        /* the DSDT's PCI0 claims the layout's hole. */
        .pci_mmio_base = GUEST_PCI_MMIO, .pci_mmio_size = GUEST_PCI_MMIO_END - GUEST_PCI_MMIO,
        /* the RTC main.c registers for every VM but a real-time one. */
        .rtc = !ctx->rtvm,
        /* The static Linux VMs' line without pci=off (PCI
         * behind CF8 / CFC); --bootargs replaces it whole. */
        .cmdline = bootargs != NULL ? bootargs : X86_BOOT_PCI_CMDLINE,
    };
    unsigned id = ctx->vmid;
    uint32_t init_size;
    int rc;

    /* a real-time VM has no PCI bus of ours: a static VM's tables
     * and line -- unless it has a passed-through function: then
     * PCI0 and the PCI line, the hypervisor answering configuration space. */
    if (ctx->rtvm && ctx->pt_dev[0] == 0) {
        bc.pci_mmio_base = bc.pci_mmio_size = 0;
        if (bootargs == NULL)
            bc.cmdline = X86_BOOT_LINUX_CMDLINE;
    }
    *klen = *rlen = 0;
    /* Staged above the kernel's working area; x86_boot_build copies the
     * protected-mode part to 16 MB, so a reload after a reset starts over. */
    rc = launch_load_file(ctx, kernel, GUEST_BZIMAGE, GUEST_BZIMAGE_MAX, klen);
    if (rc != 0) {
        printf("dm: vm%u kernel %s: %s\n", id, kernel, strerror(-rc));
        return rc;
    }
    if (ramdisk != NULL &&
        (rc = launch_load_file(ctx, ramdisk, GUEST_INITRD,
                               ctx->ram_gpa + ctx->ram_size - GUEST_INITRD, rlen)) != 0) {
        printf("dm: vm%u ramdisk %s: %s\n", id, ramdisk, strerror(-rc));
        return rc;
    }
    bc.initrd_size = *rlen;     /* Linux uses it in place, exactly this long */
    if (bc.tsc_khz == 0) {
        /* Without a PIT the guest cannot calibrate its TSC. */
        printf("dm: vm%u no tsc_early_khz= in %s\n", id, launch_cmdline_path);
        return -ENODEV;
    }
    rc = x86_boot_build((uint8_t *)ctx->ram, &bc);  /* ram_gpa is 0: guest_check */
    if (rc != 0) {
        printf("dm: vm%u kernel %s: %s\n", id, kernel,
               rc == -1 ? "not a bzImage this loader can place" :
               rc == -2 ? "does not fit the layout" : "command line too long");
        return rc == -1 ? -EINVAL : rc == -2 ? -EFBIG : -E2BIG;
    }
    memcpy(&init_size, (const uint8_t *)ctx->ram + GUEST_BOOT_PARAMS + 0x260, 4);
    *span = init_size;          /* boot_params.hdr.init_size */
    return 0;
}

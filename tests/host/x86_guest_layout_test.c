/* SPDX-License-Identifier: BSD-3-Clause */
/* the DM's x86 guest layout (devicemodel/arch/x86/guest_layout.h)
 * against the hypervisor's values, and the e820 x86_boot_build writes for it. */
#include <stdlib.h>
#include <string.h>
#include "../../hypervisor/arch/x86/guest/x86_boot.h"
#include "../../hypervisor/arch/x86/common/vioapic.h"
#include "../../hypervisor/arch/x86/board/qemu_pc/board.h"
#include "../../hypervisor/include/io_req.h"
#include "../../hypervisor/include/percpu.h"
#include "../../hypervisor/include/vm_config.h"
#include "../../devicemodel/arch/x86/guest_layout.h"
#include "host_test.h"

int tests_run, tests_failed;

#define MB      (1ULL << 20)
#define ALIGNED(v, a) (((v) & ((a) - 1U)) == 0U)

static u8 *ram;

static u64 rd(u64 gpa, u32 n)
{
    u64 v = 0;

    for (u32 i = n; i-- > 0;)
        v = (v << 8) | ram[gpa + i];
    return v;
}

static void wr(u64 gpa, u64 v, u32 n) { for (u32 i = 0; i < n; i++) ram[gpa + i] = (u8)(v >> (8 * i)); }

static void same_as_hypervisor(void)
{
    TEST_ASSERT(GUEST_BOOT_PARAMS == X86_BOOT_PARAMS_GPA && GUEST_CMDLINE == X86_BOOT_CMDLINE_GPA);
    TEST_ASSERT(GUEST_ACPI == X86_BOOT_ACPI_GPA && GUEST_KERNEL == X86_BOOT_KERNEL_GPA);
    TEST_ASSERT(GUEST_RAM_BASE == BOARD_LINUX_RAM_IPA && GUEST_RAM_MAX == BOARD_DM_VM_RAM_SIZE);
    TEST_ASSERT(GUEST_PCI_MMIO_END == VIOAPIC_GPA && VIOAPIC_GPA < VLAPIC_GPA);
    TEST_ASSERT(GUEST_BOOT_PARAMS == BOARD_LINUX_DTB_IPA);        /* VM2's bootinfo (RSI) */
    TEST_ASSERT(GUEST_KERNEL == BOARD_DM_VM_ENTRY);               /* and its RIP */
    TEST_ASSERT(GUEST_NR_VCPUS == sizeof((u8[])BOARD_DM_VM_VCPU_PCPU));
    /* the PCI INTx lines are vIOAPIC pins of their own: not
     * COM1's (4), not the HSM upcall's. */
    TEST_ASSERT(X86_BOOT_PCI_GSI >= 16U && X86_BOOT_PCI_GSI + X86_BOOT_PCI_GSIS <= VIOAPIC_PINS &&
                (BOARD_HSM_UPCALL_IRQ < X86_BOOT_PCI_GSI ||
                 BOARD_HSM_UPCALL_IRQ >= X86_BOOT_PCI_GSI + X86_BOOT_PCI_GSIS));
    /* the DM's pci_intx_gsi rotates the same lines. */
    TEST_ASSERT(GUEST_PCI_GSI == X86_BOOT_PCI_GSI && GUEST_PCI_GSIS == X86_BOOT_PCI_GSIS);
    /* pt INTx: the DM's copy of q35's wiring is the board's. */
    for (u32 s = 0; s < HOST_PCI_INTX_SLOTS; s++)
        TEST_ASSERT(HOST_PCI_INTX_GSI + s % 4U == BOARD_PCI_INTX_GSI(s, 0U));
    for (u32 s = 0; s < X86_BOOT_PCI_SLOTS; s++)    /* pci_conf1.c's formula, every pin */
        for (u32 p = 0; p < 4U; p++)
            TEST_ASSERT((s == GUEST_WDT_SLOT ? GUEST_WDT_GSI : GUEST_PCI_GSI + (s + p) % GUEST_PCI_GSIS) ==
                        x86_boot_intx_gsi(s, p));
    /* the hypervisor's watchdog, at the same slot and line in
     * both, on a pin of its own, its BAR the hole's last page. */
    TEST_ASSERT(GUEST_WDT_SLOT == X86_BOOT_WDT_SLOT && GUEST_WDT_GSI == X86_BOOT_WDT_GSI &&
                BOARD_VWDT_IRQ == X86_BOOT_WDT_GSI && BOARD_HSM_UPCALL_IRQ != X86_BOOT_WDT_GSI &&
                (X86_BOOT_WDT_GSI < X86_BOOT_PCI_GSI ||
                 X86_BOOT_WDT_GSI >= X86_BOOT_PCI_GSI + X86_BOOT_PCI_GSIS) &&
                X86_BOOT_WDT_GSI < VIOAPIC_PINS && X86_BOOT_WDT_GSI >= 16U);
    TEST_ASSERT(GUEST_PCI_MMIO == X86_BOOT_PCI_MMIO && GUEST_PCI_MMIO_END == X86_BOOT_PCI_MMIO_END &&
                BOARD_VWDT_BASE == X86_BOOT_PCI_MMIO_END - 0x1000U);
}

static void regions(void)
{
    /* Low RAM, the hole with the ACPI tables, RAM from 1 MB. */
    TEST_ASSERT(GUEST_BOOT_PARAMS + 0x1000 <= GUEST_CMDLINE &&
                GUEST_CMDLINE + X86_BOOT_CMDLINE_MAX <= GUEST_LOW_RAM_END);
    TEST_ASSERT(GUEST_LOW_RAM_END <= GUEST_ACPI && GUEST_ACPI < GUEST_HIGH_RAM);
    /* Kernel, staged bzImage, initrd: 2 MB aligned, in order, inside RAM. */
    TEST_ASSERT(ALIGNED(GUEST_KERNEL, 2 * MB) && ALIGNED(GUEST_BZIMAGE, 2 * MB) &&
                ALIGNED(GUEST_INITRD, 2 * MB) && ALIGNED(GUEST_RAM_MAX, 2 * MB));
    TEST_ASSERT(GUEST_HIGH_RAM <= GUEST_KERNEL && GUEST_KERNEL < GUEST_BZIMAGE &&
                GUEST_BZIMAGE + GUEST_BZIMAGE_MAX <= GUEST_INITRD &&
                GUEST_INITRD + GUEST_INITRD_MAX == GUEST_RAM_BASE + GUEST_RAM_MAX);
    /* The PCI hole: past RAM, 1 MB aligned, ending at the vIOAPIC. */
    TEST_ASSERT(GUEST_RAM_BASE + GUEST_RAM_MAX <= GUEST_PCI_MMIO && GUEST_PCI_MMIO < GUEST_PCI_MMIO_END &&
                ALIGNED(GUEST_PCI_MMIO, MB) && ALIGNED(GUEST_PCI_MMIO_END, MB));
    /* The Service VM's io_req pages: above its RAM, below the vIOAPIC,
     * room for the registry's every page. */
    TEST_ASSERT(ALIGNED((u64)BOARD_IO_REQ_IPA, IO_REQ_PAGE_SIZE) &&
                (u64)BOARD_IO_REQ_IPA >= BOARD_LINUX_RAM_IPA + BOARD_SERVICE_RAM_SIZE &&
                (u64)BOARD_IO_REQ_IPA + IO_REQ_MAX_PAGES * IO_REQ_PAGE_SIZE <= VIOAPIC_GPA);
}

/* x86_boot_build on this layout, with a bzImage whose init_size is the real
 * one's (25 MB): it fits, and the e820 is low RAM, the hole, RAM to the end. */
static void e820(void)
{
    const u64 bz = GUEST_BZIMAGE, bp = GUEST_BOOT_PARAMS;
    struct x86_boot_cfg c = {
        .ram_size = GUEST_RAM_MAX, .bzimage_gpa = bz, .initrd_gpa = GUEST_INITRD,
        .initrd_size = GUEST_INITRD_MAX, .ncpus = GUEST_NR_VCPUS, .tsc_khz = 2500000,
        .cmdline = "console=ttyS0",
    };

    memset(ram, 0, GUEST_RAM_MAX);
    wr(bz + 0x1F1, 2, 1);                        /* setup_sects */
    wr(bz + 0x1F4, 0x600000 / 16, 4);            /* syssize: 6 MB */
    wr(bz + 0x201, 0x6A, 1);
    wr(bz + 0x202, 0x53726448U, 4);              /* "HdrS" */
    wr(bz + 0x206, 0x020F, 2);
    wr(bz + 0x211, 0x01, 1);                     /* LOADED_HIGH */
    wr(bz + 0x230, 0x200000U, 4);
    wr(bz + 0x234, 1, 1);
    wr(bz + 0x238, 2048, 4);
    wr(bz + 0x258, GUEST_KERNEL, 8);             /* pref_address */
    wr(bz + 0x260, 0x018F2000U, 4);              /* init_size */
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    TEST_ASSERT(ram[bp + 0x1E8] == 3);
    const u64 want[3][3] = {
        { GUEST_RAM_BASE, GUEST_LOW_RAM_END, 1 },
        { GUEST_LOW_RAM_END, GUEST_HIGH_RAM - GUEST_LOW_RAM_END, 2 },
        { GUEST_HIGH_RAM, GUEST_RAM_BASE + GUEST_RAM_MAX - GUEST_HIGH_RAM, 1 },
    };
    for (u32 i = 0; i < 3; i++) {
        u64 e = bp + 0x2D0 + 20 * i;

        TEST_ASSERT(rd(e, 8) == want[i][0] && rd(e + 8, 8) == want[i][1] && rd(e + 16, 4) == want[i][2]);
    }
    TEST_ASSERT(rd(bp + 0x70, 8) == GUEST_ACPI && memcmp(ram + GUEST_ACPI, "RSD PTR ", 8) == 0);
    /* A kernel whose working area reaches the initrd does not fit. */
    wr(bz + 0x260, (u32)(GUEST_INITRD - GUEST_KERNEL + 0x1000), 4);
    TEST_ASSERT(x86_boot_build(ram, &c) == -2);
}

/* The Linux profile's pCPUs, arm64's 2x2-on-2: VM1 shares VM0's
 * pCPU0/1, the post-launched VM2 has 2/3, and every pCPU the board
 * brings up runs a vCPU (an idle one has an empty trace buffer, which the
 * x86 Linux gate refuses). */
static void pcpus(void)
{
    static const u8 want[NR_VMS][2] = { {0, 1}, {0, 1}, {2, 3} };
    u32 used = 0;

    for (u32 i = 0; i < NR_VMS; i++) {
        TEST_ASSERT(vm_configs[i].nr_vcpus == 2);
        for (u32 c = 0; c < vm_configs[i].nr_vcpus; c++) {
            TEST_ASSERT(vm_configs[i].vcpu_pcpu[c] == want[i][c] && vm_configs[i].vcpu_pcpu[c] < NR_CPUS);
            used |= 1U << vm_configs[i].vcpu_pcpu[c];
        }
    }
    TEST_ASSERT(used == (1U << NR_CPUS) - 1U);
}

int main(void)
{
    ram = calloc(1, GUEST_RAM_MAX);
    if (ram == NULL)
        return 1;
    same_as_hypervisor();
    pcpus();
    regions();
    e820();
    free(ram);
    printf("x86_guest_layout %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

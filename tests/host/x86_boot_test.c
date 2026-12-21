/* SPDX-License-Identifier: BSD-3-Clause */
/* The x86 Linux boot builder (arch/x86/guest/x86_boot.c). */
#include <stdlib.h>
#include <string.h>
#include "../../hypervisor/arch/x86/guest/x86_boot.h"
#include "host_test.h"

int tests_run, tests_failed;

#define RAM     (64ULL << 20)
#define BZ      (32ULL << 20)
#define INITRD  (48ULL << 20)
#define SETUP   2U                       /* setup_sects: kernel at (2 + 1) * 512 */
#define KSIZE   0x1000U                  /* syssize * 16 */

static u8 *ram;

static u64 rd(u64 gpa, u32 n)
{
    u64 v = 0;

    for (u32 i = n; i-- > 0;)
        v = (v << 8) | ram[gpa + i];
    return v;
}

static void wr(u64 gpa, u64 v, u32 n) { for (u32 i = 0; i < n; i++) ram[gpa + i] = (u8)(v >> (8 * i)); }

static int sum0(u64 gpa, u32 len)
{
    u8 s = 0;

    for (u32 i = 0; i < len; i++)
        s = (u8)(s + ram[gpa + i]);
    return s == 0;
}

/* A fresh RAM image with a minimal protocol-2.15 bzImage staged at `at`. */
static void stage_at(u64 at)
{
    memset(ram, 0xA5, RAM);                  /* catches anything left unwritten */
    memset(ram + at, 0, 0x290);
    wr(at + 0x1F1, SETUP, 1);
    wr(at + 0x1F4, KSIZE / 16U, 4);
    wr(at + 0x201, 0x6A, 1);             /* jump: header ends at 0x26C */
    wr(at + 0x202, 0x53726448U, 4);      /* "HdrS" */
    wr(at + 0x206, 0x020F, 2);
    wr(at + 0x211, 0x01, 1);             /* LOADED_HIGH */
    wr(at + 0x230, 0x200000U, 4);        /* kernel_alignment: 2 MB */
    wr(at + 0x234, 1, 1);                /* relocatable */
    wr(at + 0x238, 2048, 4);             /* cmdline_size */
    wr(at + 0x260, 0x100000U, 4);        /* init_size: 1 MB */
    memset(ram + at + 0x26C, 0x5A, 0x290 - 0x26C);  /* past the header: not copied */
    for (u32 i = 0; i < KSIZE; i++)
        ram[at + (SETUP + 1U) * 512U + i] = (u8)(i * 7U + 1U);
}

static void stage(void) { stage_at(BZ); }

static struct x86_boot_cfg cfg(void)
{
    struct x86_boot_cfg c = {
        .ram_size = RAM, .bzimage_gpa = BZ, .initrd_gpa = INITRD, .initrd_size = 0x1000,
        .ncpus = 2, .tsc_khz = 2500000, .cmdline = "console=ttyS0",
    };
    return c;
}

static void build_case(void)
{
    struct x86_boot_cfg c = cfg();
    const u64 bp = X86_BOOT_PARAMS_GPA;

    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    TEST_ASSERT(memcmp(ram + X86_BOOT_KERNEL_GPA, ram + BZ + (SETUP + 1U) * 512U, KSIZE) == 0);
    TEST_ASSERT(ram[X86_BOOT_KERNEL_GPA + KSIZE] == 0xA5);
    TEST_ASSERT(ram[bp] == 0 && ram[bp + 0x1E0] == 0 && ram[bp + 0x2C0] == 0 && ram[bp + 0xFFF] == 0);
    /* boot_params: setup header copied, loader fields filled. */
    TEST_ASSERT(rd(bp + 0x202, 4) == 0x53726448U && rd(bp + 0x206, 2) == 0x020F);
    TEST_ASSERT(rd(bp + 0x260, 4) == 0x100000U);
    for (u32 i = 0x26C; i < 0x290; i++)
        TEST_ASSERT(ram[bp + i] == 0);
    TEST_ASSERT(ram[bp + 0x210] == 0xFF && rd(bp + 0x214, 4) == X86_BOOT_KERNEL_GPA);
    TEST_ASSERT(rd(bp + 0x218, 4) == INITRD && rd(bp + 0x21C, 4) == 0x1000);
    TEST_ASSERT(rd(bp + 0x228, 4) == X86_BOOT_CMDLINE_GPA);
    TEST_ASSERT(rd(bp + 0x070, 8) == X86_BOOT_ACPI_GPA);
    TEST_ASSERT(strcmp((char *)ram + X86_BOOT_CMDLINE_GPA, "console=ttyS0 tsc_early_khz=2500000 hv.vm=0") == 0);
    /* e820: low RAM, the reserved BIOS hole, RAM from 1 MB to the end. */
    TEST_ASSERT(ram[bp + 0x1E8] == 3);
    TEST_ASSERT(rd(bp + 0x2D0, 8) == 0 && rd(bp + 0x2D8, 8) == 0x9FC00 && rd(bp + 0x2E0, 4) == 1);
    TEST_ASSERT(rd(bp + 0x2E4, 8) == 0x9FC00 && rd(bp + 0x2EC, 8) == 0x100000 - 0x9FC00 &&
                rd(bp + 0x2F4, 4) == 2);
    TEST_ASSERT(rd(bp + 0x2F8, 8) == 0x100000 && rd(bp + 0x300, 8) == RAM - 0x100000 &&
                rd(bp + 0x308, 4) == 1);
}

static void acpi_case(void)
{
    struct x86_boot_cfg c = cfg();
    const u64 rsdp = X86_BOOT_ACPI_GPA;

    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    TEST_ASSERT(memcmp(ram + rsdp, "RSD PTR ", 8) == 0 && ram[rsdp + 15] == 2);
    TEST_ASSERT(sum0(rsdp, 20) && sum0(rsdp, 36) && rd(rsdp + 20, 4) == 36);
    u64 xsdt = rd(rsdp + 24, 8);

    TEST_ASSERT(memcmp(ram + xsdt, "XSDT", 4) == 0 && rd(xsdt + 4, 4) == 52 && sum0(xsdt, 52));
    u64 fadt = rd(xsdt + 36, 8), madt = rd(xsdt + 44, 8);

    TEST_ASSERT(memcmp(ram + fadt, "FACP", 4) == 0 && rd(fadt + 4, 4) == 276 && ram[fadt + 8] == 6);
    TEST_ASSERT(sum0(fadt, 276));
    TEST_ASSERT(rd(fadt + 112, 4) & (1U << 20));                 /* HW_REDUCED_ACPI */
    TEST_ASSERT(rd(fadt + 109, 2) == ((1U << 2) | (1U << 5)));   /* no VGA, no CMOS */
    TEST_ASSERT(rd(fadt + 112, 4) & (1U << 10));                 /* RESET_REG_SUP */
    TEST_ASSERT(ram[fadt + 116] == 1 && ram[fadt + 117] == 8 && ram[fadt + 119] == 1 &&
                rd(fadt + 120, 8) == 0xCF9 && ram[fadt + 128] == 6);
    /* SLEEP_CONTROL_REG and SLEEP_STATUS_REG, SystemIO bytes. */
    TEST_ASSERT(ram[fadt + 244] == 1 && ram[fadt + 245] == 8 && ram[fadt + 247] == 1 &&
                rd(fadt + 248, 8) == X86_BOOT_SLEEP_PORT);
    TEST_ASSERT(ram[fadt + 256] == 1 && ram[fadt + 257] == 8 && ram[fadt + 259] == 1 &&
                rd(fadt + 260, 8) == X86_BOOT_SLEEP_PORT + 1U);
    u64 dsdt = rd(fadt + 140, 8);

    TEST_ASSERT(dsdt == rd(fadt + 40, 4) && memcmp(ram + dsdt, "DSDT", 4) == 0);
    /* The DSDT carries COM1 (PNP0501, I/O 0x3F8, IRQ 4) as iasl compiled it. */
    static const u8 com1[] = { 0x5B, 0x82, 0x2B, 'C', 'O', 'M', '1', 0x08, '_', 'H', 'I', 'D',
                               0x0C, 0x41, 0xD0, 0x05, 0x01 };
    static const u8 crs[] = { 0x47, 0x01, 0xF8, 0x03, 0xF8, 0x03, 0x01, 0x08, 0x22, 0x10, 0x00,
                              0x79, 0x00 };

    /* Then \_S5 = { 5, 5, 0, 0 }, so power-off writes SLP_TYP 5. */
    static const u8 s5[14] = { 0x08, '_', 'S', '5', '_', 0x12, 0x08, 0x04, 0x0A, 5, 0x0A, 5, 0, 0 };

    TEST_ASSERT(rd(dsdt + 4, 4) == 87 + 14 && sum0(dsdt, 87 + 14));
    TEST_ASSERT(memcmp(ram + dsdt + 42, com1, sizeof(com1)) == 0);
    TEST_ASSERT(memcmp(ram + dsdt + 87 - sizeof(crs), crs, sizeof(crs)) == 0);
    TEST_ASSERT(memcmp(ram + dsdt + 87, s5, sizeof(s5)) == 0);
    /* MADT: two enabled LAPICs (IDs 0, 1), IOAPIC at 0xFEC00000 GSI 0, COM1 override. */
    u32 len = (u32)rd(madt + 4, 4);

    TEST_ASSERT(memcmp(ram + madt, "APIC", 4) == 0 && len == 44 + 16 + 12 + 10 && sum0(madt, len));
    TEST_ASSERT(rd(madt + 36, 4) == 0xFEE00000U && rd(madt + 40, 4) == 0);
    for (u32 i = 0; i < 2; i++) {
        u64 e = madt + 44 + 8 * i;

        TEST_ASSERT(ram[e] == 0 && ram[e + 1] == 8 && ram[e + 2] == i && ram[e + 3] == i &&
                    rd(e + 4, 4) == 1);
    }
    u64 io = madt + 60;

    TEST_ASSERT(ram[io] == 1 && ram[io + 1] == 12 && rd(io + 4, 4) == 0xFEC00000U && rd(io + 8, 4) == 0);
    TEST_ASSERT(ram[io + 12] == 2 && ram[io + 13] == 10 && ram[io + 15] == 4 &&
                rd(io + 16, 4) == 4 && rd(io + 20, 2) == 5);
    /* The tables sit in the e820 reserved hole, below 1 MB. */
    TEST_ASSERT(rsdp >= 0x9FC00 && dsdt + 87 + 14 <= 0x100000 && rsdp % 16 == 0);

    c.ncpus = 1;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(madt + 4, 4) == 44 + 8 + 12 + 10 && sum0(madt, 74));
    c.ncpus = X86_BOOT_MAX_CPUS;                       /* the most that fit before the DSDT */
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && sum0(madt, (u32)rd(madt + 4, 4)) &&
                sum0(dsdt, 87 + 14));
    TEST_ASSERT(madt + rd(madt + 4, 4) <= dsdt);

    /* an upcall GSI appends the HSM device after COM1, its GSI
     * patched in (5, not the template's 23: a wrong offset must show). */
    static const u8 hsm[54] = {
        0x10, 0x35, '_', 'S', 'B', '_', 0x5B, 0x82, 0x2E, 'H', 'S', 'M', '0',
        0x08, '_', 'H', 'I', 'D', 0x0D, 'H', 'Y', 'P', 'R', '0', '0', '0', '1', 0x00,
        0x08, '_', 'U', 'I', 'D', 0x00,
        0x08, '_', 'C', 'R', 'S', 0x11, 0x0E, 0x0A, 0x0B,
        0x89, 0x06, 0x00, 0x03, 0x01, 5, 0, 0, 0, 0x79, 0x00,
    };

    c = cfg();
    c.upcall_gsi = 5;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(dsdt + 4, 4) == 87 + 54 + 14 &&
                sum0(dsdt, 87 + 54 + 14));
    TEST_ASSERT(memcmp(ram + dsdt + 87, hsm, sizeof(hsm)) == 0);
    TEST_ASSERT(memcmp(ram + dsdt + 87 - sizeof(crs), crs, sizeof(crs)) == 0);   /* COM1 intact */
    TEST_ASSERT(memcmp(ram + dsdt + 87 + 54, s5, sizeof(s5)) == 0);

    /* a PCI window appends PCI0 last: bus 0-255, CF8-CFF, and
     * the window (here [0xD000_0000, 0xE000_0000), not the template's: a
     * wrong offset must show). Then its _PRT, inside the
     * Device: both package lengths grow by its 1673 bytes. */
    static const u8 pci[98] = {
        0x10, 0x4A, 0x6E, '_', 'S', 'B', '_', 0x5B, 0x82, 0x42, 0x6E, 'P', 'C', 'I', '0',
        0x08, '_', 'H', 'I', 'D', 0x0C, 0x41, 0xD0, 0x0A, 0x03,
        0x08, '_', 'U', 'I', 'D', 0x00, 0x08, '_', 'B', 'B', 'N', 0x00,
        0x08, '_', 'C', 'R', 'S', 0x11, 0x37, 0x0A, 0x34,
        0x88, 0x0D, 0x00, 0x02, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00,
        0x00, 0x01,
        0x47, 0x01, 0xF8, 0x0C, 0xF8, 0x0C, 0x01, 0x08,
        0x87, 0x17, 0x00, 0x00, 0x0C, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0xD0, 0xFF, 0xFF, 0xFF, 0xDF, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x10, 0x79, 0x00,
    };

    c = cfg();
    c.upcall_gsi = 5;
    c.pci_mmio_base = 0xD0000000U;
    c.pci_mmio_size = 0x10000000U;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(dsdt + 4, 4) == 87 + 54 + 14 + 98 + 1673 &&
                sum0(dsdt, 87 + 54 + 14 + 98 + 1673));
    TEST_ASSERT(memcmp(ram + dsdt + 87 + 54 + 14, pci, sizeof(pci)) == 0);
    TEST_ASSERT(dsdt + 87 + 54 + 14 + 98 + 1673 <= 0x100000);

    /* the routing, written out: INTA-INTD of slot s turn
     * through GSI 16-19 starting at 16 + s % 4; all four of
     * slot 30, the watchdog's, on GSI 20. */
    static const u8 prt_head[9] = { 0x08, '_', 'P', 'R', 'T', 0x12, 0x43, 0x68, 0x80 };
    const u64 t = dsdt + 87 + 54 + 14 + 98;
    int ok = memcmp(ram + t, prt_head, sizeof(prt_head)) == 0;

    for (u32 s = 0; s < 32; s++)
        for (u32 pin = 0; pin < 4; pin++) {
            const u8 want[13] = { 0x12, 12, 4, 0x0C, 0xFF, 0xFF, (u8)s, 0,
                                  0x0A, (u8)pin, 0x00, 0x0A, (u8)(s == 30 ? 20 : 16 + (s + pin) % 4) };
            ok = ok && memcmp(ram + t + 9 + (s * 4 + pin) * 13, want, 13) == 0;
        }
    TEST_ASSERT(ok);
    TEST_ASSERT(x86_boot_intx_gsi(0, 0) == 16 && x86_boot_intx_gsi(1, 3) == 16 &&
                x86_boot_intx_gsi(2, 1) == 19 && x86_boot_intx_gsi(31, 0) == 19 &&
                x86_boot_intx_gsi(30, 0) == 20 && x86_boot_intx_gsi(29, 0) == 17);

    /* a device model's VM gets the CMOS RTC its DM emulates: the DSDT
     * ends with PNP0B00 at ports 0x70-0x71, no IRQ (no alarm; with no
     * legacy PIC Linux takes none); the FADT drops "no CMOS RTC" and names
     * the century register. A static VM's tables (above) keep neither. */
    static const u8 rtc[43] = {
        0x10, 0x2A, 0x5C, '_', 'S', 'B', '_', 0x5B, 0x82, 0x22, 'R', 'T', 'C', '_',
        0x08, '_', 'H', 'I', 'D', 0x0C, 0x41, 0xD0, 0x0B, 0x00,
        0x08, '_', 'C', 'R', 'S', 0x11, 0x0D, 0x0A, 0x0A,
        0x47, 0x01, 0x70, 0x00, 0x70, 0x00, 0x01, 0x02, 0x79, 0x00,
    };
    const u32 n = 87 + 54 + 14 + 98 + 1673;

    TEST_ASSERT(ram[fadt + 108] == 0);
    c.rtc = 1;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(dsdt + 4, 4) == n + sizeof(rtc) &&
                sum0(dsdt, n + sizeof(rtc)) && memcmp(ram + dsdt + n, rtc, sizeof(rtc)) == 0);
    TEST_ASSERT(memcmp(ram + dsdt + 87 + 54 + 14, pci, sizeof(pci)) == 0);     /* PCI0 intact */
    TEST_ASSERT(rd(fadt + 109, 2) == (1U << 2) && ram[fadt + 108] == 0x32 && sum0(fadt, 276));
    TEST_ASSERT(dsdt + n + sizeof(rtc) <= 0x100000);
    /* without PCI0 it follows \_S5. */
    c.pci_mmio_size = 0;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(dsdt + 4, 4) == 87 + 54 + 14 + sizeof(rtc) &&
                memcmp(ram + dsdt + 87 + 54 + 14, rtc, sizeof(rtc)) == 0);
}

/* A VM with an ECAM window: the XSDT's third table is the MCFG, after
 * the DSDT, its one entry segment 0, bus 0 only, at the window; e820
 * reserves the window (Linux uses no MCFG ECAM it does not). Without one
 * neither is there. */
static void mcfg_case(void)
{
    struct x86_boot_cfg c = cfg();
    const u64 bp = X86_BOOT_PARAMS_GPA, ecam = 0xCFF00000U;

    c.pci_mmio_base = 0xD0000000U;
    c.pci_mmio_size = 0x10000000U;
    c.ecam_gpa = ecam;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    u64 xsdt = rd(X86_BOOT_ACPI_GPA + 24, 8), fadt = rd(xsdt + 36, 8);
    u64 dsdt = rd(fadt + 140, 8), mcfg = rd(xsdt + 52, 8);
    u32 dlen = (u32)rd(dsdt + 4, 4);

    TEST_ASSERT(rd(xsdt + 4, 4) == 36 + 24 && sum0(xsdt, 36 + 24) && rd(xsdt + 44, 8) == fadt + 0x120);
    TEST_ASSERT(mcfg >= dsdt + dlen && mcfg < dsdt + dlen + 16 && mcfg % 16 == 0 &&
                mcfg + 60 <= 0x100000);
    if (mcfg < X86_BOOT_ACPI_GPA || mcfg + 60 > 0x100000)
        return;                                                      /* none to read */
    TEST_ASSERT(memcmp(ram + mcfg, "MCFG", 4) == 0 && rd(mcfg + 4, 4) == 60 && ram[mcfg + 8] == 1 &&
                sum0(mcfg, 60));
    TEST_ASSERT(rd(mcfg + 36, 8) == 0);                              /* reserved */
    TEST_ASSERT(rd(mcfg + 44, 8) == ecam && rd(mcfg + 52, 2) == 0 && ram[mcfg + 54] == 0 &&
                ram[mcfg + 55] == 0 && rd(mcfg + 56, 4) == 0);
    TEST_ASSERT(sum0(dsdt, dlen));                                   /* the DSDT intact */
    TEST_ASSERT(ram[bp + 0x1E8] == 4 && rd(bp + 0x2F8, 8) == 0x100000 && rd(bp + 0x308, 4) == 1);
    TEST_ASSERT(rd(bp + 0x30C, 8) == ecam && rd(bp + 0x314, 8) == 0x100000 && rd(bp + 0x31C, 4) == 2);
    TEST_ASSERT(X86_BOOT_ECAM_SIZE == 0x100000U &&
                X86_BOOT_ECAM_GPA + X86_BOOT_ECAM_SIZE == X86_BOOT_PCI_MMIO);
    /* right below the window fits; so does right after RAM */
    c.ecam_gpa = c.ram_size;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(xsdt + 52, 8) == mcfg && rd(mcfg + 44, 8) == c.ram_size);
    /* none: two tables, three e820 entries, no MCFG past the DSDT */
    c.ecam_gpa = 0;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(xsdt + 4, 4) == 52 && sum0(xsdt, 52) &&
                ram[bp + 0x1E8] == 3 && memcmp(ram + mcfg, "MCFG", 4) != 0);
}

/* Each rejected image or layout writes nothing. */
static void reject(int want, struct x86_boot_cfg *c)
{
    TEST_ASSERT(x86_boot_build(ram, c) == want);
    TEST_ASSERT(rd(X86_BOOT_PARAMS_GPA + 0x202, 4) == 0xA5A5A5A5U &&
                ram[X86_BOOT_CMDLINE_GPA] == 0xA5 && ram[X86_BOOT_ACPI_GPA] == 0xA5);
}

static void reject_case(void)
{
    struct x86_boot_cfg c = cfg();
    char longline[2100];

    stage(); wr(BZ + 0x202, 0x53726449U, 4); reject(-1, &c);            /* not "HdrS" */
    stage(); wr(BZ + 0x206, 0x020B, 2); reject(-1, &c);                 /* protocol 2.11 */
    stage(); wr(BZ + 0x211, 0x00, 1); reject(-1, &c);                   /* loads low */
    stage(); wr(BZ + 0x201, 0x90, 1); reject(-2, &c);                   /* header past 0x290 */
    /* a PCI window over RAM, over the I/O APIC, past 4 GB, or
     * wrapping; from the end of RAM right up to the I/O APIC fits. */
    c.pci_mmio_base = c.ram_size - 0x1000; c.pci_mmio_size = 0x2000;
    stage(); reject(-2, &c);
    c.pci_mmio_base = 0xF0000000U; c.pci_mmio_size = 0x0EC00001U;
    stage(); reject(-2, &c);
    c.pci_mmio_base = 0xF0000000U; c.pci_mmio_size = 0x10000001U;
    stage(); reject(-2, &c);
    c.pci_mmio_base = ~0ULL - 0xFFF; c.pci_mmio_size = 0x2000;
    stage(); reject(-2, &c);
    c.pci_mmio_base = c.ram_size; c.pci_mmio_size = 0xFEC00000U - c.ram_size;
    stage(); TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    /* an ECAM window without PCI0, over RAM, not 1 MB aligned, over the
     * PCI window or past it, or reaching into it */
    c = cfg();
    c.pci_mmio_base = 0xC0000000U;
    c.ecam_gpa = 0xBFF00000U;
    stage(); reject(-2, &c);
    c.pci_mmio_size = 0x10000000U;
    c.ecam_gpa = c.ram_size - 0x100000U;
    stage(); reject(-2, &c);
    c.ecam_gpa = 0xBFE80000U;
    stage(); reject(-2, &c);
    c.ecam_gpa = 0xC0000000U;
    stage(); reject(-2, &c);
    c.ecam_gpa = 0xE0000000U;
    stage(); reject(-2, &c);
    c.ecam_gpa = ~0ULL - 0xFFFFFULL;
    stage(); reject(-2, &c);
    c.pci_mmio_base = 0xC0080000U;
    c.ecam_gpa = 0xC0000000U;
    stage(); reject(-2, &c);
    c = cfg();
    stage(); c.initrd_gpa = X86_BOOT_KERNEL_GPA + 0x80000; reject(-2, &c); /* initrd in init_size */
    c = cfg();
    /* A relocatable kernel decompresses at max(align_up(16 MB), pref_address). */
    stage(); wr(BZ + 0x258, 20ULL << 20, 8); c.initrd_gpa = 20ULL << 20; reject(-2, &c);
    stage(); wr(BZ + 0x258, 20ULL << 20, 8); c.initrd_gpa = 21ULL << 20;
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    c = cfg();
    c.initrd_gpa = (32ULL << 20) + 0x80000;
    stage(); TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    stage(); wr(BZ + 0x230, 32ULL << 20, 4); reject(-2, &c);            /* aligned up to 32 MB */
    c = cfg();
    /* Not relocatable: only a kernel built for 16 MB can be placed. */
    stage(); wr(BZ + 0x234, 0, 1); wr(BZ + 0x258, 0x100000, 8); reject(-1, &c);
    stage(); wr(BZ + 0x234, 0, 1); wr(BZ + 0x258, X86_BOOT_KERNEL_GPA, 8);
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    stage(); c.initrd_gpa = RAM - 0x800; reject(-2, &c);                /* initrd past RAM */
    c = cfg();
    stage(); wr(BZ + 0x260, (u32)RAM, 4); reject(-2, &c);               /* init_size past RAM */
    stage_at(X86_BOOT_KERNEL_GPA); c.bzimage_gpa = X86_BOOT_KERNEL_GPA; reject(-2, &c); /* under the copy */
    c = cfg();
    stage_at(RAM - 0x2000); c.bzimage_gpa = RAM - 0x2000;
    wr(RAM - 0x2000 + 0x1F4, 0x200, 4); reject(-2, &c);                 /* kernel past RAM */
    stage(); c.bzimage_gpa = RAM - 0x100; reject(-2, &c);               /* header past RAM */
    c = cfg();
    stage(); c.upcall_gsi = X86_BOOT_GSI_MAX; reject(-2, &c);           /* past the vIOAPIC */
    c = cfg();
    memset(longline, 'a', sizeof(longline) - 1);
    longline[sizeof(longline) - 1] = '\0';
    stage(); c.cmdline = longline; reject(-3, &c);                       /* our own limit */
    longline[1000] = '\0';
    stage(); wr(BZ + 0x238, 255, 4); reject(-3, &c);                    /* the kernel's limit */
    stage(); wr(BZ + 0x238, 2048, 4);
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    /* The longest line that fits the widest numbers, and one byte more. */
    c.tsc_khz = ~0ULL; c.vm_id = ~0U;
    memset(longline, 'a', sizeof(longline));
    longline[X86_BOOT_CMDLINE_MAX - 53U] = '\0';
    stage(); TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    TEST_ASSERT(strlen((char *)ram + X86_BOOT_CMDLINE_GPA) == X86_BOOT_CMDLINE_MAX - 1U);
    TEST_ASSERT(strcmp((char *)ram + X86_BOOT_CMDLINE_GPA + X86_BOOT_CMDLINE_MAX - 53U,
                       " tsc_early_khz=18446744073709551615 hv.vm=4294967295") == 0);
    longline[X86_BOOT_CMDLINE_MAX - 53U] = 'a';
    longline[X86_BOOT_CMDLINE_MAX - 52U] = '\0';
    stage(); reject(-3, &c);
    c = cfg();
    c.ncpus = 0;
    stage(); reject(-2, &c);                                            /* no CPU */
    c.ncpus = X86_BOOT_MAX_CPUS + 1U;
    stage(); reject(-2, &c);                                            /* MADT overflow */
    c = cfg();
    /* pref_address near 2^64: the working area must not wrap past the checks. */
    stage(); wr(BZ + 0x258, ~0ULL - 0xFFFFFULL, 8); c.initrd_gpa = 20ULL << 20; reject(-2, &c);
    c = cfg();
}

static void placement_case(void)
{
    struct x86_boot_cfg c = cfg();
    const u64 bp = X86_BOOT_PARAMS_GPA;

    /* An initrd below the kernel is fine. */
    c.initrd_gpa = 8ULL << 20;
    stage();
    TEST_ASSERT(x86_boot_build(ram, &c) == 0 && rd(bp + 0x218, 4) == (8ULL << 20));
    /* A payload whose copy ends inside the staged setup area: the header in
     * boot_params is still the image's, copied before the kernel. */
    c = cfg();
    stage();
    wr(BZ + 0x1F4, ((16ULL << 20) + 0x300U) / 16U, 4);
    TEST_ASSERT(x86_boot_build(ram, &c) == 0);
    TEST_ASSERT(rd(bp + 0x202, 4) == 0x53726448U && rd(bp + 0x260, 4) == 0x100000U);
}

int main(void)
{
    ram = calloc(1, RAM);
    if (!ram)
        return 1;
    build_case();
    acpi_case();
    mcfg_case();
    reject_case();
    placement_case();
    free(ram);
    printf("x86_boot %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

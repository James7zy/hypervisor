/* SPDX-License-Identifier: BSD-3-Clause */
/* x86 Linux boot builder: see x86_boot.h. */
#include "x86_boot.h"

/* boot_params / setup header offsets (asm/bootparam.h). */
#define BP_ACPI_RSDP   0x070
#define BP_E820_N      0x1E8
#define BP_HDR         0x1F1
#define BP_SETUP_SECTS 0x1F1
#define BP_SYSSIZE     0x1F4
#define BP_JUMP        0x200
#define BP_MAGIC       0x202           /* "HdrS" */
#define BP_VERSION     0x206
#define BP_LOADER      0x210
#define BP_LOADFLAGS   0x211
#define BP_CODE32      0x214
#define BP_RAMDISK     0x218
#define BP_RAMDISK_SZ  0x21C
#define BP_CMDLINE     0x228
#define BP_ALIGN       0x230
#define BP_RELOCATABLE 0x234
#define BP_CMDLINE_SZ  0x238
#define BP_PREF        0x258
#define BP_INIT_SIZE   0x260
#define BP_HDR_END     0x290
#define BP_E820        0x2D0
#define LOADED_HIGH    0x01
#define IOAPIC_GPA     0xFEC00000U     /* the MADT's; a PCI window ends below */

static void put(u8 *p, u64 v, u32 n) { for (u32 i = 0; i < n; i++) p[i] = (u8)(v >> (8 * i)); }
static u64 get(const u8 *p, u32 n)
{
    u64 v = 0;

    for (u32 i = n; i-- > 0;)
        v = (v << 8) | p[i];
    return v;
}

static void checksum(u8 *t, u32 len, u32 at)
{
    u8 s = 0;

    t[at] = 0;
    for (u32 i = 0; i < len; i++)
        s = (u8)(s + t[i]);
    t[at] = (u8)-s;
}

/* An ACPI table header (36 bytes); the checksum is set by checksum(). */
static void hdr(u8 *t, const char *sig, u32 len, u8 rev)
{
    __builtin_memset(t, 0, len);
    __builtin_memcpy(t, sig, 4);
    put(t + 4, len, 4);
    t[8] = rev;
    __builtin_memcpy(t + 10, "HVRSCH", 6);           /* OEM ID */
    __builtin_memcpy(t + 16, "HV-X86  ", 8);         /* OEM table ID */
    put(t + 24, 1, 4);
    __builtin_memcpy(t + 28, "HVRS", 4);             /* creator */
    put(t + 32, 1, 4);
}

/*
 * The DSDT's AML (iasl 2023 output). HW-reduced mode leaves Linux no legacy
 * IRQs, so COM1's IRQ 4 must come from an ACPI device, as on a real PC:
 *   Scope (\_SB) { Device (COM1) {
 *       Name (_HID, EisaId ("PNP0501"))  Name (_UID, One)
 *       Name (_CRS, ResourceTemplate () {
 *           IO (Decode16, 0x03F8, 0x03F8, 0x01, 0x08)  IRQNoFlags () {4} }) } }
 */
static const u8 dsdt_aml[] = {
    0x10, 0x32, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x2B, 0x43, 0x4F, 0x4D, 0x31,
    0x08, 0x5F, 0x48, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x05, 0x01,
    0x08, 0x5F, 0x55, 0x49, 0x44, 0x01,
    0x08, 0x5F, 0x43, 0x52, 0x53, 0x11, 0x10, 0x0A, 0x0D,
    0x47, 0x01, 0xF8, 0x03, 0xF8, 0x03, 0x01, 0x08, 0x22, 0x10, 0x00, 0x79, 0x00,
};

/*
 * the Service VM's HSM device, a second \_SB scope after COM1.
 * The hsm module finds it by _HID and takes its IRQ (iasl 2023 output):
 *   Scope (\_SB) { Device (HSM0) {
 *       Name (_HID, "HYPR0001")  Name (_UID, Zero)
 *       Name (_CRS, ResourceTemplate () {
 *           Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) {23} }) } }
 * The GSI (u32 at HSM_AML_GSI) is the VM's upcall line. Linux takes an
 * extended Interrupt() as written (COM1's IRQNoFlags() needed the ISO).
 */
static const u8 hsm_aml[] = {
    0x10, 0x35, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x2E, 0x48, 0x53, 0x4D, 0x30,
    0x08, 0x5F, 0x48, 0x49, 0x44, 0x0D, 0x48, 0x59, 0x50, 0x52, 0x30, 0x30, 0x30, 0x31, 0x00,
    0x08, 0x5F, 0x55, 0x49, 0x44, 0x00,
    0x08, 0x5F, 0x43, 0x52, 0x53, 0x11, 0x0E, 0x0A, 0x0B,
    0x89, 0x06, 0x00, 0x03, 0x01, 0x17, 0x00, 0x00, 0x00, 0x79, 0x00,
};
#define HSM_AML_GSI 48U

/*
 * S5 for every Linux VM, so poweroff writes the FADT's
 * SLEEP_CONTROL_REG instead of halting (iasl 2023 output):
 *   Name (\_S5, Package (0x04) { 0x05, 0x05, Zero, Zero })
 */
static const u8 s5_aml[] = {
    0x08, 0x5F, 0x53, 0x35, 0x5F, 0x12, 0x08, 0x04, 0x0A, 0x05, 0x0A, 0x05, 0x00, 0x00,
};

/*
 * the PCI host bridge of a VM with a PCI window, a third \_SB
 * scope (iasl 2023 output):
 *   Scope (\_SB) { Device (PCI0) {
 *       Name (_HID, EisaId ("PNP0A03"))  Name (_UID, Zero)  Name (_BBN, Zero)
 *       Name (_CRS, ResourceTemplate () {
 *           WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,
 *                          0x0000, 0x0000, 0x00FF, 0x0000, 0x0100)
 *           IO (Decode16, 0x0CF8, 0x0CF8, 0x01, 0x08)
 *           DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed,
 *                        NonCacheable, ReadWrite, 0x00000000, 0xC0000000,
 *                        0xFEBFFFFF, 0x00000000, 0x3EC00000) }) } }
 * The window's minimum, maximum and length (u32s at PCI_AML_MIN / _MAX /
 * _LEN) are the VM's. The Device ends the template: prt() appends its
 * _PRT there and both package lengths (2-byte, at PCI_AML_SCOPE_LEN and
 * PCI_AML_DEV_LEN) grow by PRT_LEN.
 */
static const u8 pci_aml[] = {
    0x10, 0x41, 0x06, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x49, 0x05, 0x50, 0x43,
    0x49, 0x30, 0x08, 0x5F, 0x48, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x0A, 0x03, 0x08,
    0x5F, 0x55, 0x49, 0x44, 0x00, 0x08, 0x5F, 0x42, 0x42, 0x4E, 0x00, 0x08, 0x5F,
    0x43, 0x52, 0x53, 0x11, 0x37, 0x0A, 0x34, 0x88, 0x0D, 0x00, 0x02, 0x0C, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x01, 0x47, 0x01, 0xF8,
    0x0C, 0xF8, 0x0C, 0x01, 0x08, 0x87, 0x17, 0x00, 0x00, 0x0C, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0xFF, 0xFF, 0xBF, 0xFE, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xC0, 0x3E, 0x79, 0x00,
};
/*
 * a device model's CMOS RTC, a last \_SB scope; no IRQ: no alarm, and
 * with no legacy PIC Linux takes none (iasl 2023 output):
 *   Scope (\_SB) { Device (RTC) {
 *       Name (_HID, EisaId ("PNP0B00"))
 *       Name (_CRS, ResourceTemplate () { IO (Decode16, 0x0070, 0x0070, 0x01, 0x02) }) } }
 */
static const u8 rtc_aml[] = {
    0x10, 0x2A, 0x5C, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x22, 0x52, 0x54, 0x43, 0x5F,
    0x08, 0x5F, 0x48, 0x49, 0x44, 0x0C, 0x41, 0xD0, 0x0B, 0x00,
    0x08, 0x5F, 0x43, 0x52, 0x53, 0x11, 0x0D, 0x0A, 0x0A,
    0x47, 0x01, 0x70, 0x00, 0x70, 0x00, 0x01, 0x02, 0x79, 0x00,
};
#define RTC_CENTURY 0x32U   /* the century's CMOS register (the DM's vrtc.c) */

#define PCI_AML_MIN 80U
#define PCI_AML_MAX 84U
#define PCI_AML_LEN 92U
#define PCI_AML_SCOPE_LEN 1U
#define PCI_AML_DEV_LEN   9U

/* Name (_PRT, Package () { Package () { slot << 16 | 0xFFFF,
 * pin, Zero, GSI }, ... }), every slot and pin, x86_boot_intx_gsi's line.
 * Longhand AML (a byte prefix even for 0 and 1) keeps each entry 13 bytes. */
#define PRT_ENTRY 13U
#define PRT_LEN   (9U + X86_BOOT_PCI_SLOTS * 4U * PRT_ENTRY)
_Static_assert(sizeof(pci_aml) - PCI_AML_SCOPE_LEN + PRT_LEN <= 4095U &&
               X86_BOOT_PCI_SLOTS * 4U <= 255U, "a 2-byte PkgLength, a byte NumElements");

/* A 2-byte AML PkgLength: up to 4095. */
static void pkglen2(u8 *p, u32 len)
{
    p[0] = (u8)(0x40U | (len & 0xFU));
    p[1] = (u8)(len >> 4);
}

static void prt(u8 *e)
{
    e[0] = 0x08;                                      /* NameOp */
    __builtin_memcpy(e + 1, "_PRT", 4);
    e[5] = 0x12;                                      /* PackageOp */
    pkglen2(e + 6, PRT_LEN - 6U);
    e[8] = (u8)(X86_BOOT_PCI_SLOTS * 4U);
    e += 9;
    for (u32 s = 0; s < X86_BOOT_PCI_SLOTS; s++)
        for (u32 pin = 0; pin < 4U; pin++, e += PRT_ENTRY) {
            e[0] = 0x12; e[1] = PRT_ENTRY - 1U; e[2] = 4;
            e[3] = 0x0C;                              /* DWordPrefix */
            put(e + 4, s << 16 | 0xFFFFU, 4);
            e[8] = 0x0A; e[9] = (u8)pin;              /* BytePrefix */
            e[10] = 0x00;                             /* source: Zero, a GSI */
            e[11] = 0x0A; e[12] = (u8)x86_boot_intx_gsi(s, pin);
        }
}

#define MCFG_LEN 60U   /* the header, 8 reserved bytes, one 16-byte entry */

/* RSDP, XSDT, FADT (HW-reduced), MADT, DSDT, at X86_BOOT_ACPI_GPA, then
 * the MCFG of a VM with an ECAM window. */
static void acpi(u8 *ram, const struct x86_boot_cfg *c)
{
    const u64 rsdp = X86_BOOT_ACPI_GPA, xsdt = rsdp + 0x40, fadt = xsdt + 0x40,
              madt = fadt + 0x120, dsdt = madt + 0x100;
    u32 nt = c->ecam_gpa != 0U ? 3U : 2U;            /* the XSDT's tables */
    u8 *p = ram + rsdp;

    __builtin_memset(p, 0, 36);
    __builtin_memcpy(p, "RSD PTR ", 8);
    __builtin_memcpy(p + 9, "HVRSCH", 6);
    p[15] = 2;                                        /* ACPI 2.0+ */
    put(p + 20, 36, 4);
    put(p + 24, xsdt, 8);
    checksum(p, 20, 8);
    checksum(p, 36, 32);

    p = ram + xsdt;
    hdr(p, "XSDT", 36 + 8 * nt, 1);
    put(p + 36, fadt, 8);
    put(p + 44, madt, 8);

    p = ram + fadt;
    hdr(p, "FACP", 276, 6);
    put(p + 40, dsdt, 4);
    put(p + 46, 9, 2);                                /* SCI_INT: no device */
    /* IAPC_BOOT_ARCH: no VGA; no CMOS RTC unless a device model has one;
     * no 8042, no legacy devices. */
    put(p + 109, (1U << 2) | (c->rtc != 0U ? 0U : 1U << 5), 2);
    p[108] = c->rtc != 0U ? (u8)RTC_CENTURY : 0U;    /* CENTURY */
    put(p + 112, (1U << 20) | (1U << 10), 4);         /* HW_REDUCED_ACPI, RESET_REG_SUP */
    p[116] = 1; p[117] = 8; p[119] = 1;               /* RESET_REG: SystemIO, byte */
    put(p + 120, 0xCF9, 8);
    p[128] = 6;                                       /* RESET_VALUE: hard reset */
    /* SLEEP_CONTROL_REG and SLEEP_STATUS_REG: SystemIO, byte. */
    p[244] = 1; p[245] = 8; p[247] = 1;
    put(p + 248, X86_BOOT_SLEEP_PORT, 8);
    p[256] = 1; p[257] = 8; p[259] = 1;
    put(p + 260, X86_BOOT_SLEEP_PORT + 1U, 8);
    p[131] = 0;                                       /* minor version */
    put(p + 140, dsdt, 8);                            /* X_DSDT */
    checksum(p, 276, 9);

    p = ram + madt;
    u32 ncpus = c->ncpus, len = 44 + 8 * ncpus + 12 + 10;

    hdr(p, "APIC", len, 4);
    put(p + 36, 0xFEE00000U, 4);
    put(p + 40, 0, 4);                                /* no 8259 (PCAT_COMPAT 0) */
    u8 *e = p + 44;

    for (u32 i = 0; i < ncpus; i++, e += 8) {         /* processor local APIC */
        e[0] = 0; e[1] = 8; e[2] = (u8)i; e[3] = (u8)i;
        put(e + 4, 1, 4);                             /* enabled */
    }
    e[0] = 1; e[1] = 12; e[2] = 0; e[3] = 0;          /* I/O APIC, ID 0 */
    put(e + 4, IOAPIC_GPA, 4);
    put(e + 8, 0, 4);                                 /* GSI base */
    e += 12;
    /* ISA IRQ 4 (COM1) = GSI 4, edge, active high: without a legacy PIC
     * Linux would otherwise program it as a PCI-style level line. */
    e[0] = 2; e[1] = 10; e[2] = 0; e[3] = 4;
    put(e + 4, 4, 4);
    put(e + 8, 0x5, 2);                               /* high, edge */
    checksum(p, len, 9);

    p = ram + dsdt;
    len = 36 + sizeof(dsdt_aml) + (c->upcall_gsi != 0U ? sizeof(hsm_aml) : 0U) +
          sizeof(s5_aml) + (c->pci_mmio_size != 0U ? sizeof(pci_aml) + PRT_LEN : 0U) +
          (c->rtc != 0U ? sizeof(rtc_aml) : 0U);
    hdr(p, "DSDT", len, 2);                           /* zeroes the table: first */
    e = p + 36;
    __builtin_memcpy(e, dsdt_aml, sizeof(dsdt_aml));
    e += sizeof(dsdt_aml);
    if (c->upcall_gsi != 0U) {
        __builtin_memcpy(e, hsm_aml, sizeof(hsm_aml));
        put(e + HSM_AML_GSI, c->upcall_gsi, 4);
        e += sizeof(hsm_aml);
    }
    __builtin_memcpy(e, s5_aml, sizeof(s5_aml));
    e += sizeof(s5_aml);
    if (c->pci_mmio_size != 0U) {
        __builtin_memcpy(e, pci_aml, sizeof(pci_aml));
        put(e + PCI_AML_MIN, c->pci_mmio_base, 4);
        put(e + PCI_AML_MAX, c->pci_mmio_base + c->pci_mmio_size - 1U, 4);
        put(e + PCI_AML_LEN, c->pci_mmio_size, 4);
        pkglen2(e + PCI_AML_SCOPE_LEN, sizeof(pci_aml) - PCI_AML_SCOPE_LEN + PRT_LEN);
        pkglen2(e + PCI_AML_DEV_LEN, sizeof(pci_aml) - PCI_AML_DEV_LEN + PRT_LEN);
        prt(e + sizeof(pci_aml));
        e += sizeof(pci_aml) + PRT_LEN;
    }
    if (c->rtc != 0U)
        __builtin_memcpy(e, rtc_aml, sizeof(rtc_aml));
    checksum(p, len, 9);

    /* The MCFG past the DSDT: segment 0, bus 0 only (base: bus 0's). */
    if (c->ecam_gpa != 0U) {
        u64 mcfg = (dsdt + len + 15U) & ~15ULL;

        p = ram + mcfg;
        hdr(p, "MCFG", MCFG_LEN, 1);
        put(p + 44, c->ecam_gpa, 8);
        checksum(p, MCFG_LEN, 9);
        put(ram + xsdt + 52, mcfg, 8);
    }
    checksum(ram + xsdt, 36 + 8 * nt, 9);
}

/* Decimal `v` at `s` (no terminator); returns the digits written. */
static u32 dec(char *s, u64 v)
{
    char t[20];
    u32 n = 0;

    do {
        t[n++] = (char)('0' + v % 10U);
        v /= 10U;
    } while (v != 0U);
    for (u32 i = 0; i < n; i++)
        s[i] = t[n - 1U - i];
    return n;
}

int x86_boot_build(u8 *ram, const struct x86_boot_cfg *c)
{
    const u8 *bz = ram + c->bzimage_gpa;
    u8 *bp = ram + X86_BOOT_PARAMS_GPA;

    if (c->bzimage_gpa + BP_HDR_END > c->ram_size)
        return -2;
    if (get(bz + BP_MAGIC, 4) != 0x53726448U || get(bz + BP_VERSION, 2) < 0x020CU ||
        (bz[BP_LOADFLAGS] & LOADED_HIGH) == 0U)
        return -1;
    u64 pref = get(bz + BP_PREF, 8), align = get(bz + BP_ALIGN, 4);
    u64 start = X86_BOOT_KERNEL_GPA;

    if (bz[BP_RELOCATABLE] != 0U && align != 0U && (align & (align - 1U)) == 0U) {
        /* head_64.S decompresses at max(align_up(load), pref_address). */
        start = (start + align - 1U) & ~(align - 1U);
        if (pref > start)
            start = pref;
    } else if (pref != X86_BOOT_KERNEL_GPA) {
        return -1;
    }
    u32 sects = bz[BP_SETUP_SECTS] != 0U ? bz[BP_SETUP_SECTS] : 4U;
    u64 off = (sects + 1ULL) * 512U, size = get(bz + BP_SYSSIZE, 4) * 16ULL;
    u64 init = get(bz + BP_INIT_SIZE, 4);
    u32 hend = 0x202U + bz[BP_JUMP + 1];

    if (start >= c->ram_size || init > c->ram_size - start)    /* no wrap on pref */
        return -2;
    u64 end = start + init;

    if (end < X86_BOOT_KERNEL_GPA + size)
        end = X86_BOOT_KERNEL_GPA + size;
    /* A PCI window lies past RAM and below the I/O APIC, which the MADT
     * puts at IOAPIC_GPA (and the AML holds u32s). */
    if (c->pci_mmio_size != 0U && (c->pci_mmio_base < c->ram_size ||
                                   c->pci_mmio_base + c->pci_mmio_size > IOAPIC_GPA ||
                                   c->pci_mmio_base + c->pci_mmio_size < c->pci_mmio_base))
        return -2;
    /* An ECAM window is PCI0's, past RAM, wholly below PCI0's window. */
    if (c->ecam_gpa != 0U && (c->pci_mmio_size == 0U || (c->ecam_gpa & (X86_BOOT_ECAM_SIZE - 1U)) != 0U ||
                              c->ecam_gpa < c->ram_size || c->ecam_gpa > c->pci_mmio_base ||
                              c->pci_mmio_base - c->ecam_gpa < X86_BOOT_ECAM_SIZE))
        return -2;
    /* [start, end) is the kernel's working area: it must stay clear of the
     * initrd, which Linux uses in place. The copy below needs the staged
     * image above where the kernel lands. */
    if (c->ncpus == 0U || c->ncpus > X86_BOOT_MAX_CPUS || c->upcall_gsi >= X86_BOOT_GSI_MAX ||
        hend > BP_HDR_END || c->bzimage_gpa + off + size > c->ram_size ||
        c->bzimage_gpa + off < X86_BOOT_KERNEL_GPA + size ||
        c->initrd_gpa + c->initrd_size > c->ram_size || end > c->ram_size ||
        (c->initrd_size != 0U && end > c->initrd_gpa && X86_BOOT_KERNEL_GPA < c->initrd_gpa + c->initrd_size))
        return -2;

    char *cl = (char *)ram + X86_BOOT_CMDLINE_GPA;
    u32 n = 0;

    while (c->cmdline[n] != '\0' && n < X86_BOOT_CMDLINE_MAX)
        n++;
    /* Room for " tsc_early_khz=" (15) and 20 digits, " hv.vm=" (7) and 10
     * digits, and the terminator. */
    if (n + 53U > X86_BOOT_CMDLINE_MAX || (get(bz + BP_CMDLINE_SZ, 4) != 0U &&
                                           n + 53U > get(bz + BP_CMDLINE_SZ, 4)))
        return -3;
    __builtin_memcpy(cl, c->cmdline, n);
    __builtin_memcpy(cl + n, " tsc_early_khz=", 15);
    n += 15U + dec(cl + n + 15, c->tsc_khz);
    __builtin_memcpy(cl + n, " hv.vm=", 7);
    n += 7U + dec(cl + n + 7, c->vm_id);
    cl[n] = '\0';

    /* The header first: a payload ending in the staged setup area would
     * overwrite it. */
    __builtin_memset(bp, 0, 4096);
    __builtin_memcpy(bp + BP_HDR, bz + BP_HDR, hend - BP_HDR);
    __builtin_memcpy(ram + X86_BOOT_KERNEL_GPA, bz + off, size);
    bp[BP_LOADER] = 0xFF;                             /* undefined loader */
    put(bp + BP_CODE32, X86_BOOT_KERNEL_GPA, 4);
    put(bp + BP_RAMDISK, c->initrd_gpa, 4);
    put(bp + BP_RAMDISK_SZ, c->initrd_size, 4);
    put(bp + BP_CMDLINE, X86_BOOT_CMDLINE_GPA, 4);
    put(bp + BP_ACPI_RSDP, X86_BOOT_ACPI_GPA, 8);
    /* e820: low RAM, the BIOS hole (EBDA, ACPI tables), RAM from 1 MB;
     * then the ECAM window, reserved. */
    static const u64 low_end = 0x9FC00ULL;
    u8 *e = bp + BP_E820;

    put(e, 0, 8);            put(e + 8, low_end, 8);                 put(e + 16, 1, 4);
    put(e + 20, low_end, 8); put(e + 28, 0x100000ULL - low_end, 8);  put(e + 36, 2, 4);
    put(e + 40, 0x100000ULL, 8); put(e + 48, c->ram_size - 0x100000ULL, 8); put(e + 56, 1, 4);
    bp[BP_E820_N] = 3;
    if (c->ecam_gpa != 0U) {
        put(e + 60, c->ecam_gpa, 8); put(e + 68, X86_BOOT_ECAM_SIZE, 8); put(e + 76, 2, 4);
        bp[BP_E820_N] = 4;
    }
    acpi(ram, c);
    return 0;
}

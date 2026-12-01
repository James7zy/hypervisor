/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0039: a write-only flattened device tree builder (version 17) and the
 * ARM guest tree the DM gives a VM it launches -- the nodes
 * guest/qemu_virt.dts gives VM2 (HV_VM=2), with the DM's RAM in the
 * memory node.
 * ponytail: write-only; read or edit a tree (passthrough, a user DTB)
 * -> evaluate libfdt then. */
#include <stdio.h>
#include <string.h>
#include "guest_layout.h"

#define FDT_MAGIC       0xD00DFEEDU
#define FDT_BEGIN_NODE  1U
#define FDT_END_NODE    2U
#define FDT_PROP        3U
#define FDT_END         9U
#define FDT_HDR_SIZE    40U
#define FDT_STRUCT_OFF  (FDT_HDR_SIZE + 16U)    /* after one empty rsvmap entry */

#define PH_GIC  1U
#define PH_CLK  2U

struct fdt {
    uint8_t *buf;
    size_t cap, off;
    char strs[2048];        /* property names: ~1.7 KB with all 32 virtio slots */
    size_t slen;
    int err;
};

static void be32_at(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Append n bytes (NULL: zeros) and pad to a 4-byte boundary. */
static void put(struct fdt *f, const void *p, size_t n)
{
    size_t padded = (n + 3U) & ~(size_t)3U;

    if (f->err || padded > f->cap - f->off) {
        f->err = 1;
        return;
    }
    memset(f->buf + f->off, 0, padded);
    if (p != NULL)
        memcpy(f->buf + f->off, p, n);
    f->off += padded;
}

static void put32(struct fdt *f, uint32_t v)
{
    uint8_t b[4];

    be32_at(b, v);
    put(f, b, 4);
}

/* Property names are not deduplicated: a few KB of strings at most. */
static uint32_t name_off(struct fdt *f, const char *name)
{
    size_t n = strlen(name) + 1;

    if (n > sizeof(f->strs) - f->slen) {
        f->err = 1;
        return 0;
    }
    memcpy(f->strs + f->slen, name, n);
    f->slen += n;
    return (uint32_t)(f->slen - n);
}

static void begin(struct fdt *f, const char *name)
{
    put32(f, FDT_BEGIN_NODE);
    put(f, name, strlen(name) + 1);
}

static void end(struct fdt *f)
{
    put32(f, FDT_END_NODE);
}

static void prop(struct fdt *f, const char *name, const void *data, size_t len)
{
    put32(f, FDT_PROP);
    put32(f, (uint32_t)len);
    put32(f, name_off(f, name));
    put(f, data, len);
}

/* A string literal, or a string list written with embedded NULs. */
#define PROP_STR(f, name, lit)  prop(f, name, lit, sizeof(lit))

static void prop_cells(struct fdt *f, const char *name, const uint32_t *c, size_t n)
{
    uint8_t b[16 * 4];

    if (n > 16) {
        f->err = 1;
        return;
    }
    for (size_t i = 0; i < n; i++)
        be32_at(b + 4 * i, c[i]);
    prop(f, name, b, 4 * n);
}

static void prop_u32(struct fdt *f, const char *name, uint32_t v)
{
    prop_cells(f, name, &v, 1);
}

#define HI(x) ((uint32_t)((uint64_t)(x) >> 32))
#define LO(x) ((uint32_t)(x))

size_t guest_fdt_build(void *buf, size_t cap, const struct guest_dt *dt)
{
    struct fdt f = { .buf = buf, .cap = cap, .off = FDT_STRUCT_OFF };
    char name[32];

    /* RAM must at least reach past the DTB's 2 MB. */
    if (cap < FDT_STRUCT_OFF || dt->ram_size > GUEST_RAM_MAX ||
        dt->ram_size < GUEST_DTB_IPA - GUEST_RAM_BASE + GUEST_DTB_MAX ||
        dt->nr_vcpus == 0 || dt->nr_vcpus > 8 || dt->initrd_end < dt->initrd_start ||
        (GUEST_VIRTIO_SLOTS < 64 && (dt->virtio_slots >> GUEST_VIRTIO_SLOTS) != 0))
        return 0;
    memset(buf, 0, FDT_STRUCT_OFF);      /* header (filled last) + rsvmap terminator */

    begin(&f, "");
    prop_u32(&f, "#address-cells", 2);
    prop_u32(&f, "#size-cells", 2);
    PROP_STR(&f, "compatible", "linux,dummy-virt");
    PROP_STR(&f, "model", "hv-guest-qemu-virt");
    prop_u32(&f, "interrupt-parent", PH_GIC);

    begin(&f, "chosen");
    if (dt->bootargs != NULL)
        prop(&f, "bootargs", dt->bootargs, strlen(dt->bootargs) + 1);
    PROP_STR(&f, "stdout-path", "/pl011@9000000");
    if (dt->initrd_end > dt->initrd_start) {
        uint32_t s[2] = { HI(dt->initrd_start), LO(dt->initrd_start) };
        uint32_t e[2] = { HI(dt->initrd_end), LO(dt->initrd_end) };

        prop_cells(&f, "linux,initrd-start", s, 2);
        prop_cells(&f, "linux,initrd-end", e, 2);
    }
    end(&f);

    snprintf(name, sizeof(name), "memory@%llx", (unsigned long long)GUEST_RAM_BASE);
    begin(&f, name);
    PROP_STR(&f, "device_type", "memory");
    {
        uint32_t reg[4] = { HI(GUEST_RAM_BASE), LO(GUEST_RAM_BASE),
                            HI(dt->ram_size), LO(dt->ram_size) };
        prop_cells(&f, "reg", reg, 4);
    }
    end(&f);

    begin(&f, "psci");
    PROP_STR(&f, "compatible", "arm,psci-1.0\0arm,psci-0.2");
    PROP_STR(&f, "method", "hvc");
    end(&f);

    begin(&f, "cpus");
    prop_u32(&f, "#address-cells", 1);
    prop_u32(&f, "#size-cells", 0);
    for (unsigned int i = 0; i < dt->nr_vcpus; i++) {
        snprintf(name, sizeof(name), "cpu@%x", i);
        begin(&f, name);
        PROP_STR(&f, "device_type", "cpu");
        PROP_STR(&f, "compatible", "arm,cortex-a72");
        prop_u32(&f, "reg", i);             /* VMPIDR_EL2 Aff0 = vCPU index */
        PROP_STR(&f, "enable-method", "psci");
        end(&f);
    }
    end(&f);

    begin(&f, "timer");
    PROP_STR(&f, "compatible", "arm,armv8-timer");
    {
        /* PPIs: secure-phys 13, non-secure-phys 14, virt 11, hyp-phys 10. */
        static const uint32_t irq[12] = { 1, 13, 0xF08, 1, 14, 0xF08,
                                          1, 11, 0xF08, 1, 10, 0xF08 };
        prop_cells(&f, "interrupts", irq, 12);
    }
    prop(&f, "always-on", NULL, 0);
    end(&f);

    snprintf(name, sizeof(name), "pl011@%llx", (unsigned long long)GUEST_UART_BASE);
    begin(&f, name);
    PROP_STR(&f, "compatible", "arm,pl011\0arm,primecell");
    {
        uint32_t reg[4] = { HI(GUEST_UART_BASE), LO(GUEST_UART_BASE), 0, 0x1000 };
        uint32_t irq[3] = { 0, GUEST_UART_SPI, 4 };     /* SPI, level-high */
        uint32_t clk[2] = { PH_CLK, PH_CLK };

        prop_cells(&f, "reg", reg, 4);
        prop_cells(&f, "interrupts", irq, 3);
        prop_cells(&f, "clocks", clk, 2);
    }
    PROP_STR(&f, "clock-names", "uartclk\0apb_pclk");
    end(&f);

    /* DM-005/ARM: the gsi -> SPI mapping lives here, in the arm64 layout. */
    for (unsigned int i = 0; i < GUEST_VIRTIO_SLOTS; i++) {
        uint64_t ipa = GUEST_VIRTIO_BASE + i * GUEST_VIRTIO_STRIDE;
        uint32_t reg[4] = { HI(ipa), LO(ipa), 0, (uint32_t)GUEST_VIRTIO_STRIDE };
        uint32_t irq[3] = { 0, GUEST_VIRTIO_SPI + i, 1 };     /* SPI, edge rising */

        if (!(dt->virtio_slots & (1ULL << i)))
            continue;
        snprintf(name, sizeof(name), "virtio_mmio@%llx", (unsigned long long)ipa);
        begin(&f, name);
        PROP_STR(&f, "compatible", "virtio,mmio");
        prop_cells(&f, "reg", reg, 4);
        prop_cells(&f, "interrupts", irq, 3);
        prop(&f, "dma-coherent", NULL, 0);
        end(&f);
    }

    begin(&f, "apb-clk");
    PROP_STR(&f, "compatible", "fixed-clock");
    prop_u32(&f, "#clock-cells", 0);
    prop_u32(&f, "clock-frequency", 24000000);
    prop_u32(&f, "phandle", PH_CLK);
    end(&f);

    snprintf(name, sizeof(name), "interrupt-controller@%llx",
             (unsigned long long)GUEST_GICD_BASE);
    begin(&f, name);
    PROP_STR(&f, "compatible", "arm,gic-v3");
    prop_u32(&f, "#interrupt-cells", 3);
    prop_u32(&f, "#address-cells", 2);
    prop_u32(&f, "#size-cells", 2);
    prop(&f, "ranges", NULL, 0);
    prop(&f, "interrupt-controller", NULL, 0);
    {
        uint64_t rsz = GUEST_GICR_STRIDE * dt->nr_vcpus;
        uint32_t reg[8] = { HI(GUEST_GICD_BASE), LO(GUEST_GICD_BASE),
                            HI(GUEST_GICD_SIZE), LO(GUEST_GICD_SIZE),
                            HI(GUEST_GICR_BASE), LO(GUEST_GICR_BASE), HI(rsz), LO(rsz) };
        prop_cells(&f, "reg", reg, 8);
    }
    prop_u32(&f, "phandle", PH_GIC);
    end(&f);

    end(&f);                                /* root */
    put32(&f, FDT_END);

    size_t struct_size = f.off - FDT_STRUCT_OFF;
    size_t strings_off = f.off;

    put(&f, f.strs, f.slen);
    if (f.err)
        return 0;

    uint8_t *h = buf;
    be32_at(h + 0, FDT_MAGIC);
    be32_at(h + 4, (uint32_t)f.off);                /* totalsize */
    be32_at(h + 8, FDT_STRUCT_OFF);                 /* off_dt_struct */
    be32_at(h + 12, (uint32_t)strings_off);         /* off_dt_strings */
    be32_at(h + 16, FDT_HDR_SIZE);                  /* off_mem_rsvmap */
    be32_at(h + 20, 17);                            /* version */
    be32_at(h + 24, 16);                            /* last_comp_version */
    be32_at(h + 28, 0);                             /* boot_cpuid_phys */
    be32_at(h + 32, (uint32_t)f.slen);              /* size_dt_strings */
    be32_at(h + 36, (uint32_t)struct_size);         /* size_dt_struct */
    return f.off;
}

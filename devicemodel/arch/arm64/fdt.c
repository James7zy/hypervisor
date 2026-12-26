/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0039: a flattened device tree builder (version 17) and the ARM guest
 * tree the DM gives a VM it launches -- the nodes guest/arm64/qemu_virt.dts gives
 * VM2 (HV_VM=2), with the DM's RAM in the memory node. The psci,
 * cpus, timer, the GIC and the vuart are taken from the Service VM's own
 * tree, the hypervisor's watchdog and vITS from its hsm node; every other
 * host node is left out; a bounds-checked reader below, no libfdt.
 * ponytail: the reader only finds nodes and properties; editing a tree in
 * place (passthrough nodes, a user DTB) -> evaluate libfdt then. */
#include <stdio.h>
#include <string.h>
#include "guest_layout.h"

#define FDT_MAGIC       0xD00DFEEDU
#define FDT_BEGIN_NODE  1U
#define FDT_END_NODE    2U
#define FDT_PROP        3U
#define FDT_NOP         4U
#define FDT_END         9U
#define FDT_HDR_SIZE    40U
#define FDT_STRUCT_OFF  (FDT_HDR_SIZE + 16U)    /* after one empty rsvmap entry */

#define PH_GIC  1U
#define PH_CLK  2U
#define PH_ITS  3U

struct fdt {
    uint8_t *buf;
    size_t cap, off;
    char strs[2048];        /* property names: ~1.9 KB with all 32 virtio slots */
    size_t slen;
    int err;
};

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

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

/* the Service VM's tree, read only. Every offset stays inside
 * the structure block and every name inside its block, so a malformed
 * tree is refused rather than read past. */
struct host {
    const uint8_t *b;
    size_t soff, send;          /* the structure block */
    const char *str;
    size_t slen;                /* the strings block */
};

static int host_open(struct host *h, const uint8_t *b, size_t len)
{
    uint32_t total, so, to, ts, ss;

    if (b == NULL || len < FDT_HDR_SIZE || be32(b) != FDT_MAGIC)
        return -1;
    total = be32(b + 4);
    so = be32(b + 8);
    to = be32(b + 12);
    ts = be32(b + 32);
    ss = be32(b + 36);
    if (total > len || be32(b + 20) < 17 || (so & 3U) != 0 ||
        so > total || ss > total - so || to > total || ts > total - to)
        return -1;
    *h = (struct host){ .b = b, .soff = so, .send = (size_t)so + ss,
                        .str = (const char *)b + to, .slen = ts };
    return 0;
}

/* The token at *off (NOPs skipped), *off moved past it: a node's name, or
 * a property's name, value and length. 0 if the tree is malformed there. */
static uint32_t next(const struct host *h, size_t *off, const char **name,
                     const uint8_t **val, uint32_t *len)
{
    size_t o = *off;
    uint32_t t;

    do {
        if (h->send - o < 4)
            return 0;
        t = be32(h->b + o);
        o += 4;
    } while (t == FDT_NOP);
    if (t == FDT_BEGIN_NODE) {
        const uint8_t *z = memchr(h->b + o, 0, h->send - o);

        if (z == NULL)
            return 0;
        *name = (const char *)h->b + o;
        o = ((size_t)(z - h->b) + 4U) & ~(size_t)3U;
    } else if (t == FDT_PROP) {
        uint32_t l, no;

        if (h->send - o < 8)
            return 0;
        l = be32(h->b + o);
        no = be32(h->b + o + 4);
        o += 8;
        if (no >= h->slen || memchr(h->str + no, 0, h->slen - no) == NULL)
            return 0;
        *name = h->str + no;
        *val = h->b + o;
        *len = l;
        o = (o + l + 3U) & ~(size_t)3U;     /* past the block: refused below */
    } else if (t != FDT_END_NODE && t != FDT_END) {
        return 0;
    }
    if (o > h->send)
        return 0;
    *off = o;
    return t;
}

/* Property `want` of the node whose body starts at off, or NULL. */
static const uint8_t *host_prop(const struct host *h, size_t off, const char *want,
                                uint32_t *len)
{
    const char *name;
    const uint8_t *val;

    while (next(h, &off, &name, &val, len) == FDT_PROP)
        if (strcmp(name, want) == 0)
            return val;
    return NULL;
}

/* The body of the next child of a node, from *off (first call: the node's
 * body), and *off past that child; 0 after the last one, or if malformed. */
static size_t host_child(const struct host *h, size_t *off, const char **name)
{
    const char *n;
    const uint8_t *v;
    uint32_t l, t;
    size_t o = *off, body;

    while ((t = next(h, &o, name, &v, &l)) == FDT_PROP)
        ;
    if (t != FDT_BEGIN_NODE)
        return 0;
    body = o;
    for (unsigned int depth = 1; depth > 0;) {
        t = next(h, &o, &n, &v, &l);
        if (t == FDT_BEGIN_NODE)
            depth++;
        else if (t == FDT_END_NODE)
            depth--;
        else if (t != FDT_PROP)
            return 0;
    }
    *off = o;
    return body;
}

/* Whether string-list property `name` of a node has an entry starting
 * with pre. */
static int prop_has(const struct host *h, size_t node, const char *name, const char *pre)
{
    uint32_t len;
    const uint8_t *v = host_prop(h, node, name, &len);
    size_t n = strlen(pre);

    for (size_t i = 0; v != NULL && i < len;) {
        const uint8_t *z = memchr(v + i, 0, len - i);
        size_t end = z != NULL ? (size_t)(z - v) : len;

        if (end - i >= n && memcmp(v + i, pre, n) == 0)
            return 1;
        i = end + 1;
    }
    return 0;
}

/* Whether property `name` of a node is the one cell want. */
static int prop_is(const struct host *h, size_t node, const char *name, uint32_t want)
{
    uint32_t len;
    const uint8_t *v = host_prop(h, node, name, &len);

    return v != NULL && len == 4 && be32(v) == want;
}

/* The bodies of the host nodes the guest takes. */
struct from_host {
    size_t psci, cpu, timer, gic, uart;
    const char *gic_name;
    /* the hypervisor's devices, the same IPAs in every VM's tree */
    uint64_t gicd, gicd_size, gicr, uart_base, uart_size;
    uint64_t wdt_base, its_base;    /* 0: the hypervisor gives none */
    uint64_t pci_mmio, pci_mmio_size; /* 0: the host's BAR window is the layout's */
    uint32_t uart_spi, wdt_spi;
};

/* Find them and check they describe what the hypervisor gives a guest:
 * reg read as two cells (the layout's), PSCI 0.2 or later, timer PPIs, a
 * GICv3 with three interrupt cells (the vGIC) and a PL011 on an SPI (the
 * vuart); a host tree that disagrees is a misconfiguration. The watchdog
 * and the vITS are not the Service VM's own devices: its hsm node names
 * them (hyper,guest-watchdog = <addr(2) spi>, hyper,guest-its = <addr(2)>),
 * and the host's BAR window where it is not the layout's
 * (hyper,guest-pci-mmio = <addr(2) size(2)>). */
static int host_find(const struct host *h, struct from_host *n)
{
    const uint8_t *v;
    const char *name;
    uint32_t len, gic_ph;
    size_t off = h->soff, root, c, cpus = 0, hsm = 0;

    *n = (struct from_host){ 0 };
    if (next(h, &off, &name, &v, &len) != FDT_BEGIN_NODE)
        return -1;
    root = off;
    v = host_prop(h, root, "interrupt-parent", &len);
    if (v == NULL || len != 4 || !prop_is(h, root, "#address-cells", 2) ||
        !prop_is(h, root, "#size-cells", 2))
        return -1;
    gic_ph = be32(v);
    for (off = root; (c = host_child(h, &off, &name)) != 0;) {
        if (prop_has(h, c, "compatible", "arm,psci-")) {
            n->psci = c;
        } else if (prop_has(h, c, "compatible", "arm,armv8-timer")) {
            n->timer = c;
        } else if (strcmp(name, "cpus") == 0) {
            cpus = c;
        } else if (prop_is(h, c, "phandle", gic_ph)) {
            n->gic = c;
            n->gic_name = name;
        } else if (prop_has(h, c, "compatible", "arm,pl011") && n->uart == 0 &&
                   ((v = host_prop(h, c, "status", &len)) == NULL ||
                    (len == 5 && memcmp(v, "okay", 5) == 0))) {
            n->uart = c;                    /* the first enabled one */
        } else if (prop_has(h, c, "compatible", "hyper,hsm")) {
            hsm = c;
        }
    }
    for (off = cpus; cpus != 0 && n->cpu == 0 && (c = host_child(h, &off, &name)) != 0;)
        if (prop_has(h, c, "device_type", "cpu") && host_prop(h, c, "compatible", &len) != NULL)
            n->cpu = c;
    if (n->psci == 0 || n->cpu == 0 || n->timer == 0 || n->gic == 0 || n->uart == 0)
        return -1;
    if (host_prop(h, n->timer, "interrupts", &len) == NULL)
        return -1;
    v = host_prop(h, n->gic, "reg", &len);
    if (!prop_has(h, n->gic, "compatible", "arm,gic-v3") ||
        !prop_is(h, n->gic, "#interrupt-cells", 3) || v == NULL || len < 32)
        return -1;
    n->gicd = be64(v);
    n->gicd_size = be64(v + 8);
    n->gicr = be64(v + 16);
    if (n->gicd_size == 0)
        return -1;
    v = host_prop(h, n->uart, "reg", &len);
    if (v == NULL || len != 16 || be64(v + 8) == 0)
        return -1;
    n->uart_base = be64(v);
    n->uart_size = be64(v + 8);
    v = host_prop(h, n->uart, "interrupts", &len);
    if (v == NULL || len != 12 || be32(v) != 0)     /* an SPI */
        return -1;
    n->uart_spi = be32(v + 4);
    if (hsm != 0 && (v = host_prop(h, hsm, "hyper,guest-watchdog", &len)) != NULL) {
        if (len != 12 || be64(v) == 0)
            return -1;
        n->wdt_base = be64(v);
        n->wdt_spi = be32(v + 8);
    }
    if (hsm != 0 && (v = host_prop(h, hsm, "hyper,guest-its", &len)) != NULL) {
        if (len != 8 || be64(v) == 0)
            return -1;
        n->its_base = be64(v);
    }
    if (hsm != 0 && (v = host_prop(h, hsm, "hyper,guest-pci-mmio", &len)) != NULL) {
        /* a 32-bit memory window (ranges' 0x02000000), in whole pages */
        if (len != 16 || be64(v + 8) == 0 || ((be64(v) | be64(v + 8)) & 0xFFFU) != 0 ||
            be64(v) + be64(v + 8) > (1ULL << 32) || be64(v) + be64(v + 8) < be64(v))
            return -1;
        n->pci_mmio = be64(v);
        n->pci_mmio_size = be64(v + 8);
    }
    return 0;
}

/* A range that wraps past 2^64 overlaps everything. */
static int overlap(uint64_t a, uint64_t as, uint64_t b, uint64_t bs)
{
    if (a + as < a || b + bs < b)
        return 1;
    return as != 0 && bs != 0 && a < b + bs && b < a + as;
}

/* Whether the range sits in RAM or a window the DM serves itself (RTC,
 * virtio slots, PCI). */
static int in_dm_window(uint64_t a, uint64_t as, const struct guest_dt *dt)
{
    return overlap(a, as, GUEST_RAM_BASE, dt->ram_size) ||
           overlap(a, as, GUEST_RTC_BASE, 0x1000) ||
           overlap(a, as, GUEST_VIRTIO_BASE, GUEST_VIRTIO_SLOTS * GUEST_VIRTIO_STRIDE) ||
           overlap(a, as, GUEST_PCI_MMIO, GUEST_PCI_ECAM + GUEST_PCI_ECAM_SIZE - GUEST_PCI_MMIO);
}

/* Whether the SPI is one of the DM's lines (INTx, virtio slots). */
static int dm_spi(uint32_t spi)
{
    return overlap(spi, 1, GUEST_PCI_SPI, GUEST_PCI_SPIS) ||
           overlap(spi, 1, GUEST_VIRTIO_SPI, GUEST_VIRTIO_SLOTS);
}

/* Whether a hypervisor device the host tree names collides with the DM's
 * layout -- the layout is the DM's, the rest the board's. */
static int clashes(const struct from_host *n, const struct guest_dt *dt)
{
    return in_dm_window(n->gicd, n->gicd_size, dt) ||
           in_dm_window(n->gicr, GUEST_GICR_STRIDE * dt->nr_vcpus, dt) ||
           in_dm_window(n->uart_base, n->uart_size, dt) || dm_spi(n->uart_spi) ||
           (n->wdt_base != 0 && (in_dm_window(n->wdt_base, 0x1000, dt) || dm_spi(n->wdt_spi))) ||
           (n->its_base != 0 && in_dm_window(n->its_base, GUEST_ITS_SIZE, dt)) ||
           (n->pci_mmio_size != 0 && in_dm_window(n->pci_mmio, n->pci_mmio_size, dt));
}

/* Copy one property of a host node, if it has it. */
static void copy(struct fdt *f, const struct host *h, size_t node, const char *name)
{
    uint32_t len;
    const uint8_t *v = host_prop(h, node, name, &len);

    if (v != NULL)
        prop(f, name, v, len);
}

#define HI(x) ((uint32_t)((uint64_t)(x) >> 32))
#define LO(x) ((uint32_t)(x))

size_t guest_fdt_build(void *buf, size_t cap, const struct guest_dt *dt)
{
    struct fdt f = { .buf = buf, .cap = cap, .off = FDT_STRUCT_OFF };
    struct host h;
    struct from_host hn;
    char name[32];

    /* RAM must at least reach past the DTB's 2 MB. */
    if (cap < FDT_STRUCT_OFF || dt->ram_size > GUEST_RAM_MAX ||
        dt->ram_size < GUEST_DTB_IPA - GUEST_RAM_BASE + GUEST_DTB_MAX ||
        dt->nr_vcpus == 0 || dt->nr_vcpus > 8 || dt->initrd_end < dt->initrd_start ||
        (GUEST_VIRTIO_SLOTS < 64 && (dt->virtio_slots >> GUEST_VIRTIO_SLOTS) != 0) ||
        host_open(&h, dt->host, dt->host_len) != 0 || host_find(&h, &hn) != 0 ||
        clashes(&hn, dt))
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
    snprintf(name, sizeof(name), "/pl011@%llx", (unsigned long long)hn.uart_base);
    prop(&f, "stdout-path", name, strlen(name) + 1);
    if (dt->initrd_end > dt->initrd_start) {
        uint32_t s[2] = { HI(dt->initrd_start), LO(dt->initrd_start) };
        uint32_t e[2] = { HI(dt->initrd_end), LO(dt->initrd_end) };

        prop_cells(&f, "linux,initrd-start", s, 2);
        prop_cells(&f, "linux,initrd-end", e, 2);
    }
    if (dt->rtvm && dt->pt_pci)
        prop_u32(&f, "linux,pci-probe-only", 1);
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

    /* OP-TEE as the TEE clients' DTS has it: its smc calls are the only
     * ones the hypervisor's mediator passes to firmware. */
    if (dt->tee) {
        begin(&f, "firmware");
        begin(&f, "optee");
        PROP_STR(&f, "compatible", "linaro,optee-tz");
        PROP_STR(&f, "method", "smc");
        end(&f);
        end(&f);
    }

    /* The conduit is the hypervisor's, whatever the host's firmware uses.
     * PSCI over smc would get the same answers, but hvc names the
     * hypervisor as the callee; a User VM's PSCI smc never reaches firmware. */
    begin(&f, "psci");
    copy(&f, &h, hn.psci, "compatible");
    PROP_STR(&f, "method", "hvc");
    end(&f);

    begin(&f, "cpus");
    prop_u32(&f, "#address-cells", 1);
    prop_u32(&f, "#size-cells", 0);
    for (unsigned int i = 0; i < dt->nr_vcpus; i++) {
        snprintf(name, sizeof(name), "cpu@%x", i);
        begin(&f, name);
        PROP_STR(&f, "device_type", "cpu");
        /* ponytail: the Service VM's first CPU for every vCPU; a big.LITTLE
         * SoC (RK3588) wants the vCPU's own pCPU -> needs its affinity. */
        copy(&f, &h, hn.cpu, "compatible");
        prop_u32(&f, "reg", i);             /* VMPIDR_EL2 Aff0 = vCPU index */
        PROP_STR(&f, "enable-method", "psci");
        end(&f);
    }
    end(&f);

    /* The PPIs are the board's: the vtimer is the physical one, injected. */
    begin(&f, "timer");
    copy(&f, &h, hn.timer, "compatible");
    copy(&f, &h, hn.timer, "interrupts");
    copy(&f, &h, hn.timer, "always-on");
    end(&f);

    /* the PMU itself: the generic PMUv3 driver fits every core; its
     * overflow PPI, level, so Linux samples too. */
    if (dt->pmu) {
        uint32_t irq[3] = { 1, GUEST_PMU_PPI, 4 };   /* GIC_PPI, level high */

        begin(&f, "pmu");
        PROP_STR(&f, "compatible", "arm,armv8-pmuv3");
        prop_cells(&f, "interrupts", irq, 3);
        end(&f);
    }

    /* the hypervisor's vuart, where the Service VM's is. */
    snprintf(name, sizeof(name), "pl011@%llx", (unsigned long long)hn.uart_base);
    begin(&f, name);
    PROP_STR(&f, "compatible", "arm,pl011\0arm,primecell");
    {
        uint32_t reg[4] = { HI(hn.uart_base), LO(hn.uart_base), HI(hn.uart_size), LO(hn.uart_size) };
        uint32_t clk[2] = { PH_CLK, PH_CLK };

        prop_cells(&f, "reg", reg, 4);
        copy(&f, &h, hn.uart, "interrupts");
        prop_cells(&f, "clocks", clk, 2);
    }
    PROP_STR(&f, "clock-names", "uartclk\0apb_pclk");
    end(&f);

    /* the hypervisor's watchdog, where the board has one -- a real-time
     * VM's too. */
    if (hn.wdt_base != 0) {
        snprintf(name, sizeof(name), "watchdog@%llx", (unsigned long long)hn.wdt_base);
        begin(&f, name);
        PROP_STR(&f, "compatible", "arm,sp805\0arm,primecell");
        {
            uint32_t reg[4] = { HI(hn.wdt_base), LO(hn.wdt_base), 0, 0x1000 };
            uint32_t irq[3] = { 0, hn.wdt_spi, 4 };     /* SPI, level-high */
            uint32_t clk[2] = { PH_CLK, PH_CLK };

            prop_cells(&f, "reg", reg, 4);
            prop_cells(&f, "interrupts", irq, 3);
            prop_cells(&f, "clocks", clk, 2);
        }
        PROP_STR(&f, "clock-names", "wdog_clk\0apb_pclk");
        end(&f);
    }

    /* a real-time VM gets neither (the DM does not serve it). */
    if (!dt->rtvm) {
        /* the DM's RTC; no interrupts property (no alarm). The AMBA
         * bus reads its PrimeCell IDs, with apb_pclk enabled. */
        snprintf(name, sizeof(name), "rtc@%llx", (unsigned long long)GUEST_RTC_BASE);
        begin(&f, name);
        PROP_STR(&f, "compatible", "arm,pl031\0arm,primecell");
        {
            uint32_t reg[4] = { HI(GUEST_RTC_BASE), LO(GUEST_RTC_BASE), 0, 0x1000 };

            prop_cells(&f, "reg", reg, 4);
        }
        prop_u32(&f, "clocks", PH_CLK);
        PROP_STR(&f, "clock-names", "apb_pclk");
        end(&f);
    }

    /* the DM's PCI bus 0, as QEMU virt describes its own --
     * ECAM, the 32-bit MMIO window, INTx through the GIC by the layout's
     * swizzle (16 entries: the mask keeps slot bits 1:0 and the pin). No
     * I/O window. MSIs through the vITS, DeviceID = RID.
     * a real-time VM's with its passed-through function is the
     * hypervisor's: the same ECAM, window and INTx swizzle -- the host's,
     * so the function's INTx is the SPI the DM binds (guest_pt_intx) --
     * and its MSIs through the same vITS, the hypervisor's. Its window is
     * where the hypervisor placed the BARs: the host's, GPA = HPA, which
     * the hsm node names when it is not the layout's (RK3588). */
    if (!dt->rtvm || dt->pt_pci) {
        snprintf(name, sizeof(name), "pcie@%llx", (unsigned long long)GUEST_PCI_ECAM);
        begin(&f, name);
        PROP_STR(&f, "compatible", "pci-host-ecam-generic");
        PROP_STR(&f, "device_type", "pci");
        prop_u32(&f, "#address-cells", 3);
        prop_u32(&f, "#size-cells", 2);
        prop_u32(&f, "#interrupt-cells", 1);
        {
            int host_win = dt->pt_pci && hn.pci_mmio_size != 0;
            uint64_t mb = host_win ? hn.pci_mmio : GUEST_PCI_MMIO;
            uint64_t msz = host_win ? hn.pci_mmio_size : GUEST_PCI_MMIO_END - GUEST_PCI_MMIO;
            uint32_t bus[2] = { 0, 0 };
            uint32_t reg[4] = { HI(GUEST_PCI_ECAM), LO(GUEST_PCI_ECAM), 0,
                                (uint32_t)GUEST_PCI_ECAM_SIZE };
            uint32_t rng[7] = { 0x02000000, HI(mb), LO(mb),                      /* 32-bit memory */
                                HI(mb), LO(mb), HI(msz), LO(msz) };
            uint32_t mask[4] = { 0x1800, 0, 0, 7 };
            _Static_assert(GUEST_PCI_SPIS == 4, "the mask's two slot bits pick the line");
            uint8_t map[16 * 10 * 4];

            for (uint32_t i = 0; i < 16; i++) {
                uint32_t slot = i / 4, pin = i % 4;
                uint32_t e[10] = { slot << 11, 0, 0, pin + 1, PH_GIC, 0, 0,     /* SPI, level-high */
                                   0, GUEST_PCI_SPI + (slot + pin) % GUEST_PCI_SPIS, 4 };

                for (uint32_t c = 0; c < 10; c++)
                    be32_at(map + 4 * (10 * i + c), e[c]);
            }
            prop_cells(&f, "bus-range", bus, 2);
            prop_cells(&f, "reg", reg, 4);
            prop_cells(&f, "ranges", rng, 7);
            prop_cells(&f, "interrupt-map-mask", mask, 4);
            prop(&f, "interrupt-map", map, sizeof(map));
            if (hn.its_base != 0) {
                uint32_t msi[4] = { 0, PH_ITS, 0, 0x100 };      /* bus 0's RIDs */

                prop_cells(&f, "msi-map", msi, 4);
            }
            if (!dt->rtvm)
                prop(&f, "dma-coherent", NULL, 0);
        }
        end(&f);
    }

    /* the gsi -> SPI mapping lives here, in the arm64 layout. */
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

    /* The host's GIC node (host_find), as the vGIC emulates it: v3, one
     * redistributor per vCPU; with the PCI bus, the hypervisor's vITS, if
     * the board has one, as its child. */
    begin(&f, hn.gic_name);
    PROP_STR(&f, "compatible", "arm,gic-v3");
    prop_u32(&f, "#interrupt-cells", 3);
    prop_u32(&f, "#address-cells", 2);
    prop_u32(&f, "#size-cells", 2);
    prop(&f, "ranges", NULL, 0);
    prop(&f, "interrupt-controller", NULL, 0);
    {
        uint64_t rsz = GUEST_GICR_STRIDE * dt->nr_vcpus;
        uint32_t reg[8] = { HI(hn.gicd), LO(hn.gicd), HI(hn.gicd_size), LO(hn.gicd_size),
                            HI(hn.gicr), LO(hn.gicr), HI(rsz), LO(rsz) };
        prop_cells(&f, "reg", reg, 8);
    }
    prop_u32(&f, "phandle", PH_GIC);
    if ((!dt->rtvm || dt->pt_pci) && hn.its_base != 0) {
        uint32_t reg[4] = { HI(hn.its_base), LO(hn.its_base),
                            HI(GUEST_ITS_SIZE), LO(GUEST_ITS_SIZE) };

        snprintf(name, sizeof(name), "its@%llx", (unsigned long long)hn.its_base);
        begin(&f, name);
        /* no dma-noncoherent: Linux would go non-shareable; the vITS reads Inner */
        PROP_STR(&f, "compatible", "arm,gic-v3-its");
        prop(&f, "msi-controller", NULL, 0);
        prop_u32(&f, "#msi-cells", 1);
        prop_cells(&f, "reg", reg, 4);
        prop_u32(&f, "phandle", PH_ITS);
        end(&f);
    }
    end(&f);

    end(&f);                                /* root */
    put32(&f, FDT_END);

    size_t struct_size = f.off - FDT_STRUCT_OFF;
    size_t strings_off = f.off;

    put(&f, f.strs, f.slen);
    if (f.err)
        return 0;

    uint8_t *hdr = buf;
    be32_at(hdr + 0, FDT_MAGIC);
    be32_at(hdr + 4, (uint32_t)f.off);              /* totalsize */
    be32_at(hdr + 8, FDT_STRUCT_OFF);               /* off_dt_struct */
    be32_at(hdr + 12, (uint32_t)strings_off);       /* off_dt_strings */
    be32_at(hdr + 16, FDT_HDR_SIZE);                /* off_mem_rsvmap */
    be32_at(hdr + 20, 17);                          /* version */
    be32_at(hdr + 24, 16);                          /* last_comp_version */
    be32_at(hdr + 28, 0);                           /* boot_cpuid_phys */
    be32_at(hdr + 32, (uint32_t)f.slen);            /* size_dt_strings */
    be32_at(hdr + 36, (uint32_t)struct_size);       /* size_dt_struct */
    return f.off;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0039: the DM's guest device tree. Bounds and header here; the
 * tree itself is written out for guest_fdt_compare.py to check against
 * guest/arm64/qemu_virt.dts with dtc.
 * usage: guest_fdt_test VM0.dtb QEMU.dtb OUT.dtb OUT-virtio.dtb OUT-qemu.dtb RK.dtb
 * the tree is derived from a host tree -- VM0.dtb, the
 * Service VM's, QEMU.dtb, a raw QEMU virt one (qemu_virt_host.dts), and
 * RK.dtb, the RK3588 Service VM's (guest/arm64/rk3588.dts). */
#define _GNU_SOURCE             /* memmem */
#include <stdio.h>
#include <string.h>
#include "host_test.h"
#include "guest_layout.h"

int tests_run;
int tests_failed;

#define PH_GIC_HOST 1U       /* the phandle dtc gives the VM0 DTS's GIC */

static uint8_t buf[0x4000];
static uint8_t vm0[0x4000], qemu[0x4000], rk[0x4000], bent[0x4000];

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static size_t load(const char *path, uint8_t *b, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n = f != NULL ? fread(b, 1, cap, f) : 0;

    if (f != NULL)
        fclose(f);
    return n < cap ? n : 0;
}

static void save(const char *path, const uint8_t *b, size_t n)
{
    FILE *f = fopen(path, "wb");

    TEST_ASSERT(f != NULL && fwrite(b, 1, n, f) == n && fclose(f) == 0);
}

/* Copy the host tree into bent with every `from` replaced by `to` (same
 * length); whether there was one. */
static int bend(const uint8_t *host, size_t len, const void *from, const void *to, size_t n)
{
    int hit = 0;

    memcpy(bent, host, len);
    for (size_t i = 0; i + n <= len; i++)
        if (memcmp(bent + i, from, n) == 0) {
            memcpy(bent + i, to, n);
            hit = 1;
        }
    return hit;
}

/* A one-cell property's token: FDT_PROP, length 4, the name's offset in
 * the strings block, the value. */
static size_t cell_prop(const uint8_t *host, const char *name, uint32_t v, uint8_t out[16])
{
    const uint8_t *str = host + be32(host + 12);
    size_t slen = be32(host + 32), n = strlen(name) + 1;
    uint32_t w[4] = { 3, 4, 0, v };

    for (size_t i = 0; i + n <= slen; i++)
        if (memcmp(str + i, name, n) == 0) {
            w[2] = (uint32_t)i;
            for (int k = 0; k < 4; k++)
                for (int j = 0; j < 4; j++)
                    out[4 * k + j] = (uint8_t)(w[k] >> (24 - 8 * j));
            return 16;
        }
    return 0;
}

/* The VM0 tree with one-cell property `name` changed from v to w builds
 * nothing. */
static int refused_cell(struct guest_dt *dt, size_t len, const char *name, uint32_t v, uint32_t w)
{
    uint8_t from[16], to[16];

    if (cell_prop(vm0, name, v, from) == 0 || cell_prop(vm0, name, w, to) == 0 ||
        !bend(vm0, len, from, to, 16))
        return 0;
    dt->host = bent;
    return guest_fdt_build(buf + 0x2000, 0x2000, dt) == 0;
}

int main(int argc, char **argv)
{
    if (argc != 7) {
        fprintf(stderr, "usage: %s VM0.dtb QEMU.dtb OUT.dtb OUT-virtio.dtb OUT-qemu.dtb RK.dtb\n", argv[0]);
        return 2;
    }
    size_t vm0_len = load(argv[1], vm0, sizeof(vm0)), qemu_len = load(argv[2], qemu, sizeof(qemu));
    TEST_ASSERT(vm0_len > 0 && qemu_len > 0);
    struct guest_dt dt = {
        .ram_size = GUEST_RAM_MAX, .nr_vcpus = GUEST_NR_VCPUS,
        .bootargs = "console=ttyAMA0 hv.vm=2",
        .initrd_start = GUEST_INITRD_IPA, .initrd_end = GUEST_INITRD_IPA + 0x100000,
        .host = vm0, .host_len = vm0_len,
    };
    size_t n = guest_fdt_build(buf, sizeof(buf), &dt);

    TEST_ASSERT(n > 56 && (n & 3U) == 0);
    TEST_ASSERT(be32(buf) == 0xD00DFEEDU && be32(buf + 4) == n);
    TEST_ASSERT(be32(buf + 20) == 17 && be32(buf + 24) == 16);
    /* The strings end the blob, padded to 4 bytes. */
    TEST_ASSERT(n - (be32(buf + 12) + be32(buf + 32)) < 4);
    TEST_ASSERT(be32(buf + 40) == 0 && be32(buf + 52) == 0); /* rsvmap terminator */

    /* Exactly enough room works; one byte less writes nothing usable. */
    static uint8_t tight[sizeof(buf)];
    TEST_ASSERT(guest_fdt_build(tight, n, &dt) == n && memcmp(tight, buf, n) == 0);
    TEST_ASSERT(guest_fdt_build(tight, n - 1, &dt) == 0);
    TEST_ASSERT(guest_fdt_build(tight, 8, &dt) == 0);

    /* RAM must cover the DTB and fit the hypervisor's window. */
    struct guest_dt bad = dt;
    bad.ram_size = GUEST_DTB_IPA - GUEST_RAM_BASE + GUEST_DTB_MAX - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.ram_size = GUEST_RAM_MAX + 0x1000;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.ram_size = GUEST_DTB_IPA - GUEST_RAM_BASE + GUEST_DTB_MAX;     /* just enough */
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) != 0);
    bad = dt;
    bad.nr_vcpus = 0;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.nr_vcpus = 9;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.nr_vcpus = 8;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) != 0);
    bad = dt;
    bad.initrd_end = bad.initrd_start - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);

    save(argv[3], buf, n);

    /* a real-time VM's tree has neither the DM's RTC nor its PCI
     * bus, and nothing else is missing. */
    bad = dt;
    bad.rtvm = 1;
    size_t nr = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(nr > 56 && nr < n);
    TEST_ASSERT(memmem(buf, n, "rtc@9010000", 12) != NULL && memmem(buf, n, "pcie@3f000000", 14) != NULL);
    TEST_ASSERT(memmem(tight, nr, "rtc@9010000", 12) == NULL && memmem(tight, nr, "pcie@3f000000", 14) == NULL);
    TEST_ASSERT(memmem(tight, nr, "pl011@9000000", 14) != NULL && memmem(tight, nr, "apb-clk", 8) != NULL);
    TEST_ASSERT(memmem(buf, n, "linux,pci-probe-only", 21) == NULL);
    TEST_ASSERT(memmem(tight, nr, "arm,armv8-pmuv3", 16) == NULL && memmem(buf, n, "arm,armv8-pmuv3", 16) == NULL);

    /* --pmu: one more node, the PMU, and nothing else changed */
    {
        static uint8_t pm[sizeof(buf)];

        bad.pmu = 1;
        size_t npm = guest_fdt_build(pm, sizeof(pm), &bad);
        static const uint8_t ppi7[12] = { 0, 0, 0, 1, 0, 0, 0, 7, 0, 0, 0, 4 };

        TEST_ASSERT(npm > nr && memmem(pm, npm, "arm,armv8-pmuv3", 16) != NULL &&
                    memmem(pm, npm, "pmu", 4) != NULL);
        TEST_ASSERT(memmem(pm, npm, ppi7, sizeof(ppi7)) != NULL &&      /* its overflow PPI */
                    memmem(tight, nr, ppi7, sizeof(ppi7)) == NULL);
        bad.pmu = 0;
    }

    /* one given a PCI function has the bus node back -- the
     * hypervisor's: the INTx map (pt INTx: 00:02.0's INTA is SPI 5, INTID
     * 37, as on the host), the msi-map to the hypervisor's
     * vITS, no dma-coherent -- and claims the BARs as placed. */
    static uint8_t pt[sizeof(buf)];
    static const uint8_t key[16] = { 0, 0, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    static const uint8_t spi[12] = { 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 4 };
    bad.pt_pci = 1;
    size_t np = guest_fdt_build(pt, sizeof(pt), &bad);
    const uint8_t *edu = memmem(pt, np, key, sizeof(key));
    TEST_ASSERT(np > nr && np < n);
    TEST_ASSERT(memmem(pt, np, "pcie@3f000000", 14) != NULL && memmem(pt, np, "rtc@9010000", 12) == NULL);
    TEST_ASSERT(memmem(pt, np, "linux,pci-probe-only", 21) != NULL &&
                memmem(pt, np, "interrupt-map", 14) != NULL && memmem(pt, np, "#interrupt-cells", 17) != NULL &&
                memmem(pt, np, "msi-map", 8) != NULL && memmem(pt, np, "its@8080000", 12) != NULL &&
                memmem(pt, np, "dma-coherent", 13) == NULL);
    TEST_ASSERT(memmem(tight, nr, "its@8080000", 12) == NULL && memmem(tight, nr, "msi-map", 8) == NULL);
    TEST_ASSERT(edu != NULL && memcmp(edu + 28, spi, sizeof(spi)) == 0);
    TEST_ASSERT(memmem(buf, n, "interrupt-map", 14) != NULL && memmem(buf, n, "msi-map", 8) != NULL);
    bad.rtvm = 0;
    TEST_ASSERT(guest_fdt_build(pt, sizeof(pt), &bad) == n && memcmp(pt, buf, n) == 0);

    /* --tee: OP-TEE under /firmware, node for node as the TEE clients'
     * DTS has it (guest/arm64/qemu_virt.dts) -- compatible, then method smc,
     * which the hypervisor's mediator answers; no such node without it.
     * A real-time VM takes it too. */
    {
        static uint8_t te[sizeof(buf)];
        static const uint8_t node[28] = { 0, 0, 0, 1, 'f', 'i', 'r', 'm', 'w', 'a', 'r', 'e', 0, 0, 0, 0,
                                          0, 0, 0, 1, 'o', 'p', 't', 'e', 'e', 0, 0, 0 };
        const uint8_t *o;

        bad = dt;
        bad.tee = 1;
        size_t nt = guest_fdt_build(te, sizeof(te), &bad);
        o = memmem(te, nt, node, sizeof(node));
        TEST_ASSERT(nt > n && o != NULL);
        if (o != NULL) {
            const char *str = (const char *)te + be32(te + 12);

            o += sizeof(node);
            TEST_ASSERT(be32(o) == 3 && be32(o + 4) == 16 && strcmp(str + be32(o + 8), "compatible") == 0 &&
                        memcmp(o + 12, "linaro,optee-tz", 16) == 0);
            TEST_ASSERT(be32(o + 28) == 3 && be32(o + 32) == 4 && strcmp(str + be32(o + 36), "method") == 0 &&
                        memcmp(o + 40, "smc", 4) == 0);
            TEST_ASSERT(be32(o + 44) == 2 && be32(o + 48) == 2);       /* optee, firmware ends */
        }
        TEST_ASSERT(memmem(buf, n, "firmware", 9) == NULL && memmem(buf, n, "linaro,optee-tz", 16) == NULL);
        bad.rtvm = 1;
        nt = guest_fdt_build(te, sizeof(te), &bad);
        TEST_ASSERT(nt > nr && memmem(te, nt, node, sizeof(node)) != NULL &&
                    memmem(tight, nr, "linaro,optee-tz", 16) == NULL);
    }

    /* slots 0 and 1 are VM1's two virtio-mmio nodes; every slot
     * fits; a bit past the last slot is refused. */
    bad = dt;
    bad.virtio_slots = (1ULL << GUEST_VIRTIO_SLOTS) - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) > n);
    bad.virtio_slots = 1ULL << GUEST_VIRTIO_SLOTS;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.virtio_slots = 3;
    size_t nv = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(nv > n);
    save(argv[4], tight, nv);

    /* the guest's tree is itself a host tree, but without the
     * Service VM's hsm node: the same tree, less the hypervisor's watchdog
     * and vITS (and so the msi-map). QEMU's own tree works the same way
     * (compare.py --host). */
    bad = dt;
    bad.host = buf;
    bad.host_len = n;
    size_t ng = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(ng > 56 && ng < n);
    TEST_ASSERT(memmem(tight, ng, "pl011@9000000", 14) != NULL && memmem(tight, ng, "watchdog@", 9) == NULL &&
                memmem(tight, ng, "its@", 4) == NULL && memmem(tight, ng, "msi-map", 8) == NULL);
    bad.host = qemu;
    bad.host_len = qemu_len;
    size_t nq = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(nq > 0);
    save(argv[5], tight, nq);

    /* The RK3588 Service VM's tree: the vGIC and vuart where the board has
     * them (GICD 0xfe600000, UART2 on SPI 333), no watchdog or vITS -- the
     * board's hsm node names neither -- so no msi-map either. */
    size_t rk_len = load(argv[6], rk, sizeof(rk));
    static const uint8_t rk_gicd[16] = { 0, 0, 0, 0, 0xfe, 0x60, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0 };
    static const uint8_t rk_uart_irq[12] = { 0, 0, 0, 0, 0, 0, 0x01, 0x4d, 0, 0, 0, 4 };
    TEST_ASSERT(rk_len > 0);
    bad = dt;
    bad.host = rk;
    bad.host_len = rk_len;
    size_t nk = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(nk > 56);
    TEST_ASSERT(memmem(tight, nk, rk_gicd, sizeof(rk_gicd)) != NULL &&
                memmem(tight, nk, "pl011@feb50000", 15) != NULL &&
                memmem(tight, nk, "/pl011@feb50000", 16) != NULL &&
                memmem(tight, nk, rk_uart_irq, sizeof(rk_uart_irq)) != NULL);
    TEST_ASSERT(memmem(tight, nk, "watchdog@", 9) == NULL && memmem(tight, nk, "its@", 4) == NULL &&
                memmem(tight, nk, "msi-map", 8) == NULL && memmem(tight, nk, "pcie@3f000000", 14) != NULL);
    /* the DM's own bus keeps its window; a VM given a function gets the
     * host's BAR window the hsm node names (0xf4200000, 14 MB), GPA = HPA. */
    static const uint8_t own_win[28] = { 2, 0, 0, 0, 0, 0, 0, 0, 0x10, 0, 0, 0, 0, 0, 0, 0, 0x10, 0, 0, 0,
                                         0, 0, 0, 0, 0x2f, 0, 0, 0 };
    static const uint8_t host_win[28] = { 2, 0, 0, 0, 0, 0, 0, 0, 0xf4, 0x20, 0, 0, 0, 0, 0, 0, 0xf4, 0x20, 0, 0,
                                          0, 0, 0, 0, 0, 0xe0, 0, 0 };
    TEST_ASSERT(memmem(tight, nk, own_win, sizeof(own_win)) != NULL &&
                memmem(tight, nk, host_win, sizeof(host_win)) == NULL);
    bad.rtvm = 1;
    bad.pt_pci = 1;
    nk = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(nk > 56 && memmem(tight, nk, host_win, sizeof(host_win)) != NULL &&
                memmem(tight, nk, own_win, sizeof(own_win)) == NULL);
    /* the QEMU tree names none: the layout's window, which is the host's. */
    bad.host = vm0;
    bad.host_len = vm0_len;
    np = guest_fdt_build(tight, sizeof(tight), &bad);
    TEST_ASSERT(np > 56 && memmem(tight, np, own_win, sizeof(own_win)) != NULL);
    /* a window in the DM's RAM, past 4 GB, of size 0 or not in whole
     * pages is refused. */
    static const uint8_t rk_win[16] = { 0, 0, 0, 0, 0xf4, 0x20, 0, 0, 0, 0, 0, 0, 0, 0xe0, 0, 0 };
    static const uint8_t win_bad[4][16] = {
        { 0, 0, 0, 0, 0x40, 0x20, 0, 0, 0, 0, 0, 0, 0, 0xe0, 0, 0 },
        { 0, 0, 0, 1, 0xf4, 0x20, 0, 0, 0, 0, 0, 0, 0, 0xe0, 0, 0 },
        { 0, 0, 0, 0, 0xf4, 0x20, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 0, 0, 0, 0, 0xf4, 0x20, 0x08, 0, 0, 0, 0, 0, 0, 0xe0, 0, 0 },
    };
    bad.host = bent;
    bad.host_len = rk_len;
    for (size_t i = 0; i < 4; i++) {
        TEST_ASSERT(bend(rk, rk_len, rk_win, win_bad[i], 16));
        TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    }

    /* A host tree that is missing, cut short or whose blocks overrun it. */
    bad = dt;
    bad.host = NULL;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.host = vm0;
    bad.host_len = be32(vm0 + 4) - 1;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    bad.host_len = vm0_len;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == n);   /* the control */
    static const uint8_t magic[4] = { 0xD0, 0x0D, 0xFE, 0xED }, nomagic[4] = { 0xD0, 0x0D, 0xFE, 0xEE };
    TEST_ASSERT(bend(vm0, vm0_len, magic, nomagic, 4));
    bad.host = bent;
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    memcpy(bent, vm0, vm0_len);
    bent[36] = 0x7F;                    /* size_dt_struct past totalsize */
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    memcpy(bent, vm0, vm0_len);
    bent[12] = 0x7F;                    /* off_dt_strings past totalsize */
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    memcpy(bent, vm0, vm0_len);
    bent[36] = bent[37] = bent[38] = 0;
    bent[39] = 5;                       /* the root's name ends the block */
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);

    /* A host tree without a node the guest takes, or one the hypervisor
     * does not provide that way: no PSCI 0.2+, no armv8 timer, no CPU, no
     * timer interrupts, a GIC that is not v3, not the interrupt parent, or
     * with four interrupt cells, no PL011; reg not in two cells. A device
     * of the hypervisor's in a window of the DM's layout or on one of its
     * lines: the GICD or the GICR on the RTC page, the vuart on the RTC
     * page or on an INTx line, the watchdog on a virtio line, the vITS
     * in PCI MMIO. Malformed hsm properties, a zero or wrapping size. */
    static const struct { const char *from, *to; size_t n; } names[] = {
        { "arm,psci-", "arm,psci_", 9 },
        { "arm,armv8-timer", "arm,armv9-timer", 15 },
        { "cpu\0", "cpx\0", 4 },
        { "interrupts\0", "interruptz\0", 11 },
        { "arm,gic-v3", "arm,gic-v2", 10 },
        { "arm,pl011", "arm,pl012", 9 },
        { "\0\0\0\0\x08\0\0\0\0\0\0\0\0\x01\0\0", "\0\0\0\0\x09\x01\0\0\0\0\0\0\0\x01\0\0", 16 },
        { "\0\0\0\0\x08\x0A\0\0\0\0\0\0\0\x04\0\0", "\0\0\0\0\x09\x01\0\0\0\0\0\0\0\x04\0\0", 16 },
        { "\0\0\0\0\x09\0\0\0\0\0\0\0\0\0\x10\0", "\0\0\0\0\x09\x01\0\0\0\0\0\0\0\0\x10\0", 16 },
        { "\0\0\0\0\0\0\0\x01\0\0\0\x04", "\0\0\0\0\0\0\0\x03\0\0\0\x04", 12 },
        { "\0\0\0\0\x09\x0c\0\0\0\0\0\x0a", "\0\0\0\0\x09\x0c\0\0\0\0\0\x41", 12 },
        { "\0\0\0\0\x09\x0c\0\0\0\0\0\x0a", "\0\0\0\0\0\0\0\0\0\0\0\x0a", 12 },
        { "\0\0\0\0\x08\x08\0\0", "\0\0\0\0\x10\0\0\0", 8 },
        /* a GICD of size 0; a vuart whose size wraps past 2^64 */
        { "\0\0\0\0\x08\0\0\0\0\0\0\0\0\x01\0\0", "\0\0\0\0\x08\0\0\0\0\0\0\0\0\0\0\0", 16 },
        { "\0\0\0\0\x09\0\0\0\0\0\0\0\0\0\x10\0", "\0\0\0\0\x09\0\0\0\xff\xff\xff\xff\xff\xff\xff\xff", 16 },
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        TEST_ASSERT(bend(vm0, vm0_len, names[i].from, names[i].to, names[i].n));
        TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    }
    /* A property whose name or value lies past its block. */
    uint8_t tok[16], far[16];
    TEST_ASSERT(cell_prop(vm0, "interrupt-parent", PH_GIC_HOST, tok) == 16);
    memcpy(far, tok, 16);
    far[8] = 0x7F;                      /* name offset */
    TEST_ASSERT(bend(vm0, vm0_len, tok, far, 16));
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    memcpy(far, tok, 16);
    far[4] = 0x7F;                      /* length */
    TEST_ASSERT(bend(vm0, vm0_len, tok, far, 16));
    TEST_ASSERT(guest_fdt_build(tight, sizeof(tight), &bad) == 0);
    TEST_ASSERT(refused_cell(&bad, vm0_len, "interrupt-parent", PH_GIC_HOST, 7));
    TEST_ASSERT(refused_cell(&bad, vm0_len, "#interrupt-cells", 3, 4));
    TEST_ASSERT(refused_cell(&bad, vm0_len, "#size-cells", 2, 1));
    printf("guest_fdt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

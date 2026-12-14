/* SPDX-License-Identifier: BSD-3-Clause */
/* A board's Service VM device tree against its board.h (built once per
 * board, with -include that board.h). The DM gives the VMs it launches the
 * hypervisor's devices where this tree names them (fdt.c): the vGIC and
 * vuart as the Service VM's own, the watchdog and vITS through the hsm
 * node. They must be where the hypervisor emulates them. With --vm1-pt,
 * the static VM1's tree of the SMMU build instead: the PCI bus and vITS
 * its passed-through function is reached by (BOARD_LINUX2_PT).
 * usage: board_dtb_test [--vm1-pt] VM.dtb */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "host_test.h"
#include "vgic_its.h"

int tests_run;
int tests_failed;

static uint8_t dtb[0x4000];
static size_t dtb_len;

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

/* Property `name` of the node, at any depth below the root, whose name is
 * `node` or ends in it ("@addr"), or NULL. A plain walk over a tree dtc
 * wrote: a node's properties come before its subnodes. */
static const uint8_t *prop(const char *node, const char *name, uint32_t *len)
{
    size_t off = be32(dtb + 8), end = off + be32(dtb + 36);
    const char *strs = (const char *)dtb + be32(dtb + 12);
    const char *cur = "";
    int depth = 0;

    while (off + 4 <= end && off + 4 <= dtb_len) {
        uint32_t tok = be32(dtb + off);

        off += 4;
        if (tok == 1) {                                 /* FDT_BEGIN_NODE */
            const char *n = (const char *)dtb + off;
            const char *z = memchr(n, 0, dtb_len - off);
            size_t l = z != NULL ? (size_t)(z - n) : dtb_len - off;

            if (++depth >= 2)
                cur = n;
            off += (l + 4) & ~(size_t)3;
        } else if (tok == 2) {                          /* FDT_END_NODE */
            depth--;
        } else if (tok == 3) {                          /* FDT_PROP */
            uint32_t l = be32(dtb + off);
            const char *pn = strs + be32(dtb + off + 4);
            size_t nl = strlen(cur), sl = strlen(node);

            if (depth >= 2 && strcmp(pn, name) == 0 && nl >= sl &&
                strcmp(cur + nl - sl, node) == 0 && (sl == nl || node[0] == '@')) {
                *len = l;
                return dtb + off + 8;
            }
            off += 8 + ((l + 3) & ~3U);
        } else if (tok != 4) {                          /* FDT_NOP */
            break;
        }
    }
    return NULL;
}

/* VM1's function, GPA = HPA: the trapped ECAM's bus 0, the host's BAR
 * window one to one, MSIs to the vITS, no dma-coherent (RK3588's PCIe
 * DMA does not snoop; a guest that keeps its caches clean is right on
 * any board). */
static void vm1_pt(void)
{
    const uint8_t *v, *m;
    uint32_t len;
    char at[24];

    snprintf(at, sizeof(at), "@%llx", (unsigned long long)BOARD_VPCI_ECAM);
    v = prop(at, "reg", &len);
    TEST_ASSERT(v != NULL && len == 16 && be64(v) == BOARD_VPCI_ECAM &&     /* bus 0 */
                be64(v + 8) == 0x100000U && be64(v + 8) <= BOARD_VPCI_ECAM_SIZE);
    v = prop(at, "ranges", &len);
    TEST_ASSERT(v != NULL && len == 28 && be32(v) == 0x02000000U &&
                be64(v + 4) == BOARD_PCIE_MMIO && be64(v + 12) == BOARD_PCIE_MMIO &&
                be64(v + 20) == BOARD_PCIE_MMIO_SIZE);
    m = prop(at, "msi-map", &len);
    TEST_ASSERT(m != NULL && len == 16);
    TEST_ASSERT(prop(at, "dma-coherent", &len) == NULL);
    snprintf(at, sizeof(at), "@%llx", (unsigned long long)BOARD_GIC_ITS_BASE);
    v = prop(at, "reg", &len);
    TEST_ASSERT(v != NULL && len == 16 && be64(v) == BOARD_GIC_ITS_BASE && be64(v + 8) == VITS_SIZE);
    v = prop(at, "phandle", &len);              /* the msi-map's controller */
    TEST_ASSERT(v != NULL && len == 4 && m != NULL && be32(m + 4) == be32(v));
}

int main(int argc, char **argv)
{
    const bool pt = (argc == 3) && (strcmp(argv[1], "--vm1-pt") == 0);
    FILE *f = ((argc == 2) || pt) ? fopen(argv[argc - 1], "rb") : NULL;
    const uint8_t *v;
    uint32_t len;
    char at[24];

    if (f == NULL)
        return 2;
    dtb_len = fread(dtb, 1, sizeof(dtb), f);
    fclose(f);
    TEST_ASSERT(dtb_len > 40 && dtb_len < sizeof(dtb) && be32(dtb) == 0xD00DFEEDU);
    if (pt) {
        vm1_pt();
        printf("board_dtb --vm1-pt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
        return tests_failed != 0;
    }

    /* the vGIC: GICD, then GICR. */
    snprintf(at, sizeof(at), "@%llx", (unsigned long long)BOARD_GIC_DIST_BASE);
    v = prop(at, "reg", &len);
    TEST_ASSERT(v != NULL && len >= 32 && be64(v) == BOARD_GIC_DIST_BASE &&
                be64(v + 16) == BOARD_GIC_RDIST_BASE);

    /* the vuart: its page and its SPI. */
    snprintf(at, sizeof(at), "@%llx", (unsigned long long)BOARD_UART_BASE);
    v = prop(at, "reg", &len);
    TEST_ASSERT(v != NULL && len == 16 && be64(v) == BOARD_UART_BASE);
    v = prop(at, "interrupts", &len);
    TEST_ASSERT(v != NULL && len == 12 && be32(v) == 0 && be32(v + 4) + 32U == BOARD_PL011_IRQ);

    /* the hsm node: the upcall line, and what the VMs the DM launches get. */
    v = prop("hsm", "interrupts", &len);
    TEST_ASSERT(v != NULL && len == 12 && be32(v) == 0 && be32(v + 4) + 32U == BOARD_HSM_UPCALL_IRQ);
    v = prop("hsm", "hyper,guest-watchdog", &len);
#ifdef BOARD_VWDT_BASE
    TEST_ASSERT(v != NULL && len == 12 && be64(v) == BOARD_VWDT_BASE &&
                be32(v + 8) + 32U == BOARD_VWDT_IRQ);
#else
    TEST_ASSERT(v == NULL);
#endif
    /* a board may leave its vITS out of the guests' trees, never misplace it. */
    v = prop("hsm", "hyper,guest-its", &len);
    TEST_ASSERT(v == NULL || (len == 8 && be64(v) == BOARD_GIC_ITS_BASE));
    /* the BAR window, which a board without the DM layout's must name. */
    v = prop("hsm", "hyper,guest-pci-mmio", &len);
    TEST_ASSERT(v == NULL || (len == 16 && be64(v) == BOARD_PCIE_MMIO &&
                              be64(v + 8) == BOARD_PCIE_MMIO_SIZE));
#if BOARD_PCIE_ECAM_SIZE == 0
    TEST_ASSERT(v != NULL);
#endif

    printf("board_dtb %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

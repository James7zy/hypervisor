/* SPDX-License-Identifier: BSD-3-Clause */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <vm_config.h>
#include <board.h>
#include <io_req.h>
#include "stage2_build.h"
#ifdef BOARD_RK3588_H
#include <gic_v3.h>
#endif
#include "fw_carveout.h"
#include "host_test.h"
#include "guest_layout.h"
#include "hsm_uapi.h"           /* HV_HSM_IO_TEST_IPA */

int tests_run, tests_failed;
static u64 pages[PG_POOL_PAGES * 512] __attribute__((aligned(4096)));
static u64 root[512] __attribute__((aligned(4096)));

int printk(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int rc = vprintf(fmt, ap);
    va_end(ap);
    return rc;
}

#define OA_MASK 0x0000fffffffff000ULL

/* the window of `c` that holds [ipa, ipa + span), if any. */
static bool in_window(const struct vm_config *c, u64 ipa, u64 span)
{
    for (unsigned w = 0; w < VM_MAX_DEV_WIN; w++)
        if (c->dev_win[w].size && ipa >= c->dev_win[w].base &&
            ipa + span <= c->dev_win[w].base + c->dev_win[w].size)
            return true;
    return false;
}

static u64 window_bytes(const struct vm_config *c)
{
    u64 n = 0;
    for (unsigned w = 0; w < VM_MAX_DEV_WIN; w++)
        n += c->dev_win[w].size;
    return n;
}

/* the configured peer RAM window of `c`, or NULL. */
static const struct vm_config *peer_of(const struct vm_config *c)
{
    return c->peer_ram_vm ? &vm_configs[c->peer_ram_vm] : NULL;
}

static bool in_peer(const struct vm_config *c, u64 ipa, u64 span)
{
    const struct vm_config *p = peer_of(c);
    return p && ipa >= c->peer_ram_ipa && ipa + span <= c->peer_ram_ipa + p->mem_size;
}

static u64 peer_bytes;

/* Independent oracle: classify EVERY leaf by IPA, never by its MemAttr. */
static u64 check_leaves(const u64 *table, unsigned level, u64 base,
                        const struct vm_config *c, bool profile, u64 *dev_bytes)
{
    u64 span = 1ULL << (39 - 9 * level);
    u64 ram_bytes = 0;
    for (unsigned i = 0; i < 512; i++) {
        u64 d = table[i], ipa = base + i * span;
        if (!(d & 1)) {
            TEST_ASSERT(d == 0);
            continue;
        }
        if (level < 3 && (d & 3) == 3) {
            ram_bytes += check_leaves((const u64 *)(uintptr_t)(d & OA_MASK),
                                      level + 1, ipa, c, profile, dev_bytes);
            continue;
        }
        u64 pa = d & OA_MASK;
        u64 attrs = d & ~OA_MASK;
        if (ipa - (u64)BOARD_DEV_BASE < BOARD_DEV_SIZE) {
            /* only the VM's own windows, identity, Device. */
            *dev_bytes += span;
            TEST_ASSERT(in_window(c, ipa, span));
            TEST_ASSERT(pa == ipa);
            TEST_ASSERT(attrs == ((level == 3 ? 3ULL : 1ULL) | (1ULL << 2) |
                                  (3ULL << 6) | (2ULL << 8) | (1ULL << 10) |
                                  (1ULL << 54)));
        } else if (in_peer(c, ipa, span)) {
            const u64 wb = stage2_fwb_attr != 0U ? 6ULL : 15ULL;
            /* the peer's RAM, linear, Normal WB, RW, never executable. */
            const struct vm_config *p = peer_of(c);
            TEST_ASSERT(pa == p->ram_pa + ipa - c->peer_ram_ipa);
            TEST_ASSERT(attrs == ((level == 3 ? 3ULL : 1ULL) | (wb << 2) |
                                  (3ULL << 6) | (3ULL << 8) | (1ULL << 10) |
                                  (1ULL << 54)));
            peer_bytes += span;
        } else {
            const u64 wb = stage2_fwb_attr != 0U ? 6ULL : 15ULL;

            TEST_ASSERT(ipa >= c->mem_base && ipa + span <= c->mem_base + c->mem_size);
            TEST_ASSERT(pa == c->ram_pa + ipa - c->mem_base);
            TEST_ASSERT(attrs == ((level == 3 ? 3ULL : 1ULL) | (wb << 2) |
                                  (3ULL << 6) | (3ULL << 8) | (1ULL << 10)));
            if (profile) {
                TEST_ASSERT(pa + span <= 0x40080000ULL || pa >= BOARD_SVM_MEM_BASE);
                for (unsigned vm = 0; vm < NR_VMS; vm++) {
                    if (&vm_configs[vm] == c ||
                        vm_configs[vm].load_order != VM_LOAD_STATIC)
                        continue;   /* a post-launched VM owns no PA range */
                    TEST_ASSERT(pa + span <= vm_configs[vm].ram_pa ||
                                pa >= vm_configs[vm].ram_pa + vm_configs[vm].mem_size);
                }
            }
            ram_bytes += span;
        }
    }
    return ram_bytes;
}

static bool mapped(u64 ipa)
{
    const u64 *table = root;
    for (unsigned level = 1; level <= 3; level++) {
        u64 d = table[(ipa >> (39 - 9 * level)) & 511];
        if (!(d & 1))
            return false;
        if (level == 3 || (d & 3) == 1)
            return true;
        table = (const u64 *)(uintptr_t)(d & OA_MASK);
    }
    return false;
}

static void check_ram(const struct vm_config *c, bool profile)
{
    u64 dev_bytes = 0;
    peer_bytes = 0;
    /* ADR-0038: a post-launched VM's RAM comes from the device model later. */
    TEST_ASSERT(check_leaves(root, 1, 0, c, profile, &dev_bytes) ==
                (c->load_order == VM_LOAD_STATIC ? c->mem_size : 0));
    TEST_ASSERT(dev_bytes == window_bytes(c));
    if (peer_of(c)) {
        TEST_ASSERT(peer_bytes == peer_of(c)->mem_size);
        TEST_ASSERT(mapped(c->peer_ram_ipa));
        TEST_ASSERT(mapped(c->peer_ram_ipa + peer_bytes - S2_PAGE_SIZE));
        TEST_ASSERT(!mapped(c->peer_ram_ipa + peer_bytes));
    } else {
        TEST_ASSERT(peer_bytes == 0);
    }
    TEST_ASSERT(mapped(c->mem_base) == (c->load_order == VM_LOAD_STATIC));
    TEST_ASSERT(mapped(c->mem_base + c->mem_size - S2_PAGE_SIZE) ==
                (c->load_order == VM_LOAD_STATIC));
    TEST_ASSERT(!mapped(c->mem_base + c->mem_size));
    if (c->mem_base > S2_L1_BLOCK)
        TEST_ASSERT(!mapped(c->mem_base - S2_PAGE_SIZE));
    TEST_ASSERT(!mapped(BOARD_GIC_DIST_BASE));
    TEST_ASSERT(!mapped(BOARD_GIC_RDIST_BASE));
    TEST_ASSERT(!mapped(BOARD_UART_BASE));
    /* The device region outside the windows is no longer identity-mapped. */
    TEST_ASSERT(!mapped(BOARD_GIC_DIST_BASE - S2_PAGE_SIZE));
    TEST_ASSERT(!mapped(BOARD_UART_BASE + S2_L2_BLOCK));
    TEST_ASSERT(!mapped(0));
    for (unsigned w = 0; w < VM_MAX_DEV_WIN; w++) {
        if (!c->dev_win[w].size)
            continue;
        TEST_ASSERT(mapped(c->dev_win[w].base));
        TEST_ASSERT(mapped(c->dev_win[w].base + c->dev_win[w].size - S2_PAGE_SIZE));
    }
}

static int build(const struct vm_config *c, unsigned npages)
{
    struct pg_pool pool;
    memset(root, 0, sizeof(root));
    TEST_ASSERT(pg_pool_init(&pool, pages, npages) == 0);
    return stage2_build(root, &pool, c);
}

static void test_parameters(void)
{
    struct vm_config good = vm_configs[0], c;
    const struct vm_config invalid[] = {
        { .mem_base = 0x80000000, .ram_pa = 0x80000000, .mem_size = 0 },
        { .mem_base = 0x80000001, .ram_pa = 0x80000000, .mem_size = 4096 },
        { .mem_base = 0x80000000, .ram_pa = 0x80000001, .mem_size = 4096 },
        { .mem_base = 0x80000000, .ram_pa = 0x80000000, .mem_size = 4097 },
        { .mem_base = 1ULL << 39, .ram_pa = 0, .mem_size = 4096 },
        { .mem_base = (1ULL << 39) - 4096, .ram_pa = 0, .mem_size = 8192 },
        { .mem_base = 0x80000000, .ram_pa = 1ULL << 40, .mem_size = 4096 },
        { .mem_base = 0x80000000, .ram_pa = (1ULL << 40) - 4096, .mem_size = 8192 },
        { .mem_base = ~4095ULL, .ram_pa = 0, .mem_size = 8192 },
        { .mem_base = 0x80000000, .ram_pa = ~4095ULL, .mem_size = 8192 },
        { .mem_base = 0x80000000, .ram_pa = 0, .mem_size = ~4095ULL },
        { .mem_base = 0, .ram_pa = 0x80000000, .mem_size = 4096 },
        { .mem_base = BOARD_UART_BASE, .ram_pa = 0x80000000, .mem_size = 4096 },
    };
    TEST_ASSERT(build(NULL, PG_POOL_PAGES) == S2_EINVAL);
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        TEST_ASSERT(build(&invalid[i], PG_POOL_PAGES) == S2_EINVAL);
        TEST_ASSERT(root[0] == 0); /* Reject before installing device mappings. */
    }
    /* Pool exhaustion: RAM's L2 plus a window's L2 and L3 need 3 pages. */
    c = good;
    c.dev_win[0] = (struct vm_dev_window){ 0x0a000000, 0x1000 };
    TEST_ASSERT(build(&c, 1) == S2_ENOMEM);

    /* a bad window rejects the whole build before any mapping. */
    {
        const struct vm_dev_window bad_win[] = {
            { 0x0a000800, 0x1000 },                       /* unaligned base */
            { 0x0a000000, 0x0800 },                       /* partial page */
            { S2_L1_BLOCK - 0x1000, 0x2000 },             /* past the region */
            { ~0xFFFULL, 0x2000 },                        /* wraps */
            { BOARD_GIC_DIST_BASE + 0x1FF000, 0x1000 },   /* GIC trap window */
            { BOARD_UART_BASE - 0x1000, 0x2000 },         /* into the UART one */
        };
        for (unsigned i = 0; i < sizeof(bad_win) / sizeof(bad_win[0]); i++) {
            c = good;
            c.dev_win[0] = bad_win[i];
            TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
            TEST_ASSERT(root[0] == 0);
        }
        /* a VM without a vuart has no UART trap window, so the
         * physical UART page is an ordinary device window. */
        c = good;
        c.dev_win[0] = (struct vm_dev_window){ BOARD_UART_BASE, 0x1000 };
        c.vuart_base = 0;
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
        TEST_ASSERT(mapped(BOARD_UART_BASE) && !mapped(BOARD_UART_BASE + 0x1000));
        TEST_ASSERT(stage2_build_check(root, &c));
        /* Two overlapping windows: rejected before any mapping too. */
        c = good;
        c.dev_win[0] = (struct vm_dev_window){ 0x0a000000, 0x2000 };
        c.dev_win[1] = (struct vm_dev_window){ 0x0a001000, 0x1000 };
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
        TEST_ASSERT(root[0] == 0);
        /* A 4 KB window and a 2 MB block window: exactly those are mapped. */
        c = good;
        c.dev_win[0] = (struct vm_dev_window){ 0x0a000000, 0x1000 };
        c.dev_win[1] = (struct vm_dev_window){ 0x10000000, S2_L2_BLOCK };
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
        check_ram(&c, false);
        TEST_ASSERT(!mapped(0x0a001000));
        TEST_ASSERT(!mapped(0x0a000000 - S2_PAGE_SIZE));
        TEST_ASSERT(!mapped(0x10000000 + S2_L2_BLOCK));
        TEST_ASSERT(stage2_build_check(root, &c));
    }

    c = good;
    c.mem_base = (1ULL << 39) - 4096;
    c.ram_pa = (1ULL << 40) - 4096;
    c.mem_size = 4096;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(check_leaves(root, 1, 0, &c, false, &(u64){0}) == c.mem_size);
    TEST_ASSERT(stage2_build_check(root, &c));

    c.mem_base = 0x80001000;
    c.ram_pa = 0x100001000ULL;
    c.mem_size = 0x204000;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    check_ram(&c, false); /* Non-rounded OA; L3 edges across L2 boundaries. */
    c.mem_base = 0x80000000;
    c.ram_pa = 0x100000000ULL;
    c.mem_size = S2_L1_BLOCK;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    check_ram(&c, false);
}

static void test_self_check(void)
{
    struct vm_config win = vm_configs[0];
    const struct vm_config *c = &win;
    win.peer_ram_vm = 0;    /* the planted leaves below use root[4] */
    /* one 2 MB window, so the planted leaves below are blocks. */
    win.dev_win[0] = (struct vm_dev_window){ 0x10000000, S2_L2_BLOCK };
    win.dev_win[1] = (struct vm_dev_window){ 0, 0 };
    TEST_ASSERT(build(c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(stage2_build_check(root, c));
    u64 *ram = (u64 *)(uintptr_t)(root[c->mem_base / S2_L1_BLOCK] & OA_MASK);
    unsigned idx = (c->mem_base / S2_L2_BLOCK) & 511;
    u64 saved = ram[idx];
    const u64 bad[] = { 0, saved ^ (1ULL << 6), saved ^ (1ULL << 2),
                       saved + S2_L2_BLOCK };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        ram[idx] = bad[i];
        TEST_ASSERT(!stage2_build_check(root, c));
    }
    ram[idx] = saved;
    u64 *dev = (u64 *)(uintptr_t)(root[0] & OA_MASK);
    const unsigned wi = 0x10000000 / S2_L2_BLOCK;
    u64 device = dev[wi];
    root[4] = device; /* Extra leaf mislabeled Device must still be rejected. */
    TEST_ASSERT(!stage2_build_check(root, c));
    root[4] = saved;
    TEST_ASSERT(!stage2_build_check(root, c));
    root[4] = 0;
    dev[wi] = 0;      /* the authorized window must be there */
    TEST_ASSERT(!stage2_build_check(root, c));
    dev[wi] = device;
    /* A correct-looking identity Device leaf just past the window. */
    dev[wi + 1] = device + S2_L2_BLOCK;
    TEST_ASSERT(!stage2_build_check(root, c));
    dev[wi + 1] = 0;
    dev[BOARD_UART_BASE / S2_L2_BLOCK] = device;
    TEST_ASSERT(!stage2_build_check(root, c));
    dev[BOARD_UART_BASE / S2_L2_BLOCK] = 0;
    TEST_ASSERT(stage2_build_check(root, c));
}

/* a passthrough window may share the PL011 2 MB block, but not
 * the vuart page or an io_req page, and only one VM may own it. */
static void test_passthrough_window(void)
{
    struct vm_config c = vm_configs[0];
    const struct vm_dev_window bad_win[] = {
        { BOARD_UART_BASE, 0x1000 },                                 /* vuart */
        { BOARD_IO_REQ_IPA + (NR_VMS - 1) * IO_REQ_PAGE_SIZE, 0x1000 }, /* io_req */
    };

    TEST_ASSERT(c.vuart_base == BOARD_UART_BASE);
    c.dev_win[0] = (struct vm_dev_window){ BOARD_UART_BASE + 0x40000, 0x1000 };
    c.dev_win[1] = (struct vm_dev_window){ 0, 0 };
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(mapped(BOARD_UART_BASE + 0x40000) && !mapped(BOARD_UART_BASE));
    TEST_ASSERT(stage2_build_check(root, &c));
    for (unsigned i = 0; i < sizeof(bad_win) / sizeof(bad_win[0]); i++) {
        c.dev_win[0] = bad_win[i];
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
        TEST_ASSERT(root[0] == 0);
    }
#ifdef CONFIG_SVM_XVM2
    /* VM1 owns the PL061 (board.h); another VM asking for it is refused. */
    const struct vm_dev_window pl061 = BOARD_SVM2_PT_MMIO;
    TEST_ASSERT(vm_configs[1].dev_win[1].base == pl061.base &&
                vm_configs[1].dev_win[1].size == pl061.size);
    c.dev_win[0] = pl061;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
    TEST_ASSERT(root[0] == 0);
    c.arch.vmid = vm_configs[1].arch.vmid;     /* the owner itself may */
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
#endif
}

/* a Service VM may map one peer VM's RAM at a window IPA. */
static void test_peer_window(void)
{
#if !defined(CONFIG_GUEST_SVM)  /* the Linux pair: 2 MB-block RAM, peer window */
    /* VM0 (Service) sees VM1's RAM at BOARD_PEER_RAM_IPA. */
    TEST_ASSERT(vm_configs[0].peer_ram_vm == 1 &&
                vm_configs[0].peer_ram_ipa == BOARD_PEER_RAM_IPA);
    TEST_ASSERT(vm_configs[1].peer_ram_vm == 0);
    struct vm_config c = vm_configs[0];
    c.peer_ram_vm = 1;
    c.peer_ram_ipa = 0x100000000ULL;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(stage2_build_check(root, &c));
    check_ram(&c, false);

    /* Tampering with the window is caught by the check. */
    u64 *l2 = (u64 *)(uintptr_t)(root[4] & OA_MASK);
    u64 saved = l2[0];
    l2[0] = saved & ~(1ULL << 54);              /* executable */
    TEST_ASSERT(!stage2_build_check(root, &c));
    l2[0] = 0;                                  /* a block missing */
    TEST_ASSERT(!stage2_build_check(root, &c));
    l2[0] = saved;
    u64 past = vm_configs[1].mem_size / S2_L2_BLOCK;
    l2[past] = saved + vm_configs[1].mem_size;  /* one block too many */
    TEST_ASSERT(!stage2_build_check(root, &c));
    l2[past] = 0;
    TEST_ASSERT(stage2_build_check(root, &c));

    /* Invalid windows are refused before anything is mapped. */
    struct vm_config bad[6];
    for (unsigned i = 0; i < 6; i++)
        bad[i] = c;
    bad[0].peer_ram_vm = NR_VMS;                     /* no such VM */
    bad[1] = vm_configs[1];                          /* itself */
    bad[1].peer_ram_vm = 1;
    bad[1].peer_ram_ipa = 0x100000000ULL;
    bad[2].peer_ram_ipa = 0x100000800ULL;            /* misaligned */
    bad[3].peer_ram_ipa = 0x08000000ULL;             /* device region */
    bad[4].peer_ram_ipa = c.mem_base;                /* over its own RAM */
    bad[5].peer_ram_ipa = (1ULL << 39) - S2_PAGE_SIZE; /* past the IPA space */
    for (unsigned i = 0; i < 6; i++)
        TEST_ASSERT(build(&bad[i], PG_POOL_PAGES) != 0);
    /* Only the Service VM may declare a window: the same window in a config
     * whose vmid is not the Service VM's is refused. */
    struct vm_config user = c;
    user.arch.vmid = (u16)(vm_configs[1].arch.vmid + 7);
    TEST_ASSERT(build(&user, PG_POOL_PAGES) != 0);
#endif
}

/* static VM1 forwards only what hyper-dm --vmid 1 serves: the HSM's
 * io_req probe and the two virtio-mmio slots of its tree, which
 * guest_fdt_compare.py --virtio ties to guest/arm64/qemu_virt.dts
 * (virtio_mmio@b000000, @b000200) -- unmapped, so they reach the
 * forward path at all. The Service VM forwards nothing. */
static void test_forward_windows(void)
{
    const struct vm_config *c = &vm_configs[1];

    TEST_ASSERT(c->arch.fwd_win[0].base == HV_HSM_IO_TEST_IPA && c->arch.fwd_win[0].size == 4U);
    TEST_ASSERT(c->arch.fwd_win[1].base == GUEST_VIRTIO_BASE &&
                c->arch.fwd_win[1].size == 2U * GUEST_VIRTIO_STRIDE);
    TEST_ASSERT(vm_configs[0].arch.fwd_win[0].size == 0U && vm_configs[0].arch.fwd_win[1].size == 0U);
    TEST_ASSERT(build(c, PG_POOL_PAGES) == 0);
    for (u32 w = 0; w < 2U; w++)
        TEST_ASSERT(!mapped(c->arch.fwd_win[w].base) &&
                    !mapped(c->arch.fwd_win[w].base + c->arch.fwd_win[w].size - 1U));
}

#if !defined(CONFIG_GUEST_SVM) && CONFIG_NR_VMS > 2
static void post_launched_slot(const struct vm_config *c)
{
    TEST_ASSERT(c->load_order == VM_LOAD_POST_LAUNCHED && c->mem_size != 0);
    /* ADR-0039: the DM's layout is this slot's. The vGIC, vuart and
     * watchdog are the board's: the DM reads them from the Service VM's
     * tree (guest_fdt_test). */
    TEST_ASSERT(c->mem_base == GUEST_RAM_BASE && c->mem_size == GUEST_RAM_MAX);
    TEST_ASSERT(c->entry == GUEST_KERNEL_IPA && c->arch.bootinfo_ipa == GUEST_DTB_IPA);
    TEST_ASSERT(c->nr_vcpus == GUEST_NR_VCPUS);   /* the DM's tree describes them */
    TEST_ASSERT(build(c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(stage2_build_check(root, c));
    TEST_ASSERT(!mapped(c->mem_base) && !mapped(c->mem_base + c->mem_size - S2_PAGE_SIZE));
    /* the DM's RTC is forwarded: unmapped, and not the vuart's. */
    TEST_ASSERT(!mapped(GUEST_RTC_BASE) && GUEST_RTC_BASE != c->vuart_base);
    /* the watchdog, if the board has one, is trapped, not mapped. */
    TEST_ASSERT(c->vwdt_base == 0 || !mapped(c->vwdt_base));
    /* so are its PCI windows, ECAM and MMIO, end to end. */
    TEST_ASSERT(!mapped(GUEST_PCI_ECAM) && !mapped(GUEST_PCI_ECAM + GUEST_PCI_ECAM_SIZE - S2_PAGE_SIZE));
    TEST_ASSERT(!mapped(GUEST_PCI_MMIO) && !mapped(GUEST_PCI_MMIO_END - S2_PAGE_SIZE));
    /* a real-time VM's passed-through function is the board's,
     * GPA = HPA: the tree's ECAM is where the hypervisor traps it and its
     * window covers where the hypervisor placed the BARs. */
    /* pt INTx: the guest's swizzle is the host's, SPI for SPI. */
    TEST_ASSERT(32U + GUEST_PCI_SPI == BOARD_PCIE_INTX_SPI && GUEST_PCI_SPIS == 4U);
    TEST_ASSERT(GUEST_PCI_ECAM == BOARD_VPCI_ECAM && GUEST_PCI_ECAM_SIZE <= BOARD_VPCI_ECAM_SIZE &&
                GUEST_PCI_MMIO == BOARD_PCIE_MMIO &&
                GUEST_PCI_MMIO_END >= BOARD_PCIE_MMIO + BOARD_PCIE_MMIO_SIZE);
    /* The same tables as a static VM's would be missing all of its RAM. */
    struct vm_config as_static = *c;
    as_static.load_order = VM_LOAD_STATIC;
    TEST_ASSERT(!stage2_build_check(root, &as_static));
    /* A RAM leaf where none may be is caught -- even a well-formed one
     * inside the window, which only the "no RAM bytes" rule refuses. */
    {
        struct pg_pool spare;   /* pages the build above never reached */
        bool flush = false;

        TEST_ASSERT(pg_pool_init(&spare, pages + 200 * 512, 8) == 0);
        TEST_ASSERT(s2_map(root, &spare, c->mem_base, c->ram_pa, S2_PAGE_SIZE,
                           S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
        TEST_ASSERT(!stage2_build_check(root, c));
    }
    root[1] = (c->mem_base & ~(S2_L1_BLOCK - 1)) | 0x705ULL;
    TEST_ASSERT(!stage2_build_check(root, c));

    struct vm_config peer = vm_configs[0];
    peer.peer_ram_vm = (u32)(c - vm_configs);
    peer.peer_ram_ipa = 0x100000000ULL;
    TEST_ASSERT(build(&peer, PG_POOL_PAGES) != 0);
}
#endif

/* ADR-0038: a post-launched VM is built without RAM (its window stays
 * unmapped and the self-check insists), and no Service VM may take one as
 * its peer -- it has no RAM partition to map. */
static void test_post_launched(void)
{
    /* every slot the board configures gives its guest 1..VCPUS_PER_VM vCPUs
     * (vm_init halts otherwise) */
    for (u32 v = 0; v < (u32)NR_VMS; v++)
        TEST_ASSERT(vm_configs[v].nr_vcpus >= 1U && vm_configs[v].nr_vcpus <= VCPUS_PER_VM);
#if !defined(CONFIG_GUEST_SVM) && CONFIG_NR_VMS > 2
    u32 post = 0U;

    /* two VMs the DM launches; no two VMs share a VMID (their TLB entries) */
    for (u32 v = 0; v < (u32)NR_VMS; v++) {
        post += vm_configs[v].load_order == VM_LOAD_POST_LAUNCHED ? 1U : 0U;
        for (u32 o = 0; o < v; o++)
            TEST_ASSERT(vm_configs[v].arch.vmid != vm_configs[o].arch.vmid);
    }
    TEST_ASSERT(post >= 2U);
    for (u32 v = 0; v < (u32)NR_VMS; v++)
        if (vm_configs[v].load_order == VM_LOAD_POST_LAUNCHED)
            post_launched_slot(&vm_configs[v]);
#endif
}

/* firmware-reserved memory (BOARD_FW_CARVEOUT) never reaches a
 * Stage-2. The SVM pair: VM0 is the Service VM, VM1 a static VM; the
 * carveout profile makes VM1's RAM and the secure UART page firmware's. */
static void test_carveout(void)
{
#ifdef CONFIG_GUEST_SVM
    const u64 ram = BOARD_SVM2_RAM_PA, end = ram + BOARD_SVM_MEM_SIZE;
    const u64 uart = 0x09040000ULL;
    static const u64 zero[512];
    struct vm_config c = vm_configs[0];
    u32 w = 0;

    /* The Service VM's window onto VM1's RAM: allowed, unless that RAM
     * is firmware's -- VM1 being left OFF would not unmap it. */
    c.peer_ram_vm = 1;
    c.peer_ram_ipa = 0x100000000ULL;
#ifndef CONFIG_SVM_CARVEOUT
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(stage2_build_check(root, &c));
    TEST_ASSERT(!fw_carveout_hit(ram, end - ram));
    (void)uart;
    (void)zero;
    (void)w;
#else
    TEST_ASSERT(build(&c, PG_POOL_PAGES) != 0);

    TEST_ASSERT(!fw_carveout_hit(ram - S2_PAGE_SIZE, S2_PAGE_SIZE));
    TEST_ASSERT(fw_carveout_hit(ram - S2_PAGE_SIZE, 2 * S2_PAGE_SIZE));
    TEST_ASSERT(fw_carveout_hit(end - S2_PAGE_SIZE, S2_PAGE_SIZE));
    TEST_ASSERT(!fw_carveout_hit(end, S2_PAGE_SIZE));
    TEST_ASSERT(!fw_carveout_hit(ram, 0));
    TEST_ASSERT(fw_carveout_hit(uart, S2_PAGE_SIZE));
    TEST_ASSERT(!fw_carveout_hit(uart + S2_PAGE_SIZE, S2_PAGE_SIZE));

    /* VM0 is clear; VM1's RAM is firmware's: refused before any mapping,
     * and the self-check refuses it too. */
    TEST_ASSERT(build(&vm_configs[0], PG_POOL_PAGES) == 0);
    TEST_ASSERT(stage2_build_check(root, &vm_configs[0]));
    TEST_ASSERT(build(&vm_configs[1], PG_POOL_PAGES) == S2_EINVAL);
    TEST_ASSERT(memcmp(root, zero, sizeof(zero)) == 0);
    /* The same tables built by hand, leaf for leaf what stage2_build would
     * write: only the carveout makes the self-check refuse them. */
    {
        const struct vm_config *v1 = &vm_configs[1];
        struct pg_pool pool;
        bool flush = false;
        int rc = 0;

        memset(root, 0, sizeof(root));
        TEST_ASSERT(pg_pool_init(&pool, pages, PG_POOL_PAGES) == 0);
        for (u32 i = 0; i < VM_MAX_DEV_WIN && rc == 0; i++)
            if (v1->dev_win[i].size != 0)
                rc = s2_map(root, &pool, v1->dev_win[i].base, v1->dev_win[i].base,
                            v1->dev_win[i].size,
                            S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN, &flush);
        if (rc == 0)
            rc = s2_map(root, &pool, v1->mem_base, v1->ram_pa, v1->mem_size,
                        S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush);
        TEST_ASSERT(rc == 0);
        TEST_ASSERT(!stage2_build_check(root, v1));
    }

    /* A post-launched VM has no static RAM: its ram_pa is not mapped. */
    c = vm_configs[1];
    c.load_order = VM_LOAD_POST_LAUNCHED;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);

    /* A device window (GPA = HPA) on the secure UART is refused; the page
     * after it is not. */
    c = vm_configs[0];
    while (w < VM_MAX_DEV_WIN && c.dev_win[w].size != 0)
        w++;
    TEST_ASSERT(w < VM_MAX_DEV_WIN);
    if (w < VM_MAX_DEV_WIN) {
        c.dev_win[w].base = uart;
        c.dev_win[w].size = S2_PAGE_SIZE;
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
        c.dev_win[w].base = uart + S2_PAGE_SIZE;
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
        TEST_ASSERT(stage2_build_check(root, &c));
    }
#endif
#endif
}

/* FEAT_S2FWB: every configuration builds in the FWB format (RAM and
 * peer leaves force write-back, the oracle above asks for MemAttr 0b0110),
 * and the self-check refuses the other format's tables. */
static void test_fwb(void)
{
    struct pg_pool pool;

    for (u32 i = 0; i < NR_VMS; i++) {
        stage2_fwb_attr = 0;
        memset(root, 0, sizeof(root));
        TEST_ASSERT(pg_pool_init(&pool, pages, PG_POOL_PAGES) == 0);
        TEST_ASSERT(stage2_build(root, &pool, &vm_configs[i]) == 0);
        stage2_fwb_attr = S2_FWB;
        /* a static VM's RAM: tables of the plain format fail the check */
        TEST_ASSERT(stage2_build_check(root, &vm_configs[i]) ==
                    (vm_configs[i].load_order != VM_LOAD_STATIC));
        memset(root, 0, sizeof(root));
        TEST_ASSERT(pg_pool_init(&pool, pages, PG_POOL_PAGES) == 0);
        TEST_ASSERT(stage2_build(root, &pool, &vm_configs[i]) == 0);
        check_ram(&vm_configs[i], true);
    }
    stage2_fwb_attr = 0;
}

#ifdef BOARD_RK3588_H
/* RK3588: the device region is 0xF0000000-0xFFFFFFFF (board.h); below it is
 * RAM, QEMU virt's first GB included. And its cores are numbered in Aff1. */
static void test_rk3588(void)
{
    struct vm_config c = vm_configs[0];
    const struct vm_dev_window bad_win[] = {
        { 0x0a000000, 0x1000 },                       /* QEMU's device space: RAM here */
        { BOARD_DEV_BASE - 0x1000, 0x2000 },          /* straddles the base */
        { BOARD_DEV_BASE + BOARD_DEV_SIZE - 0x1000, 0x2000 }, /* past the end */
        { BOARD_GIC_DIST_BASE + 0x100000, 0x1000 },   /* GIC trap window */
    };

    TEST_ASSERT(build(&vm_configs[0], PG_POOL_PAGES) == 0);
    check_ram(&vm_configs[0], true);
    TEST_ASSERT(!mapped(BOARD_UART_BASE));            /* the vuart traps */
    /* a VM given a function sees its ECAM where the DM's layout has one;
     * the BAR window (GPA = HPA) is outside that layout, the DM names it
     * from the hsm node (guest_fdt_test). */
    TEST_ASSERT(GUEST_PCI_ECAM == BOARD_VPCI_ECAM && GUEST_PCI_ECAM_SIZE == BOARD_VPCI_ECAM_SIZE);
    TEST_ASSERT(BOARD_PCIE_MMIO >= GUEST_RAM_BASE + GUEST_RAM_MAX &&
                BOARD_PCIE_MMIO + BOARD_PCIE_MMIO_SIZE <= (1ULL << 32));
    for (unsigned i = 0; i < sizeof(bad_win) / sizeof(bad_win[0]); i++) {
        c = vm_configs[0];
        c.dev_win[0] = bad_win[i];
        TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
    }
    /* First and last page of the region: identity, and the check agrees. */
    c = vm_configs[0];
    c.dev_win[0] = (struct vm_dev_window){ BOARD_DEV_BASE, 0x1000 };
    c.dev_win[1] = (struct vm_dev_window){ BOARD_DEV_BASE + BOARD_DEV_SIZE - 0x1000, 0x1000 };
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(mapped(BOARD_DEV_BASE) && mapped(BOARD_DEV_BASE + BOARD_DEV_SIZE - 0x1000));
    TEST_ASSERT(stage2_build_check(root, &c));
    /* RAM may not reach into the region; right below it is fine. */
    c = vm_configs[0];
    c.mem_base = BOARD_DEV_BASE - S2_L2_BLOCK;
    c.ram_pa = 0x80000000;
    c.mem_size = 2 * S2_L2_BLOCK;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == S2_EINVAL);
    c.mem_size = S2_L2_BLOCK;
    TEST_ASSERT(build(&c, PG_POOL_PAGES) == 0);
    TEST_ASSERT(stage2_build_check(root, &c));

    /* ICC_SGI1R targets: Aff1 field plus TargetList bit Aff0. */
    TEST_ASSERT(gic_sgi1r_target(BOARD_PCPU_MPIDR(0)) == 1ULL);
    TEST_ASSERT(gic_sgi1r_target(BOARD_PCPU_MPIDR(5)) == ((5ULL << 16) | 1ULL));
    TEST_ASSERT(gic_sgi1r_target(BOARD_PCPU_MPIDR(7) | 0x81000000ULL) == ((7ULL << 16) | 1ULL));
    TEST_ASSERT(gic_sgi1r_target(3ULL) == (1ULL << 3));          /* QEMU virt's pCPU3 */
    TEST_ASSERT(gic_sgi1r_target(0x200010300ULL) ==
                ((3ULL << 16) | (1ULL << 32) | (2ULL << 48) | 1ULL));
    /* GICD_IROUTER and GICR_TYPER views of the same MPIDR (MT/U dropped). */
    TEST_ASSERT(gic_irouter_aff(BOARD_PCPU_MPIDR(6) | 0x81000000ULL) == 0x600ULL);
    TEST_ASSERT(gic_irouter_aff(0x200010300ULL) == 0x200010300ULL);
    TEST_ASSERT(gic_typer_aff(0x200010300ULL) == 0x02010300ULL);
    TEST_ASSERT(gic_typer_aff(BOARD_PCPU_MPIDR(3) | 0x81000000ULL) == 0x300ULL);
    /* rk3588.dts names no device-model device: VM1 forwards nothing. */
    TEST_ASSERT(vm_configs[1].arch.fwd_win[0].size == 0U && vm_configs[1].arch.fwd_win[1].size == 0U);
}
#endif

int main(void)
{
    struct pg_pool pool;

    TEST_ASSERT(BOARD_KICK_SGI < 8U);     /* not a conventionally Secure SGI */
#ifdef BOARD_RK3588_H
    test_rk3588();
    printf("stage2_build: %d assertions, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
#endif

#ifdef CONFIG_SVM_CARVEOUT
    test_carveout();
    printf("stage2_build: %d assertions, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
#endif
    for (u32 i = 0; i < NR_VMS; i++) {
        memset(root, 0, sizeof(root));
        TEST_ASSERT(pg_pool_init(&pool, pages, PG_POOL_PAGES) == 0);
        TEST_ASSERT(stage2_build(root, &pool, &vm_configs[i]) == 0);
        check_ram(&vm_configs[i], true);
    }
    test_parameters();
    test_self_check();
    test_passthrough_window();
    test_peer_window();
    test_post_launched();
    test_forward_windows();
    test_carveout();
    test_fwb();
    printf("stage2_build: %d assertions, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}

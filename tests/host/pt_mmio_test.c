/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: run-time assignment of the board's platform
 * devices (arch/arm64/guest/pt_mmio.c) over the real Stage-2 tables
 * (s2_table.c), one per VM; the region ops are recorded and can be made to
 * fail. Built three times: PT_CLAIM gives VM1's configuration the PL061
 * page as a device window, which takes it out of run-time hands; PT_WIN3
 * is a board with a three-page device (pt_mmio_win3.h).
 */
#include <board.h>
#include <vm.h>
#include <vm_config.h>
#include <vm_mem.h>
#include <hypercall.h>
#include <pgpool.h>
#include "host_test.h"
#include "../../hypervisor/arch/arm64/guest/pt_mmio.h"
#include "../../hypervisor/arch/arm64/mmu/s2_table.h"

int tests_run;
int tests_failed;

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS] = {
#ifdef PT_CLAIM
    [1] = { .dev_win = { { 0x09030000UL + 0x0, 0x1000 } } },
#endif
};

static int s2_rc;
static u32 s2_calls, s2_op, s2_prot;
static u64 s2_ipa, s2_pa, s2_len;
static struct vm *s2_vm;

/* The tables: a root per VM. s2_rc fails every op, bad_page the UNMAPs that
 * reach that page; a failing op changes nothing. Lookups never fail for it:
 * a page the test cannot unmap is still there to be found. */
#define PAGE 0x1000ULL
#define POOL_PAGES 16U
static u8 pool_mem[POOL_PAGES][PAGE] __attribute__((aligned(4096)));
static struct pg_pool pool;
static u64 *root[NR_VMS];
static u64 bad_page = ~0ULL;

static void tables_reset(void)
{
    TEST_ASSERT(pg_pool_init(&pool, pool_mem, POOL_PAGES) == 0);
    for (u32 i = 0; i < NR_VMS; i++)
        root[i] = pg_pool_alloc(&pool);
}

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    bool flush = false;
    int rc;

    s2_calls++; s2_vm = m; s2_op = op; s2_ipa = ipa; s2_pa = pa; s2_len = len; s2_prot = prot;
    if (s2_rc != 0)
        return s2_rc;
    if (op == HC_MEM_OP_UNMAP && bad_page >= ipa && bad_page - ipa < len)
        return VM_MEM_EBUSY;
    rc = op == HC_MEM_OP_MAP ?
         s2_map(root[m - vm], &pool, ipa, pa, len, s2_attr_from_prot(prot), &flush) :
         s2_unmap(root[m - vm], &pool, ipa, len, &flush);
    return rc == 0 ? 0 : (rc == S2_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL);
}

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    return s2_lookup(root[m - vm], gpa, pa) == 0 ? 0 : VM_MEM_EINVAL;
}

#define PL061 0x09030000ULL

/* ids up to 0xFFFF are PCI functions (pt_pci.c's). */
static u32 pci_calls, pci_bdf;
static struct vm *pci_vm;
int pt_pci_dev_assign(struct vm *m, u32 bdf) { pci_calls++; pci_vm = m; pci_bdf = bdf; return 7; }
int pt_pci_dev_deassign(struct vm *m, u32 bdf) { pci_calls += 0x100; pci_vm = m; pci_bdf = bdf; return 8; }
void pt_pci_vm_quiesce(struct vm *m) { pci_calls += 0x10000; pci_vm = m; }
int pt_pci_dev_intx(struct vm *m, u32 bdf) { pci_calls += 0x1000000; pci_vm = m; pci_bdf = bdf; return 9; }

#ifndef PT_CLAIM
#ifdef PT_WIN3
#define WIN_PAGES 3U
#else
#define WIN_PAGES 1U
#endif
#define FILL_PA 0x50000000ULL          /* RAM: the Service VM's to give */
#define NOT_MAPPED (~0ULL)

/* What the Service VM did to a page of the window (HC_VM_MEM_REGION, which
 * lets it on a static VM) between the assign and the deassign. */
enum page_state { KEPT, HOLE, FILLED, PAGE_STATES };
static const char *const state_name[] = { "kept", "hole", "filled" };
static u32 st[WIN_PAGES];

#define CASE_ASSERT(cond, ...) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        printf("FAIL %s:%d: window", __FILE__, __LINE__); \
        for (u32 k_ = 0; k_ < WIN_PAGES; k_++) \
            printf(" %s", state_name[st[k_]]); \
        printf(": " __VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static u64 pa_of(struct vm *m, u64 gpa)
{
    u64 pa;

    return vm_arch_gpa2hpa(m, gpa, &pa) == 0 ? pa : NOT_MAPPED;
}

/* VM `a` with the device, its pages then as case `c` says (base 3). The
 * pages next to the window are GPA = HPA too, and not the device's. */
static void window_setup(struct vm *a, u32 c)
{
    s2_rc = 0, bad_page = ~0ULL;
    for (u32 i = 0; i < NR_VMS; i++)
        pt_mmio_vm_release(&vm[i]);
    tables_reset();
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == 0);
    TEST_ASSERT(vm_arch_mem_region(a, HC_MEM_OP_MAP, PL061 - PAGE, PL061 - PAGE, PAGE,
                                   VM_MEM_R) == 0);
    TEST_ASSERT(vm_arch_mem_region(a, HC_MEM_OP_MAP, PL061 + WIN_PAGES * PAGE,
                                   PL061 + WIN_PAGES * PAGE, PAGE, VM_MEM_R) == 0);
    for (u32 k = 0; k < WIN_PAGES; k++, c /= PAGE_STATES) {
        u64 p = PL061 + k * PAGE;

        st[k] = c % PAGE_STATES;
        if (st[k] != KEPT)
            TEST_ASSERT(vm_arch_mem_region(a, HC_MEM_OP_UNMAP, p, 0, PAGE, 0) == 0);
        if (st[k] == FILLED)
            TEST_ASSERT(vm_arch_mem_region(a, HC_MEM_OP_MAP, p, FILL_PA + k * PAGE, PAGE,
                                           VM_MEM_R | VM_MEM_W) == 0);
    }
}

/* After a deassign that said 0: no page of the device left in VM `a`, what
 * filled a hole still there, the neighbours too, and the device is free. */
static void window_gone(struct vm *a, struct vm *b)
{
    int rc;

    for (u32 k = 0; k < WIN_PAGES; k++) {
        u64 p = PL061 + k * PAGE, pa = pa_of(a, p);

        CASE_ASSERT(pa != p, "deassign left the device's page %u mapped", (unsigned)k);
        if (st[k] == FILLED)
            CASE_ASSERT(pa == FILL_PA + k * PAGE,
                        "deassign took the page that filled hole %u", (unsigned)k);
    }
    CASE_ASSERT(pa_of(a, PL061 - PAGE) == PL061 - PAGE &&
                pa_of(a, PL061 + WIN_PAGES * PAGE) == PL061 + WIN_PAGES * PAGE,
                "deassign unmapped a page next to the window");
    rc = vm_arch_dev_deassign(a, PL061);
    CASE_ASSERT(rc == VM_DEV_ENODEV, "second deassign %d, want ENODEV", rc);
    rc = vm_arch_dev_assign(b, PL061);
    CASE_ASSERT(rc == 0, "assign to another VM %d, the device is stuck", rc);
    for (u32 k = 0; k < WIN_PAGES; k++)
        CASE_ASSERT(pa_of(b, PL061 + k * PAGE) == PL061 + k * PAGE,
                    "the new owner lacks page %u", (unsigned)k);
}

/* A deassign whose window is no longer whole: every mix of page states. */
static void test_window_holes(struct vm *a, struct vm *b)
{
    u32 cases = 1;
    int rc;

    for (u32 k = 0; k < WIN_PAGES; k++)
        cases *= PAGE_STATES;
    for (u32 c = 0; c < cases; c++) {
        window_setup(a, c);
        rc = vm_arch_dev_deassign(b, PL061);
        CASE_ASSERT(rc == VM_DEV_ENODEV, "deassign by a VM without it %d", rc);
        rc = vm_arch_dev_deassign(a, PL061);
        CASE_ASSERT(rc == 0, "deassign %d, want 0 (EBUSY is %d)", rc, VM_DEV_EBUSY);
        if (rc == 0)
            window_gone(a, b);
        /* An UNMAP that really fails, at each page the device still has:
         * EBUSY, the owner kept, and a retry finishes the job. */
        for (u32 k = 0; k < WIN_PAGES; k++) {
            window_setup(a, c);
            if (st[k] != KEPT)
                continue;
            bad_page = PL061 + k * PAGE;
            rc = vm_arch_dev_deassign(a, PL061);
            CASE_ASSERT(rc == VM_DEV_EBUSY, "UNMAP of page %u fails: deassign %d, want EBUSY",
                        (unsigned)k, rc);
            CASE_ASSERT(pa_of(a, bad_page) == bad_page, "page %u gone", (unsigned)k);
            rc = vm_arch_dev_assign(b, PL061);
            CASE_ASSERT(rc == VM_DEV_EBUSY, "UNMAP of page %u failed: assign to another VM %d",
                        (unsigned)k, rc);
            bad_page = ~0ULL;
            rc = vm_arch_dev_deassign(a, PL061);
            CASE_ASSERT(rc == 0, "deassign again after page %u failed: %d, want 0",
                        (unsigned)k, rc);
            if (rc == 0)
                window_gone(a, b);
        }
    }
}
#endif

int main(void)
{
    struct vm *a = &vm[1], *b = &vm[2];

    tables_reset();
    /* The hypervisor's: the console UART, anywhere in the GIC window, the
     * SMMU; nothing reaches the Stage-2. Anything else unlisted: ENODEV. */
    TEST_ASSERT(vm_arch_dev_assign(a, BOARD_UART_BASE) == VM_DEV_EPERM);
    TEST_ASSERT(vm_arch_dev_assign(a, BOARD_GIC_RDIST_BASE) == VM_DEV_EPERM);
    TEST_ASSERT(vm_arch_dev_assign(a, BOARD_SMMUV3_BASE) == VM_DEV_EPERM);
    TEST_ASSERT(vm_arch_dev_assign(a, 0x09040000ULL) == VM_DEV_ENODEV);
    TEST_ASSERT(vm_arch_dev_assign(a, PL061 + 0x1000) == VM_DEV_ENODEV);   /* not its base */
    TEST_ASSERT(s2_calls == 0 && pci_calls == 0);
    /* A BDF goes to pt_pci.c, its answer back as it is; 64 KB does not. */
    TEST_ASSERT(vm_arch_dev_assign(a, 0xFFFF) == 7 && pci_vm == a && pci_bdf == 0xFFFFU);
    TEST_ASSERT(vm_arch_dev_deassign(b, 0x10) == 8 && pci_vm == b && pci_bdf == 0x10U);
    TEST_ASSERT(vm_arch_dev_assign(a, 0x10000) == VM_DEV_ENODEV && pci_calls == 0x101U);
    /* INTx: a PCI function's is pt_pci's to bind; a platform device has none to name */
    TEST_ASSERT(vm_arch_dev_intx(b, 0x300) == 9 && pci_vm == b && pci_bdf == 0x300U);
    TEST_ASSERT(vm_arch_dev_intx(b, PL061) == VM_DEV_EINVAL && pci_calls == 0x1000101U);
    pci_calls = 0x101U;
    vm_arch_dev_quiesce(b);
    TEST_ASSERT(pci_calls == 0x10101U && pci_vm == b && s2_calls == 0);
#ifdef PT_CLAIM
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == VM_DEV_EBUSY);
    TEST_ASSERT(vm_arch_dev_assign(b, PL061) == VM_DEV_EBUSY);
    TEST_ASSERT(vm_arch_dev_deassign(a, PL061) == VM_DEV_ENODEV && s2_calls == 0);
    printf("pt_mmio (claimed) %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
#elif defined(PT_WIN3)
    test_window_holes(a, b);
    printf("pt_mmio (3 pages) %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
#else
    /* Its page, GPA = HPA, device memory, read/write. */
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == 0);
    TEST_ASSERT(s2_calls == 1 && s2_vm == a && s2_op == HC_MEM_OP_MAP && s2_ipa == PL061 &&
                s2_pa == PL061 && s2_len == 0x1000 &&
                s2_prot == (VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE));
    /* One owner: again, or another VM, is refused without a Stage-2 op. */
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == VM_DEV_EBUSY);
    TEST_ASSERT(vm_arch_dev_assign(b, PL061) == VM_DEV_EBUSY);
    TEST_ASSERT(vm_arch_dev_deassign(b, PL061) == VM_DEV_ENODEV && s2_calls == 1);
    /* Deassign: unmapped, free again; a second one finds nothing. */
    TEST_ASSERT(vm_arch_dev_deassign(a, PL061) == 0);
    TEST_ASSERT(s2_calls == 2 && s2_vm == a && s2_op == HC_MEM_OP_UNMAP && s2_ipa == PL061 &&
                s2_len == 0x1000);
    TEST_ASSERT(vm_arch_dev_deassign(a, PL061) == VM_DEV_ENODEV && s2_calls == 2);
    /* A Stage-2 that cannot map (no table pages): no owner left behind. */
    s2_rc = VM_MEM_EBUSY;
    TEST_ASSERT(vm_arch_dev_assign(b, PL061) == VM_DEV_EBUSY);
    s2_rc = 0;
    TEST_ASSERT(vm_arch_dev_assign(b, PL061) == 0);
    /* An unmap that fails keeps the owner (its page may still be mapped). */
    s2_rc = VM_MEM_EINVAL;
    TEST_ASSERT(vm_arch_dev_deassign(b, PL061) == VM_DEV_EBUSY);
    s2_rc = 0;
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == VM_DEV_EBUSY);
    /* Destroy (vm_arch_destroy) frees it without a Stage-2 op: the tables
     * are gone already; another VM's release does not. */
    pt_mmio_vm_release(a);
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == VM_DEV_EBUSY);
    u32 n = s2_calls;
    pt_mmio_vm_release(b);
    TEST_ASSERT(s2_calls == n);
    TEST_ASSERT(vm_arch_dev_assign(a, PL061) == 0);
    vm_arch_dev_quiesce(a);                         /* nothing to do for the PL061 */
    TEST_ASSERT(s2_calls == n + 1 && vm_arch_dev_assign(b, PL061) == VM_DEV_EBUSY);
    test_window_holes(a, b);
    printf("pt_mmio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
#endif
    return tests_failed != 0;
}

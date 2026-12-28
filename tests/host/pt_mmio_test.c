/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: run-time assignment of the board's platform
 * devices (arch/arm64/guest/pt_mmio.c) over a fake Stage-2 that records
 * the region ops. Built twice: PT_CLAIM gives VM1's configuration the
 * PL061 page as a device window, which takes it out of run-time hands.
 */
#include <board.h>
#include <vm.h>
#include <vm_config.h>
#include <vm_mem.h>
#include <hypercall.h>
#include "host_test.h"
#include "../../hypervisor/arch/arm64/guest/pt_mmio.h"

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

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    s2_calls++; s2_vm = m; s2_op = op; s2_ipa = ipa; s2_pa = pa; s2_len = len; s2_prot = prot;
    return s2_rc;
}

/* Every page is still mapped GPA = HPA. */
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa) { (void)m; *pa = gpa; return 0; }

#define PL061 0x09030000ULL

/* ids up to 0xFFFF are PCI functions (pt_pci.c's). */
static u32 pci_calls, pci_bdf;
static struct vm *pci_vm;
int pt_pci_dev_assign(struct vm *m, u32 bdf) { pci_calls++; pci_vm = m; pci_bdf = bdf; return 7; }
int pt_pci_dev_deassign(struct vm *m, u32 bdf) { pci_calls += 0x100; pci_vm = m; pci_bdf = bdf; return 8; }
void pt_pci_vm_quiesce(struct vm *m) { pci_calls += 0x10000; pci_vm = m; }
int pt_pci_dev_intx(struct vm *m, u32 bdf) { pci_calls += 0x1000000; pci_vm = m; pci_bdf = bdf; return 9; }

int main(void)
{
    struct vm *a = &vm[1], *b = &vm[2];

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
    printf("pt_mmio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
#endif
    return tests_failed != 0;
}

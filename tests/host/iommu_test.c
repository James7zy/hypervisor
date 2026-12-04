/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-028/common host test: the DMA requester table (iommu.c) over a fake
 * arch backend that logs every hook call in order, so a wrong order (attach
 * before map, unmap before detach), a leaked domain or a half-done failure
 * cannot pass on return codes alone.
 */
#include <stdarg.h>
#include <string.h>
#include <iommu.h>
#include <vm.h>
#include <vm_config.h>
#include "host_test.h"

int tests_run;
int tests_failed;

struct vm vm[NR_VMS];
static struct vm_config cfg[NR_VMS];

static char out[256];
int printk(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(out, sizeof(out), fmt, ap);
    va_end(ap);
    return 0;
}

/* The fake backend: a call log ("M1 A1:0x28 D:0x28 U1 ...") and knobs. */
static char log_[512];
static bool present = true;
static int fail_map, fail_attach;
static u64 map_gpa, map_pa, map_len;

static void note(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(log_);

    va_start(ap, fmt);
    vsnprintf(log_ + n, sizeof(log_) - n, fmt, ap);
    va_end(ap);
}

bool iommu_arch_present(void) { return present; }

int iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len)
{
    note("M%u ", (unsigned)m->id);
    map_gpa = gpa; map_pa = pa; map_len = len;
    return fail_map;
}

void iommu_arch_unmap_all(struct vm *m) { note("U%u ", (unsigned)m->id); }

int iommu_arch_attach(struct vm *m, u32 dev)
{
    note("A%u:0x%x ", (unsigned)m->id, (unsigned)dev);
    return fail_attach;
}

void iommu_arch_detach(u32 dev) { note("D:0x%x ", (unsigned)dev); }

static bool log_is(const char *want)
{
    bool ok = strcmp(log_, want) == 0;

    if (!ok)
        printf("  log \"%s\", want \"%s\"\n", log_, want);
    log_[0] = '\0';
    return ok;
}

static void setup(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].id = (u16)i;
        cfg[i] = (struct vm_config){ .mem_base = 0x1000000U * (i + 1U),
                                     .ram_pa = 0x40000000U + 0x1000000U * i,
                                     .mem_size = 0x800000U };
        vm[i].config = &cfg[i];
    }
}

static void test_refusals(void)
{
    /* No IOMMU: no passthrough, and nothing reached the arch. */
    present = false;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    present = true;
    /* A VM without RAM has nothing to give a device. */
    cfg[2].mem_size = 0;
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    cfg[2].mem_size = 0x800000U;
    /* An unknown load order: refused. */
    cfg[2].load_order = 7U;
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    cfg[2].load_order = VM_LOAD_STATIC;
    /* Map fails: the half-built domain is emptied, the device untouched. */
    fail_map = -1;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is("M1 U1 "));
    fail_map = 0;
    /* Attach fails: the domain built for it is emptied again. */
    fail_attach = -1;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is("M1 A1:0x28 U1 "));
    fail_attach = 0;
    /* None of it left an owner. */
    TEST_ASSERT(iommu_release(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is(""));
}

static void test_assign_release(void)
{
    /* First device: the VM's RAM window, then attach. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("M1 A1:0x28 "));
    TEST_ASSERT(map_gpa == cfg[1].mem_base && map_pa == cfg[1].ram_pa &&
                map_len == cfg[1].mem_size);
    /* Second device of the same VM: the domain is already there. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == 0);
    TEST_ASSERT(log_is("A1:0x30 "));
    /* A later device that fails to attach: no rollback of the domain the
     * first one uses, which stays owned. */
    fail_attach = -1;
    TEST_ASSERT(iommu_assign(&vm[1], 0x38) == -1);
    TEST_ASSERT(log_is("A1:0x38 "));
    fail_attach = 0;
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == -1);
    TEST_ASSERT(log_is(""));
    /* One owner per device, whichever VM asks. */
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == -1);
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    /* Only the owner releases. */
    TEST_ASSERT(iommu_release(&vm[2], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    /* Not the last device: detach only. The last: detach, then empty. */
    TEST_ASSERT(iommu_release(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("D:0x28 "));
    TEST_ASSERT(iommu_release(&vm[1], 0x30) == 0);
    TEST_ASSERT(log_is("D:0x30 U1 "));
    /* Released means free: another VM can have it now. */
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == 0);
    TEST_ASSERT(log_is("M2 A2:0x28 "));
    TEST_ASSERT(iommu_release(&vm[2], 0x28) == 0);
    TEST_ASSERT(log_is("D:0x28 U2 "));
}

static void test_vm_release(void)
{
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    TEST_ASSERT(iommu_assign(&vm[1], 0x38) == 0);
    log_[0] = '\0';
    /* Every device of VM1 blocked, its domain emptied once, VM2 untouched. */
    iommu_vm_release(&vm[1]);
    TEST_ASSERT(log_is("D:0x28 D:0x38 U1 "));
    iommu_vm_release(&vm[1]);
    TEST_ASSERT(log_is(""));
    TEST_ASSERT(iommu_release(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is("D:0x30 U2 "));
}

/* HV-037: a post-launched VM's RAM is not ram_pa (ADR-0038): it owns the
 * device -- one owner, released like any -- but nothing is mapped or
 * attached, so the device stays blocked; a static VM's devices beside it
 * are as before. */
static void test_post_launched(void)
{
    cfg[2].load_order = VM_LOAD_POST_LAUNCHED;
    cfg[2].mem_size = 0;                                /* RAM is not needed */
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is(""));
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == -1);
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == -1);
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("M1 A1:0x28 "));
    TEST_ASSERT(iommu_assign(&vm[2], 0x38) == 0);
    TEST_ASSERT(log_is(""));
    /* Released: never detached (never attached), the empty domain emptied
     * once with the last one. */
    TEST_ASSERT(iommu_release(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is(""));
    iommu_vm_release(&vm[2]);
    TEST_ASSERT(log_is("U2 "));
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == 0);       /* free again */
    iommu_vm_release(&vm[1]);
    TEST_ASSERT(log_is("A1:0x30 D:0x30 D:0x28 U1 "));      /* table order */
    cfg[2].load_order = VM_LOAD_STATIC;
    cfg[2].mem_size = 0x800000U;
}

static void test_fault(void)
{
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == 0);
    iommu_fault(0x28, 0x5000, true);
    TEST_ASSERT(strstr(out, "dev 0x28 (VM2) write 0x5000") != NULL);
    iommu_fault(0x99, 0x6000, false);
    TEST_ASSERT(strstr(out, "dev 0x99 (unassigned) read 0x6000") != NULL);
    /* A faulting loop: 8 printed, then one in 1024 with the total. */
    for (u32 i = 3; i <= 8U; i++)
        iommu_fault(0x28, i, true);
    TEST_ASSERT(strstr(out, "write 0x8 (fault 8)") != NULL);
    iommu_fault(0x28, 9, true);
    TEST_ASSERT(strstr(out, "(fault 8)") != NULL);           /* the 9th is not printed */
    for (u32 i = 10; i <= 1024U; i++)
        iommu_fault(0x28, i, true);
    TEST_ASSERT(strstr(out, "write 0x400 (fault 1024)") != NULL);
    iommu_vm_release(&vm[2]);
    log_[0] = '\0';
}

static void test_full(void)
{
    u32 n = 0;

    while (iommu_assign(&vm[1], 0x100U + n) == 0)
        n++;
    TEST_ASSERT(n == IOMMU_DEV_MAX);
    /* The refused one changed nothing: the domain stays, not re-mapped. */
    log_[0] = '\0';
    TEST_ASSERT(iommu_assign(&vm[2], 0x200U) == -1);
    TEST_ASSERT(log_is(""));
    /* Nor for the VM whose domain exists: no attach, no unmap. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x200U) == -1);
    TEST_ASSERT(log_is(""));
    iommu_vm_release(&vm[1]);
    log_[0] = '\0';
}

int main(void)
{
    setup();
    test_refusals();
    test_assign_release();
    test_vm_release();
    test_post_launched();
    test_fault();
    test_full();

    printf("iommu %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-058: the VMX backend's pure half against a fake VMCS -- the register
 * cache's write-back rules (ACRN run_context: read at exit, dirty fields
 * written before entry and kept across a load), the CR fixed bits, and the
 * exit decoding: I/O qualification, EPT violation -> MMIO, re-injection. */
#include "host_test.h"
#include "../../hypervisor/arch/x86/vmx/vmcs.h"
#include "../../hypervisor/arch/x86/vmx/vmx_regs.h"

int tests_run;
int tests_failed;

/* The fake VMCS: one value per encoding, and a log of the writes. */
static u64 vmcs[0x7000];
static u32 writes[64], n_writes;

static u64 rd(u32 f) { return vmcs[f]; }
static void wr(u32 f, u64 v)
{
    vmcs[f] = v;
    writes[n_writes++] = f;
}

static void test_cache(void)
{
    struct vmx_regs r = { .dirty = 0 };

    /* An exit reads every register. */
    vmcs[VMCS_GUEST_RIP] = 0x1000;
    vmcs[VMCS_GUEST_RFLAGS] = 0x202;
    vmcs[VMCS_GUEST_SS_AR] = 0xC0F3;
    vmx_regs_load(&r, rd);
    TEST_ASSERT(r.val[VMX_RIP] == 0x1000 && r.val[VMX_RFLAGS] == 0x202 &&
                r.val[VMX_SS_AR] == 0xC0F3 && r.dirty == 0);

    /* Nothing set: the entry writes nothing. */
    n_writes = 0;
    vmx_regs_flush(&r, wr);
    TEST_ASSERT(n_writes == 0);

    /* A setter (another pCPU's, say) is written at the next entry, once. */
    vmx_reg_set(&r, VMX_RIP, 0x1003);
    vmx_reg_set(&r, VMX_ENTRY_INTR, 0x80000306U);
    TEST_ASSERT(r.val[VMX_RIP] == 0x1003);
    vmx_regs_flush(&r, wr);
    TEST_ASSERT(n_writes == 2 && vmcs[VMCS_GUEST_RIP] == 0x1003 &&
                vmcs[VMCS_ENTRY_INTR_INFO] == 0x80000306U && r.dirty == 0);
    n_writes = 0;
    vmx_regs_flush(&r, wr);
    TEST_ASSERT(n_writes == 0);

    /* A pending write survives a load: the VMCS value is older. */
    vmx_reg_set(&r, VMX_RSP, 0x8000);
    vmcs[VMCS_GUEST_RSP] = 0x7000;
    vmcs[VMCS_GUEST_RFLAGS] = 0x2;
    vmx_regs_load(&r, rd);
    TEST_ASSERT(r.val[VMX_RSP] == 0x8000 && r.val[VMX_RFLAGS] == 0x2);
    vmx_regs_flush(&r, wr);
    TEST_ASSERT(vmcs[VMCS_GUEST_RSP] == 0x8000);

    /* A fresh VMCS (vcpu_arch_load) gets every register. */
    n_writes = 0;
    r.dirty = VMX_REGS_ALL;
    vmx_regs_flush(&r, wr);
    TEST_ASSERT(n_writes == VMX_NREGS);
    for (u32 i = 0; i < VMX_NREGS; i++)
        TEST_ASSERT(vmcs[vmx_reg_field[i]] == r.val[i]);
}

static void test_cr_fixed(void)
{
    /* CR0: PE NE PG fixed to 1, unrestricted guest frees PE / PG. */
    TEST_ASSERT(vmx_cr_fixed(0x11, 0x80000021ULL, 0xFFFFFFFFULL, 0x80000001ULL) == 0x31);
    TEST_ASSERT(vmx_cr_fixed(0x10, 0x80000021ULL, 0xFFFFFFFFULL, 0x80000001ULL) == 0x30);
    /* CR4: VMXE forced, a bit outside fixed1 cleared. */
    TEST_ASSERT(vmx_cr_fixed(0x20, 0x2000, 0x3727FF, 0) == 0x2020);
    TEST_ASSERT(vmx_cr_fixed(0x800000, 0x2000, 0x3727FF, 0) == 0x2000);
}

static void test_io(void)
{
    struct mmio_access a = { 0 };

    /* OUT DX, AL to 0x3F8; IN EAX, 0x71; IN AX. */
    TEST_ASSERT(vmx_io_decode(0x03F80000ULL, &a) && a.addr == 0x3F8 && a.size == 1 && a.is_write);
    TEST_ASSERT(vmx_io_decode(0x0071000BULL, &a) && a.addr == 0x71 && a.size == 4 && !a.is_write);
    TEST_ASSERT(vmx_io_decode(0x02F80009ULL, &a) && a.size == 2 && !a.is_write);
    /* String, REP, size 3 (encoding 2): refused. */
    TEST_ASSERT(!vmx_io_decode(0x03F80010ULL, &a));
    TEST_ASSERT(!vmx_io_decode(0x03F80020ULL, &a));
    TEST_ASSERT(!vmx_io_decode(0x03F80030ULL, &a));
    TEST_ASSERT(!vmx_io_decode(0x03F80002ULL, &a));
}

static void test_ept(void)
{
    /* A read / write of an unmapped GPA at the final translation. */
    TEST_ASSERT(vmx_ept_mmio(0x181, 0));
    TEST_ASSERT(vmx_ept_mmio(0x182, 0));
    /* The guest's page walk (bit 8 clear), no linear address, a fetch, a
     * mapped page (R set), an event being delivered: not MMIO. */
    TEST_ASSERT(!vmx_ept_mmio(0x081, 0));
    TEST_ASSERT(!vmx_ept_mmio(0x101, 0));
    TEST_ASSERT(!vmx_ept_mmio(0x184, 0));
    TEST_ASSERT(!vmx_ept_mmio(0x18A, 0));
    TEST_ASSERT(!vmx_ept_mmio(0x181, 0x80000030U));
}

static void test_reinject(void)
{
    TEST_ASSERT(vmx_reinject(0x80000030U));             /* external interrupt 0x30 */
    TEST_ASSERT(vmx_reinject(0x80000202U));             /* NMI */
    TEST_ASSERT(vmx_reinject(0x80000B0EU));             /* #PF with error code */
    TEST_ASSERT(!vmx_reinject(0x80000480U));            /* INT 0x80: re-executes */
    TEST_ASSERT(!vmx_reinject(0x80000603U));            /* INT3 */
    TEST_ASSERT(!vmx_reinject(0x00000B0EU));            /* not valid */
}

int main(void)
{
    test_cache();
    test_cr_fixed();
    test_io();
    test_ept();
    test_reinject();
    printf("x86_vmx %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

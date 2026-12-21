/* SPDX-License-Identifier: BSD-3-Clause */
/* the VMX backend's pure half against a fake VMCS -- the register
 * cache's write-back rules (ACRN run_context: read at exit, dirty fields
 * written before entry and kept across a load), the CR fixed bits, and the
 * exit decoding: I/O qualification, EPT violation -> MMIO, re-injection.
 * interrupt injection, the window and the TPR threshold on
 * the real vLAPIC model; MOV CR8 without TPR shadow.
 * which INVVPID the VPIDs get, if any.
 * MOV to CR0 / CR4 on a host-owned bit, EFER.LMA with CR0.PG.
 * APIC-register virtualization: the virtual-APIC page mirrored from the
 * model, APIC-access exits to the MMIO path, APIC-write exits applied.
 * Virtual-interrupt delivery: VIRR the drained IRR at entry, IRR / ISR
 * from VIRR / VISR at exit, then the drain, RVI / SVI, the EOI-exit bitmap, the EOI-induced exit.
 * Posted interrupts: when they are on, their VMCS fields, the vector an
 * external-interrupt exit acknowledged. */
#include "host_test.h"
#include <mmio.h>
#include "../../hypervisor/arch/x86/common/vlapic.h"
#include "../../hypervisor/arch/x86/common/x86.h"
#include "../../hypervisor/arch/x86/vmx/vmcs.h"
#include "../../hypervisor/arch/x86/vmx/vmx_regs.h"
#include "../../hypervisor/arch/x86/vmx/vmx_irq.h"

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

static void test_irq_flush(void)
{
    struct x86_vlapic l;
    struct vmx_regs r = { .dirty = 0 };
    u32 thr = 99;

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    r.val[VMX_RFLAGS] = 0x202;
    /* Nothing pending: no event, no window, threshold 0. */
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr) && thr == 0 && r.dirty == 0);

    /* IF = 1, no shadow: 0x45 goes in as an external interrupt, acked. */
    TEST_ASSERT(vlapic_accept(&l, 0x45));
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr));
    TEST_ASSERT(r.val[VMX_ENTRY_INTR] == (0x45U | VMX_INTR_VALID) &&
                (r.dirty & (1U << VMX_ENTRY_INTR)) != 0U && l.isr[2] == 0x20U && thr == 0);
    l.isr[2] = 0;

    /* The slot is taken (that injection, an exception): the window opens. */
    TEST_ASSERT(vlapic_accept(&l, 0x41));
    TEST_ASSERT(vmx_irq_flush(&r, &l, &thr) && r.val[VMX_ENTRY_INTR] == (0x45U | VMX_INTR_VALID));
    /* IF = 0, or an STI / MOV SS shadow: the window, nothing injected. */
    r.val[VMX_ENTRY_INTR] = 0;
    r.val[VMX_RFLAGS] = 0x2;
    TEST_ASSERT(vmx_irq_flush(&r, &l, &thr) && r.val[VMX_ENTRY_INTR] == 0);
    r.val[VMX_RFLAGS] = 0x202;
    r.val[VMX_INTR_STATE] = 1;
    TEST_ASSERT(vmx_irq_flush(&r, &l, &thr) && r.val[VMX_ENTRY_INTR] == 0);
    r.val[VMX_INTR_STATE] = 2;
    TEST_ASSERT(vmx_irq_flush(&r, &l, &thr) && r.val[VMX_ENTRY_INTR] == 0);
    r.val[VMX_INTR_STATE] = 0;

    /* TPR 0x50 holds 0x41: no window, threshold its class 4 (never above
     * TPR's: VM entry checks it); TPR 0x40 still holds it (same class). */
    l.tpr = 0x50;
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr) && thr == 4 && r.val[VMX_ENTRY_INTR] == 0);
    l.tpr = 0x40;
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr) && thr == 4 && r.val[VMX_ENTRY_INTR] == 0);
    /* TPR 0x30: it goes in, threshold back to 0. */
    l.tpr = 0x30;
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr) && thr == 0 &&
                r.val[VMX_ENTRY_INTR] == (0x41U | VMX_INTR_VALID));
    /* In service, 0x42 waits for the EOI (an exit), not for TPR. */
    r.val[VMX_ENTRY_INTR] = 0;
    TEST_ASSERT(vlapic_accept(&l, 0x42));
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr) && thr == 0 && r.val[VMX_ENTRY_INTR] == 0);
    /* ... unless TPR holds it too. */
    l.tpr = 0x40;
    TEST_ASSERT(!vmx_irq_flush(&r, &l, &thr) && thr == 4);
}

static void test_cr8(void)
{
    struct x86_vlapic l;
    struct vmx_regs r = { .dirty = 0 };
    u64 gpr[16] = { 0 };

    vlapic_reset(&l, 0, 0);
    /* MOV CR8, RAX (qual: CR 8, type 0, GPR 0) = 5: TPR 0x50. */
    gpr[0] = 5;
    TEST_ASSERT(vmx_cr8(0x008, gpr, &r, &l) == VMX_CR8_DONE && l.tpr == 0x50);
    /* MOV R9, CR8 (type 1, GPR 9). */
    gpr[9] = ~0ULL;
    TEST_ASSERT(vmx_cr8(0x918, gpr, &r, &l) == VMX_CR8_DONE && gpr[9] == 5);
    /* RSP is the VMCS's: MOV RSP, CR8 marks it dirty; MOV CR8, RSP. */
    TEST_ASSERT(vmx_cr8(0x418, gpr, &r, &l) == VMX_CR8_DONE && r.val[VMX_RSP] == 5 &&
                (r.dirty & (1U << VMX_RSP)) != 0U);
    r.val[VMX_RSP] = 0xF;
    TEST_ASSERT(vmx_cr8(0x408, gpr, &r, &l) == VMX_CR8_DONE && l.tpr == 0xF0);
    /* Reserved bits 63:4: #GP, TPR unchanged. */
    gpr[3] = 0x10;
    TEST_ASSERT(vmx_cr8(0x308, gpr, &r, &l) == VMX_CR8_GP && l.tpr == 0xF0);
    /* MOV CR0 / CR4, CLTS, LMSW: not CR8. */
    TEST_ASSERT(vmx_cr8(0x000, gpr, &r, &l) == VMX_CR8_NOT);
    TEST_ASSERT(vmx_cr8(0x004, gpr, &r, &l) == VMX_CR8_NOT);
    TEST_ASSERT(vmx_cr8(0x020, gpr, &r, &l) == VMX_CR8_NOT);
    TEST_ASSERT(vmx_cr8(0x030, gpr, &r, &l) == VMX_CR8_NOT);
}

/* IA32_VMX_EPT_VPID_CAP bits 32 INVVPID, 41 single context, 42 all
 * contexts (nested KVM on this host: 0xf0106334041). */
static void test_invvpid(void)
{
    TEST_ASSERT(vmx_invvpid_type(0xf0106334041ULL) == 1U);
    TEST_ASSERT(vmx_invvpid_type((1ULL << 32) | (1ULL << 42)) == 2U);
    /* No INVVPID, or neither type: no VPIDs (they could not be flushed). */
    TEST_ASSERT(vmx_invvpid_type((1ULL << 41) | (1ULL << 42)) == 0U);
    TEST_ASSERT(vmx_invvpid_type((1ULL << 32) | (1ULL << 40) | (1ULL << 43)) == 0U);
    TEST_ASSERT(vmx_invvpid_type(0) == 0U);
}

/* This host's fixed MSRs (the VMX spec): CR0 PE NE PG, CR4 VMXE. */
static const struct vmx_cr_caps caps = { 0x80000021ULL, 0xFFFFFFFFULL, 0x2000ULL, 0x772FFFULL };

static void test_mov_cr(void)
{
    struct vmx_regs r = { .dirty = 0 };
    u64 gpr[16] = { 0 }, cr0 = 0x10, cr4 = 0;

    /* Linux's AP trampoline after a SIPI: real mode (shadow ET, NE clear),
     * CR4.PAE and EFER.LME set, then MOV CR0, EAX = CR0_STATE: paging on,
     * long mode active (LMA), NE now in the guest's view too. */
    r.val[VMX_CR0] = vmx_cr_fixed(cr0, caps.cr0_fixed0, caps.cr0_fixed1, 0x80000001ULL);
    r.val[VMX_CR4] = 0x2020;
    r.val[VMX_EFER] = 0x100;
    gpr[0] = 0x80050033;
    TEST_ASSERT(vmx_mov_cr(0x000, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_PG && cr0 == 0x80050033 &&
                r.val[VMX_CR0] == 0x80050033 && r.val[VMX_EFER] == 0x500 &&
                r.dirty == ((1U << VMX_CR0) | (1U << VMX_EFER)));
    /* NE cleared by the guest: shadow only, the VMCS keeps it; no PG change. */
    r.dirty = 0;
    gpr[2] = 0x80050013;
    TEST_ASSERT(vmx_mov_cr(0x200, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_DONE && cr0 == 0x80050013 &&
                r.val[VMX_CR0] == 0x80050033 && r.dirty == (1U << VMX_CR0));
    /* Paging off in 64-bit mode (CS.L): #GP; in compatibility mode: LMA off. */
    r.val[VMX_CS_AR] = 0xA09B;
    gpr[1] = 0x11;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP && cr0 == 0x80050013);
    r.val[VMX_CS_AR] = 0xC09B;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_PG && cr0 == 0x11 &&
                r.val[VMX_CR0] == 0x31 && r.val[VMX_EFER] == 0x100);
    /* PG with LME but without PAE; PG without PE; NW without CD; 63:32. */
    r.val[VMX_CR4] = 0x2000;
    gpr[1] = 0x80000011;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP && cr0 == 0x11);
    gpr[1] = 0x80000010;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP);
    gpr[1] = 0x20000011;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP);
    gpr[1] = 0x100000011ULL;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP && cr0 == 0x11);
    /* Without LME paging comes on in 32-bit mode: no LMA. */
    r.val[VMX_EFER] = 0;
    gpr[1] = 0x80000011;
    TEST_ASSERT(vmx_mov_cr(0x100, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_PG && r.val[VMX_EFER] == 0);
    /* CR4 from RSP (the VMCS's): VMXE stays the host's in the VMCS. */
    r.val[VMX_RSP] = 0x6F0;
    TEST_ASSERT(vmx_mov_cr(0x404, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_DONE && cr4 == 0x6F0 &&
                r.val[VMX_CR4] == 0x26F0);
    /* VMXE (no nested VMX), LA57 (outside fixed1), PAE off under LMA: #GP. */
    gpr[5] = 0x2020;
    TEST_ASSERT(vmx_mov_cr(0x504, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP && cr4 == 0x6F0);
    gpr[5] = 0x1020;
    TEST_ASSERT(vmx_mov_cr(0x504, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP);
    r.val[VMX_EFER] = 0x500;
    gpr[5] = 0x6D0;
    TEST_ASSERT(vmx_mov_cr(0x504, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_GP && cr4 == 0x6F0);
    /* MOV to CR3 / CR8, MOV from CR0, CLTS, LMSW: not this. */
    TEST_ASSERT(vmx_mov_cr(0x003, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_NOT);
    TEST_ASSERT(vmx_mov_cr(0x008, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_NOT);
    TEST_ASSERT(vmx_mov_cr(0x010, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_NOT);
    TEST_ASSERT(vmx_mov_cr(0x020, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_NOT);
    TEST_ASSERT(vmx_mov_cr(0x030, gpr, &r, &caps, &cr0, &cr4) == VMX_CR_NOT);
}

/* SDM 29.4.2: the offsets a read takes from the virtual-APIC page. */
static const u32 mirrored[] = {
    0x020, 0x030, 0x080, 0x0A0, 0x0D0, 0x0E0, 0x0F0,
    0x100, 0x110, 0x120, 0x130, 0x140, 0x150, 0x160, 0x170,    /* ISR */
    0x180, 0x190, 0x1A0, 0x1B0, 0x1C0, 0x1D0, 0x1E0, 0x1F0,    /* TMR */
    0x200, 0x210, 0x220, 0x230, 0x240, 0x250, 0x260, 0x270,    /* IRR */
    0x300, 0x310, 0x320, 0x330, 0x340, 0x350, 0x360, 0x370, 0x380, 0x3E0,
};

static void test_vapic_mirror(void)
{
    static u32 page[1024];
    struct x86_vlapic l;
    bool same = true;

    vlapic_reset(&l, 3, 0);
    l.tpr = 0x20;
    l.ldr = 0x01000000U;
    l.dfr = 0x0FFFFFFFU;
    l.svr = 0x1FF;
    l.isr[1] = 1U << (0x31 - 32);
    l.tmr[2] = 0x00010000U;
    l.irr[7] = 0x80000000U;
    l.icr_lo = 0x4041;
    l.icr_hi = 0x02000000U;
    for (u32 i = 0; i < VLAPIC_NLVT; i++)
        l.lvt[i] = 0x10030U + i;
    l.timer_init = 1234;
    l.timer_div = 0xB;
    for (u32 i = 0; i < 1024; i++)
        page[i] = 0xA5A5A5A5U;
    vapic_mirror(page, &l);
    for (u32 i = 0; i < sizeof(mirrored) / sizeof(mirrored[0]); i++)
        same = same && page[mirrored[i] / 4U] == vlapic_read(&l, mirrored[i], 4, 0);
    TEST_ASSERT(same);
    /* The model's own values, not only vlapic_read's. */
    TEST_ASSERT(page[0x020 / 4] == 3U << 24 && page[0x030 / 4] == 0x00050014U &&
                page[0x080 / 4] == 0x20 && page[0x0D0 / 4] == 0x01000000U &&
                page[0x0E0 / 4] == 0x0FFFFFFFU && page[0x0F0 / 4] == 0x1FF);
    TEST_ASSERT(page[0x110 / 4] == 1U << 17 && page[0x1A0 / 4] == 0x00010000U &&
                page[0x270 / 4] == 0x80000000U && page[0x100 / 4] == 0 && page[0x200 / 4] == 0);
    TEST_ASSERT(page[0x300 / 4] == 0x4041 && page[0x310 / 4] == 0x02000000U &&
                page[0x320 / 4] == 0x10030U && page[0x370 / 4] == 0x10035U &&
                page[0x380 / 4] == 1234 && page[0x3E0 / 4] == 0xB);
    /* PPR: the in-service class (0x30) over TPR's (0x20). */
    TEST_ASSERT(page[0x0A0 / 4] == 0x30);
    /* APR, EOI, ESR read 0; the current count is not virtualized (an
     * APIC-access exit reads it), so its slot is left as it was. */
    TEST_ASSERT(page[0x090 / 4] == 0 && page[0x0B0 / 4] == 0 && page[0x280 / 4] == 0);
    TEST_ASSERT(page[0x390 / 4] == 0xA5A5A5A5U);
    /* PPR follows TPR, and ISR once the vector ends. */
    l.tpr = 0x40;
    vapic_mirror(page, &l);
    TEST_ASSERT(page[0x0A0 / 4] == 0x40 && page[0x080 / 4] == 0x40);
    l.tpr = 0;
    vapic_mirror(page, &l);
    TEST_ASSERT(page[0x0A0 / 4] == 0x30);
    l.isr[1] = 0;
    vapic_mirror(page, &l);
    TEST_ASSERT(page[0x0A0 / 4] == 0 && page[0x110 / 4] == 0);
    /* A vector taken (IRR -> ISR) shows in both at the next mirror. */
    vlapic_drain(&l);
    vlapic_ack(&l, 0xFF);
    vapic_mirror(page, &l);
    TEST_ASSERT(page[0x270 / 4] == 0 && page[0x170 / 4] == 0x80000000U && page[0x0A0 / 4] == 0xF0);
}

/* APIC-access exit (44): bits 11:0 the offset, 15:12 the access type. */
static void test_apic_access(void)
{
    u64 gpa = 0;
    bool w = true;

    /* 0: a linear read (the current count, say) -- the MMIO path. */
    TEST_ASSERT(vmx_apic_access(0x0390, &gpa, &w) && gpa == VLAPIC_GPA + 0x390 && !w);
    /* 1: a linear write (a read-only register, or not 4 bytes wide). */
    TEST_ASSERT(vmx_apic_access(0x1030, &gpa, &w) && gpa == VLAPIC_GPA + 0x30 && w);
    TEST_ASSERT(vmx_apic_access(0x1FFF, &gpa, &w) && gpa == VLAPIC_GPA + 0xFFF && w);
    /* Fetch (2), event delivery (3), guest-physical (10, 15), and any
     * type the SDM does not define: the vCPU stops. */
    for (u32 t = 2; t < 16; t++)
        TEST_ASSERT(!vmx_apic_access(((u64)t << 12) | 0x80, &gpa, &w));
}

/* APIC-write exit (56): the value is in the virtual-APIC page already. */
static void test_apic_write(void)
{
    static u32 page[1024];
    struct x86_vlapic l;
    struct mmio_access a = { .size = 0 };

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    page[0x300 / 4] = 0x00044041U;                      /* self IPI, vector 0x41 */
    vmx_apic_write(0x300, page, &a);
    TEST_ASSERT(a.addr == VLAPIC_GPA + 0x300 && a.size == 4 && a.is_write && a.data == 0x00044041U);
    TEST_ASSERT(vlapic_write(&l, (u32)(a.addr - VLAPIC_GPA), a.size, (u32)a.data, 0) == VLAPIC_SENT &&
                l.icr_lo == 0x00044041U);
    /* Only bits 11:0 are the offset. */
    page[0x380 / 4] = 500;
    vmx_apic_write(0xFFFFF380ULL, page, &a);
    TEST_ASSERT(a.addr == VLAPIC_GPA + 0x380 && a.data == 500);
    TEST_ASSERT(vlapic_write(&l, (u32)(a.addr - VLAPIC_GPA), a.size, (u32)a.data, 0) == 0 &&
                l.timer_init == 500);
    /* EOI (no virtual-interrupt delivery): the highest in service ends. */
    l.isr[2] = 1U << 1;
    page[0x0B0 / 4] = 0;
    vmx_apic_write(0x0B0, page, &a);
    TEST_ASSERT(vlapic_write(&l, (u32)(a.addr - VLAPIC_GPA), a.size, (u32)a.data, 0) == 0 && l.isr[2] == 0);
    /* A narrower write inside a register reports its own offset: the
     * register's dword applies, as the page holds it. */
    page[0x300 / 4] = 0x00044042U;
    vmx_apic_write(0x302, page, &a);
    TEST_ASSERT(a.addr == VLAPIC_GPA + 0x300 && a.offset == 0x300 && a.data == 0x00044042U);
    TEST_ASSERT(vlapic_write(&l, (u32)a.offset, a.size, (u32)a.data, 0) == VLAPIC_SENT &&
                l.icr_lo == 0x00044042U);
    l.isr[2] = 1U << 1;
    vmx_apic_write(0x0B1, page, &a);
    TEST_ASSERT(a.offset == 0x0B0 && vlapic_write(&l, (u32)a.offset, a.size, (u32)a.data, 0) == 0 &&
                l.isr[2] == 0);
    /* Bytes 4-15 of a register's slot are no register: dropped there, not
     * taken for the register (that would resend the last ICR low). */
    page[0x308 / 4] = 0x00044043U;
    vmx_apic_write(0x308, page, &a);
    TEST_ASSERT(a.offset == 0x308 && a.data == 0x00044043U);
    TEST_ASSERT(vlapic_write(&l, (u32)a.offset, a.size, (u32)a.data, 0) == 0 && l.icr_lo == 0x00044042U);
}

/* What the CPU writes into the page without an exit (TPR, ICR high) is
 * the model's after the next exit -- before a mirror could undo it. */
static void test_vapic_sync(void)
{
    static u32 page[1024];
    struct x86_vlapic l;
    struct mmio_access a = { .size = 0 };
    struct vlapic_ipi ipi;

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    vapic_mirror(page, &l);
    /* INIT-SIPI to APIC ID 1: ICR high (no exit), then ICR low (exit). */
    page[0x310 / 4] = 0x01000000U;
    page[0x080 / 4] = 0x30;
    vapic_sync(page, &l);
    TEST_ASSERT(l.icr_hi == 0x01000000U && l.tpr == 0x30);
    page[0x300 / 4] = 0x00000698U;                      /* SIPI, vector 0x98 */
    vmx_apic_write(0x300, page, &a);
    TEST_ASSERT(vlapic_write(&l, (u32)(a.addr - VLAPIC_GPA), a.size, (u32)a.data, 0) == VLAPIC_SENT);
    ipi = vlapic_icr(&l);
    TEST_ASSERT(ipi.mode == 6 && ipi.vector == 0x98 && ipi.dest == 1);
    /* An exit between the two writes (a host interrupt): the mirror at the
     * next entry keeps the guest's ICR high. */
    page[0x310 / 4] = 0x02000000U;
    vapic_sync(page, &l);
    vapic_mirror(page, &l);
    TEST_ASSERT(page[0x310 / 4] == 0x02000000U && page[0x080 / 4] == 0x30);
    /* Reserved bits: as an MMIO write would keep them. */
    page[0x310 / 4] = 0x03FFFFFFU;
    page[0x080 / 4] = 0xFFFFFF40U;
    vapic_sync(page, &l);
    TEST_ASSERT(l.icr_hi == 0x03000000U && l.tpr == 0x40);
}

#define IRR(i) ((0x200U + 0x10U * (i)) / 4U)
#define ISR(i) ((0x100U + 0x10U * (i)) / 4U)

/* Entry: drain, then mirror -- VIRR is the IRR, RVI its highest vector.
 * A vector posted after the drain stays in PIR, out of the page, until the
 * exit's drain: the CPU cannot deliver what the exit will add again. */
static void test_vid_entry(void)
{
    static u32 page[1024];
    struct x86_vlapic l;

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    vlapic_accept(&l, 0x41);
    vlapic_accept(&l, 0x45);
    l.isr[7] = 1U << 1;                                 /* 0xE1 in service */
    vlapic_drain(&l);
    TEST_ASSERT(vlapic_accept(&l, 0x91));               /* after the drain */
    vapic_mirror(page, &l);
    TEST_ASSERT(page[IRR(2)] == ((1U << 1) | (1U << 5)) && page[IRR(4)] == 0);
    TEST_ASSERT(vapic_intr_status(&l) == 0xE145);       /* RVI from the IRR, not PIR */
    TEST_ASSERT(l.pi.pir[4] == 1U << 17);
    /* The next entry's drain brings it in. */
    vlapic_drain(&l);
    vapic_mirror(page, &l);
    TEST_ASSERT(page[IRR(4)] == 1U << 17 && vapic_intr_status(&l) == 0xE191 && l.pi.pir[4] == 0);
}

/* Exit: IRR = VIRR, ISR = VISR (what the CPU did), then the drain adds
 * what was posted meanwhile -- each vector exactly once. */
static void test_vapic_sync_vid(void)
{
    static u32 page[1024];
    struct x86_vlapic l;

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    /* Entry: 0x41, 0x42, 0x61 pending; 0xE1 in service. */
    vlapic_accept(&l, 0x41);
    vlapic_accept(&l, 0x42);
    vlapic_accept(&l, 0x61);
    l.isr[7] = 1U << 1;
    vlapic_drain(&l);
    vapic_mirror(page, &l);
    /* In the guest: 0x41 and 0x61 delivered (out of VIRR), 0x41's handler
     * still runs, 0x61 ended and 0xE1 ended (EOI virtualization); the CPU
     * set 0x45 itself (self-IPI virtualization). 0x42 still pending. */
    page[IRR(2)] = (1U << 2) | (1U << 5);
    page[IRR(3)] = 0;
    page[ISR(2)] = 1U << 1;
    page[ISR(7)] = 0;
    /* Meanwhile, from another pCPU: 0x61 again (its handler had run: it
     * pends anew), 0x41 again while in service, and 0x91, new. */
    vlapic_accept(&l, 0x61);
    vlapic_accept(&l, 0x41);
    vlapic_accept(&l, 0x91);
    vapic_sync_vid(page, &l);
    TEST_ASSERT(l.irr[2] == ((1U << 1) | (1U << 2) | (1U << 5)));  /* 0x41 again, 0x42, 0x45 */
    TEST_ASSERT(l.irr[3] == 1U << 1);                   /* 0x61 again */
    TEST_ASSERT(l.irr[4] == 1U << 17);                  /* 0x91, posted during the run */
    TEST_ASSERT(l.isr[2] == 1U << 1 && l.isr[7] == 0 && l.isr[3] == 0);    /* ISR = VISR */
    TEST_ASSERT(l.pi.pir[2] == 0 && l.pi.pir[3] == 0 && l.pi.pir[4] == 0);
    TEST_ASSERT(vlapic_pending(&l) == 0x91);            /* above 0x41's class */
    /* An exit with nothing delivered and nothing posted changes nothing. */
    vlapic_drain(&l);
    vapic_mirror(page, &l);
    vapic_sync_vid(page, &l);
    TEST_ASSERT(l.irr[2] == ((1U << 1) | (1U << 2) | (1U << 5)) && l.irr[3] == 1U << 1 &&
                l.irr[4] == 1U << 17 && l.isr[2] == 1U << 1);
}

/* No duplicate: a vector the CPU delivered, not posted again, is gone --
 * also when it was posted twice before the entry (one pending vector). */
static void test_vid_once(void)
{
    static u32 page[1024];
    struct x86_vlapic l;

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    vlapic_accept(&l, 0x41);
    vlapic_drain(&l);
    vlapic_accept(&l, 0x41);                            /* again, still pending */
    vlapic_drain(&l);
    vapic_mirror(page, &l);
    page[IRR(2)] = 0;                                   /* delivered */
    page[ISR(2)] = 1U << 1;
    vapic_sync_vid(page, &l);
    TEST_ASSERT(l.irr[2] == 0 && l.pi.pir[2] == 0 && l.isr[2] == 1U << 1);
    /* Its EOI (virtualized: VISR cleared), the next exit: nothing pending. */
    vlapic_drain(&l);
    vapic_mirror(page, &l);
    page[ISR(2)] = 0;
    vapic_sync_vid(page, &l);
    TEST_ASSERT(l.irr[2] == 0 && l.isr[2] == 0 && vlapic_pending(&l) == -1);
}

/* Guest interrupt status: SVI (the highest in service) << 8 | RVI (the
 * highest requested), 0 for none. */
static void test_intr_status(void)
{
    struct x86_vlapic l;

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    TEST_ASSERT(vapic_intr_status(&l) == 0);
    vlapic_accept(&l, 0x61);
    vlapic_accept(&l, 0x31);
    vlapic_drain(&l);
    TEST_ASSERT(vapic_intr_status(&l) == 0x0061);
    l.isr[1] = 1U << 2;                                 /* 0x22 */
    l.isr[7] = 1U << 31;                                /* 0xFF */
    TEST_ASSERT(vapic_intr_status(&l) == 0xFF61);
    l.irr[3] = 0;
    l.irr[1] = 0;
    TEST_ASSERT(vapic_intr_status(&l) == 0xFF00);
    /* Two vectors in one word: the highest. */
    l.isr[1] = l.isr[7] = 0;
    l.isr[2] = (1U << 1) | (1U << 5);
    TEST_ASSERT(vapic_intr_status(&l) == 0x4500);
}

/* EOI-exit bitmap 0..3: the TMR, vectors 0-63 in the first. */
static void test_eoi_exit_bitmap(void)
{
    struct x86_vlapic l;
    u64 bm[4] = { 1, 1, 1, 1 };

    vlapic_reset(&l, 0, 0);
    l.svr = 0x1FF;
    vapic_eoi_exit_bitmap(&l, bm);
    TEST_ASSERT(bm[0] == 0 && bm[1] == 0 && bm[2] == 0 && bm[3] == 0);
    vlapic_accept_level(&l, 0x23);
    vlapic_accept_level(&l, 0x63);
    vlapic_accept_level(&l, 0xFF);
    vlapic_accept(&l, 0x41);                            /* edge: not in it */
    vapic_eoi_exit_bitmap(&l, bm);
    TEST_ASSERT(bm[0] == 1ULL << 0x23 && bm[1] == 1ULL << (0x63 - 64) && bm[2] == 0 &&
                bm[3] == 1ULL << 63);
}

/* EOI-induced exit (45): the vector in 7:0, ended as a level EOI. */
static void test_eoi_induced(void)
{
    TEST_ASSERT(vmx_eoi_exit(0x63) == (VLAPIC_EOI_LEVEL | 0x63));
    TEST_ASSERT(vmx_eoi_exit(0xFFFFFF20ULL) == (VLAPIC_EOI_LEVEL | 0x20));
}

/* Posted interrupts: with virtual-interrupt delivery, when the pin control
 * (bit 7) and ack interrupt on exit (exit bit 15) may be 1 -- the MSRs'
 * high halves. Ack on exit comes only with them. */
static void test_pi_ctls(void)
{
    u64 pin = (u64)(1U << 7) << 32, ex = (u64)(1U << 15) << 32;
    u32 ack = 7;

    TEST_ASSERT(vmx_pi_ctls(true, pin, ex, &ack) == 1U << 7 && ack == 1U << 15);
    ack = 7;
    TEST_ASSERT(vmx_pi_ctls(false, pin, ex, &ack) == 0 && ack == 0);
    ack = 7;
    TEST_ASSERT(vmx_pi_ctls(true, 0, ex, &ack) == 0 && ack == 0);
    ack = 7;
    TEST_ASSERT(vmx_pi_ctls(true, pin, 0, &ack) == 0 && ack == 0);
    ack = 7;
    TEST_ASSERT(vmx_pi_ctls(true, 1U << 7, 1U << 15, &ack) == 0 && ack == 0);   /* low: allowed 0 */
    /* The TRUE_ pin and exit MSRs nested KVM gives on the gate host. */
    TEST_ASSERT(vmx_pi_ctls(true, 0xff00000016ULL, 0x7fffff00036dfbULL, &ack) == 1U << 7 &&
                ack == 1U << 15);
}

/* The notification vector (0x0002) and the descriptor's address (0x2016);
 * the descriptor names the vector and the pCPU's APIC ID (xAPIC: << 8). */
static void test_pi_vmcs(void)
{
    struct x86_pi_desc d;

    TEST_ASSERT(VMCS_PI_NV == 0x0002U && VMCS_PI_DESC == 0x2016U && X86_VEC_PI == 0xF1U);
    __builtin_memset(&d, 0, sizeof(d));
    n_writes = 0;
    vmx_pi_vmcs(wr, &d, 0x12345040ULL, 3);
    TEST_ASSERT(n_writes == 2 && vmcs[VMCS_PI_NV] == 0xF1U && vmcs[VMCS_PI_DESC] == 0x12345040ULL);
    TEST_ASSERT(d.nv == 0xF1U && d.ndst == 3U << 8 && (d.ctl & VLAPIC_PI_ON) == 0);
}

/* With ack on exit, an external-interrupt exit's interruption information
 * holds the vector (valid bit 31); none without it. */
static void test_ext_intr(void)
{
    TEST_ASSERT(vmx_ext_intr_vector(0x800000F1U) == 0xF1);
    TEST_ASSERT(vmx_ext_intr_vector(0x80000020U) == 0x20);
    TEST_ASSERT(vmx_ext_intr_vector(0x000000F1U) == -1);
}

int main(void)
{
    test_cache();
    test_cr_fixed();
    test_io();
    test_ept();
    test_reinject();
    test_irq_flush();
    test_cr8();
    test_invvpid();
    test_mov_cr();
    test_vapic_mirror();
    test_apic_access();
    test_apic_write();
    test_vapic_sync();
    test_vid_entry();
    test_vapic_sync_vid();
    test_vid_once();
    test_intr_status();
    test_eoi_exit_bitmap();
    test_eoi_induced();
    test_pi_ctls();
    test_pi_vmcs();
    test_ext_intr();
    printf("x86_vmx %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

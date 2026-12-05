/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-021: arch/x86/common/vmexit.c linked against a second, fake backend --
 * the seam needs nothing of SVM's. Checks the exits' guest-visible
 * effects through vendor.h only: CPUID edits, the EFER / PAT checks and
 * #GP, the APIC base MSR, the hypercall's CPL check and ABI, port I/O on an
 * empty bus, and each exit's instruction length. HV-059: what an Intel
 * Linux needs -- the MSRs it reads unguarded, the CPUID bits whose MSRs
 * are not emulated -- and VMMCALL behind an intercepted #UD. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "host_test.h"
#include <percpu.h>
#include <hypercall.h>
#include <vcpu_state.h>
#include <vm_config.h>
#include "../../hypervisor/arch/x86/common/x86.h"
#include "../../hypervisor/arch/x86/common/vlapic.h"
#include "../../hypervisor/arch/x86/common/vintr.h"
#include "../../hypervisor/arch/x86/common/vendor.h"

int tests_run;
int tests_failed;

/* ---- the fake backend: plain fields, no control block ---- */
static struct {
    u64 rip, rax, rsp, rflags, pat, efer, cr0;
    u32 cpl, skipped, inj_vec;
    bool inj_err, injected;
} g;

const char x86_virt_name[] = "FAKE";
u64  x86_guest_rip(struct vcpu *v)                { (void)v; return g.rip; }
void x86_guest_set_rip(struct vcpu *v, u64 rip)   { (void)v; g.rip = rip; }
void x86_guest_skip(struct vcpu *v, u32 len)      { (void)v; g.skipped = len; g.rip += len; }
u64  x86_guest_rax(struct vcpu *v)                { (void)v; return g.rax; }
void x86_guest_set_rax(struct vcpu *v, u64 val)   { (void)v; g.rax = val; }
u64  x86_guest_rsp(struct vcpu *v)                { (void)v; return g.rsp; }
void x86_guest_set_rsp(struct vcpu *v, u64 val)   { (void)v; g.rsp = val; }
u64  x86_guest_rflags(struct vcpu *v)             { (void)v; return g.rflags; }
u32  x86_guest_cpl(struct vcpu *v)                { (void)v; return g.cpl; }
u64  x86_guest_pat(struct vcpu *v)                { (void)v; return g.pat; }
void x86_guest_set_pat(struct vcpu *v, u64 pat)   { (void)v; g.pat = pat; }
void x86_guest_set_efer(struct vcpu *v, u64 efer) { (void)v; g.efer = efer; }
void x86_guest_sipi(struct vcpu *v, u32 vector)   { (void)v; (void)vector; }
void x86_guest_inject(struct vcpu *v, u32 vector, bool errcode)
{
    (void)v;
    g.injected = true, g.inj_vec = vector, g.inj_err = errcode;
}
void x86_guest_ctl(struct vcpu *v, struct x86_guest_ctl *c)
{
    (void)v;
    memset(c, 0, sizeof(*c));
    c->cr0 = g.cr0, c->efer = g.efer;
}

/* ---- the rest of the hypervisor, as far as vmexit.c reaches ---- */
struct percpu *x86_this_percpu;
static struct percpu pc;
static struct x86_vlapic lapic;
static u64 hc_args[5];
static u32 hc_nr;
int printk(const char *fmt, ...) { (void)fmt; return 0; }
u64 cpu_arch_now(void) { return 0; }
bool sched_queue_empty(u32 pcpu) { (void)pcpu; return true; }
void sched_yield_cur(void) {}
void sched_wake(struct vcpu *v) { (void)v; }
void vcpu_arch_block(struct vcpu *v) { (void)v; }
void vm_service_upcall(void) {}
s64 hypercall_dispatch(struct vm *caller, u32 nr, const u64 a[5], u64 *ret)
{
    (void)caller;
    hc_nr = nr;
    memcpy(hc_args, a, sizeof(hc_args));
    *ret = 0x1234;
    return 7;
}
static u64 pio_seen;
int pio_bus_dispatch(struct vm *m, struct mmio_access *acc) { (void)m; pio_seen = acc->data; return -1; }
int mmio_bus_dispatch(struct vm *m, struct mmio_access *acc) { (void)m; (void)acc; return -1; }
bool mmio_bus_has(struct vm *m, u64 addr) { (void)m; (void)addr; return false; }
/* Guest RAM for x86_exit_ud: 8 KB at an address below 4 GB (vmexit.c
 * bounds reads by it), when a test sets it. The window is identity here;
 * ram_maps counts the ones left open (HV-038/x86: each read closes its own). */
static u8 *guest_ram;
static int ram_maps;
void *cpu_arch_map_ram(uintptr_t pa, size_t len) { (void)len; ram_maps++; return (void *)pa; }
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; ram_maps--; }
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    (void)m;
    if (guest_ram == NULL || gpa >= 0x2000U)
        return -1;
    *pa = (u64)(uintptr_t)guest_ram + gpa;
    return 0;
}
struct x86_vlapic *x86_vlapic(const struct vcpu *v) { (void)v; return &lapic; }
bool x86_irq_wakeable(struct vcpu *v) { (void)v; return false; }
void x86_apic_result(struct vcpu *v, int rc) { (void)v; (void)rc; }
void x86_lapic_timer_sync(struct vcpu *v) { (void)v; }
void x86_apic_access(struct vcpu *v, struct mmio_access *a) { (void)v; (void)a; }

static struct vm_config cfg = { .load_order = VM_LOAD_STATIC };
static struct vm vm0 = { .id = 0, .config = &cfg };

static struct vcpu *fresh(void)
{
    struct vcpu *v = &vm0.vcpu[1];

    memset(&g, 0, sizeof(g));
    hc_nr = 0;
    *v = (struct vcpu){ .owner = &vm0, .vcpu_idx = 1, .state = VCPU_RUNNING };
    g.rip = 0x1000;
    return v;
}

/* wrmsr / rdmsr: ECX = msr, EDX:EAX = value. */
static void msr(struct vcpu *v, u32 n, bool wr, u64 val)
{
    v->regs.gpr[X86_RCX] = n;
    v->regs.gpr[X86_RDX] = val >> 32;
    g.rax = val & 0xFFFFFFFFULL;
    x86_exit_msr(v, wr);
}

static void test_msr(void)
{
    struct vcpu *v = fresh();

    /* EFER: SCE | LME | NXE goes to the backend, past the 2-byte WRMSR. */
    msr(v, 0xC0000080U, true, EFER_SCE | EFER_LME | EFER_NXE);
    TEST_ASSERT(!g.injected && g.efer == (EFER_SCE | EFER_LME | EFER_NXE));
    TEST_ASSERT(g.skipped == 2 && g.rip == 0x1002);
    /* A reserved bit (SVME is the backend's, not the guest's): #GP(0), RIP stays. */
    v = fresh();
    msr(v, 0xC0000080U, true, 1ULL << 12);
    TEST_ASSERT(g.injected && g.inj_vec == 13 && g.inj_err && g.rip == 0x1000 && g.efer == 0);
    /* LME may not change while paging is on. */
    v = fresh();
    g.cr0 = 1ULL << 31;
    msr(v, 0xC0000080U, true, EFER_LME);
    TEST_ASSERT(g.injected && g.inj_vec == 13 && g.efer == 0);
    /* Read: the guest's view, split into EDX:EAX. */
    v = fresh();
    g.efer = EFER_LMA | EFER_LME;
    msr(v, 0xC0000080U, false, 0);
    TEST_ASSERT(g.rax == (EFER_LMA | EFER_LME) && v->regs.gpr[X86_RDX] == 0 && g.skipped == 2);

    /* PAT: types 2, 3 and above 7 are reserved. */
    v = fresh();
    msr(v, 0x277U, true, 0x0007040600070406ULL);
    TEST_ASSERT(!g.injected && g.pat == 0x0007040600070406ULL);
    v = fresh();
    msr(v, 0x277U, true, 0x0007040600070402ULL);
    TEST_ASSERT(g.injected && g.inj_vec == 13 && g.pat == 0);
    v = fresh();
    msr(v, 0x277U, true, 0x0807040600070406ULL);
    TEST_ASSERT(g.injected && g.pat == 0);
    v = fresh();
    g.pat = 0x0007040600070406ULL;
    msr(v, 0x277U, false, 0);
    TEST_ASSERT(g.rax == 0x00070406U && v->regs.gpr[X86_RDX] == 0x00070406U);

    /* The APIC base reads from the vLAPIC; an unknown MSR is #GP. */
    v = fresh();
    vlapic_reset(&lapic, 1, 1000);
    msr(v, 0x1BU, false, 0);
    TEST_ASSERT(!g.injected && ((g.rax | v->regs.gpr[X86_RDX] << 32) == vlapic_apic_base(&lapic)));
    v = fresh();
    msr(v, 0xC0011000U, false, 0);
    TEST_ASSERT(g.injected && g.inj_vec == 13 && g.skipped == 0);

    /* HV-059: Intel family 6 writes UCODE_REV, then reads it; reads
     * MISC_ENABLE (fast strings, no BTS / PEBS), whose writes stay #GP. */
    v = fresh();
    msr(v, 0x8BU, true, 0);
    TEST_ASSERT(!g.injected && g.skipped == 2);
    v = fresh();
    msr(v, 0x8BU, false, 0);
    TEST_ASSERT(!g.injected && g.rax == 0 && v->regs.gpr[X86_RDX] == 0);
    v = fresh();
    msr(v, 0x1A0U, false, 0);
    TEST_ASSERT(!g.injected && g.rax == 0x1801U && v->regs.gpr[X86_RDX] == 0);
    v = fresh();
    msr(v, 0x1A0U, true, 0x1801U);
    TEST_ASSERT(g.injected && g.inj_vec == 13 && g.skipped == 0);
}

static void test_cpuid(void)
{
    struct vcpu *v = fresh();

    g.rax = 1;
    x86_exit_cpuid(v);
    TEST_ASSERT(((u32)v->regs.gpr[X86_RCX] >> 31) == 1U);          /* hypervisor bit */
    TEST_ASSERT(((u32)v->regs.gpr[X86_RCX] & (1U << 5)) == 0U);    /* no VMX */
    TEST_ASSERT(((u32)v->regs.gpr[X86_RBX] >> 24) == 1U);          /* APIC ID = vCPU index */
    TEST_ASSERT(g.skipped == 2);
    v = fresh();
    g.rax = 0x8000000AU;                                            /* SVM leaf: empty */
    x86_exit_cpuid(v);
    TEST_ASSERT(g.rax == 0 && v->regs.gpr[X86_RBX] == 0 && v->regs.gpr[X86_RCX] == 0 &&
                v->regs.gpr[X86_RDX] == 0);
    /* HV-059: no PMU (leaf 0xA empty, no PDCM); leaf 7: no TSC_ADJUST,
     * WAITPKG or speculation-control MSRs; leaf 0x80000008: none of AMD's.
     * The leaves are this host's, so on any CPU the bits must be clear. */
    v = fresh();
    g.rax = 0xA;
    x86_exit_cpuid(v);
    TEST_ASSERT(g.rax == 0 && v->regs.gpr[X86_RBX] == 0 && v->regs.gpr[X86_RCX] == 0 &&
                v->regs.gpr[X86_RDX] == 0);
    v = fresh();
    g.rax = 1;
    x86_exit_cpuid(v);
    TEST_ASSERT((v->regs.gpr[X86_RCX] & (1U << 15)) == 0U);
    v = fresh();
    g.rax = 7, v->regs.gpr[X86_RCX] = 0;
    x86_exit_cpuid(v);
    TEST_ASSERT((v->regs.gpr[X86_RBX] & 2U) == 0U && (v->regs.gpr[X86_RCX] & 0x20U) == 0U &&
                (v->regs.gpr[X86_RDX] & 0xFC000000U) == 0U);
    v = fresh();
    g.rax = 0x80000008U;
    x86_exit_cpuid(v);
    TEST_ASSERT((v->regs.gpr[X86_RBX] & 0x1383F000U) == 0U);
}

/* HV-059: an intercepted #UD. VMMCALL at RIP is the hypercall (3 bytes);
 * VMCALL, UD2 or an unreadable RIP go back to the guest as #UD. */
static void test_ud(void)
{
    static const u8 vmmcall[] = { 0x0F, 0x01, 0xD9 }, vmcall[] = { 0x0F, 0x01, 0xC1 },
                    ud2[] = { 0x0F, 0x0B };
    struct vcpu *v;

    guest_ram = mmap((void *)0x20000000UL, 0x2000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    TEST_ASSERT(guest_ram == (u8 *)0x20000000UL);
    if (guest_ram != (u8 *)0x20000000UL) {
        guest_ram = NULL;
        return;
    }
    v = fresh();                                    /* paging off, RIP 0x1000 */
    memcpy(guest_ram + 0x1000, vmmcall, sizeof(vmmcall));
    g.rax = 0x42;
    x86_exit_ud(v);
    TEST_ASSERT(!g.injected && hc_nr == 0x42 && g.skipped == 3 && g.rip == 0x1003);
    v = fresh();
    memcpy(guest_ram + 0x1000, vmcall, sizeof(vmcall));
    x86_exit_ud(v);
    TEST_ASSERT(g.injected && g.inj_vec == 6 && !g.inj_err && hc_nr == 0 && g.rip == 0x1000);
    v = fresh();
    memcpy(guest_ram + 0x1000, ud2, sizeof(ud2));
    x86_exit_ud(v);
    TEST_ASSERT(g.injected && g.inj_vec == 6 && hc_nr == 0 && g.skipped == 0);
    /* Two bytes of VMMCALL before the end of RAM: not readable, #UD. */
    v = fresh();
    g.rip = 0x1FFE;
    memcpy(guest_ram + 0x1FFE, vmmcall, 2);
    x86_exit_ud(v);
    TEST_ASSERT(g.injected && g.inj_vec == 6 && hc_nr == 0);
    TEST_ASSERT(ram_maps == 0);
    munmap(guest_ram, 0x2000);
    guest_ram = NULL;
}

static void test_hypercall(void)
{
    struct vcpu *v = fresh();

    /* Only the guest kernel: CPL 3 gets HC_EPERM, nothing dispatched. */
    g.cpl = 3, g.rax = 0x42;
    x86_exit_hypercall(v);
    TEST_ASSERT(g.rax == (u64)(s64)HC_EPERM && hc_nr == 0 && g.skipped == 3);
    /* ADR-0034: RAX = nr, a1..a5 = RDI RSI RDX R10 R8; back RAX = status, RDI = value. */
    v = fresh();
    g.rax = 0x42;
    v->regs.gpr[X86_RDI] = 1, v->regs.gpr[X86_RSI] = 2, v->regs.gpr[X86_RDX] = 3;
    v->regs.gpr[X86_R10] = 4, v->regs.gpr[X86_R8] = 5;
    x86_exit_hypercall(v);
    TEST_ASSERT(hc_nr == 0x42 && hc_args[0] == 1 && hc_args[1] == 2 && hc_args[2] == 3 &&
                hc_args[3] == 4 && hc_args[4] == 5);
    TEST_ASSERT(g.rax == 7 && v->regs.gpr[X86_RDI] == 0x1234 && g.skipped == 3);
}

static void test_pio_hlt(void)
{
    struct vcpu *v = fresh();
    struct mmio_access in = { .addr = 0x80, .size = 2 }, out = { .addr = 0x80, .size = 1,
                                                                 .is_write = true };

    /* An empty bus on a static VM: IN reads all ones into AX, the rest kept. */
    g.rax = 0xAAAABBBBCCCCDDDDULL;
    x86_exit_pio(v, &in);
    TEST_ASSERT(g.rax == 0xAAAABBBBCCCCFFFFULL);
    /* OUT takes AL from RAX; dropped, RAX unchanged. */
    g.rax = 0x1234;
    x86_exit_pio(v, &out);
    TEST_ASSERT(pio_seen == 0x34 && g.rax == 0x1234);
    /* HLT with nothing pending and nobody queued: BLOCKED, past the 1-byte HLT. */
    x86_exit_hlt(v);
    TEST_ASSERT(g.skipped == 1 && v->state == VCPU_BLOCKED);
}

int main(void)
{
    x86_this_percpu = &pc;
    test_msr();
    test_cpuid();
    test_hypercall();
    test_pio_hlt();
    test_ud();
    printf("x86_vmexit %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

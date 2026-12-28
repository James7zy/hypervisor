/* SPDX-License-Identifier: BSD-3-Clause */
/* arch/x86/common/vmexit.c linked against a second, fake backend --
 * the seam needs nothing of SVM's. Checks the exits' guest-visible
 * effects through vendor.h only: CPUID edits, the EFER / PAT checks and
 * #GP, the APIC base MSR, the hypercall's CPL check and ABI, port I/O on an
 * empty bus, and each exit's instruction length. What an Intel
 * Linux needs -- the MSRs it reads unguarded, the CPUID bits whose MSRs
 * are not emulated -- and VMMCALL behind an intercepted #UD.
 * MMIO's access sequence -- a read-modify-write reads, then writes; a CMP
 * only reads; MOVS's RAM side and its bounds; RFLAGS written back. */
#include <stdarg.h>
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
    u64 rip, rax, rsp, rflags, pat, efer, cr0, cr3;
    u32 cpl, skipped, inj_vec;
    bool cs_l;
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
u64  x86_guest_rflags(const struct vcpu *v)       { (void)v; return g.rflags; }
void x86_guest_set_rflags(struct vcpu *v, u64 val) { (void)v; g.rflags = val; }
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
    c->cr0 = g.cr0, c->efer = g.efer, c->cr3 = g.cr3, c->cs_l = g.cs_l;
}

/* ---- the rest of the hypervisor, as far as vmexit.c reaches ---- */
struct percpu *x86_this_percpu;
static struct percpu pc;
static struct x86_vlapic lapic;
static u64 hc_args[5];
static u32 hc_nr;
/* the lines printed, and the last one as the console has it */
static u32 lines;
static char line[128];
int printk(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    lines++;
    return 0;
}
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
/* a 16-byte device at DEV, each access logged. */
#define DEV 0x3F000000ULL
static u8 dev[16];
static struct { bool w; u8 size; u64 data; } dev_log[4];
static u32 dev_n;
int mmio_bus_dispatch(struct vm *m, struct mmio_access *acc)
{
    (void)m;
    if (acc->addr < DEV || acc->addr + acc->size > DEV + sizeof(dev) || dev_n == 4U)
        return -1;
    if (acc->is_write) {
        memcpy(dev + (acc->addr - DEV), &acc->data, acc->size);
    } else {
        acc->data = 0;
        memcpy(&acc->data, dev + (acc->addr - DEV), acc->size);
    }
    dev_log[dev_n].w = acc->is_write, dev_log[dev_n].size = acc->size;
    dev_log[dev_n++].data = acc->data;
    return 0;
}
bool mmio_bus_has(struct vm *m, u64 addr) { (void)m; return addr >= DEV && addr < DEV + sizeof(dev); }
/* Guest RAM for x86_exit_ud: 8 KB at an address below 4 GB (vmexit.c
 * bounds reads by it), when a test sets it. The window is identity here;
 * ram_maps counts the ones left open (each read closes its own). */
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
/* the second stage, with one write-protected page (ro_page)
 * from the ro_from-th lookup on (0: always). */
static u64 ro_page = ~0ULL;
static u32 s2_calls, ro_from;
int x86_gpa2hpa(struct vm *m, u64 gpa, bool write, u64 *hpa)
{
    if (write && (gpa & ~0xFFFULL) == ro_page && s2_calls++ >= ro_from)
        return -1;
    return vm_arch_gpa2hpa(m, gpa, hpa);
}
struct x86_vlapic *x86_vlapic(const struct vcpu *v) { (void)v; return &lapic; }
bool x86_irq_wakeable(struct vcpu *v) { (void)v; return false; }
void x86_apic_result(struct vcpu *v, int rc) { (void)v; (void)rc; }
void x86_lapic_timer_sync(struct vcpu *v) { (void)v; }
void x86_apic_access(struct vcpu *v, struct mmio_access *a) { (void)v; (void)a; }

static struct vm_config cfg = { .load_order = VM_LOAD_STATIC, .nr_vcpus = 2 };
const struct vm_config vm_configs[NR_VMS];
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

    /* Intel family 6 writes UCODE_REV, then reads it; reads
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
    TEST_ASSERT(((u32)v->regs.gpr[X86_RBX] >> 16 & 0xFFU) == 2U);  /* the VM's 2 cores */
    TEST_ASSERT(g.skipped == 2);
    /* a 1-vCPU VM: one core in leaf 1, 0x80000008 and 0xB, no core ID bits */
    cfg.nr_vcpus = 1;
    v = fresh();
    g.rax = 1;
    x86_exit_cpuid(v);
    TEST_ASSERT(((u32)v->regs.gpr[X86_RBX] >> 16 & 0xFFU) == 1U);
    v = fresh();
    g.rax = 0x80000008U;
    x86_exit_cpuid(v);
    TEST_ASSERT(((u32)v->regs.gpr[X86_RCX] & 0xFFU) == 0U);
    v = fresh();
    g.rax = 0xB, v->regs.gpr[X86_RCX] = 1;
    x86_exit_cpuid(v);
    TEST_ASSERT(g.rax == 0 && (u32)v->regs.gpr[X86_RBX] == 1U);
    cfg.nr_vcpus = 2;
    v = fresh();
    g.rax = 0xB, v->regs.gpr[X86_RCX] = 1;
    x86_exit_cpuid(v);
    TEST_ASSERT(g.rax == 1 && (u32)v->regs.gpr[X86_RBX] == 2U);
    v = fresh();
    g.rax = 0x8000000AU;                                            /* SVM leaf: empty */
    x86_exit_cpuid(v);
    TEST_ASSERT(g.rax == 0 && v->regs.gpr[X86_RBX] == 0 && v->regs.gpr[X86_RCX] == 0 &&
                v->regs.gpr[X86_RDX] == 0);
    /* no PMU (leaf 0xA empty, no PDCM); leaf 7: no TSC_ADJUST,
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

/* an intercepted #UD. VMMCALL at RIP is the hypercall (3 bytes);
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

/*
 * the MMIO exit's access sequence. 64-bit mode over 4-level
 * paging in the 8 KB of guest RAM: PML4 at 0, PDPT at 0x1000 with a 1 GB
 * page at gla 0 (P RW U) and a read-only one at gla 1 GB, code at 0x1800,
 * data at 0x1C00.
 */
#define CODE 0x1800U
#define DATA 0x1C00U

static u64 rd64(const u8 *p)
{
    u64 x;

    memcpy(&x, p, 8);
    return x;
}

static struct vcpu *mmio_vcpu(const u8 *insn, u32 n)
{
    struct vcpu *v = fresh();
    u64 e;

    memset(guest_ram, 0, 0x2000);
    e = 0x1007, memcpy(guest_ram, &e, 8);
    e = 0x87, memcpy(guest_ram + 0x1000, &e, 8);
    e = 0x40000085ULL & ~0x40000000ULL, memcpy(guest_ram + 0x1008, &e, 8);
    memcpy(guest_ram + CODE, insn, n);
    g.cr0 = 0x80010001ULL, g.efer = EFER_LMA | EFER_LME, g.cr3 = 0, g.cs_l = true;
    g.rip = CODE;
    g.rflags = 0x402;                                   /* DF: kept */
    memset(dev, 0, sizeof(dev));
    dev_n = 0;
    ro_page = ~0ULL, s2_calls = 0, ro_from = 0;
    cfg.ram_pa = 0x20000000UL, cfg.mem_size = 0x2000;
    return v;
}

static void test_mmio_exit(void)
{
    static const u8 orl[] = { 0x83, 0x08, 0x10 },       /* orl $0x10, (%rax) */
                    cmpl[] = { 0x39, 0x08 },             /* cmpl %ecx, (%rax) */
                    movsq[] = { 0x48, 0xA5 };
    struct vcpu *v;
    u64 x;

    guest_ram = mmap((void *)0x20000000UL, 0x2000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    TEST_ASSERT(guest_ram == (u8 *)0x20000000UL);
    if (guest_ram != (u8 *)0x20000000UL) {
        guest_ram = NULL;
        return;
    }
    /* OR to memory: read, then write the result; flags from it (0x11: PF);
     * either fault direction */
    for (u32 w = 0; w < 2; w++) {
        v = mmio_vcpu(orl, sizeof(orl));
        dev[0] = 0x01, g.rax = DEV;
        x86_exit_mmio(v, DEV, w != 0);
        TEST_ASSERT(dev_n == 2 && !dev_log[0].w && dev_log[1].w && dev_log[1].size == 4 &&
                    dev_log[1].data == 0x11 && dev[0] == 0x11);
        TEST_ASSERT(g.rip == CODE + 3 && g.rflags == (0x402 | 0x4) && v->state == VCPU_RUNNING);
    }
    /* CMP reads only: 1 - 2 sets CF, AF, SF; a write fault does not match */
    v = mmio_vcpu(cmpl, sizeof(cmpl));
    dev[0] = 1, g.rax = DEV, v->regs.gpr[X86_RCX] = 2;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 1 && !dev_log[0].w && g.rip == CODE + 2);
    TEST_ASSERT(g.rflags == (0x402 | 0x1 | 0x10 | 0x80 | 0x4));
    v = mmio_vcpu(cmpl, sizeof(cmpl));
    x86_exit_mmio(v, DEV, true);
    TEST_ASSERT(dev_n == 0 && g.rip == CODE && v->state != VCPU_RUNNING);

    /* MOVS to MMIO: the source from guest RAM; DF steps RSI / RDI down */
    v = mmio_vcpu(movsq, sizeof(movsq));
    x = 0x0102030405060708ULL, memcpy(guest_ram + DATA, &x, 8);
    v->regs.gpr[X86_RSI] = DATA, v->regs.gpr[X86_RDI] = DEV;
    x86_exit_mmio(v, DEV, true);
    TEST_ASSERT(dev_n == 1 && dev_log[0].w && dev_log[0].data == x && g.rip == CODE + 2);
    TEST_ASSERT(v->regs.gpr[X86_RSI] == DATA - 8 && v->regs.gpr[X86_RDI] == DEV - 8);
    /* MOVS from MMIO: into guest RAM */
    v = mmio_vcpu(movsq, sizeof(movsq));
    g.rflags = 0x2;
    memcpy(dev, &x, 8);
    v->regs.gpr[X86_RSI] = DEV, v->regs.gpr[X86_RDI] = DATA;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 1 && !dev_log[0].w && memcmp(guest_ram + DATA, &x, 8) == 0);
    TEST_ASSERT(v->regs.gpr[X86_RSI] == DEV + 8 && v->regs.gpr[X86_RDI] == DATA + 8);
    /* ... not through a read-only page (CR0.WP), nor outside the VM's
     * RAM: parked, no access */
    v = mmio_vcpu(movsq, sizeof(movsq));
    v->regs.gpr[X86_RSI] = DEV, v->regs.gpr[X86_RDI] = 0x40000000ULL + DATA;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 0 && v->state != VCPU_RUNNING && g.rip == CODE);
    v = mmio_vcpu(movsq, sizeof(movsq));
    v->regs.gpr[X86_RSI] = DEV, v->regs.gpr[X86_RDI] = DATA;
    cfg.mem_size = DATA;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 0 && v->state != VCPU_RUNNING);
    /* ... nor into a page the second stage write-protects (the Service
     * VM's HC_MEM_OP_PROTECT) -- RAM unchanged; reading from it is fine */
    v = mmio_vcpu(movsq, sizeof(movsq));
    memcpy(dev, &x, 8);
    v->regs.gpr[X86_RSI] = DEV, v->regs.gpr[X86_RDI] = DATA;
    ro_page = DATA & ~0xFFFULL;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 0 && v->state != VCPU_RUNNING && g.rip == CODE);
    TEST_ASSERT(rd64(guest_ram + DATA) == 0);
    v = mmio_vcpu(movsq, sizeof(movsq));
    ro_page = DATA & ~0xFFFULL;
    memcpy(guest_ram + DATA, &x, 8);
    v->regs.gpr[X86_RSI] = DATA, v->regs.gpr[X86_RDI] = DEV;
    x86_exit_mmio(v, DEV, true);
    TEST_ASSERT(dev_n == 1 && dev_log[0].data == x && v->state == VCPU_RUNNING);
    /* ... and checked again at the write: protected after the exit's check,
     * nothing lands -- RAM, RSI / RDI and RIP as they were */
    v = mmio_vcpu(movsq, sizeof(movsq));
    memcpy(dev, &x, 8);
    v->regs.gpr[X86_RSI] = DEV, v->regs.gpr[X86_RDI] = DATA;
    ro_page = DATA & ~0xFFFULL, ro_from = 1;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 1 && v->state != VCPU_RUNNING && g.rip == CODE);
    TEST_ASSERT(rd64(guest_ram + DATA) == 0 && v->regs.gpr[X86_RDI] == DATA);
    /* a supervisor write to the read-only page with CR0.WP clear is fine */
    v = mmio_vcpu(movsq, sizeof(movsq));
    g.cr0 &= ~0x10000ULL;
    v->regs.gpr[X86_RSI] = DEV, v->regs.gpr[X86_RDI] = 0x40000000ULL + DATA;
    x86_exit_mmio(v, DEV, false);
    TEST_ASSERT(dev_n == 1 && v->state == VCPU_RUNNING);

    /* A device model's device: one access per round trip, so no
     * read-modify-write */
    v = mmio_vcpu(orl, sizeof(orl));
    cfg.load_order = VM_LOAD_POST_LAUNCHED;
    g.rax = DEV + 0x100000, g.rflags = 0x402 | 0x8D5;
    x86_exit_mmio(v, DEV + 0x100000, false);
    TEST_ASSERT(v->state != VCPU_RUNNING && !v->io_wait.active && g.rip == CODE);
    TEST_ASSERT(g.rflags == (0x402 | 0x8D5));          /* not run either */
    cfg.load_order = VM_LOAD_STATIC;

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

/* HC_GUEST_DONE from vCPU `idx` of `m`, a1 = `a1`: whatever it prints, the
 * guest sees the 3-byte instruction done and its registers as they were.
 * Returns whether it printed; a printed line names this VM and value. */
static bool guest_done(struct vm *m, u32 idx, u64 a1)
{
    struct vcpu *v = &m->vcpu[idx];
    u64 before[sizeof(v->regs.gpr) / sizeof(v->regs.gpr[0])];
    u32 n = lines;
    char want[128];

    (void)fresh();
    *v = (struct vcpu){ .owner = m, .vcpu_idx = idx, .state = VCPU_RUNNING };
    for (u32 i = 0; i < sizeof(before) / sizeof(before[0]); i++)
        v->regs.gpr[i] = 0xA5A50000ULL + i;
    v->regs.gpr[X86_RDI] = a1;
    memcpy(before, v->regs.gpr, sizeof(before));
    g.rax = HC_GUEST_DONE;
    x86_exit_hypercall(v);
    TEST_ASSERT(g.rip == 0x1003 && g.skipped == 3 && !g.injected);
    TEST_ASSERT(g.rax == HC_GUEST_DONE && memcmp(before, v->regs.gpr, sizeof(before)) == 0);
    TEST_ASSERT(hc_nr == 0);                    /* never dispatched, printed or not */
    if (lines == n)
        return false;
    (void)snprintf(want, sizeof(want), "[hv] FAKE HVC: done VM%u (x1=0x%lx)\n",
                   (unsigned)m->id, (unsigned long)a1);
    TEST_ASSERT(lines == n + 1U && strcmp(line, want) == 0);
    return true;
}

/* Any guest kernel can repeat HC_GUEST_DONE: a VM's first 8 print, then one
 * in 1024, on whichever vCPU; another VM has its own count. */
static void test_guest_done_log(void)
{
    static struct vm other = { .id = 2, .config = &cfg };
    u32 printed = 0, wrong = 0, first = 0;
    int failed = tests_failed;
    struct vcpu *v;

    memset(vm0.log_count, 0, sizeof(vm0.log_count));
    for (u32 n = 1; n <= 2048U; n++) {
        bool p = guest_done(&vm0, n & 1U, n);

        printed += p;
        if (p != (n <= 8U || n == 1024U || n == 2048U) && wrong++ == 0U)
            first = n;
        if (tests_failed != failed)
            return;                             /* said once, not 2048 times */
    }
    tests_run++;
    if (wrong != 0U) {
        tests_failed++;
        printf("FAIL %s:%d: 2048 HC_GUEST_DONE printed %u lines, want 10 (1-8, 1024, 2048); "
               "first wrong call %u\n", __FILE__, __LINE__, (unsigned)printed, (unsigned)first);
    }
    /* No other kind of line is used up by it. */
    for (u32 k = 0; k < VM_LOG_KINDS; k++)
        TEST_ASSERT(k == VM_LOG_DONE || vm0.log_count[k] == 0U);
    TEST_ASSERT(guest_done(&other, 0, 0x55));
    /* CPL 3 is refused before the line and the count: the next kernel call
     * of a new VM is still its first. */
    memset(other.log_count, 0, sizeof(other.log_count));
    for (u32 n = 0; n < 9U; n++) {
        u32 before = lines;

        v = fresh();
        v->owner = &other;
        g.cpl = 3, g.rax = HC_GUEST_DONE;
        x86_exit_hypercall(v);
        TEST_ASSERT(g.rax == (u64)(s64)HC_EPERM && g.rip == 0x1003 && hc_nr == 0);
        TEST_ASSERT(lines == before && other.log_count[VM_LOG_DONE] == 0U);
    }
    TEST_ASSERT(guest_done(&other, 1, 0x56));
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
    test_guest_done_log();
    test_pio_hlt();
    test_ud();
    test_mmio_exit();
    printf("x86_vmexit %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The exits, once the backend has decoded them (ACRN
 * arch/x86/guest/vmexit.c, vmsr.c, vcpuid.c, io_emul.c): CPUID, MSRs, the
 * hypercall, HLT, port I/O and MMIO. Vendor-neutral: guest state only
 * through vendor.h's accessors.
 */
#include <types.h>
#include <cpu.h>
#include <printk.h>
#include <sched.h>
#include <vm.h>
#include <vcpu_state.h>
#include <hypercall.h>
#include <mmio.h>
#include <vm_config.h>
#include "x86.h"
#include "instr_emul.h"
#include "guest_fetch.h"
#include "vlapic.h"
#include "io_fwd.h"
#include "vintr.h"
#include "vendor.h"

#define MSR_EFER        0xC0000080U
#define MSR_PAT         0x00000277U
#define MSR_TSC_DEADLINE 0x000006E0U
#define MSR_APIC_BASE   0x0000001BU
#define MSR_UCODE_REV   0x0000008BU
#define MSR_MISC_ENABLE 0x000001A0U
/* Fast strings on, BTS and PEBS unavailable (KVM's reset value plus the
 * fast-string bit the CPU has). */
#define MISC_ENABLE_VAL ((1ULL << 0) | (1ULL << 11) | (1ULL << 12))

/* MCE, MTRR, MCA: their MSRs are not emulated, and Linux treats a #GP on
 * the machine-check ones as fatal ("MCA architectural violation"). */
#define CPUID_NO_MSRS ((1U << 7) | (1U << 12) | (1U << 14))
#define MSR_K8_INT_PENDING_MSG 0xC0010055U
/* APIC ID bits for n cores: order(n). */
static u32 topo_core_shift(u32 n)
{
    return n > 1U ? 32U - (u32)__builtin_clz(n - 1U) : 0U;
}

void x86_exit_cpuid(struct vcpu *v)
{
    u32 leaf = (u32)x86_guest_rax(v), sub = (u32)v->regs.gpr[X86_RCX];
    u32 a, b, c, d;
    u32 n = (u32)v->owner->config->nr_vcpus;

    x86_cpuid(leaf, sub, &a, &b, &c, &d);
    if (leaf == 1U) {
        c |= 1U << 31;                                  /* hypervisor present */
        /* MONITOR, VMX, XSAVE, OSXSAVE, AVX: not offered. */
        c &= ~((1U << 3) | (1U << 5) | (1U << 26) | (1U << 27) | (1U << 28));
        c |= (1U << 21) | (1U << 24);                   /* x2APIC, TSC-deadline: the vLAPIC's */
        /* initial APIC ID; one package of n cores (HTT) */
        b = (b & 0x0000FFFFU) | (n << 16) | (v->vcpu_idx << 24);
        d = (d & ~CPUID_NO_MSRS) | (1U << 28);
        c &= ~(1U << 15);                               /* PDCM: PERF_CAPABILITIES */
    } else if (leaf == 0x80000001U) {
        /* SVM; NodeId (its MSR is not emulated); TOPOEXT (0x8000001E) */
        c &= ~((1U << 2) | (1U << 19) | (1U << 22));
        d &= ~CPUID_NO_MSRS;                            /* AMD mirrors them here */
    } else if (leaf == 0x80000008U) {
        c = (c & ~0xF0FFU) | (n - 1U);                  /* NC: cores - 1 */
        /* AMD's speculation controls (IBPB, IBRS, STIBP, SSBD,
         * VIRT_SSBD, PSFD) and PPIN, which KVM also offers on Intel: their
         * MSRs are not emulated and Linux writes PRED_CMD unguarded. */
        b &= ~0x1383F000U;
    } else if (leaf == 7U && sub == 0U) {
        b &= ~((1U << 5) | (1U << 16) | (1U << 17) | (1U << 21) | (1U << 26) |
               (1U << 27) | (1U << 28) | (1U << 30) | (1U << 31));   /* AVX2, AVX-512 */
        /* What an Intel CPU adds: TSC_ADJUST's MSR; WAITPKG
         * (TPAUSE / UMWAIT #UD without their VMX control); SPEC_CTRL,
         * PRED_CMD, FLUSH_CMD, ARCH_ / CORE_CAPABILITIES. Linux reads
         * these MSRs unguarded when the bit is set, and none is emulated. */
        b &= ~(1U << 1);
        c &= ~(1U << 5);
        d &= ~0xFC000000U;
    } else if (leaf == 6U) {
        a |= 1U << 2;               /* ARAT: the vLAPIC timer runs in every C-state */
    } else if (leaf == 0xBU || leaf == 0x1FU) {
        /* Levels: SMT (one thread), then core (n); then none. */
        a = sub == 1U ? topo_core_shift(n) : 0U;
        b = sub == 0U ? 1U : sub == 1U ? n : 0U;
        c = sub < 2U ? sub | ((sub + 1U) << 8) : sub & 0xFFU;
        d = v->vcpu_idx;                                /* x2APIC ID */
    } else if (leaf == 0xAU || leaf == 0xDU || leaf == 0x8000000AU || leaf == 0x80000026U ||
               (leaf >> 8) == 0x400000U) {
        /* No PMU (its MSRs are not emulated), XSAVE, SVM, the host's
         * extended topology, no hypervisor signature yet */
        a = b = c = d = 0;
    }
    x86_guest_set_rax(v, a);
    v->regs.gpr[X86_RBX] = b;
    v->regs.gpr[X86_RCX] = c;
    v->regs.gpr[X86_RDX] = d;
    x86_guest_skip(v, 2);
}

/* ponytail: EFER, PAT, the APIC's MSRs and the others Linux reads
 * unguarded (MCE / MTRR, the PMU and the
 * speculation controls are hidden in CPUID instead). Without NRIPS
 * (TCG) RIP steps assume no prefixes -- the MMIO decoder has no CPUID / MSR
 * opcodes; decode them when a guest prefixes one on a host without NRIPS. */
void x86_exit_msr(struct vcpu *v, bool wr)
{
    u32 msr = (u32)v->regs.gpr[X86_RCX];
    u64 val = ((v->regs.gpr[X86_RDX] & 0xFFFFFFFFULL) << 32) | (x86_guest_rax(v) & 0xFFFFFFFFULL);

    if (msr == MSR_EFER) {
        struct x86_guest_ctl c;

        x86_guest_ctl(v, &c);
        if (wr && ((val & ~(EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)) ||
                   ((c.cr0 & (1ULL << 31)) && ((val ^ c.efer) & EFER_LME)))) {
            x86_guest_inject(v, 13, true);
            return;
        }
        if (wr)
            x86_guest_set_efer(v, val);
        else
            val = c.efer;
    } else if (msr == MSR_PAT && wr) {
        for (u32 i = 0; i < 64U; i += 8U) {
            u64 t = (val >> i) & 0xFFU;

            if (t == 2U || t == 3U || t > 7U) {         /* reserved memory types */
                x86_guest_inject(v, 13, true);
                return;
            }
        }
        x86_guest_set_pat(v, val);
    } else if (msr == MSR_PAT) {
        val = x86_guest_pat(v);
    } else if (msr == MSR_APIC_BASE || (msr >= 0x800U && msr <= 0x8FFU)) {
        struct x86_vlapic *l = x86_vlapic(v);
        u64 dl = l->timer_dl;
        int rc;

        if (msr == MSR_APIC_BASE && wr)
            rc = vlapic_set_apic_base(l, val);
        else if (msr == MSR_APIC_BASE)
            rc = 0, val = vlapic_apic_base(l);
        else
            rc = vlapic_msr(l, msr, wr, &val, cpu_arch_now());
        if (rc < 0) {
            x86_guest_inject(v, 13, true);
            return;
        }
        x86_apic_result(v, rc);
        if (l->timer_dl != dl)
            x86_lapic_timer_sync(v);
    } else if (msr == MSR_TSC_DEADLINE) {
        struct x86_vlapic *l = x86_vlapic(v);

        /* ponytail: guest TSC = host TSC (TSC_OFFSET 0), so no conversion;
         * add it with a nonzero offset (VM save / restore). */
        if (wr) {
            u64 dl = l->timer_dl;

            vlapic_set_tsc_deadline(l, val);
            if (l->timer_dl != dl)
                x86_lapic_timer_sync(v);
        } else {
            val = vlapic_tsc_deadline(l, cpu_arch_now());
        }
    } else if (msr == MSR_K8_INT_PENDING_MSG && !wr) {
        val = 0;                    /* no C1E: Linux reads it on family 0xF */
    } else if (msr == MSR_UCODE_REV) {
        val = 0;                    /* Intel family 6 writes 0, then reads */
    } else if (msr == MSR_MISC_ENABLE && !wr) {
        val = MISC_ENABLE_VAL;      /* read unguarded on Intel family 6 */
    } else {
        x86_guest_inject(v, 13, true);
        return;
    }
    if (!wr) {
        x86_guest_set_rax(v, val & 0xFFFFFFFFULL);
        v->regs.gpr[X86_RDX] = val >> 32;
    }
    x86_guest_skip(v, 2);
}

/* ADR-0034: RAX = nr, a1..a5 = RDI RSI RDX R10 R8; back: RAX = status,
 * RDI = value word (a1's register, as arm64's x1). VMMCALL / VMCALL work at
 * any CPL, unlike arm64's HVC at EL0: only the guest kernel may call. Both
 * are 3 bytes. */
void x86_exit_hypercall(struct vcpu *v)
{
    u32 nr = (u32)x86_guest_rax(v);
    u64 *g = v->regs.gpr;

    x86_guest_skip(v, 3);
    if (x86_guest_cpl(v) != 0U) {
        x86_guest_set_rax(v, (u64)(s64)HC_EPERM);
        return;
    }
    if (nr == HC_GUEST_DONE) {
        /* any guest kernel may repeat it: it returns to the guest */
        if (vm_log_ok(v->owner, VM_LOG_DONE))
            printk("[hv] %s HVC: done VM%u (x1=0x%lx)\n", x86_virt_name,
                   (unsigned)v->owner->id, g[X86_RDI]);
        return;
    }
    u64 ret = 0;
    const u64 args[5] = { g[X86_RDI], g[X86_RSI], g[X86_RDX], g[X86_R10], g[X86_R8] };
    s64 rc = hypercall_dispatch(v->owner, nr, args, &ret);

    x86_guest_set_rax(v, (u64)rc);
    g[X86_RDI] = ret;
}

/* HLT: an interrupt the guest can take ends it at once. With IF set it
 * blocks: every wake source calls sched_wake on a BLOCKED vCPU -- its
 * LAPIC timer (a pCPU hv_timer, vintr.c's lapic_timer_fire), IPIs, NMIs
 * and INITs (deliver_ipi, which pairs with the re-check after BLOCK), the
 * DM's and passthrough interrupts. With IF clear only an NMI or INIT ends
 * it, so it yields to a queued sibling instead: the stub guests run with
 * IF clear and hand the pCPU over that way. Blocking an IF=1 HLT keeps two
 * idle vCPUs of one pCPU from yielding to each other forever. */
void x86_exit_hlt(struct vcpu *v)
{
    x86_guest_skip(v, 1);
    if (x86_irq_wakeable(v))
        return;
    if ((x86_guest_rflags(v) & RFLAGS_IF) == 0U && !sched_queue_empty(current_vcpu_id())) {
        /* ponytail: an IF=0 HLT yields to a queued sibling and returns with
         * no interrupt, so two IF=0 halters on one pCPU still ping-pong
         * (Linux's offlined vCPUs in hlt_play_dead, stop_this_cpu in a
         * reboot). Block them once the stub guests hand over another way. */
        if (vcpu_state_step(&v->state, VCPU_EV_YIELD) == 0)
            sched_yield_cur();
    } else if (vcpu_state_step(&v->state, VCPU_EV_BLOCK) == 0) {
        vcpu_arch_block(v);
        /* Another vCPU's IPI may have landed between the check above and
         * BLOCK: deliver_ipi then saw RUNNING, and its kick is lost in the
         * idle loop. Look again. x86 locked instructions (the PIR `lock or`,
         * the state CAS) are full fences: either it saw BLOCKED or this sees
         * its PIR bit. */
        if (x86_irq_wakeable(v))
            sched_wake(v);
    }
}

/*
 * Port I/O. A port nobody claims, or whose handler fails, acts as
 * an empty ISA bus: reads all ones, writes dropped (ACRN's pio_default_read
 * / write). A 4-byte IN zero-extends into RAX in every mode: 64-bit mode
 * requires it, elsewhere bits 63:32 are not visible. A
 * DM-launched VM's unclaimed port goes to its device model instead
 * (io_fwd.c); a static VM has none, so its ports stay empty.
 */
void x86_exit_pio(struct vcpu *v, struct mmio_access *acc)
{
    u64 mask = (1ULL << (acc->size * 8U)) - 1U;

    if (acc->is_write)
        acc->data = x86_guest_rax(v) & mask;
    if (pio_bus_dispatch(v->owner, acc) != 0) {
        if (x86_pio_forward(v, acc))
            return;                                     /* RAX waits for the DM */
        acc->data = mask;                               /* unclaimed: all ones */
    }
    if (!acc->is_write)
        x86_guest_set_rax(v, x86_pio_in_rax(x86_guest_rax(v), acc->size, acc->data));
}

/*
 * MMIO: a not-present stage-2 fault on a GPA this VM's vLAPIC,
 * MMIO bus or device model claims. TCG has no DecodeAssists, so the
 * instruction is read through the guest's own page tables and decoded
 * (instr_emul.c). One pending access per vCPU, finished by mmio_finish --
 * here at once, or later by vcpu_arch_io_complete once a device model
 * answers.
 */
struct mmio_pending {
    struct x86_insn insn;
    u64 gpa, ram_gpa;           /* ram_gpa: MOVS's guest-RAM operand */
    u8 size;
    bool is_write, movs, repeat;
};
static struct mmio_pending mmio_pend[NR_VMS][VCPUS_PER_VM];

#define HOST_RAM_TOP (1ULL << 32)

bool x86_mmio_claims(struct vcpu *v, u64 gpa)
{
    return vlapic_overlaps(gpa, 1) || mmio_bus_has(v->owner, gpa) || x86_io_forwards(v);
}

/* Guest RAM through this pCPU's window, one page at most.
 * ponytail: guest code and page tables are taken to be RAM below 4 GB (all
 * a static VM has); bound the read by the region's type when a device model
 * maps device memory or RAM above 4 GB into a guest. */
static bool gpa_read(void *ctx, u64 gpa, void *dst, u32 n)
{
    u64 hpa;
    const void *p;

    if (vm_arch_gpa2hpa(ctx, gpa, &hpa) != 0 || hpa + n > HOST_RAM_TOP ||
        (p = cpu_arch_map_ram((uintptr_t)hpa, n)) == NULL)
        return false;
    __builtin_memcpy(dst, p, n);
    cpu_arch_unmap_ram((void *)(uintptr_t)p, n);
    return true;
}

static enum x86_cpu_mode cpu_mode(const struct x86_guest_ctl *c)
{
    if ((c->efer & EFER_LMA) != 0U)
        return c->cs_l ? X86_MODE_64 : X86_MODE_COMPAT;
    return (c->cr0 & 1U) != 0U ? X86_MODE_PROT : X86_MODE_REAL;
}

/* The bytes at CS:RIP (64-bit mode ignores CS.base; elsewhere the linear
 * address is 32 bits); the count read. */
static u32 fetch_insn(struct vcpu *v, const struct x86_guest_ctl *c, enum x86_cpu_mode mode,
                      u8 *buf)
{
    const struct x86_paging pg = { c->cr0, c->cr3, c->cr4, c->efer };
    u64 gla = x86_guest_rip(v);

    if (mode != X86_MODE_64)
        gla = (gla + c->cs_base) & 0xFFFFFFFFULL;
    return x86_insn_fetch(&pg, gpa_read, v->owner, gla, buf, X86_INSN_MAX);
}

/* a #UD the backend intercepts (VMX). VMMCALL, AMD's hypercall,
 * which the x86 guest images use, is the hypercall there too (KVM
 * emulates it the same way, handle_ud); any other #UD is the guest's. The
 * backend gives x86_guest_skip VMMCALL's 3 bytes. */
void x86_exit_ud(struct vcpu *v)
{
    static const u8 vmmcall[3] = { 0x0F, 0x01, 0xD9 };
    struct x86_guest_ctl c;
    u8 buf[X86_INSN_MAX];

    x86_guest_ctl(v, &c);
    if (fetch_insn(v, &c, cpu_mode(&c), buf) >= 3U && __builtin_memcmp(buf, vmmcall, 3) == 0)
        x86_exit_hypercall(v);
    else
        x86_guest_inject(v, 6, false);
}

/* RAX and RSP live in the control block; the emulator wants all sixteen. */
static void gpr_in(struct vcpu *v)
{
    v->regs.gpr[X86_RAX] = x86_guest_rax(v);
    v->regs.gpr[X86_RSP] = x86_guest_rsp(v);
}

static void gpr_out(struct vcpu *v)
{
    x86_guest_set_rax(v, v->regs.gpr[X86_RAX]);
    x86_guest_set_rsp(v, v->regs.gpr[X86_RSP]);
}

/* An emulation run on a copy becomes the guest's. */
static void gpr_commit(struct vcpu *v, const u64 g[16], u64 rflags)
{
    __builtin_memcpy(v->regs.gpr, g, sizeof(v->regs.gpr));
    gpr_out(v);
    x86_guest_set_rflags(v, rflags);
}

/* MOVS's guest-RAM operand, n bytes at gpa. The second stage
 * must allow the access -- a page the Service VM write-protected
 * (HC_MEM_OP_PROTECT) is not written for the guest; real hardware would
 * raise an NPF / EPT violation, here the vCPU is parked like every other
 * failure. And it is the VM's own RAM only -- a post-launched VM's lies in
 * the Service VM's partition, the pages the DM gave it -- never a device
 * window or hypervisor page its second stage also maps (arm64's
 * guest_insn_fetch, same bound). */
static bool ram_hpa(struct vcpu *v, u64 gpa, u32 n, bool write, u64 *hpa)
{
    const struct vm_config *cfg = v->owner->config;

    if (cfg->load_order == VM_LOAD_POST_LAUNCHED)
        cfg = &vm_configs[0];
    return x86_gpa2hpa(v->owner, gpa, write, hpa) == 0 && *hpa >= cfg->ram_pa &&
           cfg->mem_size >= n && *hpa - cfg->ram_pa <= cfg->mem_size - n;
}

static bool ram_copy(struct vcpu *v, u64 gpa, u64 *val, u32 n, bool to_guest)
{
    u64 hpa;
    u8 *p;

    if (!ram_hpa(v, gpa, n, to_guest, &hpa) || (p = cpu_arch_map_ram((uintptr_t)hpa, n)) == NULL)
        return false;
    if (to_guest) {
        __builtin_memcpy(p, val, n);                    /* little-endian */
    } else {
        *val = 0U;
        __builtin_memcpy(val, p, n);
    }
    cpu_arch_unmap_ram(p, n);
    return true;
}

/* MOVS's RAM operand at gla: through the guest's page tables with the
 * access's own permission (the CPU has not checked the destination yet,
 * it faulted on the source), then the second stage and the RAM bound.
 * ponytail: an operand across a 4 KB page is refused (the vCPU is
 * parked); split the copy when a guest moves unaligned elements. */
static bool movs_ram(struct vcpu *v, const struct x86_guest_ctl *c, u64 gla, u32 n,
                     bool write, u64 *gpa)
{
    const struct x86_paging pg = { c->cr0, c->cr3, c->cr4, c->efer };
    u64 hpa;

    return (gla & 0xFFFU) + n <= 0x1000U &&
           x86_gla2gpa(&pg, gpa_read, v->owner, gla, write, x86_guest_cpl(v) == 3U, gpa) &&
           ram_hpa(v, *gpa, n, write, &hpa);
}

/* The vLAPIC's or the MMIO bus's access, at once: 0, or -1. */
static int mmio_local(struct vcpu *v, struct mmio_access *acc)
{
    if (vlapic_overlaps(acc->addr, 1)) {
        x86_apic_access(v, acc);
        return 0;
    }
    return mmio_bus_dispatch(v->owner, acc);
}

/* ponytail: every failure stops the vCPU where ACRN injects #PF / #UD, and
 * RIP + length does not wrap in 16 / 32-bit code; do them when the guest
 * Linux meets one ("SVM MMIO: ..." lines). */
static void mmio_park(struct vcpu *v, const char *why)
{
    printk("[hv] %s MMIO: VM%u gpa=0x%lx rip=0x%lx vcpu=%u: %s, vCPU parked\n", x86_virt_name,
           (unsigned)v->owner->id, mmio_pend[v->owner->id][v->vcpu_idx].gpa, x86_guest_rip(v),
           (unsigned)v->vcpu_idx, why);
    (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
}

/* A load's value into its register (MOVS: into guest RAM), then past the
 * instruction -- unless a REP string instruction has more to do, which
 * then runs (and faults) again. Nothing changes if it fails. */
static int mmio_finish(struct vcpu *v, u64 value)
{
    struct mmio_pending *p = &mmio_pend[v->owner->id][v->vcpu_idx];

    if (!p->is_write) {
        u64 g[16], rflags = x86_guest_rflags(v);

        gpr_in(v);
        __builtin_memcpy(g, v->regs.gpr, sizeof(g));
        if (x86_insn_emulate(&p->insn, g, &rflags, &value, &p->repeat) != 0 ||
            (p->movs && !ram_copy(v, p->ram_gpa, &value, p->size, true)))
            return -1;
        gpr_commit(v, g, rflags);
    }
    if (!p->repeat)
        x86_guest_set_rip(v, x86_guest_rip(v) + p->insn.len);
    return 0;
}

/* A device model's answer (HC_IO_REQ_DONE, on the Service VM's pCPU): the
 * arm64 shape. Nothing can fail here -- the decode was checked and the
 * load tried at the exit; were MOVS's RAM page gone since, the RIP stays
 * and the guest runs the instruction again.
 * A port wait or an MMIO one. */
void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    u32 size;

    if (!v->io_wait.active)
        return;
    if ((size = x86_pio_take(v)) != 0U) {
        if (!v->io_wait.is_write)
            x86_guest_set_rax(v, x86_pio_in_rax(x86_guest_rax(v), size, value));
    } else {
        (void)mmio_finish(v, value);
    }
    v->io_wait.active = false;
}

/*
 * emulate between the operand's read and its write. A load
 * (MOV, CMP, TEST, BT ...) reads the device, then runs; a store runs, then
 * writes; a read-modify-write (OR / AND to memory, XCHG) does both, the
 * write only after the read. MOVS reads or writes guest RAM on the other
 * side: the fault says which.
 */
void x86_exit_mmio(struct vcpu *v, u64 gpa, bool fault_write)
{
    struct mmio_pending *p = &mmio_pend[v->owner->id][v->vcpu_idx];
    struct x86_guest_ctl c;

    x86_guest_ctl(v, &c);
    p->gpa = gpa;

    enum x86_cpu_mode mode = cpu_mode(&c);
    u8 buf[X86_INSN_MAX];
    u32 n = fetch_insn(v, &c, mode, buf);
    struct mmio_access acc = { .addr = gpa };
    u64 g[16], rflags = x86_guest_rflags(v), ram_gla = 0U, val;
    bool reads, local;

    if (n == 0U) {
        mmio_park(v, "instruction not readable");
        return;
    }
    int size = x86_insn_decode(&p->insn, buf, n, mode, c.cs_d);

    if (size < 0) {
        mmio_park(v, "instruction not emulated");
        return;
    }
    gpr_in(v);
    __builtin_memcpy(g, v->regs.gpr, sizeof(g));
    p->movs = x86_insn_movs_ram(&p->insn, g, fault_write, &ram_gla);
    reads = p->movs ? !fault_write : x86_insn_reads(&p->insn);
    p->is_write = p->movs ? fault_write : x86_insn_writes(&p->insn);
    p->size = (u8)size;
    p->repeat = false;
    /* Another vCPU may have rewritten the code since the fault. A
     * read-modify-write may fault on either half. */
    if (p->is_write != fault_write && !(reads && p->is_write)) {
        mmio_park(v, "instruction does not match the fault");
        return;
    }
    if (p->movs && !movs_ram(v, &c, ram_gla, p->size, !fault_write, &p->ram_gpa)) {
        mmio_park(v, "MOVS operand not guest RAM");
        return;
    }
    acc.size = p->size;
    local = vlapic_overlaps(gpa, 1) || mmio_bus_has(v->owner, gpa);
    /* ponytail: a device model answers one access per round trip, so a
     * read-modify-write to its device is refused; chain the write onto the
     * read's completion when a DM-emulated device sees one. */
    if (!local && reads && p->is_write) {
        mmio_park(v, "read-modify-write not forwarded");
        return;
    }
    if (local && reads) {
        if (mmio_local(v, &acc) != 0) {
            mmio_park(v, "device failed");
            return;
        }
    } else if (p->movs && p->is_write && !ram_copy(v, p->ram_gpa, &acc.data, p->size, false)) {
        mmio_park(v, "MOVS operand not guest RAM");
        return;
    }
    /* A store is emulated on a copy: the registers (STOS, MOVS: RDI, RCX)
     * change only once the device has taken it. A load for the device
     * model is tried on the copy, so its completion cannot fail. */
    val = acc.data;
    if ((p->is_write || !local) &&
        x86_insn_emulate(&p->insn, g, &rflags, &val, &p->repeat) != 0) {
        mmio_park(v, "instruction not emulated");
        return;
    }
    if (!local) {
        /* the device model's. A store's register effects land
         * before the vCPU can block -- a failed forward parks it anyway;
         * the RIP move and a load's result come with the answer
         * (vcpu_arch_io_complete). */
        if (p->is_write) {
            acc.data = val;
            gpr_commit(v, g, rflags);
        }
        acc.is_write = p->is_write;
        if (!x86_mmio_forward(v, &acc))
            mmio_park(v, "not forwarded");
        return;
    }
    if (p->is_write) {
        acc.data = val;
        acc.is_write = true;
        if (mmio_local(v, &acc) != 0) {
            mmio_park(v, "device failed");
            return;
        }
        gpr_commit(v, g, rflags);
    }
    if (mmio_finish(v, acc.data) != 0)
        mmio_park(v, "load not emulated");
}

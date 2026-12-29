/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VENDOR_H
#define X86_VENDOR_H

/*
 * The x86 vendor seam (ADR-0032). One backend is linked, chosen at
 * build time (X86=svm or X86=vmx): no run-time ops table. The
 * backend owns its control block (VMCB / VMCS), the second-stage tables
 * (NPT / EPT), the tags (ASID / VPID), the entry (VMRUN / VMLAUNCH) and the
 * exit decoding. Everything an exit means for the guest -- CPUID, MSRs,
 * hypercalls, HLT, port and MMIO emulation, the vLAPIC and vIOAPIC, IPIs,
 * SIPI, the reset and sleep ports -- lives in arch/x86/common and reaches
 * guest state only through the accessors below.
 *
 * The accessors are also called for a vCPU that is not running on this
 * pCPU, from another pCPU: vcpu_arch_io_complete (the Service VM's pCPU),
 * a SIPI (the sender's), an IPI or timer wake (x86_guest_rflags). SVM's
 * VMCB is plain memory; vmx/ keeps these fields in memory (vmx_regs.h:
 * read at every exit, written to the VMCS before entry, as ACRN's
 * run_context), so RFLAGS is there at put / block too.
 *
 * The seam table (each symbol's AMD and Intel side) is in
 * docs/reference/x86/architecture-x86.md.
 */
#include <types.h>
#include <mmio.h>
#include <vm.h>

struct x86_vlapic;

/* ---- provided by the backend (svm/svm.c) ---------------------------- */

/* "SVM" / "VMX": log lines name the backend (the gates match them). */
extern const char x86_virt_name[];
/* VMX posted interrupts: notify a running vCPU instead of kicking it. */
extern bool x86_pi;

u64  x86_guest_rip(struct vcpu *v);
/* A new RIP past an emulated instruction: an STI / MOV SS shadow ends. */
void x86_guest_set_rip(struct vcpu *v, u64 rip);
/* Past the instruction that exited; `len` when the CPU does not say. */
void x86_guest_skip(struct vcpu *v, u32 len);
/* RAX and RSP: kept by the hardware's control block, not in v->regs. */
u64  x86_guest_rax(struct vcpu *v);
void x86_guest_set_rax(struct vcpu *v, u64 val);
u64  x86_guest_rsp(struct vcpu *v);
void x86_guest_set_rsp(struct vcpu *v, u64 val);
/* 0 for a vCPU never reset (no control block yet). */
u64  x86_guest_rflags(const struct vcpu *v);
/* an emulated instruction's status flags. */
void x86_guest_set_rflags(struct vcpu *v, u64 val);
/* gpa through the VM's second stage (NPT / EPT), for a write
 * only if the leaf is writable -- an access the hypervisor makes for the
 * guest (MOVS's RAM side) gets no more than the guest's own. 0, or -1. */
int  x86_gpa2hpa(struct vm *m, u64 gpa, bool write, u64 *hpa);
u32  x86_guest_cpl(struct vcpu *v);

/* What instruction fetch and decode need. `efer` is the guest's view. */
struct x86_guest_ctl {
    u64 cr0, cr3, cr4, efer, cs_base;
    bool cs_l, cs_d;
};
void x86_guest_ctl(struct vcpu *v, struct x86_guest_ctl *c);
/* A checked EFER value (x86_exit_msr): the backend keeps LMA, which is the
 * CPU's, and any bit its entry needs. */
void x86_guest_set_efer(struct vcpu *v, u64 efer);
u64  x86_guest_pat(struct vcpu *v);
void x86_guest_set_pat(struct vcpu *v, u64 pat);
/* A hardware exception at the next entry. */
void x86_guest_inject(struct vcpu *v, u32 vector, bool errcode);
/* After vcpu_arch_reset: real mode, CS = vector << 8, IP 0 (a SIPI). */
void x86_guest_sipi(struct vcpu *v, u32 vector);

/* ---- provided by arch/x86/common, called by the backend ------------- */

/* vmexit.c: the exits, decoded. Each leaves RIP where the guest goes on. */
void x86_exit_cpuid(struct vcpu *v);
void x86_exit_msr(struct vcpu *v, bool wr);
void x86_exit_hypercall(struct vcpu *v);                /* VMMCALL / VMCALL */
void x86_exit_ud(struct vcpu *v);                       /* an intercepted #UD (VMX) */
void x86_exit_hlt(struct vcpu *v);
/* A port access, RIP already past it; string and REP forms are refused by
 * the backend before this. */
void x86_exit_pio(struct vcpu *v, struct mmio_access *acc);
/* Is a not-present stage-2 fault at gpa an emulated access? */
bool x86_mmio_claims(struct vcpu *v, u64 gpa);
void x86_exit_mmio(struct vcpu *v, u64 gpa, bool fault_write);

/* vintr.c */
struct x86_vlapic *x86_vlapic(const struct vcpu *v);
/* Can v take an interrupt now (its vLAPIC has one, guest IF = 1)? */
bool x86_irq_wakeable(struct vcpu *v);
/* The vendor-neutral part of vcpu_arch_reset / _destroy, called last. */
void x86_vcpu_reset(struct vcpu *v, const struct vm_config *cfg);
void x86_vcpu_destroy(struct vcpu *v);
/* Before an entry, on v's own pCPU: an INIT for it parks it OFF (true:
 * do not enter), then starts it if a SIPI was latched. */
bool x86_init_take(struct vcpu *v);
/* Before an entry, on v's own pCPU: vlapic_nmi_act on v's pending NMI
 * and the backend's NMI blocking, interrupt shadow and injection slot;
 * INJECT takes it (the caller injects X86_NMI_VECTOR). */
#define X86_NMI_VECTOR 2U
u32  x86_nmi_flush(struct vcpu *v, bool blocked, bool shadow, bool busy);

/* The backend's IOMMU (AMD-Vi / VT-d): enable it with every requester
 * blocked, once, on the boot pCPU after pci_scan; no IOMMU leaves
 * iommu_arch_present() false. */
void x86_iommu_init(void);
/* ioapic.c: what pin `pin` of the I/O APIC holds for the redirection entry
 * `rte` (compatibility format). AMD-Vi: `rte` (the I/O APIC's requests are
 * not remapped). VT-d with interrupt remapping: the pin's IRTE is written
 * from `rte` and the remappable-format entry returned. Boot pCPU, VM
 * creation or a guest's EOI (x86_ioapic_unmask_to), not in an interrupt
 * handler (it may wait for the IOMMU). */
u64 x86_iommu_rte(u32 pin, u64 rte);
/* ADR-0044: remap MSI vector `idx` of passed-through function
 * `bdf`, binding slot k, to host `vector` on the pCPU with LAPIC ID
 * `apic_id` (fixed, physical), and give the message the device must send
 * (*addr, *data; the same for every call with this bdf and idx). Again
 * for a bound slot: only the entry changes. -1 (nothing written) if the
 * IOMMU remaps no MSI of `bdf` (not attached). AMD-Vi: entry `idx` of
 * the function's own table; VT-d: global IRTE 24 + k, checked against
 * `bdf`. clear empties the entry. Both invalidate before they
 * return: under ptdev_lock, never in an interrupt handler. */
int  x86_iommu_msi(u16 bdf, u32 idx, u32 k, u32 apic_id, u32 vector, u64 *addr, u32 *data);
void x86_iommu_msi_clear(u16 bdf, u32 idx, u32 k);
/* vm_x86.c: give the VM the devices of its passthrough table (iommu_assign);
 * vm_arch_create calls it last, once the VM exists, and destroys the VM if
 * it fails. */
int x86_vm_pt_assign(struct vm *m);
/* vm_x86.c: hand the VFs lent to the VM back (pci_vf_lend); vm_arch_destroy
 * calls it once the second stage is gone. */
void x86_vm_pt_release(struct vm *m);
/* vm_x86.c: check the VM's PCI passthrough table and lay out a static
 * Linux VM's boot; vm_arch_create calls it after its config checks, before
 * building the stage-2 tables. */
int x86_vm_boot_prepare(struct vm *m);

/* FXSAVE image: x87 / SSE state across the vCPU's runs. */
static inline void x86_fx_save(struct vcpu *v) { __asm__ volatile("fxsaveq %0" : "=m"(v->arch.fx)); }
static inline void x86_fx_load(struct vcpu *v) { __asm__ volatile("fxrstorq %0" :: "m"(v->arch.fx)); }

/* DR0-DR3 and DR6 across the vCPU's runs, beside the FXSAVE image. Neither
 * the VMCS nor the VMCB holds DR0-DR3, and the VMCS has no DR6 (on SVM,
 * VMRUN reloads the VMCB's DR6 over the one loaded here anyway); DR7 is in
 * both. vCPUs of other VMs share the pCPU, unlike ACRN's partitioned ones,
 * so each needs its own. The hypervisor never uses the DRs, and an exit
 * leaves DR7 = 0x400, so a guest's breakpoints never fire in it. */
#define X86_DR6        4U               /* v->arch.dr[]'s DR6 */
#define X86_DR6_RESET  0xFFFF0FF0ULL
static inline void x86_dr_save(struct vcpu *v)
{
    u64 *d = v->arch.dr;

    __asm__ volatile("mov %%db0, %0\n\tmov %%db1, %1\n\tmov %%db2, %2\n\t"
                     "mov %%db3, %3\n\tmov %%db6, %4"
                     : "=r"(d[0]), "=r"(d[1]), "=r"(d[2]), "=r"(d[3]), "=r"(d[X86_DR6]));
}
static inline void x86_dr_load(const struct vcpu *v)
{
    const u64 *d = v->arch.dr;

    __asm__ volatile("mov %0, %%db0\n\tmov %1, %%db1\n\tmov %2, %%db2\n\t"
                     "mov %3, %%db3\n\tmov %4, %%db6"
                     :: "r"(d[0]), "r"(d[1]), "r"(d[2]), "r"(d[3]), "r"(d[X86_DR6]));
}

#endif

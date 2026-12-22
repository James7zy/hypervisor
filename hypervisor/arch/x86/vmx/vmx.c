/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Intel VMX backend, ported from ACRN arch/x86/vmx.c (VMXON),
 * guest/vmcs.c (init_vmcs), guest/vmexit.c (dispatch), guest/vmx_asm.S
 * (vmx_run.S) and guest/vcpu.c (run_context: vmx_regs.c). The twin of
 * svm/svm.c: per-pCPU enable, the EPT, the VMCS, the vcpu_arch_* run hooks
 * and exit decoding; what an exit means for the guest is arch/x86/common's.
 * Every exit returns to sched_loop; a vCPU still RUNNING is
 * re-entered by its fast path.
 *
 * A VMCS is only reachable on the pCPU where it is current, so the guest
 * state common/vendor.h exposes lives in struct vmx_regs (vmx_regs.h):
 * read after every exit, dirty fields written before every entry. The VMCS
 * itself is built on the vCPU's pinned pCPU by vcpu_arch_load, which runs
 * after every vcpu_arch_reset (the scheduler's launched = false fork).
 *
 * Interrupts go in through VM-entry interruption info (vmx_irq.c, the
 * VMX interrupt spec). Teardown, reset and the VPIDs: the VMX
 * lifecycle spec. MOV to CR0 / CR4 on a host-owned bit: vmx_mov_cr. Not
 * here yet: VT-d -- see the VMX spec.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include <vcpu_state.h>
#include <hypercall.h>
#include <vm_mem.h>
#include <pgpool.h>
#include <spinlock.h>
#include <mmio.h>
#include <io_req.h>
#include <trace.h>
#include <board.h>
#include "../common/x86.h"
#include "../common/vlapic.h"
#include "../common/vioapic.h"
#include "../common/vendor.h"
#include "../common/vintr.h"
#include "ept.h"
#include "vmcs.h"
#include "vmx_regs.h"
#include "vmx_irq.h"

#define MSR_FEATURE_CONTROL 0x03AU
#define MSR_SYSENTER_CS     0x174U
#define MSR_PAT             0x277U
#define MSR_VMX_BASIC       0x480U
#define MSR_VMX_PIN         0x481U          /* + 0xC: the TRUE_ form, VMX_BASIC bit 55 */
#define MSR_VMX_PROC        0x482U
#define MSR_VMX_EXIT        0x483U
#define MSR_VMX_ENTRY       0x484U
#define MSR_VMX_MISC        0x485U
#define MSR_VMX_CR0_FIXED0  0x486U
#define MSR_VMX_CR0_FIXED1  0x487U
#define MSR_VMX_CR4_FIXED0  0x488U
#define MSR_VMX_CR4_FIXED1  0x489U
#define MSR_VMX_PROC2       0x48BU
#define MSR_VMX_EPT_VPID    0x48CU
#define MSR_EFER            0xC0000080U
#define MSR_FS_BASE         0xC0000100U
#define MSR_GS_BASE         0xC0000101U

#define FC_LOCK             (1ULL << 0)
#define FC_VMX_OUTSIDE_SMX  (1ULL << 2)
#define CR0_PE              (1ULL << 0)
#define CR0_PG              (1ULL << 31)
#define CR4_OSFXSR          (1ULL << 9)
#define CR4_OSXMMEXCPT      (1ULL << 10)
#define CR4_VMXE            (1ULL << 13)
#define DR7_GD              (1ULL << 13)

#define PIN_EXT_INTR        (1U << 0)
#define PIN_NMI             (1U << 3)
#define PIN_VIRT_NMI        (1U << 5)
/* guest interruptibility state */
#define INTR_STATE_STI      (1U << 0)
#define INTR_STATE_MOV_SS   (1U << 1)
#define INTR_STATE_NMI      (1U << 3)               /* blocking by (virtual) NMI */
#define PROC_INTR_WINDOW    (1U << 2)
#define PROC_HLT            (1U << 7)
#define PROC_MWAIT          (1U << 10)
#define PROC_CR8_LOAD       (1U << 19)
#define PROC_CR8_STORE      (1U << 20)
#define PROC_TPR_SHADOW     (1U << 21)
#define PROC_NMI_WINDOW     (1U << 22)
#define PROC_UNCOND_IO      (1U << 24)
#define PROC_MSR_BITMAP     (1U << 28)
#define PROC_MONITOR        (1U << 29)
#define PROC_SECONDARY      (1U << 31)
#define PROC2_APIC_ACCESS   (1U << 0)
#define PROC2_EPT           (1U << 1)
#define PROC2_RDTSCP        (1U << 3)
#define PROC2_X2APIC        (1U << 4)
#define PROC2_VPID          (1U << 5)
#define PROC2_UNRESTRICTED  (1U << 7)
#define PROC2_APIC_REG      (1U << 8)
#define PROC2_VID           (1U << 9)
#define PROC2_INVPCID       (1U << 12)
#define PROC2_SHADOW_VMCS   (1U << 14)
#define PIN_PREEMPT_TIMER   (1U << 6)
#define EXIT_SAVE_DEBUG     (1U << 2)               /* DR7, IA32_DEBUGCTL to the VMCS */
#define EXIT_HOST_64        (1U << 9)
#define EXIT_SAVE_PAT       (1U << 18)
#define EXIT_LOAD_PAT       (1U << 19)
#define EXIT_SAVE_EFER      (1U << 20)
#define EXIT_LOAD_EFER      (1U << 21)
#define ENTRY_LOAD_DEBUG    (1U << 2)               /* and from it */
#define ENTRY_IA32E         (1U << 9)
#define ENTRY_LOAD_PAT      (1U << 14)
#define ENTRY_LOAD_EFER     (1U << 15)
#define EPT_CAP_WALK4       (1ULL << 6)
#define EPT_CAP_WB          (1ULL << 14)
#define EPT_CAP_2M          (1ULL << 16)
#define EPT_CAP_INVEPT      (1ULL << 20)
#define EPT_CAP_INVEPT_CTX  (1ULL << 25)

/* #DB and #AC: a guest can make their delivery loop forever inside the CPU
 * with no exit (CVE-2015-8104, CVE-2015-5307); intercept and inject them
 * ourselves, as svm.c and KVM do. */
#define EXC_BITMAP ((1U << 1) | (1U << 17) | (1U << 6))     /* and #UD, x86_exit_ud */
#define RFLAGS_IF  (1ULL << 9)
/* Shared with svm.c's reset state: 32-bit flat protected mode. */
#define AR_CODE32  0xC09BU
#define AR_DATA32  0xC093U
#define AR_UNUSABLE (1U << 16)

#define PG 4096U
typedef u8 page_t[PG] __attribute__((aligned(PG)));

int vmx_run(struct arch_regs *regs, u32 launched);
extern char vmx_exit[];

/* The MSRs VMX entry / exit do not switch but the guest may use directly
 * (SYSCALL and SWAPGS state; TSC_AUX, which RDTSCP and RDPID read
 * and Linux writes unguarded; the host uses none of them): the CPU stores
 * the guest's values at exit and loads them at entry, from the same list. */
static const u32 swap_msr[] = { 0xC0000081U, 0xC0000082U, 0xC0000083U, 0xC0000084U,
                                0xC0000102U, 0xC0000103U };
#define N_SWAP (sizeof(swap_msr) / sizeof(swap_msr[0]))
struct vmx_msr { u32 index, rsvd; u64 val; };

struct vmx_vcpu {
    struct vmx_regs r;
    u64 cr0_shadow, cr4_shadow;         /* the guest's view of the host-owned bits */
    u64 cr2;                            /* VMX does not switch CR2 */
    u32 exit_len;                       /* this exit's instruction length */
    u32 sipi;                           /* SIPI_START | vector: start in real mode */
    u32 proc, thr;                      /* this VMCS's primary controls, TPR threshold */
    u64 eoi[4];                         /* vid: this VMCS's EOI-exit bitmaps */
    bool launched;                      /* VMRESUME, not VMLAUNCH */
    bool ept_stale;                     /* INVEPT before the next entry */
    struct vmx_msr msr[N_SWAP] __attribute__((aligned(16)));
};
#define SIPI_START 0x100U

/* One VMCS per vCPU and pCPU: a VMCS is only ever VMPTRLDed on the pCPU
 * it belongs to, so one left active there by a destroyed incarnation never
 * needs a VMCLEAR from elsewhere when the VM comes back pinned to other
 * pCPUs (vCPU affinity); vcpu_arch_load VMCLEARs it, on its own pCPU,
 * whenever the vCPU is pinned there again.
 * shortcut: NR_VMS * VCPUS_PER_VM * NR_CPUS pages (48 for 3 VMs of 4
 * vCPU slots on qemu_pc's 4 pCPUs); once that is too much (a many-core
 * board) or vCPUs migrate, track the pCPU holding each vCPU's VMCS and
 * VMCLEAR it there by IPI (KVM loaded_vmcs_clear, Xen vmx_clear_vmcs). */
static page_t vmcs_page[NR_VMS][VCPUS_PER_VM][NR_CPUS];
static struct vmx_vcpu vmxv[NR_VMS][VCPUS_PER_VM];
static page_t vmxon_page[NR_CPUS];
/* TPR shadow: each vCPU's virtual-APIC page; only VTPR (0x80) is used,
 * unless APIC-register virtualization (apicv) mirrors the vLAPIC into it. */
static page_t vapic_page[NR_VMS][VCPUS_PER_VM];
static bool tpr_shadow, apicv, vid;
/* Virtual NMIs with NMI-window exiting, which NMI IPIs need: with NMI
 * exiting alone the guest's IRET does not end blocking by NMI (SDM 25.3).
 * shortcut: without them NMI IPIs are dropped; track NMI blocking in
 * software (KVM's soft vNMI) if such a CPU must run guests that use them. */
static bool vnmi;
bool x86_pi;                            /* posted interrupts (vmx_pi_ctls) */
/* apicv: every VM's EPT maps VLAPIC_GPA here. Never read or written: the
 * accesses it catches go to the vCPU's virtual-APIC page or exit. */
static page_t apic_access_page;
static u8 *cur_vmcs[NR_CPUS];           /* VMPTRLD only on a change */
static u8 msr_bitmap[PG] __attribute__((aligned(PG)));
/* shortcut: one zeroed TSS behind HOST TR selector 0x18, which has no GDT
 * entry: a VM exit loads TR from the VMCS without reading the GDT, and the
 * host never runs LTR, a task switch, an IST or a ring change. Give each
 * pCPU a real TSS and GDT slot once the host takes an IST (#DF, NMI). */
static u8 host_tss[104] __attribute__((aligned(16)));
#define HOST_TR_SEL 0x18U

const char x86_virt_name[] = "VMX";
static u32 vmx_rev, pin_ctl, proc_ctl, proc2_ctl, exit_ctl, entry_ctl;
static u64 cr0_fixed0, cr0_fixed1, cr4_fixed0, cr4_fixed1, cr0_mask, cr4_mask;
static struct vmx_cr_caps cr_caps;      /* the four fixed MSRs, for vmx_mov_cr */
static u64 invept_type;
static u32 invvpid_type;                /* 0: no VPIDs (vmx_invvpid_type) */
/* EPT pages for every VM, roots included; npt_lock's rules (svm.c). */
static u64 ept_mem[PG_POOL_PAGES * 512] __attribute__((aligned(PG)));
static struct pg_pool ept_pool;
static bool ept_pool_ready;
static struct spinlock ept_lock;

static inline u64 pa(const void *p) { return (u64)(uintptr_t)p; }
static struct vmx_vcpu *vx(const struct vcpu *v) { return &vmxv[v->owner->id][v->vcpu_idx]; }
static u32 *vtpr(const struct vcpu *v) { return (u32 *)&vapic_page[v->owner->id][v->vcpu_idx][0x80]; }

/* VMXON / VMCLEAR / VMPTRLD on a physical address; true on VMfail. */
#define VMX_PA_OP(insn, p) ({ u64 a_ = (p); u8 f_; \
    __asm__ volatile(insn " %1; setna %0" : "=qm"(f_) : "m"(a_) : "cc", "memory"); f_ != 0U; })

/* A control the guest needs (`need`) or would like (`want`), with the
 * bits the CPU forces on; halts without a needed one. */
static u32 ctl(u32 msr, u32 want, u32 need)
{
    u64 cap = x86_rdmsr(msr);
    u32 v = (want | need | (u32)cap) & (u32)(cap >> 32);

    if ((v & need) != need) {
        printk("x86: VMX control MSR 0x%x lacks 0x%x\n", (unsigned)msr, (unsigned)(need & ~v));
        cpu_arch_halt();
    }
    return v;
}

/* Let the guest read and write `msr` directly (bitmap: read low, read
 * high, write low, write high, 1 KB each). */
static void msr_pass(u32 msr)
{
    u32 base = msr >= 0xC0000000U ? 0x400U : 0U, bit = msr & 0x1FFFU;

    msr_bitmap[base + bit / 8U] &= (u8)~(1U << (bit % 8U));
    msr_bitmap[base + 0x800U + bit / 8U] &= (u8)~(1U << (bit % 8U));
}

/* The capabilities nested KVM (or the CPU) gives: logged at boot (the
 * VMX spec records this host's answer), then the ones the backend
 * cannot run without are checked. */
static void caps_init(void)
{
    u64 basic = x86_rdmsr(MSR_VMX_BASIC), ept = x86_rdmsr(MSR_VMX_EPT_VPID);
    u32 t = (basic >> 55) & 1U ? 0xCU : 0U;     /* the TRUE_ control MSRs */
    u64 pin = x86_rdmsr(MSR_VMX_PIN + t), proc = x86_rdmsr(MSR_VMX_PROC + t);
    u64 proc2 = x86_rdmsr(MSR_VMX_PROC2), ex = x86_rdmsr(MSR_VMX_EXIT + t);
    u64 en = x86_rdmsr(MSR_VMX_ENTRY + t);
    u32 a, b, c, d, ack, posted;

    x86_cpuid(1, 0, &a, &b, &c, &d);
    printk("x86: VMX caps: basic 0x%lx pin 0x%lx proc 0x%lx proc2 0x%lx exit 0x%lx entry 0x%lx\n",
           basic, pin, proc, proc2, ex, en);
    printk("x86: VMX caps: ept/vpid 0x%lx misc 0x%lx cr0 0x%lx/0x%lx cr4 0x%lx/0x%lx\n", ept,
           x86_rdmsr(MSR_VMX_MISC), x86_rdmsr(MSR_VMX_CR0_FIXED0), x86_rdmsr(MSR_VMX_CR0_FIXED1),
           x86_rdmsr(MSR_VMX_CR4_FIXED0), x86_rdmsr(MSR_VMX_CR4_FIXED1));
#define CAP(m, bit) ((unsigned)(((m) >> 32 >> (bit)) & 1U))
    printk("x86: VMX caps: EPT %u (4-level %u, WB %u, 2M %u, INVEPT %u), VPID %u, "
           "unrestricted guest %u, secondary %u, TPR shadow %u\n",
           CAP(proc2, 1), (unsigned)((ept >> 6) & 1U), (unsigned)((ept >> 14) & 1U),
           (unsigned)((ept >> 16) & 1U), (unsigned)((ept >> 20) & 1U), CAP(proc2, 5),
           CAP(proc2, 7), CAP(proc, 31), CAP(proc, 21));
    printk("x86: VMX caps: APIC-access %u, x2APIC-virt %u, APIC-register-virt %u, "
           "virtual-interrupt delivery %u, posted interrupts %u, preemption timer %u, "
           "VMCS shadowing %u, TSC-deadline %u\n",
           CAP(proc2, 0), CAP(proc2, 4), CAP(proc2, 8), CAP(proc2, 9), CAP(pin, 7), CAP(pin, 6),
           CAP(proc2, 14), (unsigned)((c >> 24) & 1U));
#undef CAP
    if ((ept & (EPT_CAP_WALK4 | EPT_CAP_WB | EPT_CAP_2M | EPT_CAP_INVEPT)) !=
        (EPT_CAP_WALK4 | EPT_CAP_WB | EPT_CAP_2M | EPT_CAP_INVEPT)) {
        printk("x86: VMX: EPT without 4-level walks, WB, 2 MB pages or INVEPT\n");
        cpu_arch_halt();
    }
    invept_type = (ept & EPT_CAP_INVEPT_CTX) != 0U ? 1U : 2U;   /* single context, else all */
    invvpid_type = vmx_invvpid_type(ept);
    vmx_rev = (u32)basic & 0x7FFFFFFFU;
    /* CR8 is the virtual-APIC page's VTPR with TPR shadow (nested KVM has
     * it); without, CR8 loads and stores exit, else they would reach the
     * host's TPR. Every port exits (and is emulated); CR3 and INVLPG do
     * not (the TRUE_ MSRs let them be clear). */
    tpr_shadow = ((proc >> 32) & PROC_TPR_SHADOW) != 0U;
    proc_ctl = ctl(MSR_VMX_PROC + t, 0, PROC_HLT | PROC_MWAIT | PROC_UNCOND_IO | PROC_MSR_BITMAP |
                   PROC_MONITOR | PROC_SECONDARY |
                   (tpr_shadow ? PROC_TPR_SHADOW : PROC_CR8_LOAD | PROC_CR8_STORE));
    /* RDTSCP and INVPCID: CPUID passes them through, and SVM runs them
     * natively. VPIDs only with an INVVPID to flush them by. */
    /* APIC-register virtualization: xAPIC reads from the virtual-APIC page,
     * writes as APIC-write exits; with TPR shadow only (its page). */
    apicv = tpr_shadow && ((proc2 >> 32) & (PROC2_APIC_ACCESS | PROC2_APIC_REG)) ==
                          (PROC2_APIC_ACCESS | PROC2_APIC_REG);
    /* Virtual-interrupt delivery on top: external-interrupt exiting, which
     * it needs, is always on. */
    vid = apicv && ((proc2 >> 32) & PROC2_VID) != 0U;
    proc2_ctl = ctl(MSR_VMX_PROC2, PROC2_RDTSCP | PROC2_INVPCID | (invvpid_type != 0U ? PROC2_VPID : 0U) |
                    (apicv ? PROC2_APIC_ACCESS | PROC2_APIC_REG : 0U) | (vid ? PROC2_VID : 0U),
                    PROC2_EPT | PROC2_UNRESTRICTED);
    if ((proc2_ctl & PROC2_VPID) == 0U)
        invvpid_type = 0;
    /* Posted interrupts on top of VID: a running vCPU takes a post without
     * an exit; ack on exit hands the host's own vectors to x86_irq. */
    posted = vmx_pi_ctls(vid, pin, ex, &ack);
    x86_pi = posted != 0U;
    vnmi = ((pin >> 32) & PIN_VIRT_NMI) != 0U && ((proc >> 32) & PROC_NMI_WINDOW) != 0U;
    pin_ctl = ctl(MSR_VMX_PIN + t, 0,
                  PIN_EXT_INTR | PIN_NMI | posted | (vnmi ? PIN_VIRT_NMI : 0U));
    /* the debug controls: else VMCS_GUEST_DR7 and _DEBUGCTL are ignored and
     * the 0x400 each exit leaves in DR7 sticks into the guest */
    exit_ctl = ctl(MSR_VMX_EXIT + t, 0, EXIT_SAVE_DEBUG | EXIT_HOST_64 | EXIT_SAVE_PAT |
                   EXIT_LOAD_PAT | EXIT_SAVE_EFER | EXIT_LOAD_EFER | ack);
    entry_ctl = ctl(MSR_VMX_ENTRY + t, 0, ENTRY_LOAD_DEBUG | ENTRY_LOAD_PAT | ENTRY_LOAD_EFER) &
                ~ENTRY_IA32E;
    cr0_fixed0 = x86_rdmsr(MSR_VMX_CR0_FIXED0);
    cr0_fixed1 = x86_rdmsr(MSR_VMX_CR0_FIXED1);
    cr4_fixed0 = x86_rdmsr(MSR_VMX_CR4_FIXED0);
    cr4_fixed1 = x86_rdmsr(MSR_VMX_CR4_FIXED1);
    cr_caps = (struct vmx_cr_caps){ cr0_fixed0, cr0_fixed1, cr4_fixed0, cr4_fixed1 };
    /* Host-owned: the bits VMX fixes (CR0.NE, CR4.VMXE), the guest sees
     * its own value through the shadow. Unrestricted guest frees PE / PG. */
    cr0_mask = (cr0_fixed0 & ~(CR0_PE | CR0_PG)) | ~cr0_fixed1;
    cr4_mask = cr4_fixed0 | ~cr4_fixed1;

    for (u32 i = 0; i < PG; i++)
        msr_bitmap[i] = 0xFF;
    /* FS / GS base and SYSENTER: VMCS guest fields; the rest: swap_msr. */
    msr_pass(MSR_FS_BASE);
    msr_pass(MSR_GS_BASE);
    for (u32 m = MSR_SYSENTER_CS; m <= MSR_SYSENTER_CS + 2U; m++)
        msr_pass(m);
    for (u32 i = 0; i < N_SWAP; i++)
        msr_pass(swap_msr[i]);
    printk("x86: VMX on: EPT, unrestricted guest, %s, %s%s%s%s\n",
           tpr_shadow ? "TPR shadow" : "CR8 exits",
           invvpid_type != 0U ? "VPID" : "no VPID", apicv ? ", APIC-register virtualization" : "",
           vid ? ", virtual-interrupt delivery" : "", x86_pi ? ", posted interrupts" : "");
}

void x86_virt_cpu_init(u32 pcpu)
{
    u32 a, b, c, d;
    u64 fc = 0, cr0, cr4;

    x86_cpuid(1, 0, &a, &b, &c, &d);
    /* No VMX (an AMD CPU): the MSR below would #GP. Firmware may leave it
     * unlocked (ACRN vmx_on): lock it with VMX on. */
    if ((c >> 5) & 1U) {
        fc = x86_rdmsr(MSR_FEATURE_CONTROL);
        if ((fc & FC_LOCK) == 0U)
            x86_wrmsr(MSR_FEATURE_CONTROL, fc |= FC_LOCK | FC_VMX_OUTSIDE_SMX);
    }
    if ((fc & FC_VMX_OUTSIDE_SMX) == 0U) {
        printk("x86: VMX is not available\n");
        cpu_arch_halt();
    }
    if (pcpu == 0U)
        caps_init();
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" :: "r"((cr0 | cr0_fixed0) & cr0_fixed1));
    /* FXSAVE / FXRSTOR then cover the guests' XMM registers (as svm.c). */
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT | CR4_VMXE;
    __asm__ volatile("mov %0, %%cr4" :: "r"((cr4 | cr4_fixed0) & cr4_fixed1));
    *(u32 *)vmxon_page[pcpu] = vmx_rev;
    if (VMX_PA_OP("vmxon", pa(vmxon_page[pcpu]))) {
        printk("x86: VMXON failed on pCPU%u\n", (unsigned)pcpu);
        cpu_arch_halt();
    }
}

_Static_assert(BOARD_IO_REQ_IPA % IO_REQ_PAGE_SIZE == 0U &&
               BOARD_IO_REQ_IPA >= BOARD_LINUX_RAM_IPA + BOARD_SERVICE_RAM_SIZE &&
               BOARD_IO_REQ_IPA + NR_VMS * IO_REQ_PAGE_SIZE <= VIOAPIC_GPA,
               "the io_req pages sit between the Service VM's RAM and the vIOAPIC");

/* The EPT (svm/npt.c's walker, ept_fmt's leaves). */
static u64 eptp(const struct vm *m)
{
    return m->arch.npt_root | (3U << 3) | 6U;   /* 4-level walk, WB tables */
}

/* Each vCPU's VPID, nonzero and unique while the vmids are (ACRN: one per
 * vCPU, from the VM's slot). Static per slot, as SVM's ASID (ADR-0037):
 * the old incarnation's translations under it die at the next
 * vcpu_arch_load on each pCPU -- INVVPID only reaches the pCPU running it,
 * so destroy, on the Service VM's pCPU, cannot do it. */
#define VPID_VMIDS (0x10000U / VCPUS_PER_VM)    /* vmid below this: VPID < 2^16 */
static u16 vpid(const struct vcpu *v)
{
    return (u16)(v->owner->config->arch.vmid * VCPUS_PER_VM + v->vcpu_idx);
}

/* svm.c's vm_arch_create on the EPT: a static VM's RAM; the Service VM's
 * io_req pages; a post-launched VM starts empty. The vmid gives the VPIDs
 * (vpid()), so it must be nonzero, in range and unique. */
int vm_arch_create(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    u64 *root = NULL;
    int rc = -1;
    u32 bad_page = NR_VMS;

    if (cfg->arch.vmid == 0U || cfg->arch.vmid >= VPID_VMIDS ||
        (cfg->mem_size != 0U && (vlapic_overlaps(cfg->mem_base, cfg->mem_size) ||
                                 vioapic_overlaps(cfg->mem_base, cfg->mem_size))))
        return -1;
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (i != m->id && vm_configs[i].arch.vmid == cfg->arch.vmid)
            return -1;
    if (x86_vm_boot_prepare(m) != 0)
        return -1;
    spin_lock(&ept_lock);
    if (!ept_pool_ready)
        ept_pool_ready = pg_pool_init(&ept_pool, ept_mem, PG_POOL_PAGES) == 0;
    if (ept_pool_ready)
        root = pg_pool_alloc(&ept_pool);
    if (root != NULL) {
        bool flush = false;

        rc = cfg->load_order != VM_LOAD_STATIC ? 0 :
             npt_map(&ept_fmt, &ept_pool, root, cfg->mem_base, cfg->ram_pa, cfg->mem_size,
                     EPT_W | EPT_X | EPT_WB, &flush);
        for (u32 i = 0; rc == 0 && vm_is_service(m) && i < (u32)NR_VMS; i++) {
            struct io_req_page *page = io_req_page_get(i);

            rc = page == NULL ? -1 :
                 npt_map(&ept_fmt, &ept_pool, root,
                         (u64)BOARD_IO_REQ_IPA + (u64)i * IO_REQ_PAGE_SIZE,
                         pa(page), IO_REQ_PAGE_SIZE, EPT_W | EPT_WB, &flush);
            if (rc != 0)
                bad_page = i;
        }
        if (rc == 0 && apicv)
            rc = npt_map(&ept_fmt, &ept_pool, root, VLAPIC_GPA, pa(apic_access_page), PG,
                         EPT_W | EPT_WB, &flush);
        if (rc != 0) {
            npt_teardown(&ept_pool, root);
            pg_pool_free(&ept_pool, root);
        }
    }
    if (rc == 0) {
        m->arch.npt_root = pa(root);
        if (vm_is_service(m))
            m->io_req_base_ipa = (u64)BOARD_IO_REQ_IPA;
    }
    spin_unlock(&ept_lock);
    if (bad_page < (u32)NR_VMS)
        printk("[hv] VMX: VM%u: io_req page %u not mapped\n", (unsigned)m->id, (unsigned)bad_page);
    if (rc != 0) {
        printk("[hv] VMX: VM%u: no EPT\n", (unsigned)m->id);
        return rc;
    }
    if (x86_vm_pt_assign(m) != 0) {
        (void)vm_arch_destroy(m);
        return -1;
    }
    return 0;
}

/* Every EPT page back to the pool; its stale translations die at the next
 * vcpu_arch_load's INVEPT and INVVPID. The VMCSs stay as they are: one
 * left active on a pCPU is only used there again (vmcs_page). */
int vm_arch_destroy(struct vm *m)
{
    spin_lock(&ept_lock);
    u64 *root = (u64 *)(uintptr_t)m->arch.npt_root;

    if (root != NULL) {
        npt_teardown(&ept_pool, root);
        pg_pool_free(&ept_pool, root);
    }
    m->arch.npt_root = 0;
    spin_unlock(&ept_lock);
    x86_vm_pt_release(m);
    return 0;
}

/* Memory-region edits on EPT, svm.c's twin. The target is paused and
 * quiesced, or CREATED (the hypercall layer checks), so no vCPU of it runs.
 * INVEPT only reaches this pCPU's caches, so each vCPU does it before its
 * next entry, on its pinned pCPU -- the only one that ran this EPTP since
 * its vcpu_arch_load's INVEPT. */
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa_, u64 len, u32 prot)
{
    /* UNMAP carries no attributes (prot 0, which has no R). */
    u64 attr = op == HC_MEM_OP_UNMAP ? 0U : npt_attr_from_prot(&ept_fmt, prot);
    bool flush = false;
    int rc;

    /* No MAP or PROTECT over the APIC pages: it would hide their MMIO path
     * or, with APIC-register virtualization, the APIC-access page
     * vm_arch_create maps VLAPIC_GPA to. An UNMAP over VLAPIC_GPA drops
     * that mapping for the VM's life; accesses then fall back to the
     * EPT-violation path, which is still correct. */
    if (attr == NPT_ATTR_INVALID || op > HC_MEM_OP_PROTECT ||
        (op != HC_MEM_OP_UNMAP && (vlapic_overlaps(ipa, len) || vioapic_overlaps(ipa, len))))
        return VM_MEM_EINVAL;
    spin_lock(&ept_lock);
    u64 *root = (u64 *)(uintptr_t)m->arch.npt_root;

    if (root == NULL)
        rc = NPT_EINVAL;
    else if (op == HC_MEM_OP_MAP)
        rc = npt_map(&ept_fmt, &ept_pool, root, ipa, pa_, len, attr, &flush);
    else if (op == HC_MEM_OP_UNMAP)
        rc = npt_unmap(&ept_fmt, &ept_pool, root, ipa, len, &flush);
    else
        rc = npt_protect(&ept_fmt, &ept_pool, root, ipa, len, attr, &flush);
    spin_unlock(&ept_lock);
    /* Failures too: a split may have happened before an ENOMEM. */
    if (flush)
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            vmxv[m->id][i].ept_stale = true;
    if (rc == 0)
        return 0;
    return rc == NPT_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
}

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *hpa)
{
    int rc;

    if (vlapic_overlaps(gpa, 1))        /* apicv's page is no guest RAM */
        return VM_MEM_EINVAL;
    spin_lock(&ept_lock);
    rc = npt_lookup((const u64 *)(uintptr_t)m->arch.npt_root, gpa, hpa);
    spin_unlock(&ept_lock);
    return rc == 0 ? 0 : VM_MEM_EINVAL;
}

u32 vm_arch_table_pages(u32 *total)
{
    /* Lockless sampling: the shell calls this from the console IRQ, and
     * other pCPUs update the pool under their table lock. */
    bool ready = __atomic_load_n(&ept_pool_ready, __ATOMIC_RELAXED);

    *total = ready ? ept_pool.npages : 0U;
    return ready ? __atomic_load_n(&ept_pool.used, __ATOMIC_RELAXED) : 0U;
}

int x86_gpa2hpa(struct vm *m, u64 gpa, bool write, u64 *hpa)
{
    int rc;

    if (vlapic_overlaps(gpa, 1))
        return -1;
    spin_lock(&ept_lock);
    rc = npt_lookup_access(&ept_fmt, (const u64 *)(uintptr_t)m->arch.npt_root, gpa, write, hpa);
    spin_unlock(&ept_lock);
    return rc == 0 ? 0 : -1;
}

/* 32-bit flat protected mode, paging off (svm.c's reset state; ACRN
 * init_vcpu_protect_mode_regs). The VMCS is written by vcpu_arch_load. */
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    struct vmx_vcpu *x = vx(v);
    struct vmx_regs *r = &x->r;

    __builtin_memset(x, 0, sizeof(*x));
    /* Nothing of the last incarnation's virtual-APIC page: irq_flush
     * rewrites VTPR before every entry, or with APIC-register
     * virtualization the whole page is the vLAPIC's mirror. */
    __builtin_memset(vapic_page[v->owner->id][v->vcpu_idx], 0, PG);
    x->cr0_shadow = 0x31;                               /* PE ET NE */
    r->val[VMX_RIP] = cfg->entry;
    r->val[VMX_RFLAGS] = 0x2;
    r->val[VMX_CR0] = vmx_cr_fixed(x->cr0_shadow, cr0_fixed0, cr0_fixed1, CR0_PE | CR0_PG);
    r->val[VMX_CR4] = vmx_cr_fixed(0, cr4_fixed0, cr4_fixed1, 0);
    r->val[VMX_PAT] = 0x0007040600070406ULL;
    r->val[VMX_CS_AR] = AR_CODE32;
    r->val[VMX_SS_AR] = AR_DATA32;
    for (u32 i = 0; i < N_SWAP; i++)
        x->msr[i].index = swap_msr[i];
    x86_vcpu_reset(v, cfg);
}

/* Memory only: the VMCS may be active on its pCPU, so it is not written;
 * the next vcpu_arch_load VMCLEARs and rebuilds it. */
void vcpu_arch_destroy(struct vcpu *v)
{
    __builtin_memset(vx(v), 0, sizeof(struct vmx_vcpu));
    x86_vcpu_destroy(v);
}

/* ES CS SS DS FS GS LDTR TR GDTR IDTR = 0..9 (GDTR / IDTR: base, limit). */
static void seg(u32 i, u16 sel, u32 ar, u32 limit, u64 base)
{
    if (i < 8U) {
        vmcs_write(VMCS_GUEST_ES_SEL + 2U * i, sel);
        vmcs_write(VMCS_GUEST_ES_AR + 2U * i, ar);
    }
    vmcs_write(VMCS_GUEST_ES_LIMIT + 2U * i, limit);
    vmcs_write(VMCS_GUEST_ES_BASE + 2U * i, base);
}

static void host_state(void)
{
    struct __attribute__((packed)) { u16 limit; u64 base; } gdt, idt;
    u64 cr;
    u16 cs;

    __asm__ volatile("mov %%cr0, %0" : "=r"(cr));
    vmcs_write(VMCS_HOST_CR0, cr);
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr));
    vmcs_write(VMCS_HOST_CR3, cr);
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr));
    vmcs_write(VMCS_HOST_CR4, cr);
    __asm__ volatile("mov %%cs, %0" : "=r"(cs));
    for (u32 i = 0; i < 6U; i++)                        /* ES CS SS DS FS GS: head.S's */
        vmcs_write(VMCS_HOST_ES_SEL + 2U * i, i == 1U ? cs : 0x10U);
    vmcs_write(VMCS_HOST_ES_SEL + 12U, HOST_TR_SEL);
    vmcs_write(VMCS_HOST_TR_BASE, pa(host_tss));
    __asm__ volatile("sgdt %0" : "=m"(gdt));
    __asm__ volatile("sidt %0" : "=m"(idt));
    vmcs_write(VMCS_HOST_GDTR_BASE, gdt.base);
    vmcs_write(VMCS_HOST_IDTR_BASE, idt.base);
    /* GS base: this pCPU's percpu slot (the vCPU is pinned here). */
    vmcs_write(VMCS_HOST_FS_BASE, x86_rdmsr(MSR_FS_BASE));
    vmcs_write(VMCS_HOST_GS_BASE, x86_rdmsr(MSR_GS_BASE));
    vmcs_write(VMCS_HOST_SYSENTER_CS, 0);
    vmcs_write(VMCS_HOST_SYSENTER_ESP, 0);
    vmcs_write(VMCS_HOST_SYSENTER_EIP, 0);
    vmcs_write(VMCS_HOST_PAT, x86_rdmsr(MSR_PAT));
    vmcs_write(VMCS_HOST_EFER, x86_rdmsr(MSR_EFER));
    vmcs_write(VMCS_HOST_RIP, (u64)(uintptr_t)vmx_exit);
}

static void invept(u64 ptr)
{
    struct { u64 eptp, rsvd; } d = { ptr, 0 };

    __asm__ volatile("invept %0, %1" :: "m"(d), "r"(invept_type) : "cc", "memory");
}

static void invvpid(u16 id)
{
    struct { u64 vpid, addr; } d = { id, 0 };

    __asm__ volatile("invvpid %0, %1" :: "m"(d), "r"((u64)invvpid_type) : "cc", "memory");
}

/* A fresh VMCS on this pCPU, the vCPU's pinned one (ACRN init_vmcs): the
 * scheduler calls it after every reset. Its stale translations go: the
 * EPT root may be a reused page, and the VPID the last incarnation's
 * (ACRN flushes the VPID at every first launch). */
void vcpu_arch_load(struct vcpu *v)
{
    struct vmx_vcpu *x = vx(v);
    u32 pc = current_vcpu_id();
    u8 *vmcs = vmcs_page[v->owner->id][v->vcpu_idx][pc];
    bool real = (x->sipi & SIPI_START) != 0U;
    u16 rsel = (u16)((x->sipi & 0xFFU) << 8);

    *(u32 *)vmcs = vmx_rev;
    if (VMX_PA_OP("vmclear", pa(vmcs)) || VMX_PA_OP("vmptrld", pa(vmcs))) {
        printk("[hv] VMX: VM%u vCPU%u: no VMCS\n", (unsigned)v->owner->id, (unsigned)v->vcpu_idx);
        cpu_arch_halt();
    }
    cur_vmcs[pc] = vmcs;
    host_state();
    vmcs_write(VMCS_PIN_CTLS, pin_ctl);
    vmcs_write(VMCS_PROC_CTLS, x->proc = proc_ctl);
    x->thr = 0;
    if (tpr_shadow) {
        vmcs_write(VMCS_VIRTUAL_APIC, pa(vapic_page[v->owner->id][v->vcpu_idx]));
        vmcs_write(VMCS_TPR_THRESHOLD, 0);
    }
    if (apicv)
        vmcs_write(VMCS_APIC_ACCESS, pa(apic_access_page));
    if (x86_pi)
        vmx_pi_vmcs(vmcs_write, &x86_vlapic(v)->pi, pa(&x86_vlapic(v)->pi), x86_apic_id[pc]);
    if (vid) {
        vmcs_write(VMCS_GUEST_INTR_STATUS, 0);
        for (u32 i = 0; i < 4U; i++)
            vmcs_write(VMCS_EOI_EXIT0 + 2U * i, x->eoi[i] = 0);
    }
    vmcs_write(VMCS_PROC_CTLS2, proc2_ctl);
    vmcs_write(VMCS_EXIT_CTLS, exit_ctl);
    vmcs_write(VMCS_ENTRY_CTLS, entry_ctl);     /* IA32E 0: the guest starts without LMA */
    vmcs_write(VMCS_EXC_BITMAP, EXC_BITMAP);
    vmcs_write(VMCS_MSR_BITMAP, pa(msr_bitmap));
    vmcs_write(VMCS_EXIT_MSR_STORE, pa(x->msr));
    vmcs_write(VMCS_ENTRY_MSR_LOAD, pa(x->msr));
    vmcs_write(VMCS_EXIT_MSR_STORE_CNT, N_SWAP);
    vmcs_write(VMCS_ENTRY_MSR_LOAD_CNT, N_SWAP);
    vmcs_write(VMCS_EXIT_MSR_LOAD_CNT, 0);
    vmcs_write(VMCS_CR3_TARGET_CNT, 0);
    vmcs_write(VMCS_EPTP, eptp(v->owner));
    vmcs_write(VMCS_CR0_MASK, cr0_mask);
    vmcs_write(VMCS_CR4_MASK, cr4_mask);
    vmcs_write(VMCS_CR0_SHADOW, x->cr0_shadow);
    vmcs_write(VMCS_CR4_SHADOW, x->cr4_shadow);
    vmcs_write(VMCS_LINK_PTR, ~0ULL);

    /* ES CS SS DS FS GS: flat 32-bit, or real mode at the SIPI vector. */
    for (u32 i = 0; i < 6U; i++) {
        u32 ar = i == 1U ? (u32)x->r.val[VMX_CS_AR] : i == 2U ? (u32)x->r.val[VMX_SS_AR] :
                 real ? 0x93U : AR_DATA32;

        seg(i, real ? (i == 1U ? rsel : 0U) : (i == 1U ? 0x10U : 0x18U), ar,
            real ? 0xFFFFU : 0xFFFFFFFFU, i == 1U ? x->r.val[VMX_CS_BASE] : 0U);
    }
    seg(6, 0, AR_UNUSABLE, 0, 0);                       /* LDTR */
    seg(7, 0, 0x8B, 0x67, 0);                           /* TR: busy TSS */
    /* ponytail: no GDT behind the flat selectors, as in svm.c's reset. */
    seg(8, 0, 0, real ? 0xFFFFU : 0U, 0);               /* GDTR */
    seg(9, 0, 0, real ? 0xFFFFU : 0U, 0);               /* IDTR */
    vmcs_write(VMCS_GUEST_DR7, 0x400);
    vmcs_write(VMCS_GUEST_DEBUGCTL, 0);
    vmcs_write(VMCS_GUEST_SYSENTER_CS, 0);
    vmcs_write(VMCS_GUEST_SYSENTER_ESP, 0);
    vmcs_write(VMCS_GUEST_SYSENTER_EIP, 0);
    vmcs_write(VMCS_GUEST_PENDING_DBG, 0);
    vmcs_write(VMCS_GUEST_ACTIVITY, 0);
    x->r.dirty = VMX_REGS_ALL;                          /* the rest: vmx_regs */
    x->launched = false;
    invept(eptp(v->owner));
    if (invvpid_type != 0U) {
        vmcs_write(VMCS_VPID, vpid(v));
        invvpid(vpid(v));
    }
    x86_fx_load(v);
    x86_dr_load(v);
}

void vcpu_arch_resume(struct vcpu *v)
{
    u32 pc = current_vcpu_id();
    u8 *vmcs = vmcs_page[v->owner->id][v->vcpu_idx][pc];

    if (cur_vmcs[pc] != vmcs) {
        if (VMX_PA_OP("vmptrld", pa(vmcs))) {
            printk("[hv] VMX: VM%u vCPU%u: VMPTRLD failed\n", (unsigned)v->owner->id,
                   (unsigned)v->vcpu_idx);
            cpu_arch_halt();
        }
        cur_vmcs[pc] = vmcs;
    }
    x86_fx_load(v);
    x86_dr_load(v);
}

/* RFLAGS and the rest of vmx_regs are already in memory (every exit). */
void vcpu_arch_put(struct vcpu *v)
{
    x86_fx_save(v);
    x86_dr_save(v);
}

/* Saved here too: another VM's vCPU may run on this pCPU while v blocks. */
void vcpu_arch_block(struct vcpu *v)
{
    x86_fx_save(v);
    x86_dr_save(v);
}

static void inject(struct vmx_vcpu *x, u32 vector, bool errcode)
{
    vmx_reg_set(&x->r, VMX_ENTRY_INTR, vector | (VMX_INTR_HW_EXC << 8) | VMX_INTR_VALID |
                                       (errcode ? VMX_INTR_ERRCODE : 0U));
    vmx_reg_set(&x->r, VMX_ENTRY_ERR, 0);
}

/* A #DB that exits leaves DR6 as it was (SDM 27.1): give the guest what
 * its delivery would have -- B0-B3, BD, BS from the exit qualification
 * (DR6 is still the guest's: nothing here touches it). */
static void db_status(u64 qual)
{
    u64 dr6;

    __asm__ volatile("mov %%db6, %0" : "=r"(dr6));
    dr6 = (dr6 & ~0xFULL) | (qual & 0x600FULL);
    __asm__ volatile("mov %0, %%db6" :: "r"(dr6));
}

/* Past an emulated instruction: an STI / MOV SS shadow ends with it. */
static void rip_to(struct vmx_vcpu *x, u64 rip)
{
    vmx_reg_set(&x->r, VMX_RIP, rip);
    vmx_reg_set(&x->r, VMX_INTR_STATE, x->r.val[VMX_INTR_STATE] & ~3ULL);
}

static void park(struct vcpu *v, u32 reason, u64 qual)
{
    printk("[hv] VMX exit 0x%x: vm=%u vcpu=%u rip=0x%lx qual=0x%lx: vCPU parked\n",
           (unsigned)reason, (unsigned)v->owner->id, (unsigned)v->vcpu_idx,
           vx(v)->r.val[VMX_RIP], qual);
    (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
}

/* common/vendor.h's guest state, from vmx_regs (any pCPU). RAX is in the
 * GPR frame on VMX. */
u64  x86_guest_rip(struct vcpu *v)                { return vx(v)->r.val[VMX_RIP]; }
void x86_guest_set_rip(struct vcpu *v, u64 rip)   { rip_to(vx(v), rip); }
/* The CPU's instruction length, not the caller's guess (ACRN). */
void x86_guest_skip(struct vcpu *v, u32 len)
{
    (void)len;
    rip_to(vx(v), vx(v)->r.val[VMX_RIP] + vx(v)->exit_len);
}
u64  x86_guest_rax(struct vcpu *v)                { return v->regs.gpr[X86_RAX]; }
void x86_guest_set_rax(struct vcpu *v, u64 val)   { v->regs.gpr[X86_RAX] = val; }
u64  x86_guest_rsp(struct vcpu *v)                { return vx(v)->r.val[VMX_RSP]; }
void x86_guest_set_rsp(struct vcpu *v, u64 val)   { vmx_reg_set(&vx(v)->r, VMX_RSP, val); }
u32  x86_guest_cpl(struct vcpu *v)                { return (u32)(vx(v)->r.val[VMX_SS_AR] >> 5) & 3U; }
u64  x86_guest_pat(struct vcpu *v)                { return vx(v)->r.val[VMX_PAT]; }
void x86_guest_set_pat(struct vcpu *v, u64 pat)   { vmx_reg_set(&vx(v)->r, VMX_PAT, pat); }
/* 0 for a vCPU never reset: vmxv is zeroed. */
u64  x86_guest_rflags(struct vcpu *v)             { return vx(v)->r.val[VMX_RFLAGS]; }
void x86_guest_set_rflags(struct vcpu *v, u64 val) { vmx_reg_set(&vx(v)->r, VMX_RFLAGS, val); }

void x86_guest_inject(struct vcpu *v, u32 vector, bool errcode)
{
    inject(vx(v), vector, errcode);
}

/* The host-owned CR bits as the guest set them (the shadows). */
void x86_guest_ctl(struct vcpu *v, struct x86_guest_ctl *c)
{
    const struct vmx_vcpu *x = vx(v);
    u64 ar = x->r.val[VMX_CS_AR];

    c->cr0 = (x->r.val[VMX_CR0] & ~cr0_mask) | (x->cr0_shadow & cr0_mask);
    c->cr3 = x->r.val[VMX_CR3];
    c->cr4 = (x->r.val[VMX_CR4] & ~cr4_mask) | (x->cr4_shadow & cr4_mask);
    c->efer = x->r.val[VMX_EFER];
    c->cs_base = x->r.val[VMX_CS_BASE];
    c->cs_l = (ar & (1U << 13)) != 0U;
    c->cs_d = (ar & (1U << 14)) != 0U;
}

/* LMA belongs to the CPU: it and the entry control IA-32e mode guest,
 * which every exit saves, must agree. */
void x86_guest_set_efer(struct vcpu *v, u64 efer)
{
    struct vmx_vcpu *x = vx(v);

    vmx_reg_set(&x->r, VMX_EFER, (efer & ~EFER_LMA) | (x->r.val[VMX_EFER] & EFER_LMA));
}

/* After vcpu_arch_reset, on the sender's pCPU: vcpu_arch_load writes the
 * real-mode segments (ACRN set_vcpu_startup_entry). */
void x86_guest_sipi(struct vcpu *v, u32 vector)
{
    struct vmx_vcpu *x = vx(v);

    x->sipi = SIPI_START | (vector & 0xFFU);
    x->cr0_shadow = 0x10;                               /* ET: real mode */
    x->r.val[VMX_CR0] = vmx_cr_fixed(x->cr0_shadow, cr0_fixed0, cr0_fixed1, CR0_PE | CR0_PG);
    x->r.val[VMX_RIP] = 0;
    x->r.val[VMX_CS_BASE] = (u64)(vector & 0xFFU) << 12;
    x->r.val[VMX_CS_AR] = 0x9B;
    x->r.val[VMX_SS_AR] = 0x93;
}

/* Port I/O, from the exit qualification; the access is
 * x86_exit_pio's. */
static void do_io(struct vcpu *v, struct vmx_vcpu *x, u64 qual)
{
    struct mmio_access acc = { 0 };

    if (!vmx_io_decode(qual, &acc)) {
        printk("[hv] VMX IOIO: VM%u port 0x%lx info=0x%lx rip=0x%lx: string / REP I/O refused, vCPU parked\n",
               (unsigned)v->owner->id, (qual >> 16) & 0xFFFFU, qual, x->r.val[VMX_RIP]);
        (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
        return;
    }
    /* Past the instruction before anything can block the vCPU on it. */
    x86_guest_skip(v, 0);
    x86_exit_pio(v, &acc);
}

/* Before entry (svm.c's irq_flush): the vLAPIC's interrupt, the interrupt
 * window, and with TPR shadow the guest's TPR in VTPR with the threshold
 * below which lowering it exits. The threshold never exceeds VTPR's class,
 * as entry requires. */
static void irq_flush(struct vcpu *v, struct vmx_vcpu *x)
{
    struct x86_vlapic *l = x86_vlapic(v);
    u32 thr = 0;                        /* vid: the CPU evaluates TPR itself */
    u32 proc = proc_ctl;
    u64 st = x->r.val[VMX_INTR_STATE];
    u32 nmi = x86_nmi_flush(v, (st & INTR_STATE_NMI) != 0U,
                            (st & (INTR_STATE_STI | INTR_STATE_MOV_SS)) != 0U,
                            (x->r.val[VMX_ENTRY_INTR] & VMX_INTR_VALID) != 0U);

    /* Before the vLAPIC's: an injected NMI fills the slot, its vector waits.
     * Not in an STI shadow (as KVM): NMI-window exiting does not wait past
     * one, so that waits for the interrupt window (IF is 1 after STI); with
     * VID too, such an NMI is the reason for an exit 7. */
    if (!vnmi) {
        /* an INJECT took it: dropped (vnmi's shortcut) */
    } else if (nmi == VLAPIC_NMI_INJECT) {
        vmx_reg_set(&x->r, VMX_ENTRY_INTR, X86_NMI_VECTOR | (VMX_INTR_NMI << 8) | VMX_INTR_VALID);
    } else if (nmi == VLAPIC_NMI_WAIT) {
        proc |= ((st & (INTR_STATE_NMI | INTR_STATE_MOV_SS)) == 0U && (st & INTR_STATE_STI) != 0U)
                ? PROC_INTR_WINDOW : PROC_NMI_WINDOW;
    } else {
        /* VLAPIC_NMI_NONE */
    }
    /* vid: no EVENTINJ and no window for the vLAPIC's vectors; an IDT-
     * vectoring re-injection (vcpu_arch_run) stays as it is. */
    if (!vid && vmx_irq_flush(&x->r, l, &thr))
        proc |= PROC_INTR_WINDOW;
    if (proc != x->proc)
        vmcs_write(VMCS_PROC_CTLS, x->proc = proc);
    if (tpr_shadow) {
        if (vid)                        /* without vid, vmx_irq_flush has drained */
            vlapic_pi_drain(l);         /* ON first; never set without x86_pi */
        if (apicv)
            vapic_mirror((u32 *)vapic_page[v->owner->id][v->vcpu_idx], l);
        else
            *vtpr(v) = l->tpr;
        if (thr != x->thr)
            vmcs_write(VMCS_TPR_THRESHOLD, x->thr = thr);
    }
    if (vid) {
        u64 bm[4];

        vmcs_write(VMCS_GUEST_INTR_STATUS, vapic_intr_status(l));    /* RVI: VIRR's highest */
        vapic_eoi_exit_bitmap(l, bm);
        for (u32 i = 0; i < 4U; i++)
            if (bm[i] != x->eoi[i])
                vmcs_write(VMCS_EOI_EXIT0 + 2U * i, x->eoi[i] = bm[i]);
    }
}

_Static_assert(VMX_CR_DONE == VMX_CR8_DONE && VMX_CR_GP == VMX_CR8_GP && VMX_CR_NOT == VMX_CR8_NOT,
               "one set of MOV CR results");

/* MOV to CR0 / CR4 (vmx_mov_cr): the shadows, IA-32e mode guest and the
 * VPID's flush follow on this pCPU's VMCS. */
static int mov_cr(struct vcpu *v, struct vmx_vcpu *x, u64 qual)
{
    int rc = vmx_mov_cr(qual, v->regs.gpr, &x->r, &cr_caps, &x->cr0_shadow, &x->cr4_shadow);

    if (rc != VMX_CR_DONE && rc != VMX_CR_PG)
        return rc;
    vmcs_write(VMCS_CR0_SHADOW, x->cr0_shadow);
    vmcs_write(VMCS_CR4_SHADOW, x->cr4_shadow);
    /* Entry checks IA-32e mode guest against EFER.LMA. */
    vmcs_write(VMCS_ENTRY_CTLS, entry_ctl | ((x->r.val[VMX_EFER] & EFER_LMA) != 0U ? ENTRY_IA32E : 0U));
    /* The CPU's own MOV to CR0 flushes the TLB when PG changes. */
    if (rc == VMX_CR_PG && invvpid_type != 0U)
        invvpid(vpid(v));
    return VMX_CR_DONE;
}

void vcpu_arch_run(struct vcpu *v)
{
    struct vmx_vcpu *x = vx(v);

    if (x86_init_take(v))
        return;
    if (x->ept_stale) {
        x->ept_stale = false;
        invept(eptp(v->owner));
    }
    /* IF stays 0 to VM entry: a notification after irq_flush clears ON
     * waits in the LAPIC, and the guest's entry processes it as posted. */
    irq_flush(v, x);
    vmx_regs_flush(&x->r, vmcs_write);
    __asm__ volatile("mov %0, %%cr2" :: "r"(x->cr2));
    int failed = vmx_run(&v->regs, x->launched);

    __asm__ volatile("mov %%cr2, %0" : "=r"(x->cr2));
    if (failed) {
        printk("[hv] VMX: VM%u vCPU%u: VM%s failed, error %u: vCPU parked\n",
               (unsigned)v->owner->id, (unsigned)v->vcpu_idx, x->launched ? "RESUME" : "LAUNCH",
               (unsigned)vmcs_read(VMCS_INSTR_ERROR));
        (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
        return;
    }
    x->launched = true;
    vmx_regs_load(&x->r, vmcs_read);
    x->exit_len = (u32)vmcs_read(VMCS_EXIT_INSTR_LEN);
    if (apicv)                                          /* VTPR, ICR high */
        vapic_sync((const u32 *)vapic_page[v->owner->id][v->vcpu_idx], x86_vlapic(v));
    else if (tpr_shadow)                                /* MOV to CR8 wrote VTPR */
        x86_vlapic(v)->tpr = *vtpr(v);
    if (vid)                                            /* VIRR, VISR: before any wake test */
        vapic_sync_vid((const u32 *)vapic_page[v->owner->id][v->vcpu_idx], x86_vlapic(v));

    u32 reason = (u32)vmcs_read(VMCS_EXIT_REASON);
    u64 qual = vmcs_read(VMCS_EXIT_QUAL);
    u32 idt = (u32)vmcs_read(VMCS_IDT_VEC_INFO);
    u32 *ex = v->stats.exits;

    /* An event being delivered when the exit came: deliver it again. */
    if (vmx_reinject(idt)) {
        vmx_reg_set(&x->r, VMX_ENTRY_INTR, idt & (VMX_INTR_VALID | 0xFFFU));
        if ((idt & VMX_INTR_ERRCODE) != 0U)
            vmx_reg_set(&x->r, VMX_ENTRY_ERR, vmcs_read(VMCS_IDT_VEC_ERR));
        /* An NMI whose delivery the exit cut short is not in service yet,
         * but the exit left blocking by NMI set (SDM 27.7.1.2) and an entry
         * injecting an NMI under it fails (26.3.1.5): clear it, as KVM's
         * __vmx_complete_interrupts does. */
        if (VMX_INTR_TYPE(idt) == VMX_INTR_NMI) {
            vmx_reg_set(&x->r, VMX_INTR_STATE, x->r.val[VMX_INTR_STATE] & ~(u64)INTR_STATE_NMI);
        }
    }
    trace_2l(TRACE_VM_EXIT, reason, x->r.val[VMX_RIP]);
    if ((reason & (1U << 31)) != 0U) {                  /* the entry failed: guest state */
        ex[VCPU_EXIT_OTHER]++;
        park(v, reason, qual);
        return;
    }

    switch (reason & 0xFFFFU) {
    case VMX_EXIT_EXT_INTR:
        if (x86_pi) {                                   /* acked on exit: no IDT delivery */
            int vec = vmx_ext_intr_vector((u32)vmcs_read(VMCS_EXIT_INTR_INFO));

            if (vec >= 0)
                x86_irq((u32)vec);
            break;
        }
        /* The physical interrupt is still pending (no ack on exit). */
        __asm__ volatile("sti; nop; cli" ::: "memory");
        break;
    case VMX_EXIT_INTR_WINDOW:
    case VMX_EXIT_NMI_WINDOW:
    case VMX_EXIT_TPR_BELOW:
        /* The guest can take it now: irq_flush injects at the next entry. */
        break;
    case VMX_EXIT_MOV_CR: {
        int rc = vmx_cr8(qual, v->regs.gpr, &x->r, x86_vlapic(v));

        if (rc == VMX_CR8_NOT)
            rc = mov_cr(v, x, qual);
        ex[rc == VMX_CR_NOT ? VCPU_EXIT_OTHER : VCPU_EXIT_SYS]++;
        if (rc == VMX_CR_DONE)
            x86_guest_skip(v, 0);
        else if (rc == VMX_CR_GP)
            inject(x, 13, true);                        /* #GP(0) */
        else
            park(v, reason, qual);
        break;
    }
    case VMX_EXIT_EXC_NMI: {
        u32 info = (u32)vmcs_read(VMCS_EXIT_INTR_INFO);

        if (VMX_INTR_TYPE(info) == VMX_INTR_NMI) {
            /* The host's: x86_exception reports it and halts (as on SVM). */
            __asm__ volatile("int $2");
        } else if ((info & 0xFFU) == 6U) {
            ex[VCPU_EXIT_OTHER]++;
            x->exit_len = 3;                            /* a fault has none; VMMCALL's */
            x86_exit_ud(v);
        } else if ((info & 0xFFU) == 1U || (info & 0xFFU) == 17U) {
            ex[VCPU_EXIT_OTHER]++;
            if ((info & 0xFFU) == 1U) {
                /* Delivering a #DB clears GD (SDM 17.2.4), one that exits
                 * does not: the handler's first DR access would fault. */
                vmcs_write(VMCS_GUEST_DR7, vmcs_read(VMCS_GUEST_DR7) & ~DR7_GD);
                if (VMX_INTR_TYPE(info) == VMX_INTR_HW_EXC)
                    db_status(qual);                    /* not ICEBP's: it sets no DR6 bit */
            }
            if (VMX_INTR_TYPE(info) == VMX_INTR_PRIV_SW_EXC) {
                /* ICEBP, RIP still on it: delivering a trap-like software
                 * exception moves RIP past it by the entry's length (SDM
                 * "Checks on VM-Entry Control Fields": 1-15, 0 only with
                 * IA32_VMX_MISC[30]), a hardware one would return to the
                 * ICEBP byte and loop. Never stale: only this injects
                 * type 4/5/6, and vmx_reinject drops those. */
                vmcs_write(VMCS_ENTRY_INSTR_LEN, x->exit_len);
                vmx_reg_set(&x->r, VMX_ENTRY_INTR,
                            1U | (VMX_INTR_PRIV_SW_EXC << 8) | VMX_INTR_VALID);
            } else {
                inject(x, info & 0xFFU, (info & 0xFFU) == 17U);   /* #AC: error code 0 */
            }
        } else {
            ex[VCPU_EXIT_OTHER]++;
            park(v, reason, info);
        }
        break;
    }
    case VMX_EXIT_VMCALL:
        ex[VCPU_EXIT_HVC]++;
        x86_exit_hypercall(v);
        break;
    case VMX_EXIT_CPUID:
        ex[VCPU_EXIT_SYS]++;
        x86_exit_cpuid(v);
        break;
    case VMX_EXIT_RDMSR:
    case VMX_EXIT_WRMSR:
        ex[VCPU_EXIT_SYS]++;
        x86_exit_msr(v, (reason & 0xFFFFU) == VMX_EXIT_WRMSR);
        break;
    case VMX_EXIT_HLT:
        ex[VCPU_EXIT_WFX]++;
        x86_exit_hlt(v);
        break;
    case VMX_EXIT_VMCLEAR ... VMX_EXIT_VMXON:
    case VMX_EXIT_INVEPT: case VMX_EXIT_INVVPID: case VMX_EXIT_VMFUNC:
    case VMX_EXIT_INVD: case VMX_EXIT_MONITOR: case VMX_EXIT_MWAIT: case VMX_EXIT_XSETBV:
        ex[VCPU_EXIT_OTHER]++;
        inject(x, 6, false);                            /* #UD: not offered */
        break;
    case VMX_EXIT_IO:
        ex[VCPU_EXIT_DABT]++;
        do_io(v, x, qual);
        break;
    case VMX_EXIT_APIC_ACCESS: {
        u64 gpa;
        bool w;

        ex[VCPU_EXIT_DABT]++;
        /* A read of the current count, a write to a read-only register, an
         * access not 4 bytes wide: decoded as the EPT violation was. A
         * fetch, event delivery or a guest-physical access stops it. */
        if (vmx_apic_access(qual, &gpa, &w))
            x86_exit_mmio(v, gpa, w);
        else
            park(v, reason, qual);
        break;
    }
    case VMX_EXIT_APIC_WRITE: {
        struct mmio_access a;

        ex[VCPU_EXIT_DABT]++;
        /* Trap-like: RIP is past the write already. */
        vmx_apic_write(qual, (const u32 *)vapic_page[v->owner->id][v->vcpu_idx], &a);
        x86_apic_access(v, &a);
        break;
    }
    case VMX_EXIT_EOI_INDUCED:
        ex[VCPU_EXIT_DABT]++;
        /* Trap-like: VISR has ended it (and the model, vapic_sync_vid);
         * the vIOAPIC's EOI broadcast is left. */
        x86_apic_result(v, vmx_eoi_exit(qual));
        break;
    case VMX_EXIT_EPT_VIOLATION: {
        u64 gpa = vmcs_read(VMCS_GUEST_PHYS_ADDR);

        ex[VCPU_EXIT_DABT]++;
        /* a device's GPA is never mapped. */
        if (vmx_ept_mmio(qual, idt) && x86_mmio_claims(v, gpa)) {
            x86_exit_mmio(v, gpa, (qual & 2U) != 0U);
            break;
        }
        /* Any other GPA, the guest's page walk, a fetch: its vCPU stops,
         * as an unhandled abort does on arm64. */
        printk("[hv] VMX EPT: VM%u gpa=0x%lx qual=0x%lx rip=0x%lx vcpu=%u: vCPU parked\n",
               (unsigned)v->owner->id, gpa, qual, x->r.val[VMX_RIP], (unsigned)v->vcpu_idx);
        (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
        break;
    }
    default:                                            /* triple fault, ... */
        ex[VCPU_EXIT_OTHER]++;
        park(v, reason, qual);
        break;
    }
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AMD SVM backend: per-pCPU enable, the NPT (npt.c), the ASIDs,
 * the VMCB, the vcpu_arch_* run hooks and exit decoding. Every exit returns
 * to sched_loop; a vCPU still RUNNING is re-entered by its fast path. What
 * an exit means for the guest is arch/x86/common's: this file
 * decodes it and provides common/vendor.h's guest-state accessors.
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
#include "npt.h"
#include "vmcb.h"

#define MSR_EFER        0xC0000080U
#define MSR_PAT         0x00000277U
#define MSR_VM_CR       0xC0010114U
#define MSR_VM_HSAVE_PA 0xC0010117U
#define VM_CR_SVMDIS    (1ULL << 4)

/* The guest runs with the real EFER.SVME = 1 (VMRUN requires it), so every
 * SVM instruction must exit: VMSAVE / VMLOAD take a host-physical address,
 * CLGI would block the preemption tick. INVD would drop other VMs' dirty
 * lines, XSETBV would change XCR0, which VMRUN does not switch. */
#define INTERCEPT3 ((1U << 0) | (1U << 1) | (1U << 18) | (1U << 22) | (1U << 24) | \
                    (1U << 26) | (1U << 27) | (1U << 28) | (1U << 31))
#define INTERCEPT4 (0x7FU | (1U << 10) | (1U << 11) | (1U << 13))
/* #DB and #AC: a guest can make their delivery loop forever inside the
 * CPU with no INTR exit (CVE-2015-8104, CVE-2015-5307); intercept and
 * inject them ourselves, as KVM does. */
#define INTERCEPT_EXC ((1U << 1) | (1U << 17))

#define EV_VALID   (1ULL << 31)
#define EV_ERRCODE (1ULL << 11)
#define EV_EXCEPT  (3ULL << 8)

#define INTERCEPT3_VINTR (1U << 4)
#define INTERCEPT3_IRET  (1U << 20)
#define EV_NMI           (2ULL << 8)    /* EVENTINJ type 2 */
#define INT_SHADOW       1ULL           /* VMCB_INT_STATE: STI / MOV SS shadow */
#define V_TPR      0xFULL
#define V_IRQ      (1ULL << 8)
#define V_PRIO     (0xFULL << 16)
#define V_IGN_TPR  (1ULL << 20)
#define RFLAGS_IF  (1ULL << 9)

#define PG 4096U
typedef u8 page_t[PG] __attribute__((aligned(PG)));

void svm_run(u64 vmcb_pa, struct arch_regs *r, u64 host_save_pa);

static page_t vmcb[NR_VMS][VCPUS_PER_VM];
const char x86_virt_name[] = "SVM";
bool x86_pi;                            /* no posted interrupts on SVM */
static page_t hsave[NR_CPUS], host_save[NR_CPUS];
/* Per pCPU, the vCPU of each VM it last entered: another vCPU of that VM
 * needs an ASID flush, even with other VMs' vCPUs run in between (their
 * ASIDs evict none of this one's entries). */
static const struct vcpu *last_entered[NR_CPUS][NR_VMS];
/* Each vCPU's NMI blocking, kept here as KVM does: without V_NMI the VMCB
 * holds none, and TCG's EVENTINJ sets none. `masked` from an injected NMI
 * until the first exit past the IRET the intercept caught at `iret_rip`,
 * or until a HLT exit. shortcut: QEMU's TCG never takes the IRET
 * intercept, so there only a HLT ends it and a vCPU that never halts takes
 * one NMI. The HLT exit ends it on real AMD hardware too: a guest halting
 * in its NMI handler (Linux's stop_this_cpu, crash_nmi_callback) can take
 * a second NMI there, which Linux's NMI entry tolerates as nesting. Use
 * V_NMI (CPUID 8000_000A EDX 25) where the CPU has it. */
struct svm_nmi {
    bool masked;
    bool iret;                          /* the IRET intercept was taken */
    u64 iret_rip;
};
static struct svm_nmi nmi_state[NR_VMS][VCPUS_PER_VM];
static u8 msrpm[2 * PG] __attribute__((aligned(PG)));
static u8 iopm[3 * PG] __attribute__((aligned(PG)));
/* NPT pages for every VM, roots included. One lock for the
 * shared pool, every table edit and every root read or write: create,
 * destroy, region edits and gpa2hpa may run on any pCPU. */
static u64 npt_mem[PG_POOL_PAGES * 512] __attribute__((aligned(PG)));
static struct pg_pool npt_pool;
static bool npt_pool_ready;
static struct spinlock npt_lock;
static u32 n_asids;
static bool nrips, flush_by_asid;

static inline u64 pa(const void *p) { return (u64)(uintptr_t)p; }

/* Let the guest read and write `msr` directly (two bits per MSR). */
static void msr_pass(u32 msr)
{
    u32 base = msr >= 0xC0010000U ? 0x1000U : msr >= 0xC0000000U ? 0x800U : 0U;
    u32 bit = (msr & 0x1FFFU) * 2U;

    msrpm[base + bit / 8U] &= (u8)~(3U << (bit % 8U));
}

void x86_virt_cpu_init(u32 pcpu)
{
    u32 a, b, c, d;

    x86_cpuid(0x80000001U, 0, &a, &b, &c, &d);
    bool svm = (c >> 2) & 1U, nx = (d >> 20) & 1U;

    x86_cpuid(0x8000000AU, 0, &a, &b, &c, &d);
    if (!svm || !nx || !(d & 1U) || b < 2U || (x86_rdmsr(MSR_VM_CR) & VM_CR_SVMDIS)) {
        printk("x86: SVM with NPT is not available\n");
        cpu_arch_halt();
    }
    /* NXE: nested walks take it from the host EFER, and NPT leaves use NX. */
    x86_wrmsr(MSR_EFER, x86_rdmsr(MSR_EFER) | EFER_SVME | EFER_NXE);
    /* The host PAT NPT leaves index (npt.h): the power-on value with entry
     * 1 WC instead of WT, written whole so a loader's PAT cannot change
     * entries 0 (WB) and 3 (UC). The host's own tables use entry 0 only. */
    x86_wrmsr(MSR_PAT, 0x0007040600070106ULL);
    x86_wrmsr(MSR_VM_HSAVE_PA, pa(hsave[pcpu]));
    /* FXSAVE / FXRSTOR then cover the XMM registers of the guests. */
    u64 cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4 | (1ULL << 9) | (1ULL << 10)));
    /* The host's FS/GS/TR/... as svm_run's VMLOAD restores them: GS base
     * is already this pCPU's slot. ponytail: captured once -- a later
     * change of the host's GS base, TR or STAR must VMSAVE again. */
    __asm__ volatile("vmsave %%rax" :: "a"(pa(host_save[pcpu])) : "memory");

    if (pcpu != 0U)
        return;
    n_asids = b;
    nrips = (d >> 3) & 1U;
    flush_by_asid = (d >> 6) & 1U;      /* CPUID 8000_000A EDX bit 6 */
    for (u32 i = 0; i < sizeof(msrpm); i++)
        msrpm[i] = 0xFF;
    /* State VMLOAD / VMSAVE switch: FS, GS, KernelGsBase, STAR..SFMASK,
     * SYSENTER_CS/ESP/EIP. */
    for (u32 m = 0xC0000100U; m <= 0xC0000102U; m++)
        msr_pass(m);
    for (u32 m = 0xC0000081U; m <= 0xC0000084U; m++)
        msr_pass(m);
    for (u32 m = 0x174U; m <= 0x176U; m++)
        msr_pass(m);
    for (u32 i = 0; i < sizeof(iopm); i++)
        iopm[i] = 0xFF;                 /* every port exits (and is emulated) */
    printk("x86: SVM on: NPT, %u ASIDs, NRIPS %u\n", (unsigned)n_asids, (unsigned)nrips);
}

_Static_assert(BOARD_IO_REQ_IPA % IO_REQ_PAGE_SIZE == 0U &&
               BOARD_IO_REQ_IPA >= BOARD_LINUX_RAM_IPA + BOARD_SERVICE_RAM_SIZE &&
               BOARD_IO_REQ_IPA + NR_VMS * IO_REQ_PAGE_SIZE <= VIOAPIC_GPA,
               "the io_req pages sit between the Service VM's RAM and the vIOAPIC");

/* A static VM's RAM, 2 MB pages from the pool; a post-launched VM starts
 * empty (its RAM is the device model's to map, ADR-0038), as on arm64. A
 * failure leaves nothing taken.
 * ponytail: ram_pa is fixed: mmu.c checks it is RAM in the memory map at
 * boot but does not place it from the map; do when a board's layout must
 * vary. Everything beyond RAM is mapped later through vm_arch_mem_region.
 * ponytail: the ASID is the slot's vmid (ADR-0037), unique
 * among the static vm_configs (a run-time configuration must be
 * checked too) and never recycled. Reusing it for a rebuilt VM is safe because its vCPUs are not
 * launched again without vcpu_arch_load flushing every ASID on their pinned
 * pCPU; an ASID allocator with generations is needed once VMs outnumber
 * ASIDs or vCPUs migrate. A VM's vCPUs share its ASID: siblings on one
 * pCPU are told apart by the ASID flush vcpu_arch_run asks for when the
 * entry changes vCPU of that VM (per-vCPU ASIDs would avoid it; no
 * allocator, no migration). That flush is not observable on QEMU TCG
 * (VMRUN's CR3 load flushes the TLB anyway), so real AMD hardware must
 * confirm it. */
int vm_arch_create(struct vm *m)
{
    const struct vm_config *cfg = m->config;
    u64 *root = NULL;
    int rc = -1;
    u32 bad_page = NR_VMS;

    /* RAM over the APIC pages would turn their accesses into memory. */
    if (cfg->arch.vmid == 0U || cfg->arch.vmid >= n_asids ||
        (cfg->mem_size != 0U && (vlapic_overlaps(cfg->mem_base, cfg->mem_size) ||
                                 vioapic_overlaps(cfg->mem_base, cfg->mem_size))))
        return -1;
    /* A shared ASID would let one VM hit the other's translations. */
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (i != m->id && vm_configs[i].arch.vmid == cfg->arch.vmid)
            return -1;
    if (x86_vm_boot_prepare(m) != 0)
        return -1;
    spin_lock(&npt_lock);
    if (!npt_pool_ready)
        npt_pool_ready = pg_pool_init(&npt_pool, npt_mem, PG_POOL_PAGES) == 0;
    if (npt_pool_ready)
        root = pg_pool_alloc(&npt_pool);
    if (root != NULL) {
        bool flush = false;

        rc = cfg->load_order != VM_LOAD_STATIC ? 0 :
             npt_map(&npt_fmt_svm, &npt_pool, root, cfg->mem_base, cfg->ram_pa,
                     cfg->mem_size, NPT_RW, &flush);
        /* the Service VM reaches every VM's io_req page at
         * BOARD_IO_REQ_IPA, as on arm64 (stage2.c); HC_IO_REQ_PAGE answers
         * from io_req_base_ipa.
         * ponytail: WB only on the NPT side -- the guest maps it UC-, since
         * CPUID hides MTRRs and Linux then assumes UC. Fine on QEMU; on real
         * AMD hardware or for io_req speed, report MTRRdefType=WB. */
        for (u32 i = 0; rc == 0 && vm_is_service(m) && i < (u32)NR_VMS; i++) {
            struct io_req_page *page = io_req_page_get(i);

            rc = page == NULL ? -1 :
                 npt_map(&npt_fmt_svm, &npt_pool, root,
                         (u64)BOARD_IO_REQ_IPA + (u64)i * IO_REQ_PAGE_SIZE,
                         pa(page), IO_REQ_PAGE_SIZE, NPT_RW | NPT_NX, &flush);
            if (rc != 0)
                bad_page = i;
        }
        if (rc != 0) {
            npt_teardown(&npt_pool, root);
            pg_pool_free(&npt_pool, root);
        }
    }
    if (rc == 0) {
        m->arch.npt_root = pa(root);    /* under the lock: gpa2hpa reads it there */
        if (vm_is_service(m))
            m->io_req_base_ipa = (u64)BOARD_IO_REQ_IPA;
    }
    spin_unlock(&npt_lock);
    if (bad_page < (u32)NR_VMS)
        printk("[hv] SVM: VM%u: io_req page %u not mapped\n", (unsigned)m->id, (unsigned)bad_page);
    if (rc != 0) {
        printk("[hv] SVM: VM%u: no nested page table\n", (unsigned)m->id);
        return rc;
    }
    if (x86_vm_pt_assign(m) != 0) {         /* its devices, last */
        (void)vm_arch_destroy(m);
        return -1;
    }
    return 0;
}

/* Every NPT page back to the pool. The VM is not running (ADR-0037), and
 * its stale TLB entries die at its vCPUs' next vcpu_arch_load. */
int vm_arch_destroy(struct vm *m)
{
    spin_lock(&npt_lock);
    u64 *root = (u64 *)(uintptr_t)m->arch.npt_root;

    if (root != NULL) {
        npt_teardown(&npt_pool, root);
        pg_pool_free(&npt_pool, root);
    }
    /* Before the unlock: a gpa2hpa on another pCPU must not walk freed
     * (perhaps already reused) pages. */
    m->arch.npt_root = 0;
    spin_unlock(&npt_lock);
    x86_vm_pt_release(m);
    return 0;
}

/* Memory-region edits on NPT. The target is paused and quiesced, or
 * CREATED (the hypercall layer checks), so no vCPU of it runs: a changed translation
 * only needs each vCPU's next VMRUN -- on its pinned pCPU -- to flush. */
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    /* UNMAP carries no attributes (prot 0, which has no R). */
    u64 attr = op == HC_MEM_OP_UNMAP ? 0U : npt_attr_from_prot(&npt_fmt_svm, prot);
    bool flush = false;
    int rc;

    /* The APIC pages must keep faulting, or their accesses would reach RAM. */
    if (attr == NPT_ATTR_INVALID || op > HC_MEM_OP_PROTECT ||
        (op != HC_MEM_OP_UNMAP && (vlapic_overlaps(ipa, len) || vioapic_overlaps(ipa, len))))
        return VM_MEM_EINVAL;
    spin_lock(&npt_lock);
    u64 *root = (u64 *)(uintptr_t)m->arch.npt_root;

    if (root == NULL)
        rc = NPT_EINVAL;
    else if (op == HC_MEM_OP_MAP)
        rc = npt_map(&npt_fmt_svm, &npt_pool, root, ipa, pa, len, attr, &flush);
    else if (op == HC_MEM_OP_UNMAP)
        rc = npt_unmap(&npt_fmt_svm, &npt_pool, root, ipa, len, &flush);
    else
        rc = npt_protect(&npt_fmt_svm, &npt_pool, root, ipa, len, attr, &flush);
    spin_unlock(&npt_lock);
    /* Failures too: a split may have happened before an ENOMEM. A vCPU
     * never reset has no VMCB (and gets TLB_CONTROL = 1 when it is). */
    if (flush)
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            if (m->vcpu[i].arch.vmcb != NULL)
                V8(m->vcpu[i].arch.vmcb, VMCB_TLB_CONTROL) = flush_by_asid ? 3U : 1U;
    if (rc == 0)
        return 0;
    return rc == NPT_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
}

/* Under the table lock: the target may be running, and destroy frees
 * pages this walk would follow. */
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    int rc;

    spin_lock(&npt_lock);
    rc = npt_lookup((const u64 *)(uintptr_t)m->arch.npt_root, gpa, pa);
    spin_unlock(&npt_lock);
    return rc == 0 ? 0 : VM_MEM_EINVAL;
}

u32 vm_arch_table_pages(u32 *total)
{
    /* Lockless sampling: the shell calls this from the console IRQ, and
     * other pCPUs update the pool under their table lock. */
    bool ready = __atomic_load_n(&npt_pool_ready, __ATOMIC_RELAXED);

    *total = ready ? npt_pool.npages : 0U;
    return ready ? __atomic_load_n(&npt_pool.used, __ATOMIC_RELAXED) : 0U;
}

int x86_gpa2hpa(struct vm *m, u64 gpa, bool write, u64 *hpa)
{
    int rc;

    spin_lock(&npt_lock);
    rc = npt_lookup_access(&npt_fmt_svm, (const u64 *)(uintptr_t)m->arch.npt_root, gpa, write,
                           hpa);
    spin_unlock(&npt_lock);
    return rc == 0 ? 0 : -1;
}

static void seg(u8 *vb, u32 off, u16 sel, u16 attr, u32 limit, u64 base)
{
    V16(vb, off) = sel;
    V16(vb, off + 2U) = attr;
    V32(vb, off + 4U) = limit;
    V64(vb, off + 8U) = base;
}

/* 32-bit flat protected mode, paging off: the Linux x86 32-bit boot
 * protocol's entry state (the Linux boot keeps it). */
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    u8 *vb = vmcb[v->owner->id][v->vcpu_idx];

    v->arch.vmcb = vb;
    __builtin_memset(vb, 0, PG);
    nmi_state[v->owner->id][v->vcpu_idx] = (struct svm_nmi){ 0 };
    V32(vb, VMCB_INTERCEPT_EXC) = INTERCEPT_EXC;
    V32(vb, VMCB_INTERCEPT3) = INTERCEPT3;
    V32(vb, VMCB_INTERCEPT4) = INTERCEPT4;
    V64(vb, VMCB_IOPM_PA) = pa(iopm);
    V64(vb, VMCB_MSRPM_PA) = pa(msrpm);
    V32(vb, VMCB_ASID) = cfg->arch.vmid;
    V8(vb, VMCB_TLB_CONTROL) = 1;
    V64(vb, VMCB_VINTR) = 1ULL << 24;                   /* V_INTR_MASKING */
    V64(vb, VMCB_NP_ENABLE) = 1;
    V64(vb, VMCB_N_CR3) = v->owner->arch.npt_root;

    seg(vb, VMCB_CS, 0x10, 0x0C9B, 0xFFFFFFFFU, 0);     /* 32-bit code, G, D */
    seg(vb, VMCB_DS, 0x18, 0x0C93, 0xFFFFFFFFU, 0);
    seg(vb, VMCB_ES, 0x18, 0x0C93, 0xFFFFFFFFU, 0);
    seg(vb, VMCB_SS, 0x18, 0x0C93, 0xFFFFFFFFU, 0);
    seg(vb, VMCB_FS, 0x18, 0x0C93, 0xFFFFFFFFU, 0);
    seg(vb, VMCB_GS, 0x18, 0x0C93, 0xFFFFFFFFU, 0);
    seg(vb, VMCB_LDTR, 0, 0x0082, 0, 0);
    seg(vb, VMCB_TR, 0, 0x008B, 0x67, 0);
    /* ponytail: no GDT behind the flat selectors. boot.rst asks for one
     * with 0x10 / 0x18; Linux's 32-bit entry loads its own before reloading
     * a segment, and so does every test guest. Give it a GDT in guest RAM
     * if another loader target reloads a segment first. */
    seg(vb, VMCB_GDTR, 0, 0, 0, 0);
    seg(vb, VMCB_IDTR, 0, 0, 0, 0);
    V64(vb, VMCB_EFER) = EFER_SVME;                     /* VMRUN requires it */
    V64(vb, VMCB_CR0) = 0x31;                           /* PE ET NE */
    V64(vb, VMCB_DR6) = 0xFFFF0FF0ULL;
    V64(vb, VMCB_DR7) = 0x400;
    V64(vb, VMCB_RFLAGS) = 0x2;
    V64(vb, VMCB_RIP) = cfg->entry;
    V64(vb, VMCB_G_PAT) = 0x0007040600070406ULL;

    x86_vcpu_reset(v, cfg);
}

void vcpu_arch_destroy(struct vcpu *v)
{
    if (v->arch.vmcb != NULL)
        __builtin_memset(v->arch.vmcb, 0, PG);
    nmi_state[v->owner->id][v->vcpu_idx] = (struct svm_nmi){ 0 };
    x86_vcpu_destroy(v);
}

void vcpu_arch_load(struct vcpu *v)
{
    V8(v->arch.vmcb, VMCB_TLB_CONTROL) = 1;             /* no FlushByAsid on TCG */
    x86_fx_load(v);
    x86_dr_load(v);
}

void vcpu_arch_resume(struct vcpu *v)
{
    x86_fx_load(v);
    x86_dr_load(v);
}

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

/* ponytail: overwrites EVENTINJ, so a #DB / #AC raised while delivering an
 * event drops the event re-injected from EXITINTINFO (an interrupt then
 * stays in service with no handler run). Queue both as KVM does if a guest
 * ever meets it; nothing else injects. */
static void inject(u8 *vb, u64 vector, bool errcode)
{
    V64(vb, VMCB_EVENTINJ) = vector | EV_EXCEPT | EV_VALID | (errcode ? EV_ERRCODE : 0U);
}

/* Past an emulated instruction: an STI / MOV SS shadow ends with it. */
static void rip_to(u8 *vb, u64 rip)
{
    V64(vb, VMCB_RIP) = rip;
    V64(vb, VMCB_INT_STATE) &= ~1ULL;
}

static void skip(u8 *vb, u64 len)
{
    rip_to(vb, nrips ? V64(vb, VMCB_NRIP) : V64(vb, VMCB_RIP) + len);
}

/* Stop only this vCPU (as arm64's park_current_vcpu): the pCPU keeps
 * scheduling everyone else. */
static void park(struct vcpu *v, u8 *vb, u64 code)
{
    printk("[hv] SVM exit 0x%lx: vm=%u vcpu=%u rip=0x%lx info1=0x%lx info2=0x%lx: vCPU parked\n",
           code, (unsigned)v->owner->id, (unsigned)v->vcpu_idx, V64(vb, VMCB_RIP),
           V64(vb, VMCB_EXITINFO1), V64(vb, VMCB_EXITINFO2));
    (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
}

/* common/vendor.h's guest state, from the VMCB. */
u64  x86_guest_rip(struct vcpu *v)                { return V64(v->arch.vmcb, VMCB_RIP); }
void x86_guest_set_rip(struct vcpu *v, u64 rip)   { rip_to(v->arch.vmcb, rip); }
void x86_guest_skip(struct vcpu *v, u32 len)      { skip(v->arch.vmcb, len); }
u64  x86_guest_rax(struct vcpu *v)                { return V64(v->arch.vmcb, VMCB_RAX); }
void x86_guest_set_rax(struct vcpu *v, u64 val)   { V64(v->arch.vmcb, VMCB_RAX) = val; }
u64  x86_guest_rsp(struct vcpu *v)                { return V64(v->arch.vmcb, VMCB_RSP); }
void x86_guest_set_rsp(struct vcpu *v, u64 val)   { V64(v->arch.vmcb, VMCB_RSP) = val; }
u32  x86_guest_cpl(struct vcpu *v)                { return V8(v->arch.vmcb, VMCB_CPL); }
u64  x86_guest_pat(struct vcpu *v)                { return V64(v->arch.vmcb, VMCB_G_PAT); }
void x86_guest_set_pat(struct vcpu *v, u64 pat)   { V64(v->arch.vmcb, VMCB_G_PAT) = pat; }

void x86_guest_inject(struct vcpu *v, u32 vector, bool errcode)
{
    inject(v->arch.vmcb, vector, errcode);
}

u64 x86_guest_rflags(struct vcpu *v)
{
    return v->arch.vmcb != NULL ? V64(v->arch.vmcb, VMCB_RFLAGS) : 0U;
}

void x86_guest_set_rflags(struct vcpu *v, u64 val) { V64(v->arch.vmcb, VMCB_RFLAGS) = val; }

/* The guest's EFER hides SVME, which VMRUN needs on. CS attributes are
 * packed: L is bit 9, D bit 10. */
void x86_guest_ctl(struct vcpu *v, struct x86_guest_ctl *c)
{
    u8 *vb = v->arch.vmcb;
    u16 cs = V16(vb, VMCB_CS + 2U);

    c->cr0 = V64(vb, VMCB_CR0);
    c->cr3 = V64(vb, VMCB_CR3);
    c->cr4 = V64(vb, VMCB_CR4);
    c->efer = V64(vb, VMCB_EFER) & ~EFER_SVME;
    c->cs_base = V64(vb, VMCB_CS + 8U);
    c->cs_l = (cs & (1U << 9)) != 0U;
    c->cs_d = (cs & (1U << 10)) != 0U;
}

/* LMA belongs to the CPU; SVME stays on (VMRUN requires it). */
void x86_guest_set_efer(struct vcpu *v, u64 efer)
{
    u8 *vb = v->arch.vmcb;

    V64(vb, VMCB_EFER) = (efer & ~EFER_LMA) | (V64(vb, VMCB_EFER) & EFER_LMA) | EFER_SVME;
}

void x86_guest_sipi(struct vcpu *v, u32 vector)
{
    u8 *vb = v->arch.vmcb;

    seg(vb, VMCB_CS, (u16)(vector << 8), 0x009B, 0xFFFF, (u64)vector << 12);
    for (u32 s = VMCB_ES; s <= VMCB_GS; s += 0x10U)     /* ES CS SS DS FS GS */
        if (s != VMCB_CS)
            seg(vb, s, 0, 0x0093, 0xFFFF, 0);
    seg(vb, VMCB_GDTR, 0, 0, 0xFFFF, 0);
    seg(vb, VMCB_IDTR, 0, 0, 0xFFFF, 0);
    V64(vb, VMCB_CR0) = 0x10;                           /* ET: real mode */
    V64(vb, VMCB_RIP) = 0;
}

/* Before entry: an interrupt the guest can take now goes in EVENTINJ; one
 * it cannot take yet opens the interrupt window -- V_IRQ with the VINTR
 * intercept, so the virtual interrupt itself is never delivered: the
 * window exit brings the guest back here to inject (KVM without AVIC).
 * Guest GIF is always 1 (CLGI / STGI raise #UD). V_TPR mirrors TPR, as
 * CR8 writes land there. */
static void irq_flush(struct vcpu *v, u8 *vb)
{
    struct x86_vlapic *l = x86_vlapic(v);
    u64 vi = (V64(vb, VMCB_VINTR) & ~(V_TPR | V_IRQ | V_PRIO | V_IGN_TPR)) | (l->tpr >> 4);
    bool window;
    struct svm_nmi *n = &nmi_state[v->owner->id][v->vcpu_idx];

    if (n->iret && V64(vb, VMCB_RIP) != n->iret_rip) {
        *n = (struct svm_nmi){ 0 };     /* the handler's IRET has run */
    }
    /* Before the vLAPIC's: an injected NMI fills the slot, its vector waits.
     * A blocked one waits for the next exit: no NMI window without V_NMI. */
    if (x86_nmi_flush(v, n->masked, (V64(vb, VMCB_INT_STATE) & INT_SHADOW) != 0U,
                      (V64(vb, VMCB_EVENTINJ) & EV_VALID) != 0U) == VLAPIC_NMI_INJECT) {
        V64(vb, VMCB_EVENTINJ) = X86_NMI_VECTOR | EV_NMI | EV_VALID;
        V32(vb, VMCB_INTERCEPT3) |= INTERCEPT3_IRET;
        n->masked = true;
    }
    int vec = vlapic_flush(l, (V64(vb, VMCB_RFLAGS) & RFLAGS_IF) != 0U,
                           (V64(vb, VMCB_INT_STATE) & 1U) != 0U,
                           (V64(vb, VMCB_EVENTINJ) & EV_VALID) != 0U, &window);

    if (vec >= 0)
        V64(vb, VMCB_EVENTINJ) = (u64)vec | EV_VALID;   /* type 0: INTR */
    if (window) {
        vi |= V_IRQ | V_PRIO | V_IGN_TPR;
        V32(vb, VMCB_INTERCEPT3) |= INTERCEPT3_VINTR;
    } else {
        V32(vb, VMCB_INTERCEPT3) &= ~INTERCEPT3_VINTR;
    }
    V64(vb, VMCB_VINTR) = vi;
}

/*
 * Port I/O. EXITINFO1: TYPE (bit 0, 1 = IN), STR (2), REP (3),
 * SZ8 / SZ16 / SZ32 (4-6), port (16-31); EXITINFO2 is the next RIP (a
 * single-step #DB is lost, as with skip()). The access itself is
 * x86_exit_pio's.
 */
static void do_ioio(struct vcpu *v, u8 *vb)
{
    u64 info = V64(vb, VMCB_EXITINFO1);
    struct mmio_access acc = {
        .addr = info >> 16 & 0xFFFFU,
        .size = (u8)(info >> 4 & 7U),                   /* 1, 2 or 4 */
        .is_write = (info & 1U) == 0U,
    };

    if ((info & 0xCU) != 0U || (acc.size != 1U && acc.size != 2U && acc.size != 4U)) {
        printk("[hv] SVM IOIO: VM%u port 0x%lx info=0x%lx rip=0x%lx: string / REP I/O refused, vCPU parked\n",
               (unsigned)v->owner->id, acc.addr, info, V64(vb, VMCB_RIP));
        (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
        return;
    }
    /* Past the instruction before anything can block the vCPU on it. */
    rip_to(vb, V64(vb, VMCB_EXITINFO2));
    x86_exit_pio(v, &acc);
}

/* NPF EXITINFO1 */
#define PF_P     (1ULL << 0)
#define PF_RW    (1ULL << 1)
#define PF_ID    (1ULL << 4)                            /* an instruction fetch */
#define PF_FINAL (1ULL << 32)                           /* the final GPA, not a guest table */

void vcpu_arch_run(struct vcpu *v)
{
    u8 *vb = v->arch.vmcb;

    if (x86_init_take(v))
        return;
    irq_flush(v, vb);
    u32 pc = current_vcpu_id();
    const struct vcpu **last = &last_entered[pc][v->owner->id];

    /* A sibling ran here under the same ASID. A flush already asked for
     * (vcpu_arch_load, vm_arch_mem_region) is at least as strong: keep it. */
    if ((*last != v) && (*last != NULL) && (V8(vb, VMCB_TLB_CONTROL) == 0U)) {
        V8(vb, VMCB_TLB_CONTROL) = flush_by_asid ? 3U : 1U;
    }
    *last = v;
    svm_run(pa(vb), &v->regs, pa(host_save[pc]));
    V8(vb, VMCB_TLB_CONTROL) = 0;
    /* A CR8 write changed V_TPR (TPR[3:0] is lost, as with CR8 itself; a
     * write of the same class keeps them). ponytail: lowering TPR by CR8
     * does not exit, so an interrupt it unblocks waits for the next exit (a
     * quantum at most); if a guest relies on it, open the window with
     * V_IGN_TPR = 0 and V_INTR_PRIO = the blocked class while TPR is all
     * that blocks it (the ADR-0033 form), or intercept CR8 writes. */
    struct x86_vlapic *lap = x86_vlapic(v);

    if ((V64(vb, VMCB_VINTR) & V_TPR) != lap->tpr >> 4)
        lap->tpr = (u32)(V64(vb, VMCB_VINTR) & V_TPR) << 4;
    /* An event being delivered when the exit came is in EXITINTINFO:
     * deliver it again -- interrupts, NMIs and hardware exceptions. INTn,
     * #BP and #OF are not: RIP is still at their instruction, which
     * raises them again when it re-executes. */
    u64 ii = V64(vb, VMCB_EXITINTINFO);
    u64 type = (ii >> 8) & 7U, vec = ii & 0xFFU;

    if ((ii & EV_VALID) && (type == 0U || type == 2U ||
                            (type == 3U && vec != 3U && vec != 4U)))
        V64(vb, VMCB_EVENTINJ) = ii;

    u64 code = V64(vb, VMCB_EXITCODE);
    u32 *ex = v->stats.exits;

    trace_2l(TRACE_VM_EXIT, code, V64(vb, VMCB_RIP));

    switch (code) {
    case SVM_EXIT_INTR:
        /* The physical interrupt is still pending: take it here. */
        __asm__ volatile("sti; nop; cli" ::: "memory");
        break;
    case SVM_EXIT_VINTR:
        /* The window opened: irq_flush injects at the next entry. */
        break;
    case SVM_EXIT_NMI:
        /* Already delivered to the host at STGI: vector 2, which
         * x86_exception reports as an EXCEPTION and halts on. */
        break;
    case SVM_EXIT_EXC(1):
        ex[VCPU_EXIT_OTHER]++;
        /* #DB delivery clears GD (SDM 17.2.4, as KVM's injection does);
         * the VMCB's DR6 is already the guest's. TCG clears it before the
         * intercept, real AMD may not: idempotent either way. */
        V64(vb, VMCB_DR7) &= ~(1ULL << 13);
        inject(vb, 1, false);
        break;
    case SVM_EXIT_EXC(17):
        ex[VCPU_EXIT_OTHER]++;
        inject(vb, 17, true);                           /* error code 0 */
        break;
    case SVM_EXIT_VMMCALL:
        ex[VCPU_EXIT_HVC]++;
        x86_exit_hypercall(v);
        break;
    case SVM_EXIT_CPUID:
        ex[VCPU_EXIT_SYS]++;
        x86_exit_cpuid(v);
        break;
    case SVM_EXIT_MSR:
        ex[VCPU_EXIT_SYS]++;
        x86_exit_msr(v, (V64(vb, VMCB_EXITINFO1) & 1U) != 0U);
        break;
    case SVM_EXIT_IRET:
        /* Taken before the IRET runs: blocking ends once RIP has left it. */
        V32(vb, VMCB_INTERCEPT3) &= ~INTERCEPT3_IRET;
        nmi_state[v->owner->id][v->vcpu_idx].iret = true;
        nmi_state[v->owner->id][v->vcpu_idx].iret_rip = V64(vb, VMCB_RIP);
        break;
    case SVM_EXIT_HLT:
        /* the shortcut at nmi_state: taken as outside an NMI handler */
        nmi_state[v->owner->id][v->vcpu_idx] = (struct svm_nmi){ 0 };
        ex[VCPU_EXIT_WFX]++;
        x86_exit_hlt(v);
        break;
    case SVM_EXIT_VMRUN: case SVM_EXIT_VMLOAD: case SVM_EXIT_VMSAVE:
    case SVM_EXIT_STGI: case SVM_EXIT_CLGI: case SVM_EXIT_SKINIT:
    case SVM_EXIT_INVLPGA: case SVM_EXIT_INVD: case SVM_EXIT_MONITOR:
    case SVM_EXIT_MWAIT: case SVM_EXIT_XSETBV:
        ex[VCPU_EXIT_OTHER]++;
        inject(vb, 6, false);                           /* #UD: not offered */
        break;
    case SVM_EXIT_IOIO:
        ex[VCPU_EXIT_DABT]++;
        do_ioio(v, vb);
        break;
    case SVM_EXIT_NPF:
        ex[VCPU_EXIT_DABT]++;
        /* a device's GPA is never mapped, so it faults not-present. */
        /* Not while delivering an event: RIP is then the interrupted
         * instruction, not the access (a stack or IDT on a device GPA). */
        if ((V64(vb, VMCB_EXITINFO1) & (PF_P | PF_ID | PF_FINAL)) == PF_FINAL &&
            (V64(vb, VMCB_EXITINTINFO) & EV_VALID) == 0U &&
            x86_mmio_claims(v, V64(vb, VMCB_EXITINFO2))) {
            x86_exit_mmio(v, V64(vb, VMCB_EXITINFO2), (V64(vb, VMCB_EXITINFO1) & PF_RW) != 0U);
            break;
        }
        /* Any other GPA of a VM without a device model, or a write / fetch
         * the NPT forbids: the guest's own fault stops its vCPU, as an
         * unhandled abort does on arm64. */
        printk("[hv] SVM NPF: VM%u gpa=0x%lx info=0x%lx rip=0x%lx vcpu=%u: vCPU parked\n",
               (unsigned)v->owner->id, V64(vb, VMCB_EXITINFO2), V64(vb, VMCB_EXITINFO1),
               V64(vb, VMCB_RIP), (unsigned)v->vcpu_idx);
        (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
        break;
    default:                                            /* SHUTDOWN, INVALID, ... */
        ex[VCPU_EXIT_OTHER]++;
        park(v, vb, code);
        break;
    }
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AMD SVM backend (HV-052): per-pCPU enable, the NPT (npt.c), the VMCB, the
 * vcpu_arch_* run hooks and exit dispatch. Every exit returns to sched_loop;
 * a vCPU still RUNNING is re-entered by its fast path.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <sched.h>
#include <vm.h>
#include <vm_config.h>
#include <vcpu_state.h>
#include <hypercall.h>
#include <vm_mem.h>
#include <pgpool.h>
#include <spinlock.h>
#include <mmio.h>
#include <hv_timer.h>
#include <virq.h>
#include <io_req.h>
#include <board.h>
#include "../common/x86.h"
#include "../common/instr_emul.h"
#include "../common/guest_fetch.h"
#include "../common/vlapic.h"
#include "../common/vioapic.h"
#include "../common/io_fwd.h"
#include "../guest/x86_boot.h"

_Static_assert(X86_BOOT_GSI_MAX == VIOAPIC_PINS, "the DSDT's GSIs are the vIOAPIC's pins");
#ifdef CONFIG_X86_MMIO_TESTDEV
#include "mmio_testdev.h"
#endif
#include "npt.h"
#include "vmcb.h"

#define MSR_EFER        0xC0000080U
#define MSR_PAT         0x00000277U
#define MSR_TSC_DEADLINE 0x000006E0U
#define MSR_APIC_BASE   0x0000001BU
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
#define V_TPR      0xFULL
#define V_IRQ      (1ULL << 8)
#define V_PRIO     (0xFULL << 16)
#define V_IGN_TPR  (1ULL << 20)
#define RFLAGS_IF  (1ULL << 9)

#define PG 4096U
typedef u8 page_t[PG] __attribute__((aligned(PG)));

void svm_run(u64 vmcb_pa, struct arch_regs *r, u64 host_save_pa);

static page_t vmcb[NR_VMS][VCPUS_PER_VM];
static struct x86_vlapic vlapic[NR_VMS][VCPUS_PER_VM];
/* One I/O APIC per VM (HV-042/AMD D); the lock guards its RTEs against
 * raises from any pCPU and the guest's own accesses. Taken only with host
 * interrupts masked (exits, interrupt context), and never across a virq
 * call or a wake / kick. */
static struct vioapic vioapic[NR_VMS];
static struct spinlock vioapic_lock[NR_VMS] = { [0 ... NR_VMS - 1] = SPINLOCK_INIT };
/* Each vCPU's LAPIC timer on its affinity pCPU's hv_timer queue; never
 * re-initialised (it may be queued). `lock`: the callback changes the
 * vLAPIC on that pCPU while a paused VM is reset or destroyed from another
 * (pausing stops vCPUs, not their pCPU's timer interrupt). Its own exits
 * need no lock: same pCPU, interrupts masked, never during a reset. */
struct lapic_timer {
    struct hv_timer t;
    struct spinlock lock;
};
#define LAPIC_MIN_PERIOD_US 500U        /* ACRN MIN_TIMER_PERIOD_US */
/* A halted v leaves HLT for an interrupt it can take now: one its vLAPIC
 * would deliver, with guest IF = 1 (no wake for a masked one, as on
 * hardware). Stable while v is BLOCKED; a remote reader racing a wake of
 * v at worst calls sched_wake on a vCPU no longer BLOCKED (a no-op) or
 * skips one whose flush after LOAD sees the IRR bit: harmless. */
static bool irq_wakeable(struct vcpu *v)
{
    return vlapic_pending(&vlapic[v->owner->id][v->vcpu_idx]) >= 0 && v->arch.vmcb != NULL &&
           (V64(v->arch.vmcb, VMCB_RFLAGS) & RFLAGS_IF) != 0U;
}

static void lapic_timer_fire(struct hv_timer *t);
static void lapic_timer_sync(struct vcpu *v);
static void send_ipi(struct vcpu *v);
static void apic_result(struct vcpu *v, int rc);
static struct lapic_timer lapic_timer[NR_VMS][VCPUS_PER_VM] = {
    [0 ... NR_VMS - 1] = { [0 ... VCPUS_PER_VM - 1] = {
        .t = { .fn = lapic_timer_fire, .pcpu = HV_TIMER_IDLE },
        .lock = SPINLOCK_INIT } },
};
static page_t hsave[NR_CPUS], host_save[NR_CPUS];
static u8 msrpm[2 * PG] __attribute__((aligned(PG)));
static u8 iopm[3 * PG] __attribute__((aligned(PG)));
/* NPT pages for every VM (HV-045/AMD), roots included. One lock for the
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
        iopm[i] = 0xFF;                 /* every port exits (HV-053 emulates) */
    printk("x86: SVM on: NPT, %u ASIDs, NRIPS %u\n", (unsigned)n_asids, (unsigned)nrips);
}

_Static_assert(BOARD_IO_REQ_IPA % IO_REQ_PAGE_SIZE == 0U &&
               BOARD_IO_REQ_IPA >= BOARD_LINUX_RAM_IPA + BOARD_SERVICE_RAM_SIZE &&
               BOARD_IO_REQ_IPA + NR_VMS * IO_REQ_PAGE_SIZE <= VIOAPIC_GPA,
               "the io_req pages sit between the Service VM's RAM and the vIOAPIC");

/* A static VM's RAM, 2 MB pages from the pool; a post-launched VM starts
 * empty (its RAM is the device model's to map, ADR-0038), as on arm64. A
 * failure leaves nothing taken.
 * ponytail: ram_pa is trusted (not checked against RAM / e820); everything
 * beyond RAM is mapped later through vm_arch_mem_region.
 * ponytail: the ASID is the slot's vmid (ADR-0037, HV-045/AMD), unique
 * among the static vm_configs (a run-time configuration, DM-004, must be
 * checked too) and never recycled. Reusing it for a rebuilt VM is safe because its vCPUs are not
 * launched again without vcpu_arch_load flushing every ASID on their pinned
 * pCPU; an ASID allocator with generations is needed once VMs outnumber
 * ASIDs or vCPUs migrate. A VM's vCPUs share its ASID, and vcpu_arch_resume
 * does not flush, so they must not share a pCPU: start_ap refuses an AP
 * pinned where a sibling runs (per-vCPU ASIDs or a flush lift that). */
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
        if (&vm_configs[i] != cfg && vm_configs[i].arch.vmid == cfg->arch.vmid)
            return -1;
    /* A Linux VM (HV-054): lay out its boot from the images QEMU's loader
     * staged in its RAM (identity-mapped, so ram_pa is a host pointer).
     * shortcut: vm_reset does not rebuild, and a VM re-created after
     * hc_vm_destroy rebuilds from RAM its last run wrote (bounded, it only
     * spoils its own boot). A Linux VM that resets itself (port 0xCF9)
     * stays stopped; restarting it needs the images from outside any VM
     * (the device model, AMD-DM). */
    if (cfg->load_order == VM_LOAD_STATIC && cfg->arch.bootinfo_ipa != 0U) {
        /* shortcut: one command line for every Linux VM; move it into
         * vm_config_arch when two VMs differ. */
        const struct x86_boot_cfg bc = {
            .ram_size = cfg->mem_size, .bzimage_gpa = X86_BOOT_BZIMAGE_GPA,
            .initrd_gpa = X86_BOOT_INITRD_GPA, .initrd_size = X86_BOOT_INITRD_MAX,
            .ncpus = VCPUS_PER_VM, .tsc_khz = cpu_arch_timer_freq() / 1000U, .vm_id = m->id,
            .upcall_gsi = cfg->upcall_irq,
            .cmdline = X86_BOOT_LINUX_CMDLINE,
        };
        int b = cfg->mem_base != 0U || cfg->entry != X86_BOOT_KERNEL_GPA ||
                cfg->arch.bootinfo_ipa != X86_BOOT_PARAMS_GPA ? -4 :
                x86_boot_build((u8 *)cfg->ram_pa, &bc);

        if (b != 0) {
            printk("[hv] SVM: VM%u: no Linux to boot (%d)\n", (unsigned)m->id, b);
            return -1;
        }
    }
    spin_lock(&npt_lock);
    if (!npt_pool_ready)
        npt_pool_ready = pg_pool_init(&npt_pool, npt_mem, PG_POOL_PAGES) == 0;
    if (npt_pool_ready)
        root = pg_pool_alloc(&npt_pool);
    if (root != NULL) {
        bool flush = false;

        rc = cfg->load_order != VM_LOAD_STATIC ? 0 :
             npt_map(&npt_pool, root, cfg->mem_base, cfg->ram_pa, cfg->mem_size,
                     NPT_RW, &flush);
        /* DM-004/AMD: the Service VM reaches every VM's io_req page at
         * BOARD_IO_REQ_IPA, as on arm64 (stage2.c); HC_IO_REQ_PAGE answers
         * from io_req_base_ipa.
         * ponytail: WB only on the NPT side -- the guest maps it UC-, since
         * CPUID hides MTRRs and Linux then assumes UC. Fine on QEMU; on real
         * AMD hardware or for io_req speed, report MTRRdefType=WB. */
        for (u32 i = 0; rc == 0 && vm_is_service(m) && i < (u32)NR_VMS; i++) {
            struct io_req_page *page = io_req_page_get(i);

            rc = page == NULL ? -1 :
                 npt_map(&npt_pool, root, (u64)BOARD_IO_REQ_IPA + (u64)i * IO_REQ_PAGE_SIZE,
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
    if (rc != 0)
        printk("[hv] SVM: VM%u: no nested page table\n", (unsigned)m->id);
    return rc;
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
    return 0;
}

/* HSM-004 on NPT (HV-046/AMD). The target is paused and quiesced, or
 * CREATED (the hypercall layer checks), so no vCPU of it runs: a changed translation
 * only needs each vCPU's next VMRUN -- on its pinned pCPU -- to flush. */
int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    /* UNMAP carries no attributes (prot 0, which has no R). */
    u64 attr = op == HC_MEM_OP_UNMAP ? 0U : npt_attr_from_prot(prot);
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
        rc = npt_map(&npt_pool, root, ipa, pa, len, attr, &flush);
    else if (op == HC_MEM_OP_UNMAP)
        rc = npt_unmap(&npt_pool, root, ipa, len, &flush);
    else
        rc = npt_protect(&npt_pool, root, ipa, len, attr, &flush);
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

static void seg(u8 *vb, u32 off, u16 sel, u16 attr, u32 limit, u64 base)
{
    V16(vb, off) = sel;
    V16(vb, off + 2U) = attr;
    V32(vb, off + 4U) = limit;
    V64(vb, off + 8U) = base;
}

/* 32-bit flat protected mode, paging off: the Linux x86 32-bit boot
 * protocol's entry state (HV-054 keeps it). */
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    u8 *vb = vmcb[v->owner->id][v->vcpu_idx];

    v->arch.vmcb = vb;
    __builtin_memset(vb, 0, PG);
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

    __builtin_memset(&v->regs, 0, sizeof(v->regs));
    v->regs.gpr[X86_RSI] = cfg->arch.bootinfo_ipa;
    struct lapic_timer *lt = &lapic_timer[v->owner->id][v->vcpu_idx];

    spin_lock(&lt->lock);
    hv_timer_del(&lt->t);
    vlapic_reset(&vlapic[v->owner->id][v->vcpu_idx], v->vcpu_idx,
                 cpu_arch_timer_freq() * LAPIC_MIN_PERIOD_US / 1000000U);
    spin_unlock(&lt->lock);
    /* The VM's I/O APIC resets with its boot vCPU (vm_create, vm_reset). */
    if (v->vcpu_idx == 0U) {
        spin_lock(&vioapic_lock[v->owner->id]);
        vioapic_reset(&vioapic[v->owner->id]);
        spin_unlock(&vioapic_lock[v->owner->id]);
    }
    __builtin_memset(v->arch.fx, 0, sizeof(v->arch.fx));
    *(u16 *)&v->arch.fx[0] = 0x037F;                    /* FCW */
    *(u32 *)&v->arch.fx[24] = 0x1F80;                   /* MXCSR */
    if (v->vcpu_idx == 0U)                              /* an AP prints its SIPI */
        printk("SVM: launching VMID=%u entry=0x%lx\n", (unsigned)cfg->arch.vmid, cfg->entry);
}

void vcpu_arch_destroy(struct vcpu *v)
{
    if (v->arch.vmcb != NULL)
        __builtin_memset(v->arch.vmcb, 0, PG);
    struct lapic_timer *lt = &lapic_timer[v->owner->id][v->vcpu_idx];

    spin_lock(&lt->lock);                   /* see struct lapic_timer */
    hv_timer_del(&lt->t);
    __builtin_memset(&vlapic[v->owner->id][v->vcpu_idx], 0, sizeof(struct x86_vlapic));
    spin_unlock(&lt->lock);
    __builtin_memset(&v->regs, 0, sizeof(v->regs));
    __builtin_memset(v->arch.fx, 0, sizeof(v->arch.fx));
}

static void fx_save(struct vcpu *v) { __asm__ volatile("fxsaveq %0" : "=m"(v->arch.fx)); }
static void fx_load(struct vcpu *v) { __asm__ volatile("fxrstorq %0" :: "m"(v->arch.fx)); }

void vcpu_arch_load(struct vcpu *v)
{
    V8(v->arch.vmcb, VMCB_TLB_CONTROL) = 1;             /* no FlushByAsid on TCG */
    fx_load(v);
}

void vcpu_arch_resume(struct vcpu *v) { fx_load(v); }
void vcpu_arch_put(struct vcpu *v)    { fx_save(v); }
void vcpu_arch_block(struct vcpu *v)  { fx_save(v); }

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

/* MCE, MTRR, MCA: their MSRs are not emulated, and Linux treats a #GP on
 * the machine-check ones as fatal ("MCA architectural violation"). */
#define CPUID_NO_MSRS ((1U << 7) | (1U << 12) | (1U << 14))
#define MSR_K8_INT_PENDING_MSG 0xC0010055U
/* APIC ID bits for VCPUS_PER_VM cores: order(VCPUS_PER_VM). */
#define TOPO_CORE_SHIFT (VCPUS_PER_VM > 1 ? 32U - (u32)__builtin_clz(VCPUS_PER_VM - 1U) : 0U)

static void do_cpuid(struct vcpu *v, u8 *vb)
{
    u32 leaf = (u32)V64(vb, VMCB_RAX), sub = (u32)v->regs.gpr[X86_RCX];
    u32 a, b, c, d;

    x86_cpuid(leaf, sub, &a, &b, &c, &d);
    if (leaf == 1U) {
        c |= 1U << 31;                                  /* hypervisor present */
        /* MONITOR, VMX, XSAVE, OSXSAVE, AVX: not offered (HV-052). */
        c &= ~((1U << 3) | (1U << 5) | (1U << 26) | (1U << 27) | (1U << 28));
        c |= (1U << 21) | (1U << 24);                   /* x2APIC, TSC-deadline: the vLAPIC's */
        /* initial APIC ID; one package of VCPUS_PER_VM cores (HTT) */
        b = (b & 0x0000FFFFU) | ((u32)VCPUS_PER_VM << 16) | (v->vcpu_idx << 24);
        d = (d & ~CPUID_NO_MSRS) | (1U << 28);
    } else if (leaf == 0x80000001U) {
        /* SVM; NodeId (its MSR is not emulated); TOPOEXT (0x8000001E) */
        c &= ~((1U << 2) | (1U << 19) | (1U << 22));
        d &= ~CPUID_NO_MSRS;                            /* AMD mirrors them here */
    } else if (leaf == 0x80000008U) {
        c = (c & ~0xF0FFU) | (VCPUS_PER_VM - 1U);       /* NC: cores - 1 */
    } else if (leaf == 7U && sub == 0U) {
        b &= ~((1U << 5) | (1U << 16) | (1U << 17) | (1U << 21) | (1U << 26) |
               (1U << 27) | (1U << 28) | (1U << 30) | (1U << 31));   /* AVX2, AVX-512 */
    } else if (leaf == 6U) {
        a |= 1U << 2;               /* ARAT: the vLAPIC timer runs in every C-state */
    } else if (leaf == 0xBU || leaf == 0x1FU) {
        /* Levels: SMT (one thread), then core (VCPUS_PER_VM); then none. */
        a = sub == 1U ? TOPO_CORE_SHIFT : 0U;
        b = sub == 0U ? 1U : sub == 1U ? VCPUS_PER_VM : 0U;
        c = sub < 2U ? sub | ((sub + 1U) << 8) : sub & 0xFFU;
        d = v->vcpu_idx;                                /* x2APIC ID */
    } else if (leaf == 0xDU || leaf == 0x8000000AU || leaf == 0x80000026U ||
               (leaf >> 8) == 0x400000U) {
        /* XSAVE, SVM, the host's extended topology, no hypervisor signature yet */
        a = b = c = d = 0;
    }
    V64(vb, VMCB_RAX) = a;
    v->regs.gpr[X86_RBX] = b;
    v->regs.gpr[X86_RCX] = c;
    v->regs.gpr[X86_RDX] = d;
    skip(vb, 2);
}

/* ponytail: EFER, PAT, the APIC's MSRs and the one other MSR Linux reads
 * unguarded (HV-054; MCE / MTRR are hidden in CPUID instead). Without NRIPS
 * (TCG) RIP steps assume no prefixes -- HV-053's decoder has no CPUID / MSR
 * opcodes; decode them when a guest prefixes one on a host without NRIPS. */
static void do_msr(struct vcpu *v, u8 *vb)
{
    u32 msr = (u32)v->regs.gpr[X86_RCX];
    bool wr = V64(vb, VMCB_EXITINFO1) & 1U;
    u64 val = ((v->regs.gpr[X86_RDX] & 0xFFFFFFFFULL) << 32) | (V64(vb, VMCB_RAX) & 0xFFFFFFFFULL);

    if (msr == MSR_EFER && wr) {
        bool pg = V64(vb, VMCB_CR0) & (1ULL << 31);

        if ((val & ~(EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)) ||
            (pg && ((val ^ V64(vb, VMCB_EFER)) & EFER_LME))) {
            inject(vb, 13, true);
            return;
        }
        /* LMA belongs to the CPU; SVME stays on (VMRUN requires it). */
        val = (val & ~EFER_LMA) | (V64(vb, VMCB_EFER) & EFER_LMA) | EFER_SVME;
        V64(vb, VMCB_EFER) = val;
    } else if (msr == MSR_EFER) {
        val = V64(vb, VMCB_EFER) & ~EFER_SVME;
    } else if (msr == MSR_PAT && wr) {
        for (u32 i = 0; i < 64U; i += 8U) {
            u64 t = (val >> i) & 0xFFU;

            if (t == 2U || t == 3U || t > 7U) {         /* reserved memory types */
                inject(vb, 13, true);
                return;
            }
        }
        V64(vb, VMCB_G_PAT) = val;
    } else if (msr == MSR_PAT) {
        val = V64(vb, VMCB_G_PAT);
    } else if (msr == MSR_APIC_BASE || (msr >= 0x800U && msr <= 0x8FFU)) {
        struct x86_vlapic *l = &vlapic[v->owner->id][v->vcpu_idx];
        u64 dl = l->timer_dl;
        int rc;

        if (msr == MSR_APIC_BASE && wr)
            rc = vlapic_set_apic_base(l, val);
        else if (msr == MSR_APIC_BASE)
            rc = 0, val = vlapic_apic_base(l);
        else
            rc = vlapic_msr(l, msr, wr, &val, cpu_arch_now());
        if (rc < 0) {
            inject(vb, 13, true);
            return;
        }
        apic_result(v, rc);
        if (l->timer_dl != dl)
            lapic_timer_sync(v);
    } else if (msr == MSR_TSC_DEADLINE) {
        struct x86_vlapic *l = &vlapic[v->owner->id][v->vcpu_idx];

        /* ponytail: guest TSC = host TSC (TSC_OFFSET 0), so no conversion;
         * add it with a nonzero offset (VM save / restore). */
        if (wr) {
            u64 dl = l->timer_dl;

            vlapic_set_tsc_deadline(l, val);
            if (l->timer_dl != dl)
                lapic_timer_sync(v);
        } else {
            val = vlapic_tsc_deadline(l, cpu_arch_now());
        }
    } else if (msr == MSR_K8_INT_PENDING_MSG && !wr) {
        val = 0;                    /* no C1E: Linux reads it on family 0xF */
    } else {
        inject(vb, 13, true);
        return;
    }
    if (!wr) {
        V64(vb, VMCB_RAX) = val & 0xFFFFFFFFULL;
        v->regs.gpr[X86_RDX] = val >> 32;
    }
    skip(vb, 2);
}

/* ADR-0034: RAX = nr, a1..a5 = RDI RSI RDX R10 R8; back: RAX = status,
 * RDI = value word (a1's register, as arm64's x1). VMMCALL works at any
 * CPL, unlike arm64's HVC at EL0: only the guest kernel may call. */
static void do_vmmcall(struct vcpu *v, u8 *vb)
{
    u32 nr = (u32)V64(vb, VMCB_RAX);
    u64 *g = v->regs.gpr;

    skip(vb, 3);
    if (V8(vb, VMCB_CPL) != 0U) {
        V64(vb, VMCB_RAX) = (u64)(s64)HC_EPERM;
        return;
    }
    if (nr == HC_GUEST_DONE) {
        printk("[hv] SVM HVC: done VM%u (x1=0x%lx)\n", (unsigned)v->owner->id, g[X86_RDI]);
        return;
    }
    u64 ret = 0;
    const u64 args[5] = { g[X86_RDI], g[X86_RSI], g[X86_RDX], g[X86_R10], g[X86_R8] };
    s64 rc = hypercall_dispatch(v->owner, nr, args, &ret);

    V64(vb, VMCB_RAX) = (u64)rc;
    g[X86_RDI] = ret;
}

/* HLT: an interrupt the guest can take ends it at once; else yield to a
 * queued sibling, else block. Wake sources: its LAPIC timer (local, see
 * lapic_timer_fire) and IPIs from other vCPUs (send_ipi, which pairs with
 * the re-check after BLOCK). */
static void do_hlt(struct vcpu *v, u8 *vb)
{
    skip(vb, 1);
    if (irq_wakeable(v))
        return;
    if (!sched_queue_empty(current_vcpu_id())) {
        if (vcpu_state_step(&v->state, VCPU_EV_YIELD) == 0)
            sched_yield_cur();
    } else if (vcpu_state_step(&v->state, VCPU_EV_BLOCK) == 0) {
        vcpu_arch_block(v);
        /* Another vCPU's IPI may have landed between the check above and
         * BLOCK: send_ipi then saw RUNNING, and its kick is lost in the idle
         * loop. Look again. x86 locked instructions (the IRR `lock or`, the
         * state CAS) are full fences: either it saw BLOCKED or this sees
         * its IRR bit. */
        if (irq_wakeable(v))
            sched_wake(v);
    }
}

/*
 * Port I/O (HV-053). EXITINFO1: TYPE (bit 0, 1 = IN), STR (2), REP (3),
 * SZ8 / SZ16 / SZ32 (4-6), port (16-31); EXITINFO2 is the next RIP (a
 * single-step #DB is lost, as with skip()). A port nobody claims, or whose
 * handler fails, acts as an empty ISA bus: reads all ones, writes dropped
 * (ACRN's pio_default_read / write). A 4-byte IN zero-extends into RAX in
 * every mode: 64-bit mode requires it, elsewhere bits 63:32 are not visible.
 * DM-012/AMD: a DM-launched VM's unclaimed port goes to its device model
 * instead (common/io_fwd.c); a static VM has none, so its ports stay empty.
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
    u64 mask = (1ULL << (acc.size * 8U)) - 1U;

    /* Past the instruction before anything can block the vCPU on it. */
    rip_to(vb, V64(vb, VMCB_EXITINFO2));
    if (acc.is_write)
        acc.data = V64(vb, VMCB_RAX) & mask;
    if (pio_bus_dispatch(v->owner, &acc) != 0) {
        if (x86_pio_forward(v, &acc))
            return;                                     /* RAX waits for the DM */
        acc.data = mask;                                /* unclaimed: all ones */
    }
    if (!acc.is_write)
        V64(vb, VMCB_RAX) = x86_pio_in_rax(V64(vb, VMCB_RAX), acc.size, acc.data);
}

/*
 * MMIO (HV-053): a not-present NPF on a GPA a device of this VM's MMIO bus
 * claims. TCG has no DecodeAssists, so the instruction is read through the
 * guest's own page tables and decoded (common/instr_emul.c). One pending
 * access per vCPU, finished by mmio_finish -- here at once, or later by
 * vcpu_arch_io_complete once a device model answers.
 */
struct mmio_pending {
    struct x86_insn insn;
    bool is_write, repeat;
};
static struct mmio_pending mmio_pend[NR_VMS][VCPUS_PER_VM];

#define PF_P     (1ULL << 0)
#define PF_RW    (1ULL << 1)
#define PF_ID    (1ULL << 4)                            /* an instruction fetch */
#define PF_FINAL (1ULL << 32)                           /* the final GPA, not a guest table */
#define HOST_MAPPED (1ULL << 32)                        /* head.S identity-maps 4 GB */

/* Guest RAM through the host identity map, one page at most.
 * ponytail: guest code and page tables are taken to be RAM below 4 GB (all
 * a static VM has); bound the read by the region's type when a device model
 * maps device memory or RAM above 4 GB into a guest. */
static bool gpa_read(void *ctx, u64 gpa, void *dst, u32 n)
{
    u64 hpa;

    if (vm_arch_gpa2hpa(ctx, gpa, &hpa) != 0 || hpa + n > HOST_MAPPED)
        return false;
    __builtin_memcpy(dst, (const void *)(uintptr_t)hpa, n);
    return true;
}

static enum x86_cpu_mode cpu_mode(u8 *vb)
{
    u16 cs = V16(vb, VMCB_CS + 2U);

    if ((V64(vb, VMCB_EFER) & EFER_LMA) != 0U)
        return (cs & (1U << 9)) != 0U ? X86_MODE_64 : X86_MODE_COMPAT;
    return (V64(vb, VMCB_CR0) & 1U) != 0U ? X86_MODE_PROT : X86_MODE_REAL;
}

/* The bytes at CS:RIP (64-bit mode ignores CS.base; elsewhere the linear
 * address is 32 bits); the count read. */
static u32 fetch_insn(struct vm *m, u8 *vb, enum x86_cpu_mode mode, u8 *buf)
{
    const struct x86_paging pg = { V64(vb, VMCB_CR0), V64(vb, VMCB_CR3),
                                   V64(vb, VMCB_CR4), V64(vb, VMCB_EFER) };
    u64 gla = V64(vb, VMCB_RIP);

    if (mode != X86_MODE_64)
        gla = (gla + V64(vb, VMCB_CS + 8U)) & 0xFFFFFFFFULL;
    return x86_insn_fetch(&pg, gpa_read, m, gla, buf, X86_INSN_MAX);
}

/* RAX and RSP live in the VMCB; the emulator wants all sixteen. */
static void gpr_in(struct vcpu *v, u8 *vb)
{
    v->regs.gpr[X86_RAX] = V64(vb, VMCB_RAX);
    v->regs.gpr[X86_RSP] = V64(vb, VMCB_RSP);
}

static void gpr_out(struct vcpu *v, u8 *vb)
{
    V64(vb, VMCB_RAX) = v->regs.gpr[X86_RAX];
    V64(vb, VMCB_RSP) = v->regs.gpr[X86_RSP];
}

/* ponytail: every failure stops the vCPU where ACRN injects #PF / #UD, and
 * RIP + length does not wrap in 16 / 32-bit code; do them when HV-054's
 * Linux meets one ("SVM MMIO: ..." lines). */
static void mmio_park(struct vcpu *v, u8 *vb, const char *why)
{
    printk("[hv] SVM MMIO: VM%u gpa=0x%lx rip=0x%lx vcpu=%u: %s, vCPU parked\n",
           (unsigned)v->owner->id, V64(vb, VMCB_EXITINFO2), V64(vb, VMCB_RIP),
           (unsigned)v->vcpu_idx, why);
    (void)vcpu_state_step(&v->state, VCPU_EV_OFF);
}

/* A load's value into its register, then past the instruction -- unless a
 * REP STOS has more to store, which then runs (and faults) again. */
static int mmio_finish(struct vcpu *v, u8 *vb, u64 value)
{
    struct mmio_pending *p = &mmio_pend[v->owner->id][v->vcpu_idx];

    if (!p->is_write) {
        gpr_in(v, vb);
        if (x86_insn_emulate(&p->insn, v->regs.gpr, V64(vb, VMCB_RFLAGS), &value,
                             &p->repeat) != 0)
            return -1;
        gpr_out(v, vb);
    }
    if (!p->repeat)
        rip_to(vb, V64(vb, VMCB_RIP) + p->insn.len);
    return 0;
}

/* Arm the vCPU's hv_timer at its vLAPIC deadline, or take it off. On the
 * vCPU's own pCPU: its exits and its timer callback. */
static void lapic_timer_sync(struct vcpu *v)
{
    struct lapic_timer *lt = &lapic_timer[v->owner->id][v->vcpu_idx];
    u64 dl = vlapic[v->owner->id][v->vcpu_idx].timer_dl;

    if (dl != 0U)
        hv_timer_add(&lt->t, v->owner->config->vcpu_pcpu[v->vcpu_idx], dl);
    else
        hv_timer_del(&lt->t);
}

/* Timer interrupt, on the vCPU's pCPU: raise the vector, re-arm a periodic
 * timer, wake a vCPU halted waiting for it with IF set (do_hlt's rule; the
 * next entry injects). Its HLT path runs with interrupts masked on this
 * pCPU, so it cannot lose this wake. */
static void lapic_timer_fire(struct hv_timer *t)
{
    struct lapic_timer *lt = (struct lapic_timer *)((u8 *)t - __builtin_offsetof(struct lapic_timer, t));
    u32 i = (u32)(lt - &lapic_timer[0][0]);
    struct vcpu *v = &vm[i / VCPUS_PER_VM].vcpu[i % VCPUS_PER_VM];
    struct x86_vlapic *l = &vlapic[i / VCPUS_PER_VM][i % VCPUS_PER_VM];

    spin_lock(&lt->lock);
    vlapic_timer_expire(l, cpu_arch_now());
    lapic_timer_sync(v);
    bool wake = irq_wakeable(v);
    spin_unlock(&lt->lock);
    if (wake)
        sched_wake(v);
}

/*
 * SIPI (HV-054 L2): an OFF vCPU is waiting for one; it starts in real mode
 * at vector << 12, the shape of arm64's PSCI CPU_ON -- author its state,
 * publish ON_PENDING, queue, kick. A vCPU that is not OFF ignores it (Linux
 * sends two). A sender that sees OFF skips its vLAPIC (deliver_ipi), so the
 * reset races none of them; the window left is in the HV-054 spec (L2, 3).
 * shortcut: with VCPUS_PER_VM = 2 the only sender is the sibling, so two
 * SIPIs never author one target at once; a third vCPU needs a claim.
 */
static void start_ap(struct vcpu *t, u32 vector)
{
    /* shortcut: never vCPU0 -- vcpu_arch_reset would reset the VM's I/O
     * APIC with it; a parked BSP restarts only with the VM (vm_reset). */
    if (t->vcpu_idx == 0U || __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != VCPU_OFF)
        return;
    const u8 *pin = t->owner->config->vcpu_pcpu;

    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        if (i != t->vcpu_idx && pin[i] == pin[t->vcpu_idx]) {
            printk("[hv] SVM: VM%u vCPU%u shares pCPU%u with a sibling: no SIPI\n",
                   (unsigned)t->owner->id, (unsigned)t->vcpu_idx, (unsigned)pin[i]);
            return;
        }
    vcpu_arch_reset(t, t->owner->config);
    u8 *vb = t->arch.vmcb;

    seg(vb, VMCB_CS, (u16)(vector << 8), 0x009B, 0xFFFF, (u64)vector << 12);
    for (u32 s = VMCB_ES; s <= VMCB_GS; s += 0x10U)     /* ES CS SS DS FS GS */
        if (s != VMCB_CS)
            seg(vb, s, 0, 0x0093, 0xFFFF, 0);
    seg(vb, VMCB_GDTR, 0, 0, 0xFFFF, 0);
    seg(vb, VMCB_IDTR, 0, 0, 0xFFFF, 0);
    V64(vb, VMCB_CR0) = 0x10;                           /* ET: real mode */
    V64(vb, VMCB_RIP) = 0;
    t->regs.gpr[X86_RSI] = 0;
    t->launched = false;
    printk("[hv] SVM: VM%u SIPI vCPU%u at 0x%x\n", (unsigned)t->owner->id,
           (unsigned)t->vcpu_idx, (unsigned)(vector << 12));
    (void)vcpu_state_step(&t->state, VCPU_EV_CPU_ON);   /* a locked op: orders the above */
    sched_enqueue(t);
    cpu_arch_kick(t->owner->config->vcpu_pcpu[t->vcpu_idx]);
}

/* An interrupt message -- an IPI from `src`'s ICR, or an I/O APIC RTE
 * (src NULL) -- to every vCPU of m it hits. Fixed and lowest priority
 * only: a vCPU that is OFF (waiting for SIPI) ignores them. A target's
 * state is read after the IRR `lock or`: BLOCKED is woken when it can take
 * the interrupt (do_hlt pairs with this), RUNNING is kicked out of its
 * guest to the flush unless it is this pCPU's own vCPU (then this is its
 * exit or a host interrupt, and the flush comes before it re-enters); any
 * other state passes the flush before it next enters. No kick otherwise:
 * the pCPU may be running another VM. ponytail: dest is decoded in the sender's mode and matched
 * against each target's own ID / LDR / DFR; mixed xAPIC / x2APIC VMs only
 * arise during AP start (HV-054). Vendor-neutral: moves into vlapic.c
 * with the vLAPIC storage when a VMX backend shares it.
 * ponytail: lowest priority goes to the first hit that accepts, not by
 * arbitration (SDM 10.6.2.4), broadcasts included; arbitrate when a guest
 * spreads device or IPI load by it (MSI with AMD-DM). INIT and SIPI come
 * only from an ICR (vioapic_raise drops modes above 1) and go to start_ap
 * by vCPU index. NMI, SMI and ExtINT are dropped; NMI IPIs when a guest
 * needs them. */
static void deliver_ipi(struct vm *m, const struct x86_vlapic *src, const struct vlapic_ipi *ipi)
{
    /* INIT: an OFF vCPU already waits for SIPI. shortcut: INIT to a running
     * vCPU is ignored (resetting it means stopping it on its pCPU); needed
     * once a guest re-onlines a CPU it took down. */
    if ((ipi->mode == 5U || ipi->mode == 6U) && src != NULL) {
        u32 self = (u32)(src - vlapic[m->id]);

        if (ipi->mode == 6U)
            for (u32 i = 0; i < VCPUS_PER_VM; i++)
                if (vlapic_startup_hits(ipi, self, i))
                    start_ap(&m->vcpu[i], ipi->vector);
        return;
    }
    if (ipi->mode > 1U)
        return;
    for (u32 i = 0; i < VCPUS_PER_VM; i++) {
        struct vcpu *t = &m->vcpu[i];
        struct x86_vlapic *l = &vlapic[m->id][i];

        if (!vlapic_ipi_hits(ipi, src, l) ||
            __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == VCPU_OFF)
            continue;
        if (!(ipi->level ? vlapic_accept_level(l, ipi->vector) : vlapic_accept(l, ipi->vector)))
            continue;
        u32 st = __atomic_load_n(&t->state, __ATOMIC_SEQ_CST);

        if (st == VCPU_BLOCKED && irq_wakeable(t))
            sched_wake(t);
        else if (st == VCPU_RUNNING && t != current_vcpu())
            cpu_arch_kick(m->config->vcpu_pcpu[i]);
        if (ipi->mode == 1U)
            break;
    }
}

static void send_ipi(struct vcpu *v)
{
    struct x86_vlapic *src = &vlapic[v->owner->id][v->vcpu_idx];
    struct vlapic_ipi ipi = vlapic_icr(src);

    deliver_ipi(v->owner, src, &ipi);
}

/* ADR-0033 on AMD: the shared lines are the I/O APIC's pins. The vCPU is
 * only the core's handle on the VM: vcpu_arch_virq_raise reads the
 * targets from the RTE (a logical one may name several). */
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    return m != NULL && virq < VIOAPIC_PINS ? &m->vcpu[0] : NULL;
}

/* A line rose (or is high): its RTE decides whether and where it goes --
 * `v` is only the core's hint, a logical RTE may name several vCPUs.
 * Delivery outside the lock: it may wake or kick. */
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    struct vm *m = v->owner;
    struct vlapic_ipi ipi;
    bool go;

    (void)flags;
    if (virq >= VIOAPIC_PINS)
        return;
    spin_lock(&vioapic_lock[m->id]);
    go = vioapic_raise(&vioapic[m->id], virq, &ipi);
    spin_unlock(&vioapic_lock[m->id]);
    if (go)
        deliver_ipi(m, NULL, &ipi);
}

/* The vCPU's own xAPIC page: register access, and an IPI it sends. */
static void apic_access(struct vcpu *v, struct mmio_access *a)
{
    struct x86_vlapic *l = &vlapic[v->owner->id][v->vcpu_idx];
    u32 off = (u32)(a->addr - VLAPIC_GPA);

    u64 dl = l->timer_dl;

    if (!a->is_write) {
        a->data = vlapic_read(l, off, a->size, cpu_arch_now());
        return;
    }
    apic_result(v, vlapic_write(l, off, a->size, (u32)a->data, cpu_arch_now()));
    if (l->timer_dl != dl)
        lapic_timer_sync(v);
}

/* The VM's I/O APIC page, on its MMIO bus (ctx: the VM). An RTE left
 * level and unmasked with remote IRR clear takes its line now if it is
 * high: virq_eoi samples it again (outside the lock).
 * ponytail: virq_eoi releases a passthrough line's physical source; x86
 * has none (vm_arch_ptdev_bind refuses). AMD-Passthrough adds a resample
 * entry to the virq core. */
static int ioapic_mmio(struct mmio_access *a, void *ctx)
{
    struct vm *m = ctx;
    int pin;

    spin_lock(&vioapic_lock[m->id]);
    if (!a->is_write) {
        a->data = vioapic_read(&vioapic[m->id], (u32)a->offset, a->size);
        spin_unlock(&vioapic_lock[m->id]);
        return 0;
    }
    pin = vioapic_write(&vioapic[m->id], (u32)a->offset, a->size, (u32)a->data);
    spin_unlock(&vioapic_lock[m->id]);
    if (pin >= 0)
        virq_eoi(m, (u32)pin);
    return 0;
}

/* After a vLAPIC register write: send the IPI it asked for, or broadcast
 * the EOI of a level vector to the I/O APIC, whose lines still high are
 * delivered again (virq_eoi, outside the lock). */
static void apic_result(struct vcpu *v, int rc)
{
    struct vm *m = v->owner;

    if (rc == VLAPIC_SENT) {
        send_ipi(v);
    } else if (rc > 0 && (rc & VLAPIC_EOI_LEVEL) != 0) {
        spin_lock(&vioapic_lock[m->id]);
        u32 pins = vioapic_eoi(&vioapic[m->id], (u32)rc & 0xFFU);

        spin_unlock(&vioapic_lock[m->id]);
        for (u32 i = 0; pins != 0U; i++, pins >>= 1)
            if ((pins & 1U) != 0U)
                virq_eoi(m, i);
    }
}

/* Before entry: an interrupt the guest can take now goes in EVENTINJ; one
 * it cannot take yet opens the interrupt window -- V_IRQ with the VINTR
 * intercept, so the virtual interrupt itself is never delivered: the
 * window exit brings the guest back here to inject (KVM without AVIC).
 * Guest GIF is always 1 (CLGI / STGI raise #UD). V_TPR mirrors TPR, as
 * CR8 writes land there. */
static void irq_flush(struct vcpu *v, u8 *vb)
{
    struct x86_vlapic *l = &vlapic[v->owner->id][v->vcpu_idx];
    u64 vi = (V64(vb, VMCB_VINTR) & ~(V_TPR | V_IRQ | V_PRIO | V_IGN_TPR)) | (l->tpr >> 4);
    bool window;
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

/* The reset control register (the FADT's RESET_REG): a write with RST_CPU
 * (bit 2) stops the whole VM and tells the Service VM, as arm64's PSCI
 * SYSTEM_RESET does. Reads 0; other writes are dropped. On the writing
 * vCPU's own exit, so its run loop sees it OFF next. */
static int reset_port(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;

    if (!acc->is_write) {
        acc->data = 0;
    } else if (acc->data & 4U) {
        printk("[hv] SVM: VM%u reset (port 0xcf9) - stopping all vCPUs\n", (unsigned)m->id);
        vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    }
    return 0;
}

/* The sleep control register (the FADT's SLEEP_CONTROL_REG, DM-014/AMD):
 * SLP_EN (bit 5) with SLP_TYP 5, the DSDT's \_S5, powers the VM off as
 * PSCI SYSTEM_OFF does on arm64. The status register next to it reads 0;
 * other writes are dropped. */
static int sleep_port(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;

    if (!acc->is_write) {
        acc->data = 0;
    } else if (acc->addr == X86_BOOT_SLEEP_PORT && (acc->data & 0x20U) &&
               ((acc->data >> 2) & 7U) == 5U) {
        printk("[hv] SVM: VM%u power-off (S5) - stopping all vCPUs\n", (unsigned)m->id);
        vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);
    }
    return 0;
}

/* Each VM's I/O APIC on its MMIO bus (the vLAPIC is per vCPU: svm.c's
 * NPF path takes its page itself), its reset port and its sleep ports. */
void vm_arch_devices_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (mmio_bus_register(&vm[i], VIOAPIC_GPA, VIOAPIC_SIZE, ioapic_mmio, &vm[i]) != 0 ||
            pio_bus_register(&vm[i], 0xCF9U, 1U, reset_port, &vm[i]) != 0 ||
            pio_bus_register(&vm[i], X86_BOOT_SLEEP_PORT, 2U, sleep_port, &vm[i]) != 0)
            printk("[hv] BUG: VM%u: no room for the I/O APIC or the reset / sleep ports\n", (unsigned)i);
#ifdef CONFIG_X86_MMIO_TESTDEV
    x86_mmio_testdev_init();                            /* test-only (HV-053) */
#endif
}

/* A device model's answer (HC_IO_REQ_DONE, on the Service VM's pCPU): the
 * arm64 shape. Nothing can fail here -- the decode was checked at the exit.
 * A port wait (DM-012/AMD) or an MMIO one (DM-006/AMD). */
void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    u8 *vb = v->arch.vmcb;
    u32 size;

    if (!v->io_wait.active)
        return;
    if ((size = x86_pio_take(v)) != 0U) {
        if (!v->io_wait.is_write)
            V64(vb, VMCB_RAX) = x86_pio_in_rax(V64(vb, VMCB_RAX), size, value);
    } else {
        (void)mmio_finish(v, vb, value);
    }
    v->io_wait.active = false;
}

static void do_mmio(struct vcpu *v, u8 *vb, u64 gpa, u64 info)
{
    struct mmio_pending *p = &mmio_pend[v->owner->id][v->vcpu_idx];
    enum x86_cpu_mode mode = cpu_mode(vb);
    u8 buf[X86_INSN_MAX];
    u32 n = fetch_insn(v->owner, vb, mode, buf);
    struct mmio_access acc = { .addr = gpa };
    u64 g[16];

    if (n == 0U) {
        mmio_park(v, vb, "instruction not readable");
        return;
    }
    int size = x86_insn_decode(&p->insn, buf, n, mode,
                               (V16(vb, VMCB_CS + 2U) & (1U << 10)) != 0U);

    if (size < 0) {
        mmio_park(v, vb, "instruction not emulated");
        return;
    }
    p->is_write = x86_insn_writes(&p->insn);
    p->repeat = false;
    /* Another vCPU may have rewritten the code since the fault. */
    if (p->is_write != ((info & PF_RW) != 0U)) {
        mmio_park(v, vb, "instruction does not match the fault");
        return;
    }
    acc.size = (u8)size;
    acc.is_write = p->is_write;
    /* A store is emulated on a copy: the registers (STOS: RDI, RCX) change
     * only once the device has taken it. */
    if (p->is_write) {
        gpr_in(v, vb);
        __builtin_memcpy(g, v->regs.gpr, sizeof(g));
        if (x86_insn_emulate(&p->insn, g, V64(vb, VMCB_RFLAGS), &acc.data, &p->repeat) != 0) {
            mmio_park(v, vb, "store not emulated");
            return;
        }
    }
    if (vlapic_overlaps(gpa, 1)) {
        apic_access(v, &acc);
    } else if (!mmio_bus_has(v->owner, gpa)) {
        /* DM-006/AMD: the device model's. A store's register effects
         * (STOS: RDI, RCX) land before the vCPU can block -- a failed
         * forward parks it anyway; the RIP move and a load's result come
         * with the answer (vcpu_arch_io_complete). */
        if (p->is_write) {
            __builtin_memcpy(v->regs.gpr, g, sizeof(g));
            gpr_out(v, vb);
        }
        /* ponytail: a load is not trial-emulated before it goes out; every
         * load the decoder accepts emulates today, so mmio_finish cannot
         * fail at completion. Check here when the decoder gains one that can. */
        if (!x86_mmio_forward(v, &acc))
            mmio_park(v, vb, "not forwarded");
        return;
    } else if (mmio_bus_dispatch(v->owner, &acc) != 0) {
        mmio_park(v, vb, "device failed");
        return;
    }
    if (p->is_write) {
        __builtin_memcpy(v->regs.gpr, g, sizeof(g));
        gpr_out(v, vb);
    }
    if (mmio_finish(v, vb, acc.data) != 0)
        mmio_park(v, vb, "load not emulated");
}

void vcpu_arch_run(struct vcpu *v)
{
    u8 *vb = v->arch.vmcb;

    irq_flush(v, vb);
    svm_run(pa(vb), &v->regs, pa(host_save[current_vcpu_id()]));
    V8(vb, VMCB_TLB_CONTROL) = 0;
    /* A CR8 write changed V_TPR (TPR[3:0] is lost, as with CR8 itself; a
     * write of the same class keeps them). ponytail: lowering TPR by CR8
     * does not exit, so an interrupt it unblocks waits for the next exit (a
     * quantum at most); if a guest relies on it, open the window with
     * V_IGN_TPR = 0 and V_INTR_PRIO = the blocked class while TPR is all
     * that blocks it (the ADR-0033 form), or intercept CR8 writes. */
    struct x86_vlapic *lap = &vlapic[v->owner->id][v->vcpu_idx];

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
        inject(vb, 1, false);
        break;
    case SVM_EXIT_EXC(17):
        ex[VCPU_EXIT_OTHER]++;
        inject(vb, 17, true);                           /* error code 0 */
        break;
    case SVM_EXIT_VMMCALL:
        ex[VCPU_EXIT_HVC]++;
        do_vmmcall(v, vb);
        break;
    case SVM_EXIT_CPUID:
        ex[VCPU_EXIT_SYS]++;
        do_cpuid(v, vb);
        break;
    case SVM_EXIT_MSR:
        ex[VCPU_EXIT_SYS]++;
        do_msr(v, vb);
        break;
    case SVM_EXIT_HLT:
        ex[VCPU_EXIT_WFX]++;
        do_hlt(v, vb);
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
        /* HV-053: a device's GPA is never mapped, so it faults not-present. */
        /* Not while delivering an event: RIP is then the interrupted
         * instruction, not the access (a stack or IDT on a device GPA). */
        if ((V64(vb, VMCB_EXITINFO1) & (PF_P | PF_ID | PF_FINAL)) == PF_FINAL &&
            (V64(vb, VMCB_EXITINTINFO) & EV_VALID) == 0U &&
            (vlapic_overlaps(V64(vb, VMCB_EXITINFO2), 1) ||
             mmio_bus_has(v->owner, V64(vb, VMCB_EXITINFO2)) || x86_io_forwards(v))) {
            do_mmio(v, vb, V64(vb, VMCB_EXITINFO2), V64(vb, VMCB_EXITINFO1));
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

/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <cpu.h>
#include "data_abort.h"
void abort_snapshot_read(struct abort_snapshot *fault, u64 esr, u64 elr)
{
    fault->esr = esr;
    fault->elr = elr;
    asm volatile("mrs %0, far_el2" : "=r"(fault->far));
    asm volatile("mrs %0, hpfar_el2" : "=r"(fault->hpfar));
}

/*
 * Translate a guest VA with the guest's EL1&0 regime (TTBR0/TTBR1/TCR_EL1 plus
 * the VM's Stage-2) and read the instruction through this pCPU's EL2 RAM
 * window (EL2 maps no guest RAM otherwise). PAR_EL1 belongs to EL1
 * state: save and restore it around the AT, like Xen's gva_to_ma_par().
 */
bool guest_insn_fetch(u64 va, u32 *insn)
{
    struct vm *v = current_vcpu()->owner;
    const struct vm_config *cfg = v->config;
    const volatile u32 *p;
    u64 par_saved, par, pa;

    asm volatile("mrs %0, par_el1" : "=r"(par_saved));
    asm volatile("at s12e1r, %0" : : "r"(va) : "memory");
    asm volatile("isb");
    asm volatile("mrs %0, par_el1" : "=r"(par));
    asm volatile("msr par_el1, %0" : : "r"(par_saved));

    if ((par & 1ULL) != 0)
        return false;

    pa = (par & 0x0000FFFFFFFFF000ULL) | (va & 0xFFFULL);

    /* Only the VM's authorized RAM is EL2's to read here; anything else
     * (a device page, another VM's RAM) fails closed: the access is not
     * made and the guest takes an external abort.
     * A post-launched VM's RAM is Service VM pages the DM gave it
     * (ADR-0038): the AT above already went through this VM's own Stage-2,
     * so the page is one it was given. Its PA must lie in the Service VM's
     * partition (VM 0, vm_is_service) -- the source bound HC_VM_MEM_REGION
     * MAP puts on the pages it accepts (hypercall.c); change both together. */
    if (cfg->load_order == VM_LOAD_POST_LAUNCHED)
        cfg = &vm_configs[0];
    if (pa < cfg->ram_pa || pa - cfg->ram_pa >= cfg->mem_size)
        return false;

    p = cpu_arch_map_ram(pa, sizeof(*insn));
    if (p == NULL)
        return false;
    /* A guest with its MMU or caches off stores its code non-cacheably,
     * and without FEAT_S2FWB nothing makes EL2's Normal-WB view coherent
     * with that: a line left by an earlier fetch or a speculative fill
     * holds an older word. Clean+invalidate it to PoC first (a cached
     * guest's dirty line is written back); an A64 word never spans two. */
    cpu_arch_dcache_clean((const void *)p, sizeof(*insn));
    *insn = *p;
    cpu_arch_unmap_ram((void *)(uintptr_t)p, sizeof(*insn));
    return true;
}

/* One record binds fault identity, syndrome and address validity. */
void data_abort_report(const struct abort_snapshot *fault)
{
    struct abort_info info = abort_classify(fault);
    struct vcpu *v = current_vcpu();

    if (!abort_report_prints(v->owner, info.guest_sea))
        return;
    printk("[hv] s2 fault: vCPU%u ipa=0x%lx fsc=0x%x ec=0x%x "
           "class=%s vm=%u vcpu=%u pcpu=%u ipa_valid=%u far_valid=%u "
           "far=0x%lx elr=0x%lx esr=0x%lx wnr_valid=%u wnr=%u\n",
           (unsigned)v->vcpu_idx, info.ipa_valid ? info.ipa : 0,
           info.fsc, info.ec, info.class_name, (unsigned)v->owner->id,
           (unsigned)v->vcpu_idx, (unsigned)current_vcpu_id(),
           (unsigned)info.ipa_valid, (unsigned)info.far_valid, fault->far,
           fault->elr, fault->esr, (unsigned)info.wnr_valid,
           (unsigned)((fault->esr >> 6) & 1));
}

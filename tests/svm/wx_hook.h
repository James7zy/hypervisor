/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef SVM_WX_HOOK_H
#define SVM_WX_HOOK_H

/*
 * W^X test hook, svm_wx profile only: EL2 probes its own Stage-1.
 *   x1 = 0: translation checks with AT S1E2R/W, no fault taken -- text not
 *           writable but readable, data writable, the guest's RAM unmapped,
 *           readable through the pCPU's window (x2 = the word the guest
 *           reads at its RAM base) and unmapped again after it, WXN on.
 *           Prints "[hv] wx probe: PASS" or "FAIL (mask)"; x0 <- the mask.
 *           Also: this pCPU's stack guard page unmapped.
 *   x1 = 1..5: one real access that must kill EL2 (panic_vector's "!VEC"):
 *           write text, run .data, run the stack, read the guest's RAM,
 *           recurse until the stack overflows into its guard page.
 */
#include <cpu.h>
#include <vm_config.h>
#include "../../hypervisor/arch/arm64/mmu/el2_pt.h"   /* EL2_STACK_SLOT */

#define SVM_WX_HVC 0x8600FFFCU
#define WX_RET     0xd65f03c0U          /* "ret" */
#define WX_WXN     (1UL << 19)

extern char __text_start[], hv_stacks[];
static u32 wx_data_ret = WX_RET;        /* .data */

/* 256 bytes a frame until the stack runs out; the bound only keeps
 * -Winfinite-recursion quiet (it is far past the stack's 16 KB). */
static __attribute__((noinline)) u32 wx_recurse(u32 depth)
{
    volatile u8 pad[256];

    pad[0] = (u8)depth;
    if (depth > (1U << 20))
        return 0;
    return wx_recurse(depth + 1U) + pad[0];
}

/* True if an EL2 read (or write) of va would fault. PAR_EL1 is the
 * guest's: kept across the AT, as guest_insn_fetch does. */
static inline bool wx_faults(const volatile void *va, bool write)
{
    u64 saved, par;

    __asm__ volatile("mrs %0, par_el1" : "=r"(saved));
    if (write)
        __asm__ volatile("at s1e2w, %0" :: "r"(va) : "memory");
    else
        __asm__ volatile("at s1e2r, %0" :: "r"(va) : "memory");
    __asm__ volatile("isb\n\tmrs %0, par_el1" : "=r"(par));
    __asm__ volatile("msr par_el1, %0" :: "r"(saved));
    return (par & 1U) != 0U;
}

static inline void svm_wx_hook(struct arch_regs *regs)
{
    const struct vm_config *cfg = current_vcpu()->owner->config;
    volatile u32 stack_ret[1] = { WX_RET };
    u32 bad = 0;
    u64 sctlr;

    switch (regs->x[1]) {
    case 0: {
        volatile u32 *w;

        __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
        bad |= !wx_faults(__text_start, true) ? 0x1U : 0U;
        bad |= wx_faults(__text_start, false) ? 0x2U : 0U;
        bad |= wx_faults(&wx_data_ret, true) ? 0x4U : 0U;
        bad |= !wx_faults((void *)cfg->ram_pa, false) ? 0x8U : 0U;
        w = cpu_arch_map_ram(cfg->ram_pa, sizeof(u32));
        if (w == NULL || wx_faults(w, false) || *w != (u32)regs->x[2])
            bad |= 0x10U;
        if (w != NULL) {
            cpu_arch_unmap_ram((void *)(uintptr_t)w, sizeof(u32));
            bad |= !wx_faults(w, false) ? 0x20U : 0U;
        }
        bad |= (sctlr & WX_WXN) == 0U ? 0x40U : 0U;
        bad |= !wx_faults(hv_stacks + (u64)current_vcpu_id() * EL2_STACK_SLOT,
                          false) ? 0x80U : 0U;
        printk("[hv] wx probe: %s (0x%x)\n", bad != 0U ? "FAIL" : "PASS",
               (unsigned)bad);
        regs->x[0] = bad;
        return;
    }
    case 1:
        *(volatile u32 *)__text_start = WX_RET;
        break;
    case 2:
        ((void (*)(void))(uintptr_t)&wx_data_ret)();
        break;
    case 3:
        ((void (*)(void))(uintptr_t)stack_ret)();
        break;
    case 4:
        (void)*(volatile u32 *)cfg->ram_pa;
        break;
    case 5:
        (void)wx_recurse(0);
        break;
    default:
        regs->x[0] = ~0UL;
        return;
    }
    printk("[hv] wx probe %u SURVIVED\n", (unsigned)regs->x[1]);
    regs->x[0] = ~0UL;
}

#endif

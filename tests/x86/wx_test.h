/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_WX_TEST_H
#define X86_WX_TEST_H

/*
 * HV-038/x86 self-test, svm_x86_wx profile only: the hypervisor probes its
 * own page tables at the end of cpu_arch_init, before any VM exists. Each
 * access that must fault is armed with a fixup (wx_access), so a #PF comes
 * back here with its error code instead of halting: one boot runs them all.
 *   writes:  .text and .rodata          -> #PF 0x3  (present, write)
 *   runs:    .rodata, .data, the stack, the window, a slot and the RAM
 *            past VM0's (free in this profile)  -> #PF 0x11 (present, fetch)
 *   reads:   VM0's RAM at its PA        -> #PF 0x0  (not present)
 *            the window and a slot after their unmap -> #PF 0x0
 * plus the window and a slot reach the same memory as the identity map,
 * a second map and a span over 1 GB are refused, and CR0.WP, EFER.NXE,
 * CR4.SMEP / SMAP are on (the last two as CPUID offers them). Prints
 * "[hv] wx probe: PASS (0x0)" or "FAIL (mask)"; an access that does not
 * fault prints "SURVIVED".
 */
#include <cpu.h>
#include <printk.h>
#include <vm_config.h>

#define WX_RET  0xC3U                   /* "ret" */
#define WX_WORD 0x3178772d3633302eULL   /* ".036-wx1" */

/* wx_access arms these; wx_fault consumes them. */
u64 wx_fixup_rip, wx_fixup_rsp;
static u64 wx_err, wx_cr2;
static const u8 wx_ro_ret[1] __attribute__((used)) = { WX_RET };     /* .rodata */
static u8 wx_data_ret[1] __attribute__((used)) = { WX_RET };         /* .data */
static u8 wx_page[4096] __attribute__((aligned(4096)));              /* .bss */

/* kind 0 reads a byte at p, 1 writes it back, 2 calls p (a "ret"):
 * 1 if that faulted (wx_err / wx_cr2 hold the #PF), 0 if it went through. */
int wx_access(u32 kind, volatile void *p);
__asm__(
    "    .text\n"
    "    .global wx_access\n"
    "wx_access:\n"
    "    movq %rsp, wx_fixup_rsp(%rip)\n"
    "    leaq 9f(%rip), %rax\n"
    "    movq %rax, wx_fixup_rip(%rip)\n"
    "    cmpl $2, %edi\n"
    "    je 2f\n"
    "    movb (%rsi), %al\n"
    "    cmpl $1, %edi\n"
    "    jne 8f\n"
    "    movb %al, (%rsi)\n"
    "    jmp 8f\n"
    "2:  call *%rsi\n"
    "8:  movq $0, wx_fixup_rip(%rip)\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    "9:  movl $1, %eax\n"
    "    ret\n");

/* x86_exception: an armed #PF resumes at the fixup, on wx_access's frame. */
static bool wx_fault(struct x86_frame *f)
{
    if (f->vector != 14U || wx_fixup_rip == 0U)
        return false;
    __asm__ volatile("mov %%cr2, %0" : "=r"(wx_cr2));
    wx_err = f->error;
    f->rip = wx_fixup_rip;
    f->rsp = wx_fixup_rsp;
    wx_fixup_rip = 0;
    return true;
}

/* One probe: it must fault at p with error code err. */
static bool wx_probe(const char *what, u32 kind, volatile void *p, u64 err)
{
    if (wx_access(kind, p) == 0) {
        printk("[hv] wx: %s: SURVIVED\n", what);
        return false;
    }
    printk("[hv] wx: %s: #PF 0x%lx\n", what, (unsigned long)wx_err);
    return wx_err == err && wx_cr2 == (u64)(uintptr_t)p;
}

static void x86_wx_test(void)
{
    volatile u8 stack_ret[1] = { WX_RET };
    volatile u8 *free_ram = (volatile u8 *)(uintptr_t)(vm_configs[0].ram_pa + vm_configs[0].mem_size);
    volatile u64 *w, *s;
    u64 cr0, cr4, want = 0;
    u8 old;
    u32 a, b, c, d, bad = 0;

    bad |= wx_probe("write .text", 1, (volatile void *)wx_access, 0x3) ? 0 : 0x1U;
    bad |= wx_probe("write .rodata", 1, (volatile void *)wx_ro_ret, 0x3) ? 0 : 0x2U;
    bad |= wx_probe("run .rodata", 2, (volatile void *)wx_ro_ret, 0x11) ? 0 : 0x4U;
    bad |= wx_probe("run .data", 2, wx_data_ret, 0x11) ? 0 : 0x8U;
    bad |= wx_probe("run the stack", 2, stack_ret, 0x11) ? 0 : 0x10U;
    bad |= wx_probe("read VM0 RAM", 0, (volatile void *)(uintptr_t)vm_configs[0].ram_pa, 0) ?
           0 : 0x20U;
    old = *free_ram;
    *free_ram = WX_RET;
    bad |= wx_probe("run free RAM", 2, free_ram, 0x11) ? 0 : 0x10000U;
    *free_ram = old;

    /* The window: the identity map's word, written back through it. */
    *(volatile u64 *)wx_page = WX_WORD;
    w = cpu_arch_map_ram((uintptr_t)wx_page, 8U);
    if (w == NULL || (void *)w == (void *)wx_page || *w != *(volatile u64 *)wx_page ||
        cpu_arch_map_ram((uintptr_t)wx_page, 8U) != NULL)
        bad |= 0x40U;
    if (w != NULL) {
        *w = ~*w;
        bad |= *(volatile u64 *)wx_page == ~WX_WORD ? 0 : 0x40U;
        wx_page[8] = WX_RET;
        bad |= wx_probe("run the window", 2, (volatile u8 *)w + 8, 0x11) ? 0 : 0x4000U;
        cpu_arch_unmap_ram((void *)(uintptr_t)w, 8U);
        bad |= wx_probe("read the window after unmap", 0, w, 0) ? 0 : 0x80U;
    }
    bad |= cpu_arch_map_ram(0x40000000UL, 0x40000001UL) == NULL ? 0 : 0x100U;

    /* A slot: the same, at the last slot (sbuf uses NR_CPUS * 2). */
    s = cpu_arch_map_ram_slot(CPU_RAM_SLOTS - 1U, (uintptr_t)wx_page, sizeof(wx_page));
    if (s == NULL || (void *)s == (void *)wx_page || *s != *(volatile u64 *)wx_page) {
        bad |= 0x200U;
    } else {
        bad |= wx_probe("run a slot", 2, (volatile u8 *)s + 8, 0x11) ? 0 : 0x8000U;
        cpu_arch_unmap_ram_slot(CPU_RAM_SLOTS - 1U);
        bad |= wx_probe("read a slot after unmap", 0, s, 0) ? 0 : 0x400U;
    }

    __asm__ volatile("mov %%cr0, %0\n\tmov %%cr4, %1" : "=r"(cr0), "=r"(cr4));
    x86_cpuid(0, 0, &a, &b, &c, &d);
    b = 0;
    if (a >= 7U)
        x86_cpuid(7, 0, &a, &b, &c, &d);
    want = ((b & (1U << 7)) != 0U ? (1ULL << 20) : 0U) | ((b & (1U << 20)) != 0U ? (1ULL << 21) : 0U);
    bad |= (cr0 & (1ULL << 16)) != 0U ? 0 : 0x800U;                     /* WP */
    bad |= (x86_rdmsr(0xC0000080U) & EFER_NXE) != 0U ? 0 : 0x1000U;
    bad |= (cr4 & ((1ULL << 20) | (1ULL << 21))) == want ? 0 : 0x2000U;  /* SMEP, SMAP */
    printk(bad == 0U ? "[hv] wx probe: PASS (0x%x)\n" : "[hv] wx probe: FAIL (0x%x)\n",
           (unsigned)bad);
}

#endif /* X86_WX_TEST_H */

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 CPU bring-up (XL-018): the IDT for exceptions 0-31 and the boot
 * self-test that proves the exception path both reports and returns.
 */
#include <types.h>
#include <cpu.h>
#include <printk.h>

/* Built by entry.S, lowest address first. */
struct x86_frame {
    u64 r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector, error;
    u64 rip, cs, rflags, rsp, ss;           /* pushed by the CPU */
};

_Static_assert(sizeof(struct x86_frame) == 22U * 8U,
               "x86_frame must match entry.S (15 GPRs, vector, error, 5 CPU words)");

#define X86_VEC_UD   6U
#define X86_CS       0x08U                  /* head.S's 64-bit code selector */

extern const u64 x86_vectors[32];
void x86_exception(struct x86_frame *f);

static u64 idt[2 * 32] __attribute__((aligned(16)));
static volatile int ud_selftest;

static void idt_init(void)
{
    for (u32 v = 0; v < 32U; v++) {
        u64 h = x86_vectors[v];

        /* 64-bit interrupt gate, present, DPL 0, no IST. */
        idt[2 * v] = (h & 0xFFFFULL) | ((u64)X86_CS << 16) | (0x8EULL << 40) |
                     (((h >> 16) & 0xFFFFULL) << 48);
        idt[2 * v + 1] = h >> 32;
    }

    struct __attribute__((packed)) { u16 limit; u64 base; } d = {
        (u16)(sizeof(idt) - 1U), (u64)(uintptr_t)idt,
    };
    __asm__ volatile("lidt %0" :: "m"(d));
}

static inline void outb(u16 p, u8 v)
{
    __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p));
}

void cpu_arch_init(void)
{
    /* Mask both 8259s: the BIOS leaves them on vectors 0x08-0x0F, which
     * would alias #DF..#PF the first time interrupts are enabled. The
     * LAPIC / IOAPIC replace them (XL-019). */
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
    idt_init();
    /* The LAPIC page sits just below 4 GB: reading it proves the identity
     * map reaches that far (a short map faults here and the test fails). */
    u32 lapic_ver = *(volatile u32 *)(uintptr_t)0xFEE00030UL;
    printk("x86: long mode, 4 GB identity map, IDT armed (LAPIC version 0x%x)\n",
           (unsigned)lapic_ver);

    /* The handler recognises this one #UD, steps over UD2 and returns. */
    ud_selftest = 1;
    __asm__ volatile("ud2" ::: "memory");
    printk(ud_selftest ? "x86: #UD self-test FAILED\n" : "x86: #UD self-test ok\n");
}

void x86_exception(struct x86_frame *f)
{
    u64 cr2;

    if (f->vector == X86_VEC_UD && ud_selftest) {
        ud_selftest = 0;
        f->rip += 2U;                       /* UD2 is 0F 0B */
        return;
    }
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    printk("x86: EXCEPTION vector %u error 0x%lx rip 0x%lx cr2 0x%lx\n",
           (unsigned)f->vector, (unsigned long)f->error,
           (unsigned long)f->rip, (unsigned long)cr2);
    cpu_arch_halt();
}

void cpu_arch_halt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

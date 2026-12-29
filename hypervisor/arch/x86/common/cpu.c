/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 CPU bring-up: the IDT for exceptions 0-31 and the boot
 * self-test that proves the exception path both reports and returns.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include "x86.h"
#include "pci.h"
#include "vendor.h"
#include "ioapic.h"
#include "acpi.h"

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
extern const u64 x86_irq_vectors[4];      /* timer, kick, spurious, posted (entry.S) */
extern const u64 x86_gsi_vectors[IOAPIC_PINS_MAX];
extern const u64 x86_msi_vectors[X86_MSI_VECS];

_Static_assert(X86_VEC_KICK >= 32U && X86_VEC_KICK < X86_VEC_GSI &&
               X86_VEC_GSI + IOAPIC_PINS_MAX <= X86_VEC_MSI &&
               X86_VEC_MSI + X86_MSI_VECS <= X86_VEC_PI &&
               X86_VEC_PI < X86_VEC_TIMER && X86_VEC_TIMER < X86_VEC_SPURIOUS,
               "the gates overlap no other; the timer goes first, the kick after the devices");
void x86_exception(struct x86_frame *f);

#ifdef CONFIG_X86_WX_TEST
#include "wx_test.h"
#include "irq_window_test.h"
#endif

static u64 idt[2 * 256] __attribute__((aligned(16)));
static volatile int ud_selftest;

/* GS base -> slot; slot -> &percpu[id] (arch/percpu.h). */
static struct percpu *percpu_slot[NR_CPUS];

static void set_gate(u32 v, u64 h)
{
    /* 64-bit interrupt gate, present, DPL 0, no IST. */
    idt[2 * v] = (h & 0xFFFFULL) | ((u64)X86_CS << 16) | (0x8EULL << 40) |
                 (((h >> 16) & 0xFFFFULL) << 48);
    idt[2 * v + 1] = h >> 32;
}

void x86_idt_load(void)
{
    struct __attribute__((packed)) { u16 limit; u64 base; } d = {
        (u16)(sizeof(idt) - 1U), (u64)(uintptr_t)idt,
    };
    __asm__ volatile("lidt %0" :: "m"(d));
}

static void idt_init(void)
{
    for (u32 v = 0; v < 32U; v++)
        set_gate(v, x86_vectors[v]);
    set_gate(X86_VEC_TIMER, x86_irq_vectors[0]);
    set_gate(X86_VEC_KICK, x86_irq_vectors[1]);
    set_gate(X86_VEC_SPURIOUS, x86_irq_vectors[2]);
    set_gate(X86_VEC_PI, x86_irq_vectors[3]);
    for (u32 p = 0; p < IOAPIC_PINS_MAX; p++)
        set_gate(X86_VEC_GSI + p, x86_gsi_vectors[p]);
    for (u32 k = 0; k < X86_MSI_VECS; k++)
        set_gate(X86_VEC_MSI + k, x86_msi_vectors[k]);
    x86_idt_load();
}

void x86_set_this_percpu(struct percpu *pc)
{
    u32 id = (u32)(pc - percpu);
    u64 slot = (u64)(uintptr_t)&percpu_slot[id];

    percpu_slot[id] = pc;
    x86_wrmsr(0xC0000101U, slot);                         /* IA32_GS_BASE */
}

void x86_percpu_bind(u32 pcpu)
{
    x86_set_this_percpu(&percpu[pcpu]);
}

/* the platform's S5 registers, read once at boot (the tables are
 * the firmware's, outside every VM); s5_why says why not if they are not
 * usable, and cpu_arch_system_off then only halts. */
static struct acpi_s5 s5;
static const char *s5_why = "not probed";

static void s5_init(void)
{
    const u8 *fadt = acpi_find("FACP");
    u64 dsdt = 0;

    s5_why = fadt == NULL ? "no FADT" : acpi_fadt_pm1(fadt, &s5, &dsdt);
    if (s5_why == NULL)
        s5_why = acpi_dsdt_s5((const u8 *)(uintptr_t)dsdt, &s5);
    if (s5_why == NULL)
        printk("x86: ACPI S5: PM1a_CNT 0x%x SLP_TYP %u, PM1b_CNT 0x%x SLP_TYP %u\n",
               (unsigned)s5.pm1a_cnt, (unsigned)s5.slp_typ_a,
               (unsigned)s5.pm1b_cnt, (unsigned)s5.slp_typ_b);
    else
        printk("x86: ACPI S5: none (%s): system off halts\n", s5_why);
}

void cpu_arch_init(void)
{
    x86_mmu_init();                       /* before any AP starts */
    x86_percpu_bind(0);                   /* the IRQ path reads it from here on */
    /* Mask both 8259s: the BIOS leaves them on vectors 0x08-0x0F, which
     * would alias #DF..#PF the first time interrupts are enabled. The
     * LAPIC replaces them; smp_init masks every I/O APIC pin. */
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

    lapic_enable();
    lapic_timer_calibrate();
    lapic_timer_selftest();
    smp_init();
    x86_virt_cpu_init(0);
    (void)x86_pci_ecam_init(acpi_find("MCFG"));
    pci_scan(false);                      /* before any VM is created; firmware numbered the buses */
    pci_place_vf_bars();
    printk("x86: PCI: %u devices\n", (unsigned)pci_n_pdevs);
    x86_iommu_init();
    s5_init();
#ifdef CONFIG_X86_WX_TEST
    x86_irq_window_test();                /* test-only, both */
    x86_wx_test();
#endif
}

void x86_exception(struct x86_frame *f)
{
    u64 cr2;

    if (f->vector >= 32U) {
        x86_irq((u32)f->vector);
        f->rflags &= ~RFLAGS_IF;            /* one interrupt a window, as arm64 */
        return;
    }
#ifdef CONFIG_X86_WX_TEST
    if (wx_fault(f))
        return;
#endif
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

#define PM1_SLP_TYP_SHIFT  10U
#define PM1_SLP_TYP_MASK   (7U << PM1_SLP_TYP_SHIFT)
#define PM1_SLP_EN         (1U << 13)

/* Keeps the register's other bits, as ACPI asks (Linux does the same). */
static void pm1_sleep(u16 port, u8 typ)
{
    u32 v = (u32)inw(port) & ~(PM1_SLP_TYP_MASK | PM1_SLP_EN);

    outw(port, (u16)(v | ((u32)typ << PM1_SLP_TYP_SHIFT) | PM1_SLP_EN));
}

/* ACRN's shutdown_system: every VM is off, so the other pCPUs are
 * idle; S5 through PM1a (and PM1b), and if the machine is still on 100 ms
 * later, or there is no usable S5, this pCPU halts as before.
 * shortcut: no ACPI_ENABLE through SMI_CMD first: QEMU and firmware that
 * traps SLP_EN in SMM power off either way; add it if a board halts here. */
void cpu_arch_system_off(void)
{
    if (s5_why == NULL) {
        pm1_sleep(s5.pm1a_cnt, s5.slp_typ_a);
        if (s5.pm1b_cnt != 0U)
            pm1_sleep(s5.pm1b_cnt, s5.slp_typ_b);
        for (u64 t = cpu_arch_now() + cpu_arch_timer_freq() / 10U; cpu_arch_now() < t; ) {
            __asm__ volatile("pause");
        }
        s5_why = "still on after the S5 write";
    }
    printk("x86: system off: %s - halting\n", s5_why);
    cpu_arch_halt();
}

/* Caches are coherent with every access the guest can make. */
void cpu_arch_dcache_clean(const void *p, size_t len)
{
    (void)p;
    (void)len;
}

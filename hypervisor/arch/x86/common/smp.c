/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Secondary pCPU bring-up (XL-019): ACPI MADT discovery, then INIT-SIPI-SIPI
 * to a 16-bit trampoline that enters long mode directly (head.S), one AP at
 * a time.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <sched.h>
#include <vm.h>
#include "acpi.h"
#include "ioapic.h"
#include "x86.h"

#define TRAMP_BASE     0x8000UL         /* must match head.S */
#define AP_STACK_SIZE  16384U
#define ICR_INIT       0x00004500U      /* INIT, level assert */
#define ICR_SIPI       0x00004600U      /* STARTUP | vector (page number) */

extern const u8 x86_tramp_start[], x86_tramp_end[];
/* Read by x86_ap_entry64 (head.S): one AP comes up at a time. */
volatile u64 x86_ap_stack;
volatile u32 x86_ap_id;

static u32 n_pcpus = 1;
static bool bringup_stopped;            /* a late AP would reuse the shared stack slot */
static u8 ap_stacks[NR_CPUS - 1][AP_STACK_SIZE] __attribute__((aligned(16)));

void smp_init(void)
{
    const u8 *madt = acpi_find("APIC");
    struct acpi_madt_info mi;
    u8 ids[NR_CPUS];
    u32 me = lapic_id();

    x86_apic_id[0] = (u8)me;
    if (madt == NULL || acpi_madt_parse(madt, ids, NR_CPUS, &mi) != 0) {
        printk("x86: no usable ACPI MADT, uniprocessor\n");
        return;
    }
    printk("x86: ACPI MADT: %u CPUs, IOAPIC 0x%x\n",
           (unsigned)mi.n_enabled, (unsigned)mi.ioapic_addr);
    x86_ioapic_init(mi.ioapic_addr, mi.ioapic_gsi_base);   /* every pin masked */
    n_pcpus = acpi_pcpu_map(ids, mi.n_ids, (u8)me, x86_apic_id, NR_CPUS);
}

s64 cpu_arch_power_on(u32 pcpu)
{
    if (pcpu == 0U || pcpu >= n_pcpus)
        return -1;
    if (bringup_stopped)
        return -2;                      /* an earlier AP is late: same failure */

    u8 *t = (u8 *)TRAMP_BASE;

    for (u32 i = 0; i < (u32)(x86_tramp_end - x86_tramp_start); i++)
        t[i] = x86_tramp_start[i];
    x86_ap_id = pcpu;
    x86_ap_stack = (u64)(uintptr_t)&ap_stacks[pcpu - 1U][AP_STACK_SIZE];

    lapic_ipi(x86_apic_id[pcpu], ICR_INIT);
    pit_wait_us(10000);
    for (u32 i = 0; i < 2U; i++) {
        lapic_ipi(x86_apic_id[pcpu], ICR_SIPI | (u32)(TRAMP_BASE >> 12));
        pit_wait_us(200);
    }
    for (u32 ms = 0; !__atomic_load_n(&percpu[pcpu].online, __ATOMIC_ACQUIRE); ms++) {
        if (ms >= 1000U) {           /* wall-clock budget, generous for TCG */
            bringup_stopped = true;
            return -2;
        }
        pit_wait_us(1000);
    }

    /* Ready means it takes IPIs too, and acknowledges them: the AP waits
     * for two kicks before its scheduler loop (where a pinned vCPU may keep
     * IF clear); a missing EOI would hold the second one pending. */
    for (u32 n = 1; n <= 2U; n++) {
        cpu_arch_kick(pcpu);
        for (u32 us = 0; x86_kicks[pcpu] < n; us += 100U) {
            if (us >= 100000U)
                return -3;
            pit_wait_us(100);
        }
    }
    return 0;
}

void x86_secondary_main(u32 id)
{
    x86_percpu_bind(id);
    x86_idt_load();
    lapic_enable();
    x86_virt_cpu_init(id);

    struct vcpu *v = vcpu_for_pcpu(id);
    percpu[id].cur_vcpu = v;
    percpu[id].cpu_id = id;
    __atomic_store_n(&percpu[id].online, 1, __ATOMIC_RELEASE);

    while (x86_kicks[id] < 2U)
        __asm__ volatile("sti; hlt; cli" ::: "memory");

    printk("[hv] pCPU%u online, entering guest\n", (unsigned)id);
    sched_loop(id);
}

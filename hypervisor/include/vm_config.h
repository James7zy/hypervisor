/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VM_CONFIG_H
#define HV_VM_CONFIG_H

#include <types.h>
#include <vm.h>       /* NR_VMS */

/* XL-003/ARM: a device window identity-mapped into one VM's second stage
 * (4 KB granular; size 0 = unused slot). Every other device address faults.
 * shortcut: two fixed slots cover the first passthrough device (HV-027);
 * switch to a pointer + count when a VM needs more. */
#define VM_MAX_DEV_WIN 2U
struct vm_dev_window {
    uintptr_t base;
    size_t    size;
};

struct vm_config {
    u32       vmid;
    uintptr_t entry;       /* guest address of the kernel entry point    */
    /* Exact RAM authorization: [mem_base, mem_base + mem_size) -> ram_pa. */
    uintptr_t mem_base;    /* guest address of RAM base                  */
    uintptr_t ram_pa;      /* physical address backing mem_base (second stage)*/
    size_t    mem_size;
    uintptr_t bootinfo_ipa; /* guest address where the boot info (e.g. a
                               device tree) is visible to the guest      */
    /* Per-vCPU pCPU affinity (M11 slice A, D6): vCPU i runs on
     * vcpu_pcpu[i]. 1:N is legal data (several vCPUs may name one pCPU);
     * shared EXECUTION arrives with slice B's scheduler — slice A runs the
     * lowest-(vmi,idx) vCPU of a pCPU and leaves the rest pending. Bounds
     * are validated at boot in vm_init(). */
    u8        vcpu_pcpu[VCPUS_PER_VM];
    uintptr_t vuart_base;  /* guest-physical base of the emulated console
                              UART (dm/vuart.c); same in every VM (unified
                              guest address map, ADR-0014) */
    u32       vuart_irq;   /* virtual INTID the vuart raises in this VM */
    u32       upcall_irq;  /* HSM-007: virq line for io_req upcalls (0 = none) */
    struct vm_dev_window dev_win[VM_MAX_DEV_WIN];   /* authorized devices */
    /* XL-017 (ADR-0036), Service VM only: map the RAM of vm_configs[peer_ram_vm]
     * at IPA peer_ram_ipa (Normal WB, RW, XN). 0 = no peer window. */
    u32       peer_ram_vm;
    uintptr_t peer_ram_ipa;
};

/*
 * The static VM configuration table (ADR-0008), defined in vm_configs.c --
 * the one file outside arch/ allowed to read BOARD_* (ADR-0015). This
 * header stays board-free so dm/ and common code can use struct vm_config.
 */
extern const struct vm_config vm_configs[NR_VMS];

/* XL-004: the board config's initial physical-INTID claims (EL2-owned). */
void board_irq_owners_init(void);

#endif /* HV_VM_CONFIG_H */

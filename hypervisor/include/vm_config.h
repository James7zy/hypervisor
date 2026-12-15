/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VM_CONFIG_H
#define HV_VM_CONFIG_H

#include <types.h>
#include <vm.h>       /* NR_VMS */
#include <arch/vm_config.h>   /* struct vm_config_arch */

/* a device window identity-mapped into one VM's second stage
 * (4 KB granular; size 0 = unused slot). Every other device address faults.
 * shortcut: two fixed slots cover the first passthrough device;
 * switch to a pointer + count when a VM needs more. */
#define VM_MAX_DEV_WIN 2U
struct vm_dev_window {
    uintptr_t base;
    size_t    size;
};

/* ADR-0038 (ACRN load_order): how a slot comes to life. Static (0, the
 * default of every existing initializer): built and started at boot from
 * its own RAM partition. Post-launched: left EMPTY at boot, no RAM of its
 * own -- the device model creates it and supplies its RAM at run time,
 * inside the [mem_base, mem_base + mem_size) window. */
#define VM_LOAD_STATIC         0U
#define VM_LOAD_POST_LAUNCHED  1U

struct vm_config {
    u32       load_order;  /* VM_LOAD_* (ADR-0038)                       */
    uintptr_t entry;       /* guest address of the kernel entry point    */
    /* Exact RAM authorization: [mem_base, mem_base + mem_size) -> ram_pa. */
    uintptr_t mem_base;    /* guest address of RAM base                  */
    uintptr_t ram_pa;      /* physical address backing mem_base (second stage)*/
    size_t    mem_size;
    /* Per-vCPU pCPU affinity (M11 slice A, D6): vCPU i runs on
     * vcpu_pcpu[i]. 1:N is legal data (several vCPUs may name one pCPU);
     * shared EXECUTION arrives with slice B's scheduler — slice A runs the
     * lowest-(vmi,idx) vCPU of a pCPU and leaves the rest pending. Bounds
     * are validated at boot in vm_init(). A post-launched VM's
     * comes from the device model (vm_set_affinity) before it starts. */
    u8        vcpu_pcpu[VCPUS_PER_VM];
    /* how many vCPUs the guest has (1..VCPUS_PER_VM, checked in vm_init):
     * vcpu[0 .. nr_vcpus-1], and only their vcpu_pcpu entries count. The
     * other slots stay OFF and the guest sees no CPU, redistributor or PSCI
     * target for them. A post-launched VM's comes from vm_set_affinity. */
    u8        nr_vcpus;
    /* Real-time: each vCPU owns its pCPU (no other vCPU of any VM is
     * affined there) and is never time-sliced (sched_loop arms no quantum
     * for it). A post-launched VM's is vm_set_affinity's; a static one's
     * pCPUs vm_init checks. */
    bool      rt;
    /* The PMU passed through (ACRN's PMU passthrough for an RTVM): a
     * real-time VM only, whose pCPUs nothing else runs on, on a CPU that
     * has one (vm_arch_pmu_ok). A static VM's is the board's
     * (vm_arch_create refuses it otherwise); a post-launched VM's comes
     * with its rt from vm_set_affinity. */
    bool      pmu;
    /* A post-launched VM the device model made an OP-TEE client
     * (vm_set_affinity, vm_arch_tee); a static VM's is arch.tee_client. */
    bool      tee;
    /* ADR-0038 (2026-12-04 amendment), post-launched VMs only: the second
     * window MAP may target besides RAM -- the PCI MMIO window the device
     * model declares (vm_set_mmio_window) before the VM starts, for the
     * memory BARs it backs (ivshmem). 0 / 0 = none, the board's default. */
    uintptr_t mmio_base;
    size_t    mmio_size;
    uintptr_t vuart_base;  /* guest-physical base of the emulated console
                              UART (dm/vuart.c); same in every VM (unified
                              guest address map, ADR-0014) */
    u32       vuart_irq;   /* virtual INTID the vuart raises in this VM */
    /* guest-physical base of the emulated SP805 watchdog
     * (dm/vwdt.c; 0 = none) and the level line it raises. */
    uintptr_t vwdt_base;
    u32       vwdt_irq;
    u32       upcall_irq;  /* virq line for io_req upcalls (0 = none) */
    struct vm_dev_window dev_win[VM_MAX_DEV_WIN];   /* authorized devices */
    /* ADR-0036, Service VM only: map the RAM of vm_configs[peer_ram_vm]
     * at IPA peer_ram_ipa (Normal WB, RW, XN). 0 = no peer window. */
    u32       peer_ram_vm;
    uintptr_t peer_ram_ipa;
    /* Static VMs only: [ram_pa + boot_off, + boot_len) holds its
     * boot image as the loader left it; vm_init keeps a copy at
     * boot_copy_pa, memory no VM maps, and a guest reset reloads it
     * (vm_restart). boot_len 0: a reset only stops the VM. */
    uintptr_t boot_off;
    size_t    boot_len;
    uintptr_t boot_copy_pa;
    /* what only the arch reads -- arm64: Stage-2 VMID and the
     * device tree address; x86 (AMD-Core): ASID and boot parameters. */
    struct vm_config_arch arch;
};

/*
 * The static VM configuration table (ADR-0008), defined in vm_configs.c --
 * the one file outside arch/ allowed to read BOARD_* (ADR-0015). This
 * header stays board-free so dm/ and common code can use struct vm_config.
 */
extern const struct vm_config vm_configs[NR_VMS];

/* the board config's initial physical-INTID claims (EL2-owned). */
void board_irq_owners_init(void);

#endif /* HV_VM_CONFIG_H */

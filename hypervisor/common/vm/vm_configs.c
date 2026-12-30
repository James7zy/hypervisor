/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Static VM configuration table (ADR-0008). This is board configuration, so
 * it is the one file outside arch/ that reads BOARD_* (the permanent
 * exemption in scripts/check-arch-boundary.sh, ADR-0015).
 */
#include <types.h>
#include <board.h>
#include <vm.h>
#include <vm_config.h>

/* Every VM's console: the PL011 window and SPI the guest DTS describes. */
#define VM_VUART_CONFIG .vuart_base = BOARD_UART_BASE, .vuart_irq = BOARD_PL011_IRQ
/* the Service VM's console. In the release build the board hands
 * it the physical UART instead, and it has no vuart. */
#ifdef CONFIG_DEBUG_UART
#define VM0_CONSOLE VM_VUART_CONFIG
#elif defined(BOARD_RELEASE_CONSOLE)
#define VM0_CONSOLE BOARD_RELEASE_CONSOLE
#else
#error "release build: this board cannot hand the console UART to the Service VM"
#endif
#if !defined(CONFIG_DEBUG_UART) && defined(CONFIG_SVM_XVM2)
#error "release build: VM0's dev_win is the virtio window in this profile"
#endif
/* a watchdog for the guest VMs, where the board has one. Not the
 * Service VM's: its reset is the whole system's. */
#ifdef BOARD_VWDT_BASE
#define VM_VWDT_CONFIG .vwdt_base = BOARD_VWDT_BASE, .vwdt_irq = BOARD_VWDT_IRQ
#else
#define VM_VWDT_CONFIG
#endif
/* the Service VM (VM0) is told of a new io_req on this line. */
#define VM_SERVICE_UPCALL .upcall_irq = BOARD_HSM_UPCALL_IRQ

/* VM0's test-guest RAM is identity-mapped unless the board says where it is */
#ifndef BOARD_SVM_RAM_PA
#define BOARD_SVM_RAM_PA BOARD_SVM_MEM_BASE
#endif
#ifdef CONFIG_GUEST_SVM
const struct vm_config vm_configs[NR_VMS] = {
#ifdef CONFIG_SVM_SHARED_PCPU
    /*
     * ctxsw detector profile (M11 slice A, D3; shared EXECUTION since B1):
     * both vCPUs affinity to pCPU0 and round-robin via the WFI yield.
     * vSGI pending state is per target vCPU since M11 C T2 (was per
     * pCPU, which made vCPU1-aimed vSGIs reach vCPU0 on this profile).
     *
     * B1 boundary (gate-1 R5 + gate-2 additions): cases on this profile
     * must NOT use the vGIC, must NOT program CNTV, keep DAIF masked, and
     * must NOT write EL1 system registers (B1 switches GPR frame only —
     * divergent VBAR/CPACR/TPIDR/SCTLR values corrupt the other vCPU).
     * MPIDR_EL1 reads return the live VMPIDR_EL2, which resume does not
     * reprogram — a resumed vCPU sees the last fresh-LOADED vCPU's Aff0.
     * Cases also take no console input (the only remote vGIC publisher).
     * The runtime save/restore protocol (shadow vs live LR, wake merge)
     * lands in B2; until then sharing must not run Linux or any
     * interrupt-driven guest.
     */
    [0] = { .arch.vmid = 1, .entry = BOARD_SVM_ENTRY, .mem_base = BOARD_SVM_MEM_BASE,
            .ram_pa = BOARD_SVM_MEM_BASE, .mem_size = BOARD_SVM_MEM_SIZE,
            .arch.bootinfo_ipa = 0, .vcpu_pcpu = {0, 0}, .nr_vcpus = 2,
            VM0_CONSOLE, VM_SERVICE_UPCALL },
#else
    [0] = { .arch.vmid = 1, .entry = BOARD_SVM_ENTRY, .mem_base = BOARD_SVM_MEM_BASE,
#ifdef CONFIG_SVM_MEM_SIZE
            /* a bigger VM0 (tests/svm/cases/setway_share.c) */
            .ram_pa = BOARD_SVM_RAM_PA, .mem_size = CONFIG_SVM_MEM_SIZE,
#else
            .ram_pa = BOARD_SVM_RAM_PA, .mem_size = BOARD_SVM_MEM_SIZE,
#endif
            .arch.bootinfo_ipa = 0,
#ifdef CONFIG_SVM_KICK
            /* siblings that kick each other, VM1 on two of their pCPUs
             * (tests/svm/cases/kick.c, tests/x86/guest/kick.c). */
            .vcpu_pcpu = {0, 1, 2, 3}, .nr_vcpus = 4,
#elif defined(CONFIG_SVM_X86_STORM)
            /* its device interrupts where VM1 runs (tests/x86/guest/storm.c). */
            .vcpu_pcpu = {0, 2}, .nr_vcpus = 2, .arch.pt = BOARD_SVM_PT,
#else
            .vcpu_pcpu = {0, 1}, .nr_vcpus = 2,
#endif
#ifdef CONFIG_SVM_XVM2
            /* each VM owns one virtio-mmio page (s2bounds 3). */
            .dev_win = { { BOARD_VIRTIO_MMIO_BASE, 0x1000 } },
#endif
#ifdef BOARD_SVM_SMMU_UNASSIGNED
            BOARD_SVM_SMMU_UNASSIGNED,  /* a DMA device it was not given */
#endif
            VM0_CONSOLE, VM_SERVICE_UPCALL },
#endif
#if CONFIG_NR_VMS > 1
    /*
     * VM1's SVM guest: SAME guest-visible IPA as VM0 (entry/mem_base =
     * BOARD_SVM_MEM_BASE, unified guest address map) but a DIFFERENT backing
     * PA (BOARD_SVM2_RAM_PA) — the second-stage tables (arm64: Stage-2) map that shared IPA to a distinct
     * physical block per VM. This only works because every SVM test case
     * links at the SAME address via tests/svm/svm.lds (0x40200000): the
     * guest code executes correctly regardless of which physical RAM backs
     * its IPA.
     */
    [1] = { .arch.vmid = 2, .entry = BOARD_SVM_ENTRY, .mem_base = BOARD_SVM_MEM_BASE,
            .ram_pa = BOARD_SVM2_RAM_PA, .mem_size = BOARD_SVM_MEM_SIZE,
            .arch.bootinfo_ipa = 0,
#ifdef CONFIG_TEE_CLIENTS
            .arch.tee_client = true,    /* tests/svm/cases/tee_clients.c */
#endif
#ifdef CONFIG_SVM_PMU
            .rt = true, .pmu = true,   /* tests/svm/cases/pmu.c */
#endif
#ifdef CONFIG_SVM_XVM2
            /* Survivor profile (M11 C): BOTH pCPUs shared 2x2-on-2, VM1 vCPU1
             * on pCPU1 — the pCPU whose sibling survives the SYSTEM_OFF
             * (tests/svm/cases/xvm2.c). */
            .vcpu_pcpu = {0, 1}, .nr_vcpus = 2,
            .dev_win = { { BOARD_VIRTIO_MMIO_BASE + 0x1000, 0x1000 },
#ifdef BOARD_SVM2_PT_MMIO
                         BOARD_SVM2_PT_MMIO,   /* VM1's own device */
#endif
                       },
#ifdef BOARD_SVM2_PT
            .arch.pt = BOARD_SVM2_PT,       /* x86 passthrough profile */
#endif
#elif defined(CONFIG_SVM_KICK)
            .vcpu_pcpu = {0, 1}, .nr_vcpus = 2,
#ifdef BOARD_SVM2_WAKE_PT
            BOARD_SVM2_WAKE_PT,     /* what VM1 sleeps for (tests/svm/cases/kick.c) */
#endif
#elif defined(CONFIG_SVM_X86_STORM)
            .vcpu_pcpu = {0, 1}, .nr_vcpus = 2,
#elif defined(CONFIG_SVM_XVM)
            /* Cross-VM isolation profile (M11 C T5): VM1 vCPU1 shares
             * pCPU0 with VM0 vCPU0 (tests/svm/cases/xvm.c). */
            .vcpu_pcpu = {2, 0}, .nr_vcpus = 2,
#elif defined(CONFIG_SVM_MSI_STORM)
            /* its device's MSIs come where VM0 runs (tests/svm/cases/msi_storm.c). */
            .vcpu_pcpu = {0, 2}, .nr_vcpus = 2,
#else
            .vcpu_pcpu = {2, 3}, .nr_vcpus = 2,
#endif
#ifdef BOARD_SVM2_SMMU_PT
            BOARD_SVM2_SMMU_PT,     /* a PCI function behind the SMMU */
#endif
#ifdef BOARD_VM1_FWD_WIN
            BOARD_VM1_FWD_WIN,      /* tests/svm/cases/mmio_fwd.c, bench.c */
#endif
            VM_VUART_CONFIG },
#endif
};
#else
/* A slot the device model launches a VM in ([2] below). Entry: the kernel;
 * by default the RAM start, 2 MB aligned (booting.rst). */
#ifndef BOARD_DM_VM_ENTRY
#define BOARD_DM_VM_ENTRY BOARD_LINUX_RAM_IPA
#endif
#ifndef BOARD_DM_VM_VCPU_PCPU
#define BOARD_DM_VM_VCPU_PCPU {2, 3}
#endif
#define DM_VM_SLOT(id)                                                      \
    { .load_order = VM_LOAD_POST_LAUNCHED, .arch.vmid = (id),               \
      .entry = BOARD_DM_VM_ENTRY, .arch.bootinfo_ipa = BOARD_LINUX_DTB_IPA, \
      .mem_base = BOARD_LINUX_RAM_IPA, .mem_size = BOARD_DM_VM_RAM_SIZE,    \
      .vcpu_pcpu = BOARD_DM_VM_VCPU_PCPU, .nr_vcpus = 2,                    \
      VM_VUART_CONFIG, VM_VWDT_CONFIG }

const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .arch.vmid = 1,
            .entry = BOARD_LINUX_IMAGE_PA - BOARD_LINUX_RAM_PA + BOARD_LINUX_RAM_IPA,
            /* ADR-0038: the Service VM is larger -- the device model takes
             * post-launched VMs' RAM out of it. */
            .mem_base = BOARD_LINUX_RAM_IPA, .ram_pa = BOARD_LINUX_RAM_PA,
            .mem_size = BOARD_SERVICE_RAM_SIZE, .arch.bootinfo_ipa = BOARD_LINUX_DTB_IPA,
            .vcpu_pcpu = {0, 1}, .nr_vcpus = 2,
            VM0_CONSOLE, VM_SERVICE_UPCALL,
#ifdef BOARD_SERVICE_PT
            BOARD_SERVICE_PT,       /* a PCI function behind the SMMU */
#endif
#if CONFIG_NR_VMS > 1 && defined(BOARD_PEER_RAM_IPA)
            /* the device model reads VM1's virtqueues here. Boards
             * without a window (the x86 stub until AMD-DM) declare none. */
            .peer_ram_vm = 1, .peer_ram_ipa = BOARD_PEER_RAM_IPA,
#endif
          },
#if CONFIG_NR_VMS > 1
    /*
     * VM1's Linux guest: SAME guest-visible IPA map as VM0 (entry/mem_base/
     * bootinfo_ipa unchanged — one guest DTB compiled once, loaded at the same IPA
     * for both VMs) but backed by the distinct physical block at
     * BOARD_LINUX2_RAM_PA/BOARD_LINUX2_IMAGE_PA.
     */
    [1] = { .arch.vmid = 2,
            .entry = BOARD_LINUX2_IMAGE_PA - BOARD_LINUX2_RAM_PA + BOARD_LINUX_RAM_IPA,
            .mem_base = BOARD_LINUX_RAM_IPA, .ram_pa = BOARD_LINUX2_RAM_PA,
            .mem_size = BOARD_LINUX_RAM_SIZE, .arch.bootinfo_ipa = BOARD_LINUX_DTB_IPA,
            /* 2x2-on-2 (M11 C T7, adjudication 9.2): VM1 shares pCPU0/1
             * with VM0; pCPU2/3 belong to the post-launched VMs. */
            .vcpu_pcpu = {0, 1}, .nr_vcpus = 2,
#ifdef BOARD_LINUX2_BOOT_LEN
            /* the hypervisor reboots it from its boot image. */
            .boot_off = BOARD_LINUX2_BOOT_OFF, .boot_len = BOARD_LINUX2_BOOT_LEN,
            .boot_copy_pa = BOARD_LINUX2_BOOT_COPY_PA,
#endif
#ifdef BOARD_LINUX2_PT
            BOARD_LINUX2_PT,        /* a PCI function behind the IOMMU */
#endif
#ifdef CONFIG_TEE_CLIENTS
            .arch.tee_client = true,    /* HV_GUEST=linux_tee_clients */
#endif
#ifdef BOARD_VM1_FWD_WIN
            BOARD_VM1_FWD_WIN,      /* what hyper-dm --vmid 1 serves */
#endif
            VM_VUART_CONFIG, VM_VWDT_CONFIG },
#endif
#if CONFIG_NR_VMS > 2
    /*
     * ADR-0038: VM2 is post-launched -- EMPTY at boot, created by the
     * device model, which supplies its RAM inside this window. The Linux
     * VMs' DTB address, its own entry, on pCPU2/3 (a board may place it
     * elsewhere: x86, board.h). The DM
     * builds the guest's device tree from its copy of this layout
     * (devicemodel/arch/arm64/guest_layout.h, ADR-0039; stage2_build_test
     * compares the two; on x86 devicemodel/arch/x86/guest_layout.h, checked
     * against board.h by x86_guest_layout_test).
     * ponytail: entry and x0 stay here until the HSM
     * can set vCPU registers.
     */
    [2] = DM_VM_SLOT(3),
#endif
#if CONFIG_NR_VMS > 3
    [3] = DM_VM_SLOT(4),
#endif
};
#endif

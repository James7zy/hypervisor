# SPDX-License-Identifier: BSD-3-Clause

# Board selection works like Linux:
#
#   export ARCH=arm64                              # default; ARCH=x86 = QEMU pc build
#   export CROSS_COMPILE=aarch64-none-linux-gnu-   # that compiler must be on PATH
#   make qemu_virt_defconfig                       # copy arch/$(ARCH)/configs/ -> .config
#   make
#
# ARCH picks hypervisor/arch/<arch>/. The board comes from CONFIG_BOARD_* in the
# config file, which must have been generated for the same ARCH (CONFIG_ARCH_*).
# CONFIG defaults to .config; a sub-make may point it at a checked-in defconfig
# instead (see test-x86-stub).
ARCH ?= arm64
ifeq ($(wildcard hypervisor/arch/$(ARCH)/Makefile),)
$(error unsupported ARCH='$(ARCH)' (available: $(notdir $(wildcard hypervisor/arch/*))))
endif

CROSS_COMPILE_arm64 := aarch64-none-linux-gnu-
CROSS_COMPILE_x86   := x86_64-linux-gnu-
CROSS_COMPILE ?= $(CROSS_COMPILE_$(ARCH))

CONFIG ?= .config

# Goals that only write or remove the config, print help, or build for the
# host or a guest (host-test, hsm, dm-x86, hyper-trace), need neither a
# config nor a compiler. Nor do host test binaries: host-test builds the
# ThreadSanitizer ones in a sub-make.
BUILD_DIR ?= build
ifeq ($(filter %_defconfig defconfig clean help menuconfig host-test hsm hsm-clean dm-x86 \
    hyper-trace hyper-trace-x86 $(BUILD_DIR)/host/%,$(MAKECMDGOALS)),)
need-config := y

ifeq ($(wildcard $(CONFIG)),)
$(error $(CONFIG) not found. Run 'make <board>_defconfig' first (see 'make help'))
endif
cfg-arch  := $(shell sed -n 's/^CONFIG_ARCH_\([A-Z0-9_]*\)=y$$/\1/p' $(CONFIG) | tr 'A-Z' 'a-z')
cfg-board := $(shell sed -n 's/^CONFIG_BOARD_\([A-Z0-9_]*\)=y$$/\1/p' $(CONFIG) | tr 'A-Z' 'a-z')
ifneq ($(words $(cfg-arch)),1)
$(error $(CONFIG) must set exactly one CONFIG_ARCH_<arch>=y (found: $(cfg-arch)))
endif
ifneq ($(words $(cfg-board)),1)
$(error $(CONFIG) must set exactly one CONFIG_BOARD_<board>=y (found: $(cfg-board)))
endif
ifneq ($(cfg-arch),$(ARCH))
$(error $(CONFIG) was generated for arch '$(cfg-arch)' but ARCH=$(ARCH). Run: ARCH=$(ARCH) make <board>_defconfig)
endif
# There is no BOARD variable (as in Linux); restating the config's is harmless.
ifeq ($(origin BOARD),command line)
ifneq ($(BOARD),$(cfg-board))
$(error BOARD=$(BOARD) contradicts $(CONFIG), which selects board '$(cfg-board)'. Run: make <board>_defconfig)
endif
endif
BOARD := $(cfg-board)
CONFIG_DEFS := $(shell \
    sed -n 's/^CONFIG_\([A-Za-z0-9_]*\)=y$$/-DCONFIG_\1=1/p' $(CONFIG))

ifeq ($(shell which $(CROSS_COMPILE)gcc 2>/dev/null),)
$(error '$(CROSS_COMPILE)gcc' not found in PATH. Put the toolchain on PATH and export CROSS_COMPILE (e.g. CROSS_COMPILE=$(CROSS_COMPILE_$(ARCH))))
endif
endif

CC      := $(CROSS_COMPILE)gcc
CPP     := $(CROSS_COMPILE)cpp
LD      := $(CROSS_COMPILE)ld
OBJCOPY := $(CROSS_COMPILE)objcopy

OBJ_DIR   := $(BUILD_DIR)/obj
ELF       := $(BUILD_DIR)/hypervisor.elf
BIN       := $(BUILD_DIR)/hypervisor.bin

HV_GUEST ?= linux

CFLAGS := \
    -ffreestanding -nostdlib -nostartfiles \
    -fno-pic -fno-stack-protector \
    -fno-strict-aliasing \
    -Wall -Wextra -Werror -O2 -g

# the Linux profiles' VM slots: arm64 has a second one for the device model
LINUX_NR_VMS_arm64 := 4
LINUX_NR_VMS_x86   := 3
ifeq ($(HV_GUEST),svm)
CFLAGS += -DCONFIG_GUEST_SVM=1
else ifeq ($(HV_GUEST),svm_dual)
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2
else ifeq ($(HV_GUEST),svm_pmu)
# svm_dual with VM1 a real-time VM that has the PMU passed through
# (vm_configs.c): test-qemu-pmu only.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_PMU=1
else ifeq ($(HV_GUEST),svm_tee_clients)
# svm_dual with VM1 a TEE client (vm_configs.c): the OP-TEE two-client
# check, under TF-A + OP-TEE only (test-svm-tee-clients-build).
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_TEE_CLIENTS=1
else ifeq ($(HV_GUEST),svm_ctxsw)
# M11 slice A ctxsw detector: shared-affinity data (see vm_configs.c); only
# make test-qemu-ctxsw builds this profile.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=1 -DCONFIG_SVM_SHARED_PCPU=1
else ifeq ($(HV_GUEST),svm_xvm)
# M11 slice C cross-VM isolation: VM0 vCPU0 and VM1 vCPU1 share pCPU0 (see
# vm_configs.c); only make test-qemu-xvm builds this profile.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM=1
# SVM_MEM_SIZE: VM0's RAM, when it is not 2 MB (test-qemu-setway-share).
CFLAGS += $(if $(SVM_MEM_SIZE),-DCONFIG_SVM_MEM_SIZE=$(SVM_MEM_SIZE))
else ifeq ($(HV_GUEST),svm_kick)
# VM0's four vCPUs on pCPU0-3, VM1's two on pCPU0 and 1 (vm_configs.c);
# only make test-qemu-kick and test-x86 build this profile.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_KICK=1
else ifeq ($(HV_GUEST),svm_x86_storm)
# VM0's two vCPUs on pCPU0 and 2, VM1's on pCPU0; VM0 has QEMU's edu
# (board.h); only make test-x86 builds this profile.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_X86_STORM=1
else ifeq ($(HV_GUEST),svm_xvm2)
# M11 slice C survivor detector: BOTH pCPUs shared 2x2-on-2 (see
# vm_configs.c); make test-qemu-xvm2 and test-qemu-s2fault build this profile.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1
else ifeq ($(HV_GUEST),svm_s2perm)
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1 -DCONFIG_SVM_S2PERM=1
CFLAGS += -Itests/svm
else ifeq ($(HV_GUEST),svm_carveout)
# svm_xvm2 with VM1's RAM declared firmware memory (board.h
# BOARD_FW_CARVEOUT); make test-qemu-carveout only.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1 -DCONFIG_SVM_CARVEOUT=1
else ifeq ($(HV_GUEST),svm_serror)
# svm_xvm2 plus the EL2 hook that fakes a guest SError (QEMU has none).
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1 -DCONFIG_SVM_SERROR=1
CFLAGS += -Itests/svm
else ifeq ($(HV_GUEST),svm_wx)
# svm plus the EL2 hook that probes EL2's own W^X and guest-RAM map.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_SVM_WX=1
CFLAGS += -Itests/svm
else ifeq ($(HV_GUEST),svm_fwb)
# svm plus the EL2 hook that reads a guest page's combined memory type.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_SVM_FWB=1
CFLAGS += -Itests/svm
else ifeq ($(HV_GUEST),svm_ptdev)
# svm_dual plus the test hook that drives the PTDEV table.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_PTDEV=1
CFLAGS += -Itests/svm
else ifeq ($(HV_GUEST),svm_smmu)
# svm_dual with the SMMUv3 driver and VM1's edu device
# (QEMU -M virt,iommu=smmuv3; make test-qemu-smmu only). VM1's
# domain (2 MB of RAM, the ITS doorbell page) needs a handful of table
# pages: 16.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_ARM_SMMUV3=1 -DCONFIG_SVM_SMMU=1
CFLAGS += -DCONFIG_IOMMU_POOL_PAGES=16
# SMMU_BRIDGE=1, VM1's edu behind a PCIe root port (test-qemu-smmu).
CFLAGS += $(if $(SMMU_BRIDGE),-DCONFIG_SVM_SMMU_BRIDGE=1)
# SMMU_PTRESET=1, VM1's static function is igb's link partner, an e1000 (test-qemu-ptreset).
CFLAGS += $(if $(SMMU_PTRESET),-DCONFIG_SVM_PTRESET=1)
# SMMU_MSI_STORM=1, VM1's vCPU 0 on VM0's pCPU0 (test-qemu-msi-storm).
CFLAGS += $(if $(SMMU_MSI_STORM),-DCONFIG_SVM_MSI_STORM=1)
else ifeq ($(HV_GUEST),svm_x86)
# svm_xvm2 plus the x86 MMIO test device (make test-x86 only).
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1 -DCONFIG_X86_MMIO_TESTDEV=1
CFLAGS += -Itests/x86
else ifeq ($(HV_GUEST),svm_x86_pt)
# svm_x86 plus VM1's passthrough table (QEMU q35 with an edu device).
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1 -DCONFIG_X86_MMIO_TESTDEV=1
CFLAGS += -DCONFIG_X86_PT_TEST=1
CFLAGS += -Itests/x86
else ifeq ($(HV_GUEST),svm_x86_wx)
# svm_x86 plus the boot probe of the hypervisor's own page tables.
CFLAGS += -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 -DCONFIG_SVM_XVM2=1 -DCONFIG_X86_MMIO_TESTDEV=1
CFLAGS += -DCONFIG_X86_WX_TEST=1
CFLAGS += -Itests/x86
else ifeq ($(HV_GUEST),linux)
# ADR-0038: VM2 and VM3 are post-launched (the device model creates them).
CFLAGS += -DCONFIG_NR_VMS=$(LINUX_NR_VMS_$(ARCH))
# X86_PF_HOLDER=1: x86's VM1 holds the igb PF (board.h; make test-x86-dm).
CFLAGS += $(if $(X86_PF_HOLDER),-DCONFIG_X86_PF_HOLDER=1)
else ifeq ($(HV_GUEST),linux_tee_clients)
# linux with VM1 a TEE client and an OP-TEE node in VM0's and VM1's guest
# DTB: both Linux VMs reach OP-TEE, under TF-A + OP-TEE only.
CFLAGS += -DCONFIG_NR_VMS=$(LINUX_NR_VMS_$(ARCH)) -DCONFIG_TEE_CLIENTS=1
else ifeq ($(HV_GUEST),linux_smmu)
# linux plus the SMMUv3 and the PCIe scan (make test-linux:
# QEMU -M virt,iommu=smmuv3,highmem-ecam=off, LINUX_QEMU_ARGS). The
# SMMU's table pool, in its 2 MB block (BOARD_SMMU_MEM_PA) with the stream
# table and queues, so at most about 500 pages and no more than
# CONFIG_PGTABLE_POOL_PAGES (pg_pool_init): it mirrors the 128 MB of VM2 and
# of VM3 (2 MB blocks when the DM got 2 MB pages, else about 66 pages each
# for scattered 4 KB ones) and VM1's, which
# holds the igb PF (2 MB blocks: a few tables), and the Service VM's, which
# holds the qemu-xhci (its 768 MB in 2 MB blocks), plus a stream-table page
# per StreamID group. The CPU's (Stage-2), in
# the board's carve-out since it left the image, keeps 192 for the four
# VMs' Stage-2. VM0 and VM1 boot with Linux's pseudo-NMI on
# (GUEST_PSEUDO_NMI, the guest DTBs' bootargs): they mask interrupts with
# the priority mask, VM2 with PSTATE.I, so the gate runs both.
CFLAGS += -DCONFIG_NR_VMS=$(LINUX_NR_VMS_$(ARCH)) -DCONFIG_ARM_SMMUV3=1 -DCONFIG_IOMMU_POOL_PAGES=160 \
          -DCONFIG_PGTABLE_POOL_PAGES=192 -DCONFIG_GUEST_PSEUDO_NMI=1
else
$(error HV_GUEST must be 'linux', 'linux_smmu', 'linux_tee_clients', 'svm', 'svm_dual', 'svm_pmu', 'svm_tee_clients', 'svm_ctxsw', 'svm_xvm', 'svm_kick', 'svm_xvm2', 'svm_s2perm', 'svm_carveout', 'svm_serror', 'svm_wx', 'svm_fwb', 'svm_ptdev', 'svm_smmu', 'svm_x86', 'svm_x86_pt', 'svm_x86_storm' or 'svm_x86_wx')
endif

ASFLAGS := -g

include hypervisor/Makefile
ifneq ($(need-config),)
include hypervisor/arch/$(ARCH)/Makefile
endif

INCLUDES := $(hv-includes) $(arch-includes)

CFLAGS  += $(arch-cflags) $(CONFIG_DEFS) $(board-cflags) $(INCLUDES)
ASFLAGS += $(CONFIG_DEFS) $(board-cflags) $(INCLUDES)

# scripts/run-qemu.sh sizes -smp from this, so QEMU's pCPU count can never
# drift from the NR_CPUS the hypervisor was built with.
export HV_NR_CPUS := $(board-nr-cpus)

ALL_OBJS  := $(addprefix $(OBJ_DIR)/, $(hv-objs) $(arch-objs) $(board-drivers))
ifeq ($(HV_GUEST),svm_s2perm)
ALL_OBJS += $(OBJ_DIR)/tests/svm/s2perm_fixture.o
endif
LD_SCRIPT := $(arch-ldscript)

# Objects also depend on the flags they were built with: -MMD tracks headers
# only, so a changed CONFIG_*, HV_GUEST or board.mk value (CONFIG_NR_CPUS)
# would leave stale objects behind. The stamp changes only with the flags.
# The stamp rule below is the first with a target: without this, a bare
# `make` would build only the first object.
.DEFAULT_GOAL := all

ifneq ($(need-config),)
FLAGS_STAMP := $(OBJ_DIR)/.flags
flags-now   := $(CC) $(CFLAGS) | $(ASFLAGS)
ifneq ($(flags-now),$(file < $(FLAGS_STAMP)))
$(shell mkdir -p $(OBJ_DIR))
$(file > $(FLAGS_STAMP),$(flags-now))
endif
$(ALL_OBJS): $(FLAGS_STAMP)
endif

SVM_CFLAGS := -ffreestanding -nostdlib -nostartfiles -fno-pic -fno-pie \
              -Wall -Wextra -Werror -O2 -g -Ihypervisor/include
# Bare-metal SVM test guests: one shared runtime, one binary per case
# (tests/svm/cases/<case>.c -> $(BUILD_DIR)/svm/svm-<case>.bin).
SVM_CASES  := basic release sysoff sysoff_peer vtimer wfi vgicfuzz vm1 traps psci ctxsw preempt hcall s2fault mmio_isv0 mmio_isv0_mmu mmio_isv0_hold pause_confirm pause_smp pause_timer pause_dual pause_fault ioreq mmio_fwd serror survivor lifecycle mmio_pt smmu smmu_unassigned ptreset throttle sbuf bench bench_ctxsw regtrap setway mops tee tee_clients debug undef impdef pmu kick msi_storm
SVM_BINS   := $(SVM_CASES:%=$(BUILD_DIR)/svm/svm-%.bin)
SVM_COMMON := tests/svm/svm_lib.c tests/svm/svm_vectors.S

HOST_CC    := cc

.PHONY: all run clean defconfig menuconfig help svm check-offsets check-atomics host-test check-arch-boundary irqinj \
	test-svm-build test-svm-dual-build test-svm-tee-clients-build test-qemu test-qemu-vtimer \
	test-qemu-traps test-qemu-setway test-qemu-regtrap test-qemu-mops test-qemu-fgt test-qemu-undef test-qemu-impdef test-qemu-tee test-qemu-debug test-qemu-psci test-qemu-dual test-qemu-pmu test-qemu-shell \
	test-qemu-ctxsw test-qemu-preempt test-qemu-hcall test-qemu-ioreq test-qemu-mmio-fwd test-qemu-pause-confirm \
	test-qemu-pause-confirm-xvm2 test-qemu-hcall-xvm2 test-qemu-lifecycle test-qemu-lifecycle-xvm2 test-qemu-pause-smp \
	test-qemu-pause-timer test-qemu-pause-dual test-qemu-pause-fault \
	test-qemu-s2fault test-qemu-serror test-qemu-s2bounds test-qemu-fwb test-qemu-carveout test-qemu-wx test-qemu-mmio-pt test-qemu-mmio-isv0 \
	test-qemu-mmio-isv0-mmu \
	test-qemu-mmio-isv0-vm1 test-qemu-throttle test-qemu-sbuf \
	test-linux linux-gate-images linux-gate-build test-hsm-fuzz test-soak test-x86-stub test-x86-linux test-x86-dm test guest hsm hsm-clean

.NOTPARALLEL: test

all: $(ELF) $(BIN)

-include $(ALL_OBJS:.o=.d)

$(BIN): $(ELF)
ifeq ($(ARCH),arm64)
	@# booti needs head.S's Image header: text_offset 0x80000, flags 0xa, magic.
	$(OBJCOPY) -O binary $< $@.new
	@test "$$(od -An -tx8 -j8 -N8 $@.new | tr -d ' ')$$(od -An -tx8 -j24 -N8 $@.new | tr -d ' ')$$(od -An -tx4 -j56 -N4 $@.new | tr -d ' ')" = \
	    "0000000000080000000000000000000a644d5241" || \
	    { echo "$@: not an arm64 Image (head.S header)"; exit 1; }
	mv $@.new $@
else
	$(OBJCOPY) -O binary $< $@
endif

$(ELF): $(ALL_OBJS) $(LD_SCRIPT)
	@mkdir -p $(dir $@)
	$(LD) -T $(LD_SCRIPT) --no-warn-rwx-segments -o $@ $(ALL_OBJS)

$(OBJ_DIR)/tests/svm/s2perm_fixture.o: tests/svm/s2perm_fixture.c tests/svm/s2perm_fixture.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OBJ_DIR)/%.o: hypervisor/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OBJ_DIR)/%.o: hypervisor/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -MMD -MP -c -o $@ $<

.SECONDARY: $(SVM_BINS:.bin=.elf)
svm: $(SVM_BINS)

$(BUILD_DIR)/svm/svm-%.elf: tests/svm/cases/%.c $(SVM_COMMON) tests/svm/svm_lib.h hypervisor/include/hypercall.h tests/svm/svm_fp.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds \
	      -o $@ $< $(SVM_COMMON)

# The impdef case writes IMPDEF registers only on QEMU's board: it needs
# the board, and a rebuild when the board changes.
$(BUILD_DIR)/svm/svm-impdef.elf: $(FLAGS_STAMP)
$(BUILD_DIR)/svm/svm-impdef.elf: SVM_CFLAGS += $(filter -DCONFIG_BOARD_%,$(CONFIG_DEFS))

# VM0's half of the smmu case is smmu.c built again.
$(BUILD_DIR)/svm/svm-smmu_unassigned.elf: tests/svm/cases/smmu.c
SVM_CFLAGS += $(if $(SMMU_BRIDGE),-DSMMU_BRIDGE=1)

# FP canaries are trustworthy only if the compiler never touches v0-v31
# (M11 C T3).
$(BUILD_DIR)/svm/svm-ctxsw.elf $(BUILD_DIR)/svm/svm-s2perm_survivor.elf $(BUILD_DIR)/svm/svm-fwb.elf: SVM_CFLAGS += -mgeneral-regs-only
# The guest never enables FP, so forbid the compiler from vectorizing its
# Stage-1 table init into q0/d0 accesses.
$(BUILD_DIR)/svm/svm-mmio_isv0_mmu.elf $(BUILD_DIR)/svm/svm-setway.elf $(BUILD_DIR)/svm/svm-mops.elf: SVM_CFLAGS += -mgeneral-regs-only
# The guest never enables FP; forbid vectorizing the io_req slot loop.
# The SMMU case's failure messages are char arrays a literal initialises,
# which GCC copies through q registers: a failing check hung instead of
# reporting.
$(BUILD_DIR)/svm/svm-smmu.elf $(BUILD_DIR)/svm/svm-smmu_unassigned.elf $(BUILD_DIR)/svm/svm-ptreset.elf: SVM_CFLAGS += -mgeneral-regs-only
$(BUILD_DIR)/svm/svm-ioreq.elf $(BUILD_DIR)/svm/svm-vgicfuzz.elf: SVM_CFLAGS += -mgeneral-regs-only
# The MMIO-forwarding guest polls the shared page; keep the slot loop off FP/SIMD too.
$(BUILD_DIR)/svm/svm-mmio_fwd.elf $(BUILD_DIR)/svm/svm-throttle.elf: SVM_CFLAGS += -mgeneral-regs-only
# The OP-TEE guest builds its messages in loops; it never enables FP either.
$(BUILD_DIR)/svm/svm-tee.elf $(BUILD_DIR)/svm/svm-tee_clients.elf: SVM_CFLAGS += -mgeneral-regs-only
$(BUILD_DIR)/svm/svm-tee_clients.elf: tests/svm/cases/tee.c
# the sample sort and the slot access stay off FP/SIMD.
$(BUILD_DIR)/svm/svm-bench.elf $(BUILD_DIR)/svm/svm-bench_ctxsw.elf: SVM_CFLAGS += -mgeneral-regs-only

$(BUILD_DIR)/svm/svm-%.bin: $(BUILD_DIR)/svm/svm-%.elf
	$(OBJCOPY) -O binary $< $@

.PHONY: vspi test-qemu-vspi
VSPI_BINS := $(BUILD_DIR)/vspi/vspi-vm0.bin $(BUILD_DIR)/vspi/vspi-vm1.bin
.SECONDARY: $(VSPI_BINS:.bin=.elf)
vspi: $(VSPI_BINS)

$(BUILD_DIR)/vspi/vspi-vm%.elf: tests/arm64/vspi/vspi_main.c tests/arm64/vspi/vspi_entry.S tests/arm64/vspi/vspi_vectors.S tests/arm64/vspi/vspi.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -mstrict-align -fno-stack-protector \
	      -DVSPI_VM_ID=$* -T tests/arm64/vspi/vspi.lds -o $@ \
	      tests/arm64/vspi/vspi_main.c tests/arm64/vspi/vspi_entry.S tests/arm64/vspi/vspi_vectors.S

$(BUILD_DIR)/vspi/vspi-vm%.bin: $(BUILD_DIR)/vspi/vspi-vm%.elf
	$(OBJCOPY) -O binary $< $@

VSPI_BUILD_DIR ?= build/test-vspi
test-qemu-vspi:
	$(MAKE) BUILD_DIR=$(VSPI_BUILD_DIR) HV_GUEST=svm_dual all vspi
	HYPERVISOR_ELF=$(VSPI_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(VSPI_BUILD_DIR)/vspi/vspi-vm0.bin \
	SVM_BIN2=$(VSPI_BUILD_DIR)/vspi/vspi-vm1.bin sh tests/integration/run_vspi_test.sh

# HC_VM_IRQLINE delivers a virtual SPI into a bare-metal guest.
IRQINJ_BUILD_DIR ?= build/test-irqinj
IRQINJ_BINS := $(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm0.bin \
               $(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm1.bin

irqinj: $(IRQINJ_BINS)

$(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm%.elf: tests/arm64/irqinj/irqinj_main.c \
    tests/arm64/irqinj/irqinj_entry.S tests/arm64/irqinj/irqinj_vectors.S tests/arm64/irqinj/irqinj.lds \
    hypervisor/arch/arm64/board/$(BOARD)/board.h
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -mstrict-align -fno-stack-protector \
	      -DIRQINJ_VM_ID=$* -Ihypervisor/arch/arm64/board/$(BOARD) -T tests/arm64/irqinj/irqinj.lds -o $@ \
	      tests/arm64/irqinj/irqinj_main.c tests/arm64/irqinj/irqinj_entry.S \
	      tests/arm64/irqinj/irqinj_vectors.S

$(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm%.bin: $(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm%.elf
	$(OBJCOPY) -O binary $< $@

test-qemu-irqinj:
	$(MAKE) BUILD_DIR=$(IRQINJ_BUILD_DIR) HV_GUEST=svm_ptdev all irqinj
	HYPERVISOR_ELF=$(IRQINJ_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm0.bin \
	SVM_BIN2=$(IRQINJ_BUILD_DIR)/irqinj/irqinj-vm1.bin sh tests/integration/run_irqinj_test.sh

# M11 ctxsw detector: cooperative round-robin on the shared-affinity
# profile. Controlled-red through slice A; GREEN and in the `test`
# aggregate since slice B1 (GPR-level; EL1-sysreg stamps join in B2).
CTXSW_BUILD_DIR := build/test-ctxsw
# each vCPU's breakpoints, watchpoints, step and OS lock across switches
test-qemu-debug:
	$(MAKE) BUILD_DIR=$(CTXSW_BUILD_DIR) HV_GUEST=svm_ctxsw all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(CTXSW_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(CTXSW_BUILD_DIR)/svm/svm-debug.bin SVM_FORBID=tests/svm/expect/debug-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/debug.txt

test-qemu-ctxsw:
	$(MAKE) BUILD_DIR=$(CTXSW_BUILD_DIR) HV_GUEST=svm_ctxsw all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(CTXSW_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(CTXSW_BUILD_DIR)/svm/svm-ctxsw.bin QEMU_EXTRA_ARGS="-cpu cortex-a76" \
	SVM_EXPECT_RE='wfi exits [0-9]{2,}' \
	sh tests/integration/run_svm_test.sh tests/svm/expect/ctxsw.txt

# M11 slice D preemption gate: the same shared-pCPU profile as ctxsw, but
# neither vCPU ever yields — WITHOUT the EL2 tick the run times out with
# vCPU1 unscheduled (shared-pCPU starvation, ADR-0019; controlled red in
# docs/debug/2026-11-07-m11-d-preempt-controlled-red.md).
PREEMPT_BUILD_DIR := build/test-preempt
test-qemu-preempt:
	$(MAKE) BUILD_DIR=$(PREEMPT_BUILD_DIR) HV_GUEST=svm_ctxsw all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(PREEMPT_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PREEMPT_BUILD_DIR)/svm/svm-preempt.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/preempt.txt

# M11 slice C cross-VM isolation on a shared pCPU: one source, one image per
# VM (vspi precedent), FP-canary-safe flags.
.PHONY: xvm test-qemu-xvm
XVM_BINS := $(BUILD_DIR)/xvm/xvm-vm0.bin $(BUILD_DIR)/xvm/xvm-vm1.bin
.SECONDARY: $(XVM_BINS:.bin=.elf)
xvm: $(XVM_BINS)

$(BUILD_DIR)/xvm/xvm-vm%.elf: tests/svm/cases/xvm.c $(SVM_COMMON) tests/svm/svm_lib.h hypervisor/include/hypercall.h tests/svm/svm_fp.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -DXVM_ID=$* \
	      -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

$(BUILD_DIR)/xvm/xvm-vm%.bin: $(BUILD_DIR)/xvm/xvm-vm%.elf
	$(OBJCOPY) -O binary $< $@

XVM_BUILD_DIR := build/test-xvm
test-qemu-xvm:
	$(MAKE) BUILD_DIR=$(XVM_BUILD_DIR) HV_GUEST=svm_xvm all xvm
	LINUX_IMAGE= HYPERVISOR_ELF=$(XVM_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(XVM_BUILD_DIR)/xvm/xvm-vm0.bin \
	SVM_BIN2=$(XVM_BUILD_DIR)/xvm/xvm-vm1.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/xvm.txt

# Interrupts without end between VM0's vCPUs leave VM1, on the same pCPUs, its
# time (kick.c: three sets of 2.75 s), and the interrupt it sleeps for (three
# of 1.2 s). SVM_SHOW: what it ran in each window, for the log.
KICK_BUILD_DIR := build/test-kick
.PHONY: test-qemu-kick
test-qemu-kick:
	$(MAKE) BUILD_DIR=$(KICK_BUILD_DIR) HV_GUEST=svm_kick all $(KICK_BUILD_DIR)/svm/svm-kick.bin
	LINUX_IMAGE= HYPERVISOR_ELF=$(KICK_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(KICK_BUILD_DIR)/svm/svm-kick.bin SVM_BIN2=$(KICK_BUILD_DIR)/svm/svm-kick.bin \
	SVM_FORBID=tests/svm/expect/kick-forbid.txt SVM_SHOW='KICK[01]: (pCPU|fewest|began|waits)' SVM_TEST_TIMEOUT=19 \
	sh tests/integration/run_svm_test.sh tests/svm/expect/kick.txt

# A set/way clean on a shared pCPU: VM0, with about the 1 GB of RAM the
# Service VM maps, cleans it while VM1 shares pCPU0 and times its longest
# gap (setway_share.c).
.PHONY: setway-share test-qemu-setway-share
SWSHARE_BINS := $(BUILD_DIR)/setway-share/setway-share-vm0.bin $(BUILD_DIR)/setway-share/setway-share-vm1.bin
.SECONDARY: $(SWSHARE_BINS:.bin=.elf)
setway-share: $(SWSHARE_BINS)

$(BUILD_DIR)/setway-share/setway-share-vm%.elf: tests/svm/cases/setway_share.c $(SVM_COMMON) tests/svm/svm_lib.h hypervisor/include/hypercall.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -DXVM_ID=$* \
	      -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

$(BUILD_DIR)/setway-share/setway-share-vm%.bin: $(BUILD_DIR)/setway-share/setway-share-vm%.elf
	$(OBJCOPY) -O binary $< $@

SWSHARE_BUILD_DIR := build/test-setway-share
test-qemu-setway-share:
	$(MAKE) BUILD_DIR=$(SWSHARE_BUILD_DIR) HV_GUEST=svm_xvm SVM_MEM_SIZE=0x3F800000UL all setway-share
	LINUX_IMAGE= HYPERVISOR_ELF=$(SWSHARE_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(SWSHARE_BUILD_DIR)/setway-share/setway-share-vm0.bin \
	SVM_BIN2=$(SWSHARE_BUILD_DIR)/setway-share/setway-share-vm1.bin \
	SVM_EXPECT_COUNT='3:VM0 vcpu0: set/way: cleaned 10403[0-9]{2} KB to PoC' \
	sh tests/integration/run_svm_test.sh tests/svm/expect/setway_share.txt

# A guest repeating what EL2 logs: VM0 makes seven such accesses 2048
# times each on pCPU0 while VM1 shares it (glog.c). Each kind's lines are
# counted -- the first 8, then one in 1024, each naming its VM -- and
# VM1's own lines after them still print. ERRIDR_EL1 traps only with
# FEAT_RAS, LORC_EL1 exists only with FEAT_LOR: cortex-a76.
.PHONY: glog test-qemu-glog
GLOG_BINS := $(BUILD_DIR)/glog/glog-vm0.bin $(BUILD_DIR)/glog/glog-vm1.bin
.SECONDARY: $(GLOG_BINS:.bin=.elf)
glog: $(GLOG_BINS)

$(BUILD_DIR)/glog/glog-vm%.elf: tests/svm/cases/glog.c $(SVM_COMMON) tests/svm/svm_lib.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -DXVM_ID=$* \
	      -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

$(BUILD_DIR)/glog/glog-vm%.bin: $(BUILD_DIR)/glog/glog-vm%.elf
	$(OBJCOPY) -O binary $< $@

GLOG_BUILD_DIR := build/test-glog
GLOG_COUNTS := 10:HVC: unknown func_id=0x82000010\n10:SMC func_id=0x82000010 denied\n10:PSCI: unknown fn=0x8400001e\n10:EC=0x18 unhandled sysreg cpu0 S3_0_C5_C3_0 rd\n10:EC=0x18 unhandled sysreg cpu0 S3_0_C10_C4_3 rd -> UNDEF\n10:TID3: unknown ID reg C0_C3_3 read as 0\n10:SVM HVC: done .x1=0x77. wfi exits [0-9]+
test-qemu-glog:
	$(MAKE) BUILD_DIR=$(GLOG_BUILD_DIR) HV_GUEST=svm_xvm all glog
	LINUX_IMAGE= HYPERVISOR_ELF=$(GLOG_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(GLOG_BUILD_DIR)/glog/glog-vm0.bin \
	SVM_BIN2=$(GLOG_BUILD_DIR)/glog/glog-vm1.bin QEMU_EXTRA_ARGS="-cpu cortex-a76" \
	SVM_EXPECT_COUNT="$$(printf '$(GLOG_COUNTS)')" \
	sh tests/integration/run_svm_test.sh tests/svm/expect/glog.txt

# The EL2 entries an unprivileged guest reaches, with pseudo-random
# arguments: VM1 fuzzes on both vCPUs and checks each result against the
# architecture and the ABI, while VM0's vCPU0, sharing pCPU0 with VM1's
# vCPU1 until that is off, checks its own state (gfuzz.c). A longer run:
# make test-qemu-gfuzz GFUZZ_SEED=7 GFUZZ_STEPS=200000 GFUZZ_SECS=300
# SVM_TEST_TIMEOUT=360. cortex-a76: LSE atomics, RAS and LOR reach EL2.
.PHONY: gfuzz test-qemu-gfuzz
GFUZZ_SEED  ?= 1
GFUZZ_STEPS ?= 1500
GFUZZ_SECS  ?= 20
GFUZZ_CPU   ?= cortex-a76
GFUZZ_BINS  := $(BUILD_DIR)/gfuzz/gfuzz-vm0.bin $(BUILD_DIR)/gfuzz/gfuzz-vm1.bin
GFUZZ_ARGS  := -DGFUZZ_SEED=$(GFUZZ_SEED)UL -DGFUZZ_STEPS=$(GFUZZ_STEPS)UL -DGFUZZ_SECS=$(GFUZZ_SECS)UL
.SECONDARY: $(GFUZZ_BINS:.bin=.elf)
gfuzz: $(GFUZZ_BINS)

# a new seed, length or board rebuilds the guests
ifneq ($(filter gfuzz,$(MAKECMDGOALS)),)
GFUZZ_STAMP := $(BUILD_DIR)/gfuzz/.args
ifneq ($(GFUZZ_ARGS) $(CONFIG_DEFS),$(file < $(GFUZZ_STAMP)))
$(shell mkdir -p $(BUILD_DIR)/gfuzz)
$(file > $(GFUZZ_STAMP),$(GFUZZ_ARGS) $(CONFIG_DEFS))
endif
$(GFUZZ_BINS:.bin=.elf): $(GFUZZ_STAMP)
endif

$(BUILD_DIR)/gfuzz/gfuzz-vm%.elf: tests/svm/cases/gfuzz.c $(SVM_COMMON) tests/svm/svm_lib.h tests/svm/svm_fp.h tests/svm/svm.lds hypervisor/include/hypercall.h
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -mstrict-align -DXVM_ID=$* $(GFUZZ_ARGS) \
	      $(filter -DCONFIG_BOARD_%,$(CONFIG_DEFS)) \
	      -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

$(BUILD_DIR)/gfuzz/gfuzz-vm%.bin: $(BUILD_DIR)/gfuzz/gfuzz-vm%.elf
	$(OBJCOPY) -O binary $< $@

GFUZZ_BUILD_DIR := build/test-gfuzz
test-qemu-gfuzz:
	$(MAKE) BUILD_DIR=$(GFUZZ_BUILD_DIR) HV_GUEST=svm_xvm all gfuzz
	LINUX_IMAGE= HYPERVISOR_ELF=$(GFUZZ_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(GFUZZ_BUILD_DIR)/gfuzz/gfuzz-vm0.bin \
	SVM_BIN2=$(GFUZZ_BUILD_DIR)/gfuzz/gfuzz-vm1.bin QEMU_EXTRA_ARGS="-cpu $(GFUZZ_CPU)" \
	SVM_FORBID=tests/svm/expect/gfuzz-forbid.txt SVM_TEST_TIMEOUT=$${SVM_TEST_TIMEOUT:-30} \
	sh tests/integration/run_svm_test.sh tests/svm/expect/gfuzz.txt

# M11 slice C survivor detector: both pCPUs shared 2x2-on-2; after VM1's
# SYSTEM_OFF the survivor's vCPU1 must keep taking its own timer. NOT yet in
# the `test` aggregate: it is RED on dev HEAD (survivor freeze, see
# docs/debug/m11-c-survivor-freeze.md) and joins the gate with its GREEN
# commit.
.PHONY: xvm2 test-qemu-xvm2
XVM2_BINS := $(BUILD_DIR)/xvm2/xvm2-vm0.bin $(BUILD_DIR)/xvm2/xvm2-vm1.bin
.SECONDARY: $(XVM2_BINS:.bin=.elf)
xvm2: $(XVM2_BINS)

$(BUILD_DIR)/xvm2/xvm2-vm%.elf: tests/svm/cases/xvm2.c $(SVM_COMMON) tests/svm/svm_lib.h hypervisor/include/hypercall.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -DXVM_ID=$* \
	      -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

$(BUILD_DIR)/xvm2/xvm2-vm%.bin: $(BUILD_DIR)/xvm2/xvm2-vm%.elf
	$(OBJCOPY) -O binary $< $@

XVM2_BUILD_DIR := build/test-xvm2
test-qemu-xvm2:
	$(MAKE) BUILD_DIR=$(XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all xvm2
	LINUX_IMAGE= HYPERVISOR_ELF=$(XVM2_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(XVM2_BUILD_DIR)/xvm2/xvm2-vm0.bin \
	SVM_BIN2=$(XVM2_BUILD_DIR)/xvm2/xvm2-vm1.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/xvm2.txt

DTC        ?= dtc
GUEST_DTS  := $(or $(board-guest-dts),guest/arm64/qemu_virt.dts)
# One DTS, one DTB per VM: they differ in the hv.vm= bootargs token, which
# the initramfs init turns into a distinct prompt (guest/initramfs-init.sh),
# and in what `#if HV_VM == 1` adds for VM1 (the virtio-mmio node).
# Without it both guests render an identical `~ #` on the shared console and
# there is no way to tell which VM the EL2 shell attached you to.
GUEST_DTB  := $(BUILD_DIR)/guest/guest.dtb
GUEST_DTB1 := $(BUILD_DIR)/guest/guest-vm1.dtb

# The DTS takes its whole bootargs value as one cpp string (dtc will not
# concatenate adjacent literals), so preprocess before dtc.
# $(1) = output DTB, $(2) = VM id baked into that VM's hv.vm= token.
GUEST_BOOTARGS_BASE := $(strip earlycon=pl011,$(or $(board-guest-uart),0x9000000) console=ttyAMA0 nokaslr \
                       $(if $(filter -DCONFIG_GUEST_PSEUDO_NMI=1,$(CFLAGS)),irqchip.gicv3_pseudo_nmi=1))
define build_guest_dtb
	@command -v $(DTC) >/dev/null 2>&1 || { \
	    echo "ERROR: '$(DTC)' not found. Install it:"; \
	    echo "  Debian/Ubuntu: sudo apt-get install device-tree-compiler"; \
	    exit 1; }
	@mkdir -p $(dir $(1))
	$(CPP) -nostdinc -undef -x assembler-with-cpp \
	    -DHV_BOOTARGS='"$(GUEST_BOOTARGS_BASE) hv.vm=$(2)"' -DHV_VM=$(2) \
	    $(filter -DCONFIG_%,$(CFLAGS)) $(GUEST_DTS) \
	    | $(DTC) -I dts -O dtb -o $(1)
endef

# A board switch in the same BUILD_DIR changes the flags, and the DTS choice.
$(GUEST_DTB) $(GUEST_DTB1): $(FLAGS_STAMP)

$(GUEST_DTB): $(GUEST_DTS)
	$(call build_guest_dtb,$@,0)

$(GUEST_DTB1): $(GUEST_DTS)
	$(call build_guest_dtb,$@,1)

guest: $(GUEST_DTB) $(GUEST_DTB1)

$(BUILD_DIR)/check_offsets: tests/checks/check_offsets.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -o $@ $<

check-offsets: $(BUILD_DIR)/check_offsets
	$(BUILD_DIR)/check_offsets

$(BUILD_DIR)/check_offsets_target.o: tests/checks/check_offsets_target.c \
    hypervisor/include/vm.h hypervisor/include/percpu.h \
    hypervisor/arch/$(ARCH)/include/arch/vm.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

check-offsets-target: $(BUILD_DIR)/check_offsets_target.o
	@echo "PASS: cross-compiled struct offsets match assembly macros"

# A board whose cores have LSE uses it for every atomic, one without it for
# none (check_arm64_atomics.sh). linux_smmu: the profile with the most code.
ATOMICS_BUILD_DIR := build/check-atomics

check-atomics:
	$(MAKE) CONFIG=hypervisor/arch/arm64/configs/qemu_virt_defconfig \
	        BUILD_DIR=$(ATOMICS_BUILD_DIR)-qemu_virt HV_GUEST=linux_smmu all
	OBJDUMP=$(CROSS_COMPILE)objdump sh tests/checks/check_arm64_atomics.sh llsc \
	    $(ATOMICS_BUILD_DIR)-qemu_virt/hypervisor.elf
	$(MAKE) CONFIG=hypervisor/arch/arm64/configs/rk3588_defconfig \
	        BUILD_DIR=$(ATOMICS_BUILD_DIR)-rk3588 HV_GUEST=linux_smmu all
	OBJDUMP=$(CROSS_COMPILE)objdump sh tests/checks/check_arm64_atomics.sh lse \
	    $(ATOMICS_BUILD_DIR)-rk3588/hypervisor.elf

# Host unit tests (ADR-0009, 2026-10-30 revision): second-level feedback for
# arch-neutral logic; NOT part of `make test` (that stays the QEMU gate).
# -fno-builtin: host gcc -O2 turns string.c's memset loop into a call to
# itself without it. -U_FORTIFY_SOURCE: Ubuntu default fortify would redirect
# the tests' memset calls to glibc __memset_chk (fake green). Every host
# test runs under ASan, LSan and UBSan: an out-of-bounds read passes silently
# without them.
HOST_SAN := -fsanitize=address,undefined -fno-sanitize-recover=all
HOST_TEST_CFLAGS := -Wall -Wextra -Werror -O2 -g -fno-builtin -U_FORTIFY_SOURCE \
    -std=c11 -Ihypervisor/include -Ihypervisor/arch/arm64/vgic $(HOST_SAN)
HOST_TEST_SRCS := tests/host/runner.c tests/host/string_test.c tests/host/mmio_test.c \
    tests/host/vcpu_state_test.c tests/host/sched_q_test.c \
    tests/host/vgic_lr_place_test.c \
    hypervisor/lib/string.c hypervisor/common/io/mmio.c \
    hypervisor/common/vm/vcpu_state.c \
    hypervisor/common/sched/sched_q.c \
    hypervisor/arch/arm64/vgic/vgic_lr_place.c

$(BUILD_DIR)/host/host_test: $(HOST_TEST_SRCS) tests/host/host_test.h \
    hypervisor/include/mmio.h hypervisor/include/types.h \
    hypervisor/include/vcpu_state.h hypervisor/include/sched_q.h \
    hypervisor/arch/arm64/vgic/vgic_lr.h hypervisor/include/vm.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 \
	    -DCONFIG_NR_VMS=2 -o $@ $(HOST_TEST_SRCS)

HOST_SCHED_SRCS := tests/host/sched_test.c tests/host/fake_arch.c hypervisor/common/vm/vm.c \
    hypervisor/common/sched/sched.c hypervisor/common/timer/hv_timer.c hypervisor/common/io/io_req.c \
    hypervisor/common/sched/sched_q.c hypervisor/common/vm/vcpu_state.c \
    hypervisor/common/vm/vm_lifecycle.c

$(BUILD_DIR)/host/sched_test: $(HOST_SCHED_SRCS) tests/host/host_test.h tests/host/fake_arch.h \
    hypervisor/include/hv_timer.h \
    hypervisor/include/cpu.h hypervisor/include/percpu.h \
    hypervisor/include/printk.h hypervisor/include/sched_q.h \
    hypervisor/include/spinlock.h hypervisor/include/types.h \
    hypervisor/include/uart.h hypervisor/include/vm.h \
    hypervisor/include/vm_config.h hypervisor/include/vuart.h \
    hypervisor/include/sched.h hypervisor/include/vcpu_state.h \
    hypervisor/include/io_req.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=2 -DVM_SCRUB_CHUNK=8 -ffunction-sections -fdata-sections \
	    -Wl,--gc-sections -o $@ $(HOST_SCHED_SRCS)

# Production-path pause confirmation regression.
# Link the actual VM query helpers; discard only unused boot/arch dependencies.
HOST_PAUSE_CONFIRMATION_SRCS := tests/host/pause_confirmation_test.c tests/host/fake_arch.c \
    hypervisor/common/sched/sched.c hypervisor/common/timer/hv_timer.c hypervisor/common/sched/sched_q.c \
    hypervisor/common/vm/vcpu_state.c hypervisor/common/vm/vm.c \
    hypervisor/common/hypercall/hypercall.c hypervisor/common/io/io_req.c \
    hypervisor/common/irq/irq_owner.c hypervisor/common/irq/virq.c \
    hypervisor/common/irq/ptdev.c hypervisor/common/vm/vm_lifecycle.c

$(BUILD_DIR)/host/pause_confirmation_test: $(HOST_PAUSE_CONFIRMATION_SRCS) \
    hypervisor/include/hv_timer.h \
    tests/host/host_test.h tests/host/pause_interleave.h tests/host/fake_arch.h \
    hypervisor/include/vm.h hypervisor/include/sched.h \
    hypervisor/include/hypercall.h hypervisor/include/vcpu_state.h \
    hypervisor/include/io_req.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=2 -ffunction-sections -fdata-sections \
	    -include tests/host/pause_interleave.h \
	    -Wl,--gc-sections -o $@ $(HOST_PAUSE_CONFIRMATION_SRCS)

# the hook-call order contract on the real loop, against the
# shared fake (tests/host/fake_arch.c) every backend's contract is read from.
HOST_CONTRACT_SRCS := tests/host/hook_contract_test.c tests/host/fake_arch.c \
    hypervisor/common/sched/sched.c hypervisor/common/timer/hv_timer.c hypervisor/common/sched/sched_q.c \
    hypervisor/common/vm/vcpu_state.c hypervisor/common/vm/vm.c \
    hypervisor/common/hypercall/hypercall.c hypervisor/common/io/io_req.c \
    hypervisor/common/irq/irq_owner.c hypervisor/common/irq/virq.c \
    hypervisor/common/irq/ptdev.c hypervisor/common/vm/vm_lifecycle.c

$(BUILD_DIR)/host/hook_contract_test: $(HOST_CONTRACT_SRCS) tests/host/host_test.h tests/host/fake_arch.h \
    hypervisor/include/hv_timer.h hypervisor/include/vm.h hypervisor/include/sched.h \
    hypervisor/include/hypercall.h hypervisor/include/vcpu_state.h hypervisor/include/io_req.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=2 -ffunction-sections -fdata-sections \
	    -Wl,--gc-sections -o $@ $(HOST_CONTRACT_SRCS)

.PHONY: host-test-pause-confirmation
host-test-pause-confirmation: $(BUILD_DIR)/host/pause_confirmation_test
	$(BUILD_DIR)/host/pause_confirmation_test

$(BUILD_DIR)/host/vcpu_state_race_test: tests/host/vcpu_state_race_test.c \
    hypervisor/common/vm/vcpu_state.c hypervisor/include/vcpu_state.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -pthread -o $@ \
	    tests/host/vcpu_state_race_test.c hypervisor/common/vm/vcpu_state.c

$(BUILD_DIR)/host/spinlock_test: tests/host/spinlock_test.c tests/host/yield_spinlock.h \
    hypervisor/include/spinlock.h hypervisor/include/types.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -pthread -Ihypervisor/arch/x86/include \
	    -include tests/host/yield_spinlock.h -o $@ tests/host/spinlock_test.c

HOST_HCALL_SRCS := tests/host/hypercall_test.c hypervisor/common/hypercall/hypercall.c \
    hypervisor/common/irq/irq_owner.c hypervisor/common/irq/virq.c \
    hypervisor/common/irq/ptdev.c \
    hypervisor/common/vm/vm.c hypervisor/common/io/io_req.c \
    hypervisor/common/vm/vm_lifecycle.c hypervisor/common/pci/pci_vdev.c \
    hypervisor/arch/arm64/mmu/s2_table.c hypervisor/arch/x86/svm/npt.c \
    hypervisor/common/mm/pgpool.c

$(BUILD_DIR)/host/hypercall_test: $(HOST_HCALL_SRCS) tests/host/host_test.h \
    hypervisor/include/hypercall.h hypervisor/include/vm.h hypervisor/include/io_req.h \
    hypervisor/include/sbuf.h hypervisor/include/trace.h guest/hsm/hsm_hc.h \
    hypervisor/include/pci.h hypervisor/arch/arm64/mmu/s2_table.h hypervisor/arch/x86/svm/npt.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -Ihypervisor/arch/arm64/mmu -Ihypervisor/arch/x86/svm \
	    -DCONFIG_NR_CPUS=4 -DCONFIG_NR_VMS=3 -DCONFIG_DEBUG_UART=1 -ffunction-sections -fdata-sections \
	    -Wl,--gc-sections -o $@ $(HOST_HCALL_SRCS)

# x86 port I/O forwarding (arch/x86/common, vendor-neutral).
HOST_X86_IO_FWD_SRCS := tests/host/x86_io_fwd_test.c hypervisor/arch/x86/common/io_fwd.c \
    hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c

$(BUILD_DIR)/host/x86_io_fwd_test: $(HOST_X86_IO_FWD_SRCS) tests/host/host_test.h \
    hypervisor/arch/x86/common/io_fwd.h hypervisor/include/io_req.h hypervisor/include/vm.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -o $@ $(HOST_X86_IO_FWD_SRCS)

# the exits' emulation against a fake (non-SVM) backend.
HOST_X86_VMEXIT_SRCS := tests/host/x86_vmexit_test.c hypervisor/arch/x86/common/vmexit.c \
    hypervisor/arch/x86/common/io_fwd.c hypervisor/arch/x86/common/vlapic.c \
    hypervisor/arch/x86/common/instr_emul.c hypervisor/arch/x86/common/guest_fetch.c \
    hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c

$(BUILD_DIR)/host/x86_vmexit_test: $(HOST_X86_VMEXIT_SRCS) tests/host/host_test.h \
    hypervisor/arch/x86/common/vendor.h hypervisor/arch/x86/common/vintr.h \
    hypervisor/arch/x86/common/vlapic.h hypervisor/include/vm.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -o $@ $(HOST_X86_VMEXIT_SRCS)

# host PCI BAR sizing and passthrough table checks (vendor-neutral).
$(BUILD_DIR)/host/x86_pci_test: tests/host/x86_pci_test.c hypervisor/arch/x86/common/pci.c \
    hypervisor/arch/x86/common/pci.h hypervisor/arch/x86/include/arch/vm_config.h \
    hypervisor/common/pci/pci.c hypervisor/include/pci.h tests/host/host_test.h \
    hypervisor/arch/x86/common/acpi.c hypervisor/arch/x86/common/acpi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=2 -Wl,--wrap=pci_cfg_read -Wl,--wrap=pci_cfg_write \
	    -o $@ tests/host/x86_pci_test.c hypervisor/arch/x86/common/pci.c hypervisor/common/pci/pci.c \
	    hypervisor/arch/x86/common/acpi.c

# vm_x86.c's passthrough view (vBDF, configuration window, MSI keys) on
# the real PCI checks; the vdev, IOMMU and buses stubbed.
$(BUILD_DIR)/host/vm_x86_pt_test: tests/host/vm_x86_pt_test.c hypervisor/arch/x86/common/vm_x86.c \
    hypervisor/arch/x86/common/pci.c hypervisor/arch/x86/common/pci.h \
    hypervisor/common/pci/pci.c hypervisor/include/pci.h tests/host/host_test.h \
    hypervisor/arch/x86/common/acpi.c hypervisor/arch/x86/common/acpi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 \
	    -DCONFIG_VWDT_I6300ESB -Wl,--wrap=pci_cfg_read -o $@ tests/host/vm_x86_pt_test.c \
	    hypervisor/arch/x86/common/vm_x86.c hypervisor/arch/x86/common/pci.c hypervisor/common/pci/pci.c \
	    hypervisor/arch/x86/common/acpi.c

# the host I/O APIC driver against a fake register window.
$(BUILD_DIR)/host/x86_ioapic_test: tests/host/x86_ioapic_test.c \
    hypervisor/arch/x86/common/ioapic.c hypervisor/arch/x86/common/ioapic.h \
    hypervisor/arch/x86/common/vendor.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=2 -o $@ tests/host/x86_ioapic_test.c \
	    hypervisor/arch/x86/common/ioapic.c

# the VMX register cache and exit decoding against a fake VMCS;
# interrupt injection on the vLAPIC model; APIC-register virtualization.
$(BUILD_DIR)/host/x86_vmx_test: tests/host/x86_vmx_test.c hypervisor/arch/x86/vmx/vmx_regs.c \
    hypervisor/arch/x86/vmx/vmx_regs.h hypervisor/arch/x86/vmx/vmcs.h \
    hypervisor/arch/x86/vmx/vmx_irq.c hypervisor/arch/x86/vmx/vmx_irq.h \
    hypervisor/arch/x86/common/vlapic.c hypervisor/arch/x86/common/vlapic.h \
    hypervisor/arch/x86/common/x86.h hypervisor/include/mmio.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -o $@ tests/host/x86_vmx_test.c \
	    hypervisor/arch/x86/vmx/vmx_regs.c hypervisor/arch/x86/vmx/vmx_irq.c \
	    hypervisor/arch/x86/common/vlapic.c

# a passed-through function's configuration space as its VM sees it;
# its MSI / MSI-X shadow and the trapped MSI-X table.
$(BUILD_DIR)/host/pci_vdev_test: tests/host/pci_vdev_test.c \
    hypervisor/common/pci/pci_vdev.c hypervisor/include/pci.h hypervisor/include/ptdev.h \
    hypervisor/include/mmio.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) \
	    -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=2 -o $@ tests/host/pci_vdev_test.c \
	    hypervisor/common/pci/pci_vdev.c

# bus-0 enumeration and BAR placement over a fake ECAM, the
# create-time checks and the trapped ECAM window (arch/arm64/guest/pt_pci.c);
# the run-time assignment to VM2, the DM-launched VM's slot.
HOST_PT_PCI_SRCS := tests/host/pt_pci_test.c hypervisor/arch/arm64/guest/pt_pci.c \
    hypervisor/common/pci/pci.c hypervisor/common/pci/pci_vdev.c

$(BUILD_DIR)/host/pt_pci_test: $(HOST_PT_PCI_SRCS) hypervisor/arch/arm64/guest/pt_pci.h \
    hypervisor/include/pci.h hypervisor/arch/arm64/include/arch/vm_config.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) \
	    -Itests/host -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include hypervisor/arch/x86/include/arch/spinlock.h \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -o $@ $(HOST_PT_PCI_SRCS)

# the same over a root bus that is not 0 (RK3588's pcie2x1l2), a last bus
# that leaves a second root port unnumbered, and a VM's ECAM apart from
# the host's (RK3588 has none).
$(BUILD_DIR)/host/pt_pci_root_test: $(HOST_PT_PCI_SRCS) hypervisor/arch/arm64/guest/pt_pci.h \
    hypervisor/include/pci.h hypervisor/arch/arm64/include/arch/vm_config.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Itests/host -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include hypervisor/arch/x86/include/arch/spinlock.h \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -DCONFIG_PCI_ROOT_BUS=0x40U -DCONFIG_PCI_LAST_BUS=0x41U \
	    -DBOARD_VPCI_ECAM=0x3F800000UL -DBOARD_VPCI_ECAM_SIZE=0x100000UL -o $@ $(HOST_PT_PCI_SRCS)

# the same sources fuzzed: two guests at a fake SR-IOV PF, its VFs and a
# plain function, mixed with assign, deassign, reset and destroy
# (PCI_FUZZ_SEED / PCI_FUZZ_STEPS replay a run).
PCI_FUZZ_SRCS := tests/host/pci_cfg_fuzz_test.c hypervisor/arch/arm64/guest/pt_pci.c \
    hypervisor/common/pci/pci.c hypervisor/common/pci/pci_vdev.c
PCI_FUZZ_FLAGS := -Ihypervisor/arch/arm64/board/qemu_virt -Ihypervisor/arch/arm64/include \
    -Ihypervisor/arch/x86/include -include hypervisor/arch/x86/include/arch/spinlock.h \
    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -Wl,--wrap=pci_bar_read32,--wrap=pci_bar_write32

$(BUILD_DIR)/host/pci_cfg_fuzz_test: $(PCI_FUZZ_SRCS) hypervisor/arch/arm64/guest/pt_pci.h \
    hypervisor/include/pci.h hypervisor/arch/arm64/board/qemu_virt/board.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) $(PCI_FUZZ_FLAGS) -o $@ $(PCI_FUZZ_SRCS)

# the DesignWare configuration access over a fake DBI and config window.
$(BUILD_DIR)/host/pci_dwc_test: tests/host/pci_dwc_test.c hypervisor/arch/arm64/guest/pci_dwc.c \
    hypervisor/arch/arm64/guest/pci_dwc.h hypervisor/include/pci.h tests/host/pci_dwc_fake.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/board/qemu_virt \
	    -include tests/host/pci_dwc_fake.h -DCONFIG_PCI_ROOT_BUS=0x40U -o $@ \
	    tests/host/pci_dwc_test.c hypervisor/arch/arm64/guest/pci_dwc.c

# AMD-Vi I/O page table, device table entries, IVRS, events.
$(BUILD_DIR)/host/amdvi_test: tests/host/amdvi_test.c hypervisor/arch/x86/svm/amdvi_tbl.c \
    hypervisor/arch/x86/svm/amdvi_tbl.h hypervisor/common/mm/pgpool.c tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/amdvi_test.c \
	    hypervisor/arch/x86/svm/amdvi_tbl.c hypervisor/common/mm/pgpool.c

# VT-d second-level table (npt.c in vtd_fmt), context entry,
# interrupt remapping entries, DMAR and its device scope, fault records.
$(BUILD_DIR)/host/vtd_test: tests/host/vtd_test.c hypervisor/arch/x86/vmx/vtd_tbl.c \
    hypervisor/arch/x86/vmx/vtd_tbl.h hypervisor/arch/x86/svm/npt.c hypervisor/arch/x86/svm/npt.h \
    hypervisor/common/mm/pgpool.c tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/vtd_test.c \
	    hypervisor/arch/x86/vmx/vtd_tbl.c hypervisor/arch/x86/svm/npt.c hypervisor/common/mm/pgpool.c

# What an IOMMU that does not snoop finds in memory while its tables are
# edited: the whole driver, its stores seen through ThreadSanitizer's
# callbacks (the test's own, no libtsan), its .bss a section of its own.
HOST_IOMMU_ORDER_vtd := arch/x86/vmx/vtd arch/x86/vmx/vtd_tbl arch/x86/svm/npt common/mm/pgpool
HOST_IOMMU_ORDER_amd := arch/x86/svm/amd_iommu arch/x86/svm/amdvi_tbl common/mm/pgpool
HOST_IOMMU_ORDER_CFLAGS = $(filter-out $(HOST_SAN),$(HOST_TEST_CFLAGS)) -std=gnu11 \
    -Itests/host -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=4 \
    -DCONFIG_IOMMU_POOL_PAGES=16
$(BUILD_DIR)/host/iommu_order_vtd_test $(BUILD_DIR)/host/iommu_order_amd_test: \
$(BUILD_DIR)/host/iommu_order_%_test: tests/host/iommu_order_test.c tests/host/iommu_order_asm.h \
    $(addprefix hypervisor/,$(addsuffix .c,$(sort $(HOST_IOMMU_ORDER_vtd) $(HOST_IOMMU_ORDER_amd)))) \
    hypervisor/arch/x86/vmx/vtd_tbl.h hypervisor/arch/x86/svm/npt.h hypervisor/arch/x86/svm/amdvi_tbl.h \
    hypervisor/include/pgpool.h hypervisor/include/iommu.h hypervisor/include/spinlock.h
	@mkdir -p $@.o
	for f in $(HOST_IOMMU_ORDER_$*); do o=$@.o/$${f##*/}.o; \
	    $(HOST_CC) $(HOST_IOMMU_ORDER_CFLAGS) -fsanitize=thread -mgeneral-regs-only \
	        -include tests/host/iommu_order_asm.h -c -o $$o hypervisor/$$f.c && \
	    objcopy --rename-section .bss=drvbss,alloc $$o || exit 1; done
	$(HOST_CC) $(HOST_IOMMU_ORDER_CFLAGS) $(if $(filter amd,$*),-DORDER_AMD) -o $@ \
	    tests/host/iommu_order_test.c $(foreach f,$(HOST_IOMMU_ORDER_$*),$@.o/$(notdir $f).o)

# SMMUv3 stream table entries, queue pointers, events, ID check.
$(BUILD_DIR)/host/smmuv3_test: tests/host/smmuv3_test.c hypervisor/arch/arm64/iommu/smmuv3_tbl.c \
    hypervisor/arch/arm64/iommu/smmuv3_tbl.h hypervisor/include/pci.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/smmuv3_test.c \
	    hypervisor/arch/arm64/iommu/smmuv3_tbl.c

# the same StreamID check over root bus 0x40.
$(BUILD_DIR)/host/smmuv3_root_test: tests/host/smmuv3_test.c hypervisor/arch/arm64/iommu/smmuv3_tbl.c \
    hypervisor/arch/arm64/iommu/smmuv3_tbl.h hypervisor/include/pci.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -DCONFIG_PCI_ROOT_BUS=0x40U -o $@ tests/host/smmuv3_test.c \
	    hypervisor/arch/arm64/iommu/smmuv3_tbl.c

# the order the SMMUv3 driver writes its stream table and registers in, on a
# model of the SMMU; instrumented as gic_v3.c for gic_v3_test. No loop may
# become a memset, which nothing would announce.
HOST_SMMU_ORDER_SRCS := $(addprefix hypervisor/,arch/arm64/iommu/smmuv3.c \
    arch/arm64/iommu/smmuv3_tbl.c arch/arm64/mmu/s2_table.c common/mm/pgpool.c)
HOST_SMMU_ORDER_CFLAGS := -Itests/host -Ihypervisor/arch/arm64/board/qemu_virt \
    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/arm64/iommu \
    -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=4 -DCONFIG_IOMMU_POOL_PAGES=8
$(BUILD_DIR)/host/smmuv3_order_test: tests/host/smmuv3_order_test.c tests/host/smmuv3_order_fake.h \
    $(HOST_SMMU_ORDER_SRCS) hypervisor/arch/arm64/iommu/smmuv3_tbl.h \
    hypervisor/arch/arm64/mmu/s2_table.h hypervisor/include/pgpool.h hypervisor/include/iommu.h \
    hypervisor/include/vm.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h tests/host/arch/percpu.h tests/host/host_test.h
	@mkdir -p $@.o
	for f in $(HOST_SMMU_ORDER_SRCS); do \
	    $(HOST_CC) $(filter-out $(HOST_SAN),$(HOST_TEST_CFLAGS)) $(HOST_SMMU_ORDER_CFLAGS) \
	        -fsanitize=thread -fno-tree-loop-distribute-patterns \
	        -include tests/host/smmuv3_order_fake.h -c -o $@.o/$${f##*/}.o $$f || exit 1; done
	$(HOST_CC) $(HOST_TEST_CFLAGS) $(HOST_SMMU_ORDER_CFLAGS) -o $@ \
	    tests/host/smmuv3_order_test.c $(patsubst %,$@.o/%.o,$(notdir $(HOST_SMMU_ORDER_SRCS)))

# the physical ITS's commands, table registers, ID check, MAPD bookkeeping.
$(BUILD_DIR)/host/gic_its_test: tests/host/gic_its_test.c hypervisor/arch/arm64/irq/gic_its_tbl.c \
    hypervisor/arch/arm64/irq/gic_its.h hypervisor/include/pci.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/gic_its_test.c \
	    hypervisor/arch/arm64/irq/gic_its_tbl.c

# the same DeviceID check over root bus 0x40.
$(BUILD_DIR)/host/gic_its_root_test: tests/host/gic_its_test.c hypervisor/arch/arm64/irq/gic_its_tbl.c \
    hypervisor/arch/arm64/irq/gic_its.h hypervisor/include/pci.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -DCONFIG_PCI_ROOT_BUS=0x40U -o $@ tests/host/gic_its_test.c \
	    hypervisor/arch/arm64/irq/gic_its_tbl.c

# the physical GIC driver's waits, over fake frames. -fsanitize=thread only
# makes the compiler announce gic_v3.c's accesses; the test takes the calls,
# so the link has no TSan runtime.
$(BUILD_DIR)/host/gic_v3_test: tests/host/gic_v3_test.c tests/host/gic_v3_fake.h \
    hypervisor/arch/arm64/irq/gic_v3.c hypervisor/arch/arm64/irq/gic_v3.h \
    hypervisor/arch/arm64/include/arch/sysreg.h hypervisor/include/cpu.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out $(HOST_SAN),$(HOST_TEST_CFLAGS)) -fsanitize=thread \
	    -Wno-unused-variable -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/include \
	    -include tests/host/gic_v3_fake.h -c -o $@.o hypervisor/arch/arm64/irq/gic_v3.c
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/irq -o $@ tests/host/gic_v3_test.c $@.o

# EL2 Stage-1 W^X page attributes and RAM window spans.
$(BUILD_DIR)/host/el2_pt_test: tests/host/el2_pt_test.c hypervisor/arch/arm64/mmu/el2_pt.c \
    hypervisor/arch/arm64/mmu/el2_pt.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/mmu -o $@ \
	    tests/host/el2_pt_test.c hypervisor/arch/arm64/mmu/el2_pt.c

HOST_S2_SRCS := tests/host/s2_test.c hypervisor/arch/arm64/mmu/s2_table.c \
    hypervisor/common/mm/pgpool.c

$(BUILD_DIR)/host/s2_test: $(HOST_S2_SRCS) tests/host/host_test.h \
    hypervisor/arch/arm64/mmu/s2_table.h hypervisor/include/pgpool.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/mmu -o $@ $(HOST_S2_SRCS)

# every second-stage and I/O page table walker against one reference map.
HOST_S2MODEL_SRCS := tests/host/s2_model_test.c hypervisor/arch/arm64/mmu/s2_table.c \
    hypervisor/arch/x86/svm/npt.c hypervisor/arch/x86/svm/amdvi_tbl.c \
    hypervisor/arch/x86/vmx/ept.c hypervisor/arch/x86/vmx/vtd_tbl.c hypervisor/common/mm/pgpool.c
$(BUILD_DIR)/host/s2_model_test: $(HOST_S2MODEL_SRCS) hypervisor/arch/arm64/mmu/s2_table.h \
    hypervisor/arch/x86/svm/npt.h hypervisor/arch/x86/svm/amdvi_tbl.h hypervisor/arch/x86/vmx/ept.h \
    hypervisor/arch/x86/vmx/vtd_tbl.h hypervisor/include/pgpool.h hypervisor/include/vm_mem.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/mmu -Ihypervisor/arch/x86/svm \
	    -Ihypervisor/arch/x86/vmx -DCONFIG_PGTABLE_POOL_PAGES=64 -Wl,--wrap=pg_pool_alloc \
	    -Wl,--wrap=pg_pool_free -o $@ $(HOST_S2MODEL_SRCS)

# The VM lifecycle state machine, arch hooks faked by the test.
# the vUART's console multiplexing (input drops, background lines).
$(BUILD_DIR)/host/vuart_test: tests/host/vuart_test.c hypervisor/dm/vuart.c \
    hypervisor/include/vuart.h hypervisor/include/vm.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 \
	    -DCONFIG_NR_VMS=2 -DCONFIG_DEBUG_UART=1 -o $@ tests/host/vuart_test.c hypervisor/dm/vuart.c

# the virtual ITS over a fake guest RAM that records every map; under
# ASan and UBSan, for its random phase.
$(BUILD_DIR)/host/vits_test: tests/host/vits_test.c hypervisor/arch/arm64/vgic/vgic_its.c \
    hypervisor/arch/arm64/vgic/vgic_its.h hypervisor/arch/arm64/vgic/vgic_v3_mmio.h \
    hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/include/vm.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) \
	    -Ihypervisor/arch/arm64/irq -Itests/host -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include hypervisor/arch/x86/include/arch/spinlock.h -DCONFIG_NR_CPUS=4 \
	    -DCONFIG_NR_VMS=2 -o $@ tests/host/vits_test.c hypervisor/arch/arm64/vgic/vgic_its.c

# the virtual distributor and redistributors under random accesses, the
# rest of the vGIC stubbed; under ASan and UBSan.
$(BUILD_DIR)/host/vgic_mmio_test: tests/host/vgic_mmio_test.c hypervisor/arch/arm64/vgic/vgic_v3_mmio.c \
    hypervisor/arch/arm64/vgic/vgic_v3_mmio.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/irq/gic_v3.h \
    hypervisor/include/vm.h hypervisor/lib/string.c tests/host/arch/percpu.h tests/host/arch/barrier.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -pthread -Itests/host \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include hypervisor/arch/x86/include/arch/spinlock.h -DCONFIG_NR_CPUS=4 \
	    -DCONFIG_NR_VMS=2 -o $@ tests/host/vgic_mmio_test.c hypervisor/arch/arm64/vgic/vgic_v3_mmio.c \
	    hypervisor/lib/string.c

# the PSCI dispatch: directed answers, then random calls against random
# vCPU states, with the real vCPU state machine; under ASan and UBSan.
$(BUILD_DIR)/host/vpsci_test: tests/host/vpsci_test.c hypervisor/arch/arm64/vmexit/vpsci.c \
    hypervisor/arch/arm64/vmexit/vpsci.h hypervisor/common/vm/vcpu_state.c \
    hypervisor/include/vcpu_state.h hypervisor/arch/arm64/include/arch/psci.h \
    hypervisor/include/vm.h tests/host/arch/percpu.h tests/host/arch/barrier.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Itests/host \
	    -Ihypervisor/arch/arm64/vmexit -Ihypervisor/arch/arm64/irq \
	    -Ihypervisor/arch/arm64/board/qemu_virt -Ihypervisor/arch/arm64/include \
	    -Ihypervisor/arch/x86/include -include hypervisor/arch/x86/include/arch/spinlock.h \
	    -DCONFIG_NR_CPUS=4 -DCONFIG_NR_VMS=2 -o $@ tests/host/vpsci_test.c \
	    hypervisor/arch/arm64/vmexit/vpsci.c hypervisor/common/vm/vcpu_state.c

# the guest's ICC_SGI1R_EL1 relay: which vCPUs a write marks, kicks and
# wakes, directed, at random and against a switch-in on a second thread;
# under ASan and UBSan.
$(BUILD_DIR)/host/vgic_sgi_test: tests/host/vgic_sgi_test.c hypervisor/arch/arm64/vgic/vgic_sgi.c \
    hypervisor/arch/arm64/vgic/vgic_sgi.h hypervisor/arch/arm64/vgic/vgic.h \
    hypervisor/arch/arm64/irq/gic_v3.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/include/vm.h tests/host/arch/percpu.h tests/host/arch/barrier.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -pthread -Itests/host \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include hypervisor/arch/x86/include/arch/spinlock.h -DCONFIG_NR_CPUS=2 \
	    -DCONFIG_NR_VMS=2 -o $@ tests/host/vgic_sgi_test.c hypervisor/arch/arm64/vgic/vgic_sgi.c

# the whole vGIC (distributor, list registers, SGIs, placement) under a
# seeded random mix of guest and hypervisor events, only the ICH_*
# registers and the physical GIC faked; under ASan and UBSan.
VGIC_FUZZ_SRCS := hypervisor/arch/arm64/vgic/vgic.c hypervisor/arch/arm64/vgic/vgic_v3_mmio.c \
    hypervisor/arch/arm64/vgic/vgic_sgi.c hypervisor/arch/arm64/vgic/vgic_lr_place.c \
    hypervisor/lib/string.c
$(BUILD_DIR)/host/vgic_fuzz_test: tests/host/vgic_fuzz_test.c $(VGIC_FUZZ_SRCS) \
    tests/host/vgic_fuzz/arch/sysreg.h hypervisor/arch/arm64/vgic/vgic.h \
    hypervisor/arch/arm64/vgic/vgic_lr.h hypervisor/arch/arm64/vgic/vgic_v3_mmio.h \
    hypervisor/arch/arm64/include/arch/vm.h hypervisor/arch/arm64/irq/gic_v3.h \
    hypervisor/arch/arm64/vgic/vgic_sgi.h hypervisor/arch/arm64/vgic/vgic_its.h \
    hypervisor/arch/arm64/vgic/vgic_debug.h hypervisor/arch/arm64/board/qemu_virt/board.h \
    hypervisor/include/vm.h hypervisor/include/virq.h hypervisor/include/sched.h \
    hypervisor/include/vm_config.h hypervisor/include/mmio.h \
    tests/host/arch/percpu.h tests/host/arch/barrier.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Itests/host/vgic_fuzz -Itests/host \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include hypervisor/arch/x86/include/arch/spinlock.h -DCONFIG_NR_CPUS=4 \
	    -DCONFIG_NR_VMS=2 -Wl,--wrap=vgic_sgi_take -o $@ tests/host/vgic_fuzz_test.c $(VGIC_FUZZ_SRCS)

# Real threads, one per pCPU, under ThreadSanitizer (it does not mix with
# ASan); run with ASLR off, which this TSan needs on 6.x kernels.
HOST_TSAN_CFLAGS := $(filter-out $(HOST_SAN),$(HOST_TEST_CFLAGS)) -fsanitize=thread \
    -Wno-tsan -pthread -DHOST_PERCPU_TLS=_Thread_local
HOST_TSAN_RUN := setarch $$(uname -m) -R env TSAN_OPTIONS=halt_on_error=1
# both needed: the TSan runtime (gcc's libtsan) and ASLR off (setarch -R,
# refused in some containers). Without either the two threaded tests are
# skipped with a SKIP line (a warning on GitHub), never failed or passed.
HOST_TSAN_PROBE := printf 'int main(void){return 0;}\n' | \
    $(HOST_CC) -x c -fsanitize=thread -o $(BUILD_DIR)/host/tsan_probe - && \
    setarch $$(uname -m) -R $(BUILD_DIR)/host/tsan_probe

# the vGIC, its vITS and passed-through lines driven from two pCPU threads
# at once: no data race, no interrupt lost, foreign or delivered after its
# clear, no line stuck.
$(BUILD_DIR)/host/vgic_race_test: tests/host/vgic_race_test.c $(VGIC_FUZZ_SRCS) hypervisor/arch/arm64/vgic/vgic_its.c \
    hypervisor/common/irq/virq.c hypervisor/common/irq/ptdev.c hypervisor/common/irq/irq_owner.c \
    tests/host/vgic_fuzz/arch/sysreg.h hypervisor/arch/arm64/vgic/vgic.h \
    hypervisor/arch/arm64/vgic/vgic_lr.h hypervisor/arch/arm64/vgic/vgic_v3_mmio.h \
    hypervisor/arch/arm64/include/arch/vm.h hypervisor/arch/arm64/vgic/vgic_sgi.h \
    hypervisor/include/vm.h hypervisor/include/spinlock.h tests/host/arch/percpu.h \
    hypervisor/arch/arm64/vmexit/vpsci.c hypervisor/common/vm/vcpu_state.c \
    tests/host/arch/barrier.h tests/host/vgic_race_spinlock.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TSAN_CFLAGS) -Itests/host/vgic_fuzz -Itests/host \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include tests/host/vgic_race_spinlock.h -DCONFIG_NR_CPUS=4 \
	    -DCONFIG_NR_VMS=2 -Ihypervisor/arch/arm64/vmexit -o $@ tests/host/vgic_race_test.c $(VGIC_FUZZ_SRCS) \
	    hypervisor/arch/arm64/vmexit/vpsci.c hypervisor/common/vm/vcpu_state.c \
	    hypervisor/common/irq/virq.c hypervisor/common/irq/ptdev.c hypervisor/common/irq/irq_owner.c \
	    hypervisor/arch/arm64/vgic/vgic_its.c

# a guest reset and destroyed while its vUART, watchdog, throttle timer and
# passed-through line fire into it from other threads (irq_lock, irq_shut).
HOST_IRQSHUT_SRCS := tests/host/irq_shut_race_test.c hypervisor/common/vm/vm_lifecycle.c \
    hypervisor/common/irq/virq.c hypervisor/common/irq/ptdev.c hypervisor/common/irq/irq_owner.c \
    hypervisor/dm/vuart.c hypervisor/dm/vwdt.c hypervisor/common/timer/hv_timer.c \
    hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c hypervisor/common/mm/pgpool.c
$(BUILD_DIR)/host/irq_shut_race_test: $(HOST_IRQSHUT_SRCS) hypervisor/include/vm.h \
    hypervisor/include/virq.h hypervisor/include/ptdev.h hypervisor/include/spinlock.h \
    tests/host/arch/percpu.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TSAN_CFLAGS) -Itests/host -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=4 -DCONFIG_NR_VMS=2 -DCONFIG_DEBUG_UART=1 -o $@ $(HOST_IRQSHUT_SRCS)

# Service VM hypercalls from three threads at once on the same guests, over
# the real lifecycle, interrupt and Stage-2 table code.
HOST_HCRACE_SRCS := tests/host/hcall_race_test.c hypervisor/common/hypercall/hypercall.c \
    hypervisor/common/irq/irq_owner.c hypervisor/common/irq/virq.c hypervisor/common/irq/ptdev.c \
    hypervisor/common/vm/vm.c hypervisor/common/io/io_req.c hypervisor/common/vm/vm_lifecycle.c \
    hypervisor/common/pci/pci_vdev.c hypervisor/arch/arm64/mmu/s2_table.c \
    hypervisor/common/mm/pgpool.c hypervisor/common/vm/vcpu_state.c
$(BUILD_DIR)/host/hcall_race_test: $(HOST_HCRACE_SRCS) hypervisor/include/hypercall.h \
    hypervisor/include/vm.h hypervisor/include/spinlock.h hypervisor/arch/arm64/mmu/s2_table.h \
    tests/host/arch/percpu.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TSAN_CFLAGS) -Itests/host -Ihypervisor/arch/x86/include \
	    -Ihypervisor/arch/arm64/mmu -DCONFIG_NR_CPUS=8 -DCONFIG_NR_VMS=4 -DCONFIG_DEBUG_UART=1 \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $(HOST_HCRACE_SRCS)

# a guest reset, destroyed and created on the real vGIC and vITS while its
# vCPUs run and its device model's lines, MSIs and passed-through line fire.
HOST_VMVGIC_SRCS := tests/host/vm_vgic_race_test.c $(VGIC_FUZZ_SRCS) hypervisor/arch/arm64/vgic/vgic_its.c \
    hypervisor/common/vm/vm_lifecycle.c hypervisor/common/irq/virq.c hypervisor/common/irq/ptdev.c \
    hypervisor/common/irq/irq_owner.c hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c \
    hypervisor/common/mm/pgpool.c hypervisor/common/sched/sched.c hypervisor/common/sched/sched_q.c
$(BUILD_DIR)/host/vm_vgic_race_test: $(HOST_VMVGIC_SRCS) tests/host/vgic_fuzz/arch/sysreg.h \
    hypervisor/arch/arm64/vgic/vgic.h hypervisor/arch/arm64/vgic/vgic_v3_mmio.h \
    hypervisor/arch/arm64/include/arch/vm.h hypervisor/include/vm.h hypervisor/include/spinlock.h \
    tests/host/arch/percpu.h tests/host/arch/barrier.h tests/host/vgic_race_spinlock.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TSAN_CFLAGS) -Itests/host/vgic_fuzz -Itests/host \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include tests/host/vgic_race_spinlock.h -DCONFIG_NR_CPUS=4 \
	    -DCONFIG_NR_VMS=2 -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $(HOST_VMVGIC_SRCS)

# Stage-2 edits (stage2.c, s2_table.c, the SMMU's domains) against guest
# walks, DMA and EL2 lookups, on a model of the TLBs fed by the product's own
# asm (stage2_race_asm.h: assembler macros, so gnu11 and no reordering).
HOST_S2RACE_SRCS := tests/host/stage2_race_test.c $(addprefix hypervisor/arch/arm64/mmu/, \
    stage2.c stage2_build.c s2_table.c) $(addprefix hypervisor/arch/arm64/iommu/, \
    smmuv3.c smmuv3_tbl.c) hypervisor/common/mm/iommu.c hypervisor/common/mm/pgpool.c \
    hypervisor/common/hypercall/hypercall.c hypervisor/common/vm/vm.c \
    hypervisor/common/vm/vm_lifecycle.c hypervisor/common/vm/vcpu_state.c \
    hypervisor/common/io/io_req.c hypervisor/common/pci/pci_vdev.c \
    hypervisor/common/irq/irq_owner.c hypervisor/common/irq/virq.c hypervisor/common/irq/ptdev.c
$(BUILD_DIR)/host/stage2_race_test: $(HOST_S2RACE_SRCS) tests/host/stage2_race_asm.h \
    tests/host/stage2_hw_model.h \
    hypervisor/arch/arm64/mmu/s2_table.h hypervisor/arch/arm64/mmu/stage2.h \
    hypervisor/arch/arm64/iommu/smmuv3_tbl.h hypervisor/include/iommu.h hypervisor/include/vm.h \
    hypervisor/include/spinlock.h hypervisor/include/pgpool.h tests/host/arch/percpu.h \
    hypervisor/arch/arm64/include/arch/sysreg.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TSAN_CFLAGS) -std=gnu11 -fno-toplevel-reorder \
	    -include tests/host/stage2_race_asm.h -Itests/host \
	    -Ihypervisor/arch/arm64/board/qemu_virt -Ihypervisor/arch/arm64/include \
	    -Ihypervisor/arch/arm64/mmu -Ihypervisor/arch/arm64/iommu \
	    -DCONFIG_NR_CPUS=5 -DCONFIG_NR_VMS=4 -DCONFIG_PGTABLE_POOL_PAGES=24 \
	    -DCONFIG_IOMMU_POOL_PAGES=6 -Wl,--wrap=pg_pool_alloc -Wl,--wrap=pg_pool_free \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $(HOST_S2RACE_SRCS)

# the vCPU lifecycle: five pCPUs as coroutines, the run loop, the lifecycle,
# vPSCI, the vGIC and arm64's save and restore linked, handle_wfx cut out of
# vmexit.c (the build fails unless both functions are found, whole). gic_its.c
# is built with its four register accessors (all must be found) and its table
# memory the test's.
# LIFE_SEED / LIFE_SEEDS / LIFE_STEPS replay a run or make a longer one.
HOST_LIFE_SRCS := tests/host/lifecycle_model_test.c $(addprefix hypervisor/, \
    common/sched/sched.c common/sched/sched_q.c common/vm/vm.c common/vm/vm_lifecycle.c \
    common/vm/vcpu_state.c common/timer/hv_timer.c common/irq/virq.c common/io/io_req.c \
    common/io/mmio.c common/irq/ptdev.c common/irq/irq_owner.c dm/vwdt.c lib/string.c) \
    $(addprefix hypervisor/arch/arm64/, \
    guest/vm.c timer/vtimer.c irq/irq_handler.c vmexit/vpsci.c vmexit/vdebug.c vmexit/optee_med.c \
    vgic/vgic.c vgic/vgic_v3_mmio.c vgic/vgic_sgi.c vgic/vgic_lr_place.c vgic/vgic_its.c irq/gic_its_tbl.c)
HOST_LIFE_WRAP := vcpu_arch_load vcpu_arch_resume vcpu_arch_put vcpu_arch_block vcpu_arch_destroy \
    vcpu_arch_virq_raise vgic_flush vgic_inject_hw sched_wake ptdev_reset_vm ptdev_release_vm ptdev_msi_unhold
$(BUILD_DIR)/host/lifecycle_model_test: $(HOST_LIFE_SRCS) hypervisor/arch/arm64/vmexit/vmexit.c \
    hypervisor/arch/arm64/irq/gic_its.c tests/host/lifecycle/hook.h tests/host/lifecycle/arch/sysreg.h $(wildcard hypervisor/include/*.h) \
    $(wildcard hypervisor/arch/arm64/*/*.h hypervisor/arch/arm64/include/arch/*.h) \
    hypervisor/arch/arm64/board/qemu_virt/board.h tests/host/arch/percpu.h tests/host/arch/barrier.h
	@mkdir -p $(dir $@)
	awk '/^static (bool wfi_own_wake|void handle_wfx)\(/ { keep = 1; heads++ } \
	    keep { print; if (/^}/) { keep = 0; ends++ } } \
	    END { exit !(heads == 2 && ends == 2) }' hypervisor/arch/arm64/vmexit/vmexit.c > $@.wfx.inc
	awk 'BEGIN { print "#include <board.h>\n#include <arch/sysreg.h>\n#undef BOARD_GIC_ITS_MEM_PA"; \
	        print "#define BOARD_GIC_ITS_MEM_PA 0x10000000UL" } \
	    /^static (u32|u64|void) +(rd|wr)(32|64)\(unsigned long a/ { sub(/^static /, ""); sub(/ *\{.*/, ";"); n++ } \
	    { print } END { exit n != 4 }' hypervisor/arch/arm64/irq/gic_its.c > $@.its.c
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Itests/host/lifecycle -Itests/host \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/guest -Ihypervisor/arch/arm64/timer \
	    -Ihypervisor/arch/arm64/vmexit -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/x86/include \
	    -include tests/host/lifecycle/hook.h -DLIFE_WFX='"$(abspath $@).wfx.inc"' \
	    -DCONFIG_NR_CPUS=5 -DCONFIG_NR_VMS=4 -DVM_SCRUB_CHUNK=4096 -DCONFIG_ARM_SMMUV3 \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections \
	    $(foreach f,$(HOST_LIFE_WRAP),-Wl,--wrap=$(f)) -o $@ $(HOST_LIFE_SRCS) $@.its.c

# a reset VM's registers on x86: SVM's save and restore under the run loop.
# No XMM register but the guest's, as in the hypervisor's own build.
HOST_LIFEX86_SRCS := tests/host/lifecycle_x86_test.c $(addprefix hypervisor/, \
    common/sched/sched.c common/sched/sched_q.c common/vm/vm.c common/vm/vm_lifecycle.c \
    common/vm/vcpu_state.c common/timer/hv_timer.c common/irq/virq.c common/io/io_req.c \
    common/io/mmio.c lib/string.c arch/x86/svm/svm.c $(addprefix arch/x86/common/, \
    vintr.c vlapic.c vioapic.c))
$(BUILD_DIR)/host/lifecycle_x86_test: $(HOST_LIFEX86_SRCS) $(wildcard hypervisor/include/*.h) \
    $(wildcard hypervisor/arch/x86/*/*.h hypervisor/arch/x86/include/arch/*.h) \
    tests/host/host_test.h tests/host/arch/percpu.h tests/host/arch/barrier.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -mgeneral-regs-only -Itests/host -Ihypervisor/arch/x86/include \
	    -Ihypervisor/arch/x86/board/qemu_pc -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=3 \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,--wrap=vcpu_arch_run \
	    -Wl,--wrap=vm_arch_create -Wl,--wrap=vm_arch_destroy \
	    -o $@ $(HOST_LIFEX86_SRCS)

# x86's IPIs: whom one interrupts, and INIT / SIPI against the target's own
# pCPU, two pCPUs as coroutines (x86_vintr_atomic.h). The run loop is real.
HOST_X86_VINTR_SRCS := tests/host/x86_vintr_test.c $(addprefix hypervisor/, \
    common/sched/sched.c common/sched/sched_q.c common/vm/vcpu_state.c \
    $(addprefix arch/x86/common/, vintr.c vlapic.c vioapic.c vmexit.c))
$(BUILD_DIR)/host/x86_vintr_test: $(HOST_X86_VINTR_SRCS) tests/host/x86_vintr_atomic.h \
    tests/host/host_test.h $(wildcard hypervisor/include/*.h) \
    $(wildcard hypervisor/arch/x86/common/*.h hypervisor/arch/x86/include/arch/*.h)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -include tests/host/x86_vintr_atomic.h -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
	    -o $@ $(HOST_X86_VINTR_SRCS)

# passed-through interrupts without end, on a model of the LAPICs and the I/O
# APIC's pins.
HOST_X86_STORM_SRCS := tests/host/x86_storm_test.c $(addprefix hypervisor/, \
    common/irq/ptdev.c common/irq/virq.c common/irq/irq_owner.c \
    common/sched/sched.c common/sched/sched_q.c common/vm/vcpu_state.c \
    $(addprefix arch/x86/common/, vm_x86.c vintr.c vlapic.c vioapic.c ioapic.c))
$(BUILD_DIR)/host/x86_storm_test: $(HOST_X86_STORM_SRCS) tests/host/host_test.h \
    $(wildcard hypervisor/include/*.h) \
    $(wildcard hypervisor/arch/x86/common/*.h hypervisor/arch/x86/include/arch/*.h)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_VWDT_I6300ESB -DCONFIG_NR_CPUS=4 -DCONFIG_NR_VMS=3 \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections \
	    -o $@ $(HOST_X86_STORM_SRCS)

# the same product code and TLB model, one thread, against a reference map of
# every page. No sanitizer: ASan's shadow lies on the pools' fixed addresses.
$(BUILD_DIR)/host/stage2_model_test: tests/host/stage2_model_test.c $(HOST_S2RACE_SRCS) \
    tests/host/stage2_race_asm.h tests/host/stage2_hw_model.h \
    hypervisor/arch/arm64/mmu/s2_table.h hypervisor/arch/arm64/mmu/stage2.h \
    hypervisor/arch/arm64/iommu/smmuv3_tbl.h hypervisor/include/iommu.h hypervisor/include/vm.h \
    hypervisor/include/spinlock.h hypervisor/include/pgpool.h tests/host/arch/percpu.h \
    hypervisor/arch/arm64/include/arch/sysreg.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out $(HOST_SAN),$(HOST_TEST_CFLAGS)) -std=gnu11 -pthread \
	    -DHOST_PERCPU_TLS=_Thread_local -fno-toplevel-reorder \
	    -include tests/host/stage2_race_asm.h -Itests/host \
	    -Ihypervisor/arch/arm64/board/qemu_virt -Ihypervisor/arch/arm64/include \
	    -Ihypervisor/arch/arm64/mmu -Ihypervisor/arch/arm64/iommu \
	    -DCONFIG_NR_CPUS=5 -DCONFIG_NR_VMS=4 -DCONFIG_PGTABLE_POOL_PAGES=24 \
	    -DCONFIG_IOMMU_POOL_PAGES=10 -Wl,--wrap=pg_pool_alloc -Wl,--wrap=pg_pool_free \
	    -Wl,--wrap=pg_pool_init -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ \
	    tests/host/stage2_model_test.c $(filter-out tests/host/%,$(HOST_S2RACE_SRCS))

# the SP805 virtual watchdog over a faked timer queue and clock.
$(BUILD_DIR)/host/vwdt_test: tests/host/vwdt_test.c hypervisor/dm/vwdt.c \
    hypervisor/include/vwdt.h hypervisor/include/vm.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 \
	    -DCONFIG_NR_VMS=2 -o $@ tests/host/vwdt_test.c hypervisor/dm/vwdt.c

# the same backend behind the i6300ESB front end.
$(BUILD_DIR)/host/vwdt_esb_test: tests/host/vwdt_esb_test.c hypervisor/dm/vwdt.c \
    hypervisor/include/vwdt.h hypervisor/include/vm.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 \
	    -DCONFIG_NR_VMS=2 -DCONFIG_VWDT_I6300ESB=1 -o $@ tests/host/vwdt_esb_test.c hypervisor/dm/vwdt.c

$(BUILD_DIR)/host/mb_mmap_test: tests/host/mb_mmap_test.c \
    hypervisor/arch/x86/common/mb_mmap.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/mb_mmap_test.c

$(BUILD_DIR)/host/lapic_conv_test: tests/host/lapic_conv_test.c \
    hypervisor/arch/x86/common/x86.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/lapic_conv_test.c

$(BUILD_DIR)/host/hv_timer_test: tests/host/hv_timer_test.c hypervisor/common/timer/hv_timer.c \
    hypervisor/include/hv_timer.h hypervisor/include/cpu.h hypervisor/include/spinlock.h \
    hypervisor/include/percpu.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 \
	    -o $@ tests/host/hv_timer_test.c hypervisor/common/timer/hv_timer.c

# the deadline a blocked arm64 vCPU is woken by; the shims are
# lifecycle_model_test's
$(BUILD_DIR)/host/vtimer_wake_test: tests/host/vtimer_wake_test.c hypervisor/arch/arm64/timer/vtimer.c \
    hypervisor/arch/arm64/timer/vtimer.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/include/hv_timer.h hypervisor/include/vm.h tests/host/lifecycle/arch/sysreg.h \
    tests/host/lifecycle/hook.h tests/host/arch/percpu.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Itests/host/lifecycle -Itests/host \
	    -Ihypervisor/arch/arm64/timer -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/include \
	    -include tests/host/lifecycle/hook.h -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=2 \
	    -o $@ tests/host/vtimer_wake_test.c hypervisor/arch/arm64/timer/vtimer.c

# the hypervisor's own W^X page attributes and RAM window spans.
$(BUILD_DIR)/host/x86_pt_test: tests/host/x86_pt_test.c hypervisor/arch/x86/common/x86_pt.c \
    hypervisor/arch/x86/common/x86_pt.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/common -o $@ \
	    tests/host/x86_pt_test.c hypervisor/arch/x86/common/x86_pt.c

$(BUILD_DIR)/host/guest_fetch_test: tests/host/guest_fetch_test.c \
    hypervisor/arch/x86/common/guest_fetch.c hypervisor/arch/x86/common/guest_fetch.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/guest_fetch_test.c \
	    hypervisor/arch/x86/common/guest_fetch.c

$(BUILD_DIR)/host/vlapic_test: tests/host/vlapic_test.c \
    hypervisor/arch/x86/common/vlapic.c hypervisor/arch/x86/common/vlapic.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -pthread -o $@ tests/host/vlapic_test.c \
	    hypervisor/arch/x86/common/vlapic.c

$(BUILD_DIR)/host/vioapic_test: tests/host/vioapic_test.c \
    hypervisor/arch/x86/common/vioapic.c hypervisor/arch/x86/common/vioapic.h \
    hypervisor/arch/x86/common/vlapic.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/vioapic_test.c \
	    hypervisor/arch/x86/common/vioapic.c

$(BUILD_DIR)/host/x86_boot_test: tests/host/x86_boot_test.c \
    hypervisor/arch/x86/guest/x86_boot.c hypervisor/arch/x86/guest/x86_boot.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/x86_boot_test.c \
	    hypervisor/arch/x86/guest/x86_boot.c

# the DM's x86 guest layout against the hypervisor's values, and the
# Linux profile's pCPUs on the board's NR_CPUS (its board.mk).
$(BUILD_DIR)/host/x86_guest_layout_test: tests/host/x86_guest_layout_test.c \
    hypervisor/arch/x86/guest/x86_boot.c hypervisor/arch/x86/guest/x86_boot.h \
    devicemodel/arch/x86/guest_layout.h hypervisor/arch/x86/board/qemu_pc/board.h \
    hypervisor/arch/x86/board/qemu_pc/board.mk hypervisor/common/vm/vm_configs.c \
    hypervisor/include/vm_config.h \
    hypervisor/arch/x86/common/vioapic.h hypervisor/include/io_req.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -Ihypervisor/arch/x86/board/qemu_pc \
	    -DCONFIG_NR_CPUS=$(shell sed -n 's/^board-nr-cpus := //p' hypervisor/arch/x86/board/qemu_pc/board.mk) \
	    -DCONFIG_NR_VMS=3 -DCONFIG_DEBUG_UART=1 -o $@ tests/host/x86_guest_layout_test.c \
	    hypervisor/arch/x86/guest/x86_boot.c hypervisor/common/vm/vm_configs.c

$(BUILD_DIR)/host/instr_emul_test: tests/host/instr_emul_test.c \
    hypervisor/arch/x86/common/instr_emul.c hypervisor/arch/x86/common/instr_emul.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/instr_emul_test.c \
	    hypervisor/arch/x86/common/instr_emul.c

$(BUILD_DIR)/host/vuart16550_test: tests/host/vuart_test.c hypervisor/dm/vuart.c \
    hypervisor/include/vuart.h hypervisor/include/vm.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -DCONFIG_NR_CPUS=2 \
	    -DCONFIG_NR_VMS=2 -DCONFIG_DEBUG_UART=1 -DCONFIG_VUART_NS16550 -o $@ tests/host/vuart_test.c hypervisor/dm/vuart.c

$(BUILD_DIR)/host/vm_lifecycle_test: tests/host/vm_lifecycle_test.c \
    hypervisor/common/vm/vm_lifecycle.c hypervisor/common/mm/pgpool.c \
    hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c \
    hypervisor/include/vm.h hypervisor/include/pgpool.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -pthread -DCONFIG_NR_CPUS=4 \
	    -DCONFIG_NR_VMS=4 -DVM_SCRUB_CHUNK=640 -Wl,--wrap=vcpu_state_stop -o $@ \
	    tests/host/vm_lifecycle_test.c \
	    hypervisor/common/vm/vm_lifecycle.c hypervisor/common/mm/pgpool.c \
	    hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c

# SVM nested page tables from that pool, and their editing.
$(BUILD_DIR)/host/npt_test: tests/host/npt_test.c hypervisor/arch/x86/svm/npt.c \
    hypervisor/arch/x86/svm/npt.h hypervisor/common/mm/pgpool.c \
    hypervisor/include/pgpool.h hypervisor/include/vm_mem.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/svm -o $@ tests/host/npt_test.c \
	    hypervisor/arch/x86/svm/npt.c hypervisor/common/mm/pgpool.c

# the same walker building and editing the EPT.
$(BUILD_DIR)/host/ept_test: tests/host/ept_test.c hypervisor/arch/x86/svm/npt.c \
    hypervisor/arch/x86/svm/npt.h hypervisor/arch/x86/vmx/ept.c hypervisor/arch/x86/vmx/ept.h \
    hypervisor/common/mm/pgpool.c hypervisor/include/pgpool.h hypervisor/include/vm_mem.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/vmx -o $@ tests/host/ept_test.c \
	    hypervisor/arch/x86/svm/npt.c hypervisor/arch/x86/vmx/ept.c hypervisor/common/mm/pgpool.c

# the shared page-table page pool and the per-VM map registry.
$(BUILD_DIR)/host/pgpool_test: tests/host/pgpool_test.c hypervisor/common/mm/pgpool.c \
    hypervisor/include/pgpool.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/pgpool_test.c hypervisor/common/mm/pgpool.c

$(BUILD_DIR)/host/vm_memmap_test: tests/host/vm_memmap_test.c hypervisor/common/vm/vm_memmap.c \
    hypervisor/include/vm_memmap.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ tests/host/vm_memmap_test.c hypervisor/common/vm/vm_memmap.c

HOST_STAGE2_BUILD_SRCS := tests/host/stage2_build_test.c \
    hypervisor/arch/arm64/mmu/stage2_build.c hypervisor/arch/arm64/mmu/s2_table.c \
    hypervisor/common/mm/pgpool.c \
    hypervisor/common/vm/vm_configs.c
HOST_STAGE2_BUILD_FLAGS := -Ihypervisor/arch/arm64/board/qemu_virt \
    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/arm64/mmu \
    -DCONFIG_NR_CPUS=4 -DCONFIG_DEBUG_UART=1

$(BUILD_DIR)/host/stage2_build_linux_test $(BUILD_DIR)/host/stage2_build_svm_test \
$(BUILD_DIR)/host/stage2_build_carveout_test: \
    $(HOST_STAGE2_BUILD_SRCS) hypervisor/arch/arm64/mmu/stage2_build.h \
    hypervisor/arch/arm64/mmu/fw_carveout.h \
    hypervisor/include/vm_config.h hypervisor/include/io_req.h hypervisor/arch/arm64/mmu/s2_table.h \
    hypervisor/arch/arm64/include/arch/vm_config.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/include/arch/percpu.h hypervisor/arch/arm64/include/arch/spinlock.h \
    hypervisor/arch/arm64/include/arch/setway.h hypervisor/arch/arm64/include/arch/vdebug.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h tests/host/host_test.h \
    devicemodel/arch/arm64/guest_layout.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) $(HOST_STAGE2_BUILD_FLAGS) -Idevicemodel/arch/arm64 -Iguest/hsm \
	    $(if $(findstring _svm_,$@)$(findstring _carveout_,$@),-DCONFIG_GUEST_SVM=1 -DCONFIG_SVM_XVM2=1 -DCONFIG_NR_VMS=2,-DCONFIG_NR_VMS=$(LINUX_NR_VMS_arm64)) \
	    $(if $(findstring _carveout_,$@),-DCONFIG_SVM_CARVEOUT=1) \
	    -o $@ $(HOST_STAGE2_BUILD_SRCS)

# The same build on the RK3588 board: its device region and MPIDR layout.
$(BUILD_DIR)/host/stage2_build_rk3588_test: $(HOST_STAGE2_BUILD_SRCS) \
    hypervisor/arch/arm64/mmu/stage2_build.h hypervisor/arch/arm64/mmu/fw_carveout.h \
    hypervisor/arch/arm64/irq/gic_v3.h hypervisor/arch/arm64/board/rk3588/board.h \
    hypervisor/arch/arm64/include/arch/vm_config.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/include/arch/percpu.h hypervisor/arch/arm64/include/arch/spinlock.h \
    hypervisor/arch/arm64/include/arch/setway.h hypervisor/arch/arm64/include/arch/vdebug.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/board/rk3588 \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/arm64/mmu \
	    -Ihypervisor/arch/arm64/irq -Idevicemodel/arch/arm64 -Iguest/hsm \
	    -DCONFIG_NR_CPUS=8 -DCONFIG_DEBUG_UART=1 -DCONFIG_GUEST_SVM=1 -DCONFIG_NR_VMS=2 \
	    -o $@ $(HOST_STAGE2_BUILD_SRCS)

HOST_ABORT_SRCS := tests/host/data_abort_test.c \
    hypervisor/arch/arm64/vmexit/data_abort_mmio.c hypervisor/common/io/mmio.c \
    hypervisor/common/io/io_req.c hypervisor/common/vm/vcpu_state.c \
    hypervisor/common/vm/vm.c \
    hypervisor/arch/arm64/vmexit/insn_decode.c

$(BUILD_DIR)/host/data_abort_test: $(HOST_ABORT_SRCS) tests/host/host_test.h \
    hypervisor/arch/arm64/vmexit/data_abort.h hypervisor/arch/arm64/include/arch/vm.h \
    hypervisor/arch/arm64/vmexit/insn_decode.h hypervisor/include/io_req.h \
    hypervisor/include/vm.h hypervisor/include/vm_config.h \
    hypervisor/arch/arm64/include/arch/vm_config.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Itests/host \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/arm64/vmexit \
	    -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=2 \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections \
	    -o $@ $(HOST_ABORT_SRCS)

HOST_INSN_DECODE_SRCS := tests/host/insn_decode_test.c \
    hypervisor/arch/arm64/vmexit/insn_decode.c

$(BUILD_DIR)/host/insn_decode_test: $(HOST_INSN_DECODE_SRCS) tests/host/host_test.h \
    hypervisor/arch/arm64/vmexit/insn_decode.h hypervisor/include/types.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/vmexit -o $@ $(HOST_INSN_DECODE_SRCS)

HOST_IRQ_OWNER_SRCS := tests/host/irq_owner_test.c \
    hypervisor/common/irq/irq_owner.c

$(BUILD_DIR)/host/irq_owner_test: $(HOST_IRQ_OWNER_SRCS) tests/host/host_test.h \
    hypervisor/include/irq_owner.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/include -o $@ $(HOST_IRQ_OWNER_SRCS)

# the device model's loop on the host, vmmapi scripted by the test.
HOST_DM_SRCS := tests/host/dm_test.c devicemodel/core/dm.c devicemodel/core/mem.c \
    devicemodel/core/inout.c

$(BUILD_DIR)/host/dm_test: $(HOST_DM_SRCS) tests/host/host_test.h \
    devicemodel/include/dm.h devicemodel/include/vmmapi.h devicemodel/include/irq.h devicemodel/include/mem.h \
    devicemodel/include/inout.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Iguest/hsm -o $@ $(HOST_DM_SRCS)

# the port I/O table and CF8 / CFC in front of the PCI core.
HOST_PCI_CONF1_SRCS := tests/host/pci_conf1_test.c devicemodel/core/inout.c \
    devicemodel/arch/x86/pci_conf1.c devicemodel/core/pci_core.c devicemodel/hw/hostbridge.c \
    devicemodel/core/mem.c

$(BUILD_DIR)/host/pci_conf1_test: $(HOST_PCI_CONF1_SRCS) tests/host/host_test.h \
    devicemodel/include/inout.h devicemodel/arch/x86/pci_conf1.h devicemodel/include/pci_core.h \
    devicemodel/include/mem.h devicemodel/include/vmmapi.h devicemodel/arch/x86/guest_layout.h \
    guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Idevicemodel/arch/x86 -Iguest/hsm \
	    -o $@ $(HOST_PCI_CONF1_SRCS)

# the PCI core over the MMIO table.
HOST_PCI_CORE_SRCS := tests/host/pci_core_test.c devicemodel/core/pci_core.c \
    devicemodel/hw/hostbridge.c devicemodel/core/mem.c

$(BUILD_DIR)/host/pci_core_test: $(HOST_PCI_CORE_SRCS) tests/host/host_test.h \
    devicemodel/include/pci_core.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Iguest/hsm -o $@ $(HOST_PCI_CORE_SRCS)

# the virtio-pci transport on the PCI core and the MMIO table.
HOST_VIRTIO_PCI_SRCS := tests/host/virtio_pci_test.c devicemodel/hw/virtio_pci.c \
    devicemodel/core/pci_core.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_pci_test: $(HOST_VIRTIO_PCI_SRCS) tests/host/host_test.h \
    devicemodel/include/virtio_pci.h devicemodel/include/pci_core.h devicemodel/include/virtio.h \
    devicemodel/include/mem.h devicemodel/include/vmmapi.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VIRTIO_PCI_SRCS)

# the virtio core, guest memory faked by the test.
HOST_VIRTIO_SRCS := tests/host/virtio_test.c devicemodel/core/virtio.c devicemodel/core/dm_later.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_test: $(HOST_VIRTIO_SRCS) tests/host/host_test.h \
    devicemodel/include/virtio.h devicemodel/include/vmmapi.h devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VIRTIO_SRCS)

# the virtio-mmio transport over the range table.
HOST_VIRTIO_MMIO_SRCS := tests/host/virtio_mmio_test.c devicemodel/hw/virtio_mmio.c \
    devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_mmio_test: $(HOST_VIRTIO_MMIO_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_mmio.h devicemodel/include/virtio.h devicemodel/include/mem.h \
    devicemodel/include/vmmapi.h devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VIRTIO_MMIO_SRCS)

# vmmapi's guest address translation bounds.
HOST_VMMAPI_SRCS := tests/host/vmmapi_test.c devicemodel/core/vmmapi.c \
    devicemodel/core/launch.c devicemodel/core/dm_log.c devicemodel/arch/arm64/launch.c devicemodel/arch/arm64/fdt.c \
    devicemodel/core/dm.c devicemodel/core/mem.c devicemodel/core/inout.c devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c \
    devicemodel/core/virtio_vq.c

# the DM's x86 loader with the hypervisor's boot builder.
HOST_DM_X86_LOAD_SRCS := tests/host/dm_x86_load_test.c devicemodel/arch/x86/launch.c \
    hypervisor/arch/x86/guest/x86_boot.c devicemodel/core/launch.c devicemodel/core/dm_log.c devicemodel/core/vmmapi.c \
    devicemodel/core/dm.c devicemodel/core/mem.c devicemodel/core/inout.c devicemodel/hw/virtio_mmio.c \
    devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/dm_x86_load_test: $(HOST_DM_X86_LOAD_SRCS) tests/host/host_test.h \
    devicemodel/include/vmmapi.h devicemodel/include/launch.h devicemodel/arch/x86/guest_layout.h \
    hypervisor/arch/x86/guest/x86_boot.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include \
	    -Idevicemodel/arch/x86 -Ihypervisor/arch/x86/guest -Iguest/hsm -o $@ $(HOST_DM_X86_LOAD_SRCS)

$(BUILD_DIR)/host/vmmapi_test: $(HOST_VMMAPI_SRCS) tests/host/host_test.h \
    devicemodel/include/vmmapi.h devicemodel/include/irq.h devicemodel/include/launch.h guest/hsm/hsm_uapi.h \
    devicemodel/arch/arm64/guest_layout.h $(BUILD_DIR)/host/qemu-virt-host.dtb
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include \
	    -Idevicemodel/arch/arm64 -Iguest/hsm -DHOST_DTB='"$(BUILD_DIR)/host/qemu-virt-host.dtb"' \
	    -o $@ $(HOST_VMMAPI_SRCS)

# the DM's interrupt-line table.
HOST_IRQ_TABLE_SRCS := tests/host/irq_table_test.c devicemodel/core/irq.c

$(BUILD_DIR)/host/irq_table_test: $(HOST_IRQ_TABLE_SRCS) tests/host/host_test.h \
    devicemodel/include/irq.h devicemodel/arch/arm64/guest_layout.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Idevicemodel/arch/arm64 \
	    -o $@ $(HOST_IRQ_TABLE_SRCS)

# the x86 ACPI MADT parser and root-table walk.
HOST_ACPI_SRCS := tests/host/acpi_test.c hypervisor/arch/x86/common/acpi.c

$(BUILD_DIR)/host/acpi_test: $(HOST_ACPI_SRCS) tests/host/host_test.h \
    hypervisor/arch/x86/common/acpi.h hypervisor/include/types.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/common -o $@ $(HOST_ACPI_SRCS)

# ADR-0039: the DM's guest device tree, and the DTS it must agree with.
HOST_GUEST_FDT_SRCS := tests/host/guest_fdt_test.c devicemodel/arch/arm64/fdt.c

$(BUILD_DIR)/host/guest_fdt_test: $(HOST_GUEST_FDT_SRCS) tests/host/host_test.h \
    devicemodel/arch/arm64/guest_layout.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/arch/arm64 -o $@ $(HOST_GUEST_FDT_SRCS)

# host-test needs no cross toolchain: preprocess with the host's cpp.
$(BUILD_DIR)/host/guest-ref-vm2.dtb: CPP := cpp
$(BUILD_DIR)/host/guest-ref-vm2.dtb: $(GUEST_DTS)
	$(call build_guest_dtb,$@,2)

# the host trees the DM derives the guest's from -- the Service
# VM's, and a raw QEMU virt one.
$(BUILD_DIR)/host/guest-ref-vm0.dtb: CPP := cpp
$(BUILD_DIR)/host/guest-ref-vm0.dtb: $(GUEST_DTS)
	$(call build_guest_dtb,$@,0)

# each board's Service VM tree against its board.h: the DM takes the
# hypervisor's devices from that tree.
$(BUILD_DIR)/host/board_dtb_qemu_test $(BUILD_DIR)/host/board_dtb_rk3588_test: \
    tests/host/board_dtb_test.c tests/host/host_test.h hypervisor/arch/arm64/board/qemu_virt/board.h \
    hypervisor/arch/arm64/board/rk3588/board.h hypervisor/arch/arm64/vgic/vgic_its.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) \
	    -include hypervisor/arch/arm64/board/$(if $(findstring rk3588,$@),rk3588,qemu_virt)/board.h \
	    -o $@ tests/host/board_dtb_test.c

# and the RK3588 Service VM's: the hypervisor's devices are the board's.
$(BUILD_DIR)/host/guest-ref-rk3588-vm0.dtb: CPP := cpp
$(BUILD_DIR)/host/guest-ref-rk3588-vm0.dtb: GUEST_DTS := guest/arm64/rk3588.dts
$(BUILD_DIR)/host/guest-ref-rk3588-vm0.dtb: guest/arm64/rk3588.dts
	$(call build_guest_dtb,$@,0)

# Each board's VM1 of the SMMU build (BOARD_LINUX2_PT): its PCI bus and vITS.
$(BUILD_DIR)/host/guest-ref-vm1-pt.dtb $(BUILD_DIR)/host/guest-ref-rk3588-vm1-pt.dtb: CPP := cpp
$(BUILD_DIR)/host/guest-ref-vm1-pt.dtb $(BUILD_DIR)/host/guest-ref-rk3588-vm1-pt.dtb: \
    CFLAGS += -DCONFIG_ARM_SMMUV3=1
$(BUILD_DIR)/host/guest-ref-rk3588-vm1-pt.dtb: GUEST_DTS := guest/arm64/rk3588.dts
$(BUILD_DIR)/host/guest-ref-vm1-pt.dtb: GUEST_DTS := guest/arm64/qemu_virt.dts
$(BUILD_DIR)/host/guest-ref-vm1-pt.dtb: guest/arm64/qemu_virt.dts
	$(call build_guest_dtb,$@,1)
$(BUILD_DIR)/host/guest-ref-rk3588-vm1-pt.dtb: guest/arm64/rk3588.dts
	$(call build_guest_dtb,$@,1)

$(BUILD_DIR)/host/qemu-virt-host.dtb: tests/host/qemu_virt_host.dts
	@mkdir -p $(dir $@)
	$(DTC) -q -I dts -O dtb -o $@ $<

# VM1's DTS carries the virtio-mmio nodes the DM's must match.
$(BUILD_DIR)/host/guest-ref-vm1.dtb: CPP := cpp
$(BUILD_DIR)/host/guest-ref-vm1.dtb: $(GUEST_DTS)
	$(call build_guest_dtb,$@,1)

# the virtio-console backend over the virtio-mmio transport.
HOST_VTCON_SRCS := tests/host/virtio_console_test.c devicemodel/hw/virtio_console.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_console_test: $(HOST_VTCON_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_console.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h devicemodel/include/irq.h \
    guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VTCON_SRCS)

# the virtio-blk backend over the virtio-mmio transport; its disk I/O
# behind a gate (--wrap) that can hold it. No hypervisor/include, as in
# the DM's own build: its sched.h would shadow libc's under pthread.h.
HOST_VTBLK_SRCS := tests/host/virtio_block_test.c devicemodel/hw/virtio_block.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_block_test: $(HOST_VTBLK_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_block.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -Ihypervisor/include,$(HOST_TEST_CFLAGS)) -D_DEFAULT_SOURCE \
	    -Idevicemodel/include -Iguest/hsm -pthread -Wl,--wrap=preadv,--wrap=pwritev,--wrap=fdatasync -o $@ $(HOST_VTBLK_SRCS)

# the virtio-net backend over the virtio-mmio transport.
HOST_VTNET_SRCS := tests/host/virtio_net_test.c devicemodel/hw/virtio_net.c devicemodel/hw/vhost.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_net_test: $(HOST_VTNET_SRCS) tests/host/host_test.h \
    devicemodel/include/virtio_net.h devicemodel/include/vhost.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h devicemodel/include/dm.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VTNET_SRCS)

# the collector's reader against a ring the test writes as the
# hypervisor would (wrap, full, corrupt head / tail, bad headers).
$(BUILD_DIR)/host/hyper_trace_test: tests/host/hyper_trace_test.c misc/debug_tools/hyper_trace/sbuf_reader.c \
    misc/debug_tools/hyper_trace/sbuf_reader.h tests/host/host_test.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Imisc/debug_tools/hyper_trace -Iguest/hsm \
	    -o $@ tests/host/hyper_trace_test.c misc/debug_tools/hyper_trace/sbuf_reader.c

# the HSM's ioeventfd rules -- valid, colliding, matching.
$(BUILD_DIR)/host/hsm_ioeventfd_test: tests/host/hsm_ioeventfd_test.c tests/host/host_test.h \
    guest/hsm/hsm_ioeventfd.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Iguest/hsm -o $@ tests/host/hsm_ioeventfd_test.c

HOST_VHOST_SRCS := tests/host/virtio_vhost_test.c devicemodel/hw/virtio_net.c devicemodel/hw/vhost.c devicemodel/hw/virtio_vsock.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_vhost_test: $(HOST_VHOST_SRCS) tests/host/host_test.h \
    devicemodel/include/virtio_net.h devicemodel/include/vhost.h devicemodel/include/virtio_vsock.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h devicemodel/include/dm.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -Wl,--wrap=vq_interrupt -o $@ $(HOST_VHOST_SRCS)

# The port of ACRN's virtio-rnd backend over the virtio-mmio transport.
HOST_VTRND_SRCS := tests/host/virtio_rnd_test.c devicemodel/hw/virtio_rnd.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_rnd_test: $(HOST_VTRND_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_rnd.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VTRND_SRCS)

# the virtio-input backend over the virtio-mmio transport, its
# evdev a socket and its EVIOCG* ioctls the test's own ioctl().
HOST_VTINPUT_SRCS := tests/host/virtio_input_test.c devicemodel/hw/virtio_input.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_input_test: $(HOST_VTINPUT_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_input.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -o $@ $(HOST_VTINPUT_SRCS)

# The port of ACRN's virtio-i2c backend over the virtio-mmio transport, the
# adapter a fake behind ioctl (--wrap): what reaches it is known exactly.
HOST_VTI2C_SRCS := tests/host/virtio_i2c_test.c devicemodel/hw/virtio_i2c.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_i2c_test: $(HOST_VTI2C_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_i2c.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -Ihypervisor/include,$(HOST_TEST_CFLAGS)) -D_DEFAULT_SOURCE \
	    -Idevicemodel/include -Iguest/hsm -pthread -Wl,--wrap=ioctl -o $@ $(HOST_VTI2C_SRCS)

# a slow backend and the DM's loop: virtio-i2c, -blk and -rnd on one
# virtio-mmio bus, the adapter's ioctl and the disk's I/O behind one gate.
HOST_DMSTALL_SRCS := tests/host/dm_stall_test.c devicemodel/hw/virtio_i2c.c \
    devicemodel/hw/virtio_block.c devicemodel/hw/virtio_rnd.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/dm_stall_test: $(HOST_DMSTALL_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_i2c.h devicemodel/include/virtio_block.h devicemodel/include/virtio_rnd.h \
    devicemodel/include/virtio_mmio.h devicemodel/include/virtio.h devicemodel/include/mem.h \
    devicemodel/include/vmmapi.h devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -Ihypervisor/include,$(HOST_TEST_CFLAGS)) -D_DEFAULT_SOURCE \
	    -Idevicemodel/include -Iguest/hsm -pthread \
	    -Wl,--wrap=ioctl,--wrap=preadv,--wrap=pwritev,--wrap=fdatasync -o $@ $(HOST_DMSTALL_SRCS)

# the virtio-gpio backend over the virtio-mmio transport, the
# gpiochip a fake behind ioctl (--wrap) whose line request is a pipe.
HOST_VTGPIO_SRCS := tests/host/virtio_gpio_test.c devicemodel/hw/virtio_gpio.c \
    devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c devicemodel/core/mem.c \
    devicemodel/core/virtio_vq.c

$(BUILD_DIR)/host/virtio_gpio_test: $(HOST_VTGPIO_SRCS) tests/host/host_test.h devicemodel/include/dm.h \
    devicemodel/include/virtio_gpio.h devicemodel/include/virtio_mmio.h \
    devicemodel/include/virtio.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm \
	    -Wl,--wrap=ioctl -o $@ $(HOST_VTGPIO_SRCS)

# random guest input for the virtio-mmio devices and the RTCs, one DM
# process; the adapters behind ioctl, blk's and i2c's workers synchronised
# by their handovers and completion writes (--wrap). DMFUZZ_SEED /
# DMFUZZ_STEPS run it longer.
HOST_DMFUZZ_SRCS := tests/host/dm_fuzz_test.c devicemodel/hw/virtio_mmio.c devicemodel/core/virtio.c devicemodel/core/dm_later.c \
    devicemodel/core/virtio_vq.c devicemodel/core/mem.c devicemodel/core/inout.c \
    devicemodel/hw/virtio_rnd.c devicemodel/hw/virtio_console.c devicemodel/hw/virtio_block.c \
    devicemodel/hw/virtio_gpio.c devicemodel/hw/virtio_i2c.c devicemodel/hw/virtio_input.c \
    devicemodel/hw/virtio_net.c devicemodel/hw/vhost.c devicemodel/hw/pl031.c devicemodel/hw/vrtc.c

$(BUILD_DIR)/host/dm_fuzz_test: $(HOST_DMFUZZ_SRCS) tests/host/host_test.h $(wildcard devicemodel/include/*.h) \
    guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(filter-out -Ihypervisor/include,$(HOST_TEST_CFLAGS)) -D_DEFAULT_SOURCE \
	    -Idevicemodel/include -Iguest/hsm -pthread -Wl,--wrap=ioctl,--wrap=pthread_cond_broadcast,--wrap=write -o $@ $(HOST_DMFUZZ_SRCS)

# the MMIO range table.
HOST_MEM_SRCS := tests/host/mem_test.c devicemodel/core/mem.c

$(BUILD_DIR)/host/mem_test: $(HOST_MEM_SRCS) tests/host/host_test.h \
    devicemodel/include/mem.h devicemodel/include/vmmapi.h devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Iguest/hsm -o $@ $(HOST_MEM_SRCS)

# the PL031 RTC over the range table.
HOST_PL031_SRCS := tests/host/pl031_test.c devicemodel/hw/pl031.c devicemodel/core/mem.c

$(BUILD_DIR)/host/pl031_test: $(HOST_PL031_SRCS) tests/host/host_test.h \
    devicemodel/include/pl031.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    devicemodel/include/irq.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Iguest/hsm -o $@ $(HOST_PL031_SRCS)

# the x86 guest's CMOS RTC over the port I/O table.
HOST_VRTC_SRCS := tests/host/vrtc_test.c devicemodel/hw/vrtc.c devicemodel/core/inout.c

$(BUILD_DIR)/host/vrtc_test: $(HOST_VRTC_SRCS) tests/host/host_test.h \
    devicemodel/include/vrtc.h devicemodel/include/inout.h devicemodel/include/vmmapi.h \
    guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include -Iguest/hsm -o $@ $(HOST_VRTC_SRCS)

# the ECAM window in front of the PCI core.
HOST_PCI_ECAM_SRCS := tests/host/pci_ecam_test.c devicemodel/arch/arm64/pci_ecam.c \
    devicemodel/core/pci_core.c devicemodel/hw/hostbridge.c devicemodel/core/mem.c

$(BUILD_DIR)/host/pci_ecam_test: $(HOST_PCI_ECAM_SRCS) tests/host/host_test.h \
    devicemodel/arch/arm64/pci_ecam.h devicemodel/arch/arm64/guest_layout.h \
    devicemodel/include/pci_core.h devicemodel/include/mem.h devicemodel/include/vmmapi.h \
    guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Idevicemodel/include -Idevicemodel/arch/arm64 -Iguest/hsm \
	    -o $@ $(HOST_PCI_ECAM_SRCS)

# the ivshmem-plain device on the PCI core, arm64 bus window.
HOST_IVSHMEM_SRCS := tests/host/ivshmem_test.c devicemodel/hw/ivshmem.c \
    devicemodel/core/pci_core.c devicemodel/core/mem.c

$(BUILD_DIR)/host/ivshmem_test: $(HOST_IVSHMEM_SRCS) tests/host/host_test.h \
    devicemodel/include/ivshmem.h devicemodel/include/pci_core.h devicemodel/include/mem.h \
    devicemodel/include/vmmapi.h devicemodel/arch/arm64/guest_layout.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include \
	    -Idevicemodel/arch/arm64 -Iguest/hsm -o $@ $(HOST_IVSHMEM_SRCS)

# random guest input for the DM's PCI side: the PCI core, virtio-pci (rnd,
# input), the xHCI with the tablet and a lent device on a fake usbfs,
# ivshmem; one DM process. DMPCIFUZZ_SEED / DMPCIFUZZ_STEPS run it longer.
HOST_DMPCIFUZZ_SRCS := tests/host/dm_pci_fuzz_test.c devicemodel/core/pci_core.c devicemodel/core/mem.c \
    devicemodel/hw/virtio_pci.c devicemodel/core/virtio.c devicemodel/core/virtio_vq.c devicemodel/core/dm_later.c \
    devicemodel/hw/virtio_rnd.c devicemodel/hw/virtio_input.c devicemodel/hw/xhci.c devicemodel/hw/usb_tablet.c \
    devicemodel/hw/usb_pt.c devicemodel/hw/ivshmem.c

$(BUILD_DIR)/host/dm_pci_fuzz_test: $(HOST_DMPCIFUZZ_SRCS) tests/host/host_test.h $(wildcard devicemodel/include/*.h) \
    devicemodel/arch/arm64/guest_layout.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include \
	    -Idevicemodel/arch/arm64 -Iguest/hsm -o $@ $(HOST_DMPCIFUZZ_SRCS)

# the DM's xHCI controller on the PCI core, arm64 bus window.
HOST_XHCI_SRCS := tests/host/xhci_test.c devicemodel/hw/xhci.c devicemodel/hw/usb_tablet.c devicemodel/hw/usb_pt.c \
    devicemodel/core/dm_later.c \
    devicemodel/core/pci_core.c devicemodel/core/mem.c

$(BUILD_DIR)/host/xhci_test: $(HOST_XHCI_SRCS) tests/host/host_test.h \
    devicemodel/include/xhci.h devicemodel/include/usb_dev.h devicemodel/include/dm.h devicemodel/include/pci_core.h devicemodel/include/mem.h \
    devicemodel/include/vmmapi.h devicemodel/arch/arm64/guest_layout.h guest/hsm/hsm_uapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -D_DEFAULT_SOURCE -Idevicemodel/include \
	    -Idevicemodel/arch/arm64 -Iguest/hsm -o $@ $(HOST_XHCI_SRCS)

HOST_IO_REQ_SRCS := tests/host/io_req_test.c hypervisor/common/io/io_req.c

$(BUILD_DIR)/host/io_req_test: $(HOST_IO_REQ_SRCS) tests/host/host_test.h \
    hypervisor/include/io_req.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -o $@ $(HOST_IO_REQ_SRCS)

HOST_VCPU_STATS_SRCS := tests/host/vcpu_stats_test.c \
    hypervisor/arch/arm64/vmexit/exit_reason.c

# the arm64 ID-register filter, asm-free like exit_reason.c.
HOST_ID_FILTER_SRCS := tests/host/id_filter_test.c hypervisor/arch/arm64/vmexit/id_filter.c

# the virq core against recording arch stubs (ADR-0033).
HOST_VIRQ_SRCS := tests/host/virq_test.c hypervisor/common/irq/virq.c

$(BUILD_DIR)/host/virq_test: $(HOST_VIRQ_SRCS) tests/host/host_test.h \
    hypervisor/include/virq.h hypervisor/include/vm.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -o $@ $(HOST_VIRQ_SRCS)

# the trace and log buffers and the leveled printk, as a debug build.
HOST_SBUF_SRCS := tests/host/sbuf_test.c hypervisor/debug/sbuf.c hypervisor/lib/print.c

$(BUILD_DIR)/host/sbuf_test: $(HOST_SBUF_SRCS) tests/host/host_test.h \
    hypervisor/include/sbuf.h hypervisor/include/trace.h hypervisor/include/printk.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=2 -DCONFIG_NR_VMS=1 -DCONFIG_DEBUG_UART=1 -o $@ $(HOST_SBUF_SRCS)

# the passthrough table on the real virq core and owner table.
HOST_PTDEV_SRCS := tests/host/ptdev_test.c hypervisor/common/irq/ptdev.c \
    hypervisor/common/irq/virq.c hypervisor/common/irq/irq_owner.c

$(BUILD_DIR)/host/ptdev_test: $(HOST_PTDEV_SRCS) tests/host/host_test.h tests/host/atomic_hook.h \
    hypervisor/include/ptdev.h hypervisor/include/virq.h \
    hypervisor/include/irq_owner.h hypervisor/include/vm.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -include tests/host/atomic_hook.h -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -o $@ $(HOST_PTDEV_SRCS)

# the DMA requester table over a fake IOMMU backend.
$(BUILD_DIR)/host/iommu_test: tests/host/iommu_test.c hypervisor/common/mm/iommu.c \
    tests/host/host_test.h hypervisor/include/iommu.h hypervisor/include/vm.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 -o $@ tests/host/iommu_test.c hypervisor/common/mm/iommu.c

# run-time assignment of the board's platform devices; the
# _claim variant has the PL061 in a static device window, _win3 a board
# whose device has three pages.
HOST_PT_MMIO_SRCS := tests/host/pt_mmio_test.c hypervisor/arch/arm64/guest/pt_mmio.c \
    hypervisor/arch/arm64/mmu/s2_table.c hypervisor/common/mm/pgpool.c

$(BUILD_DIR)/host/pt_mmio_test $(BUILD_DIR)/host/pt_mmio_claim_test \
    $(BUILD_DIR)/host/pt_mmio_win3_test: $(HOST_PT_MMIO_SRCS) tests/host/pt_mmio_win3.h \
    hypervisor/arch/arm64/guest/pt_mmio.h hypervisor/arch/arm64/guest/pt_pci.h \
    hypervisor/arch/arm64/mmu/s2_table.h hypervisor/include/pgpool.h \
    hypervisor/arch/arm64/board/qemu_virt/board.h hypervisor/include/vm.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/x86/include -Ihypervisor/arch/arm64/board/qemu_virt \
	    -DCONFIG_NR_CPUS=1 -DCONFIG_NR_VMS=3 $(if $(findstring _claim,$@),-DPT_CLAIM=1) \
	    $(if $(findstring _win3,$@),-DPT_WIN3=1 -include tests/host/pt_mmio_win3.h) \
	    -o $@ $(HOST_PT_MMIO_SRCS)

$(BUILD_DIR)/host/id_filter_test: $(HOST_ID_FILTER_SRCS) tests/host/host_test.h tests/host/id_fields.h \
    hypervisor/arch/arm64/vmexit/id_filter.h hypervisor/arch/arm64/include/arch/vdebug.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/vmexit -Ihypervisor/arch/arm64/include \
	    -o $@ $(HOST_ID_FILTER_SRCS)

$(BUILD_DIR)/host/vdebug_test: tests/host/vdebug_test.c hypervisor/arch/arm64/vmexit/vdebug.c \
    hypervisor/arch/arm64/include/arch/vdebug.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/include \
	    -o $@ tests/host/vdebug_test.c hypervisor/arch/arm64/vmexit/vdebug.c

# the arm64 SMC routing table, asm-free like id_filter.c.
$(BUILD_DIR)/host/smc_route_test: tests/host/smc_route_test.c \
    hypervisor/arch/arm64/vmexit/smc_route.c hypervisor/arch/arm64/vmexit/smc_route.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/vmexit -o $@ \
	    tests/host/smc_route_test.c hypervisor/arch/arm64/vmexit/smc_route.c

# the OP-TEE call filter, asm-free, behind smc_route's FORWARD.
$(BUILD_DIR)/host/optee_med_test: tests/host/optee_med_test.c \
    hypervisor/arch/arm64/vmexit/optee_med.c hypervisor/arch/arm64/vmexit/optee_med.h \
    hypervisor/include/spinlock.h hypervisor/arch/x86/include/arch/spinlock.h tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/vmexit -DCONFIG_NR_VMS=4 \
	    -Ihypervisor/arch/x86/include -include hypervisor/arch/x86/include/arch/spinlock.h \
	    -o $@ tests/host/optee_med_test.c hypervisor/arch/arm64/vmexit/optee_med.c

# random guests, RPCs and destroys against a fake OP-TEE that checks every
# address it is handed (OPTEE_FUZZ_SEED / OPTEE_FUZZ_STEPS replay a run).
OPTEE_FUZZ_DEPS := tests/host/optee_med_fuzz_test.c hypervisor/arch/arm64/vmexit/optee_med.c \
    hypervisor/arch/arm64/vmexit/optee_med.h hypervisor/include/spinlock.h \
    hypervisor/arch/x86/include/arch/spinlock.h
OPTEE_FUZZ_FLAGS := -Ihypervisor/arch/arm64/vmexit -DCONFIG_NR_VMS=3 -Ihypervisor/arch/x86/include \
    -include hypervisor/arch/x86/include/arch/spinlock.h

$(BUILD_DIR)/host/optee_med_fuzz_test: $(OPTEE_FUZZ_DEPS)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) $(OPTEE_FUZZ_FLAGS) \
	    -o $@ tests/host/optee_med_fuzz_test.c hypervisor/arch/arm64/vmexit/optee_med.c

# every exit of handle_exit() against a model of the architecture, on the
# product's own asm (trap_fuzz_asm.h: assembler macros, so gnu11 and no
# reordering). TRAP_FUZZ_SEED / TRAP_FUZZ_STEPS replay a run. x86 has no x0:
# smc_forward() is cut out of a copy of vmexit.c, and the build fails unless
# the cut is that one function, whole.
HOST_TRAPFUZZ_SRCS := tests/host/trap_fuzz_test.c $(addprefix hypervisor/arch/arm64/vmexit/, \
    data_abort.c data_abort_mmio.c insn_decode.c setway.c vdebug.c id_filter.c smc_route.c \
    exit_reason.c vpsci.c) hypervisor/common/io/mmio.c hypervisor/common/io/io_req.c \
    hypervisor/common/vm/vcpu_state.c
$(BUILD_DIR)/host/trap_fuzz_test: $(HOST_TRAPFUZZ_SRCS) tests/host/trap_fuzz_asm.h tests/host/id_fields.h \
    hypervisor/arch/arm64/vmexit/vmexit.c $(wildcard hypervisor/arch/arm64/vmexit/*.h \
    hypervisor/arch/arm64/include/arch/*.h hypervisor/include/*.h) \
    tests/host/arch/percpu.h tests/host/arch/barrier.h
	@mkdir -p $(dir $@)
	awk -v out=$@.vmexit.c 'BEGIN { printf "" > out } \
	    /^void smc_forward\(/ { cut = 1; heads++ } \
	    cut { if (/"smc #0"/) smcs++; if (/^{/) opens++; if (/^}/) { cut = 0; ends++ } next } \
	    { if (/"smc #0"/) left++; print > out } \
	    END { if (heads != 1 || opens != 1 || ends != 1 || smcs != 1 || left) { \
	        print "trap_fuzz_test: smc_forward() is not where the cut expects it"; exit 1 } }' \
	    hypervisor/arch/arm64/vmexit/vmexit.c
	$(HOST_CC) $(HOST_TEST_CFLAGS) -std=gnu11 -fno-toplevel-reorder \
	    -include tests/host/trap_fuzz_asm.h -include hypervisor/arch/x86/include/arch/spinlock.h \
	    -Itests/host -Ihypervisor/arch/arm64/board/qemu_virt \
	    -Ihypervisor/arch/arm64/include -Ihypervisor/arch/arm64/vmexit \
	    -Ihypervisor/arch/arm64/irq -Ihypervisor/arch/arm64/timer \
	    -DCONFIG_NR_CPUS=4 -DCONFIG_NR_VMS=3 -ffunction-sections -fdata-sections \
	    -Wl,--gc-sections -o $@ $(HOST_TRAPFUZZ_SRCS) $@.vmexit.c

# the same, two vCPUs per VM at once, under ThreadSanitizer (host-test runs
# it with the other TSan tests).
$(BUILD_DIR)/host/optee_med_race_test: $(OPTEE_FUZZ_DEPS) tests/host/yield_spinlock.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TSAN_CFLAGS) -include tests/host/yield_spinlock.h $(OPTEE_FUZZ_FLAGS) \
	    -DCONFIG_NR_CPUS=1 -DOPTEE_FUZZ_THREADS \
	    -o $@ tests/host/optee_med_fuzz_test.c hypervisor/arch/arm64/vmexit/optee_med.c

$(BUILD_DIR)/host/setway_test: tests/host/setway_test.c \
    hypervisor/arch/arm64/vmexit/setway.c hypervisor/arch/arm64/include/arch/setway.h \
    tests/host/host_test.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/include -o $@ \
	    tests/host/setway_test.c hypervisor/arch/arm64/vmexit/setway.c

$(BUILD_DIR)/host/vcpu_stats_test: $(HOST_VCPU_STATS_SRCS) tests/host/host_test.h \
    hypervisor/include/vcpu_stats.h hypervisor/arch/arm64/vmexit/exit_reason.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_TEST_CFLAGS) -Ihypervisor/arch/arm64/vmexit -o $@ $(HOST_VCPU_STATS_SRCS)

host-test: $(BUILD_DIR)/host/pause_confirmation_test $(BUILD_DIR)/host/hook_contract_test $(BUILD_DIR)/host/id_filter_test $(BUILD_DIR)/host/vdebug_test $(BUILD_DIR)/host/setway_test $(BUILD_DIR)/host/smc_route_test $(BUILD_DIR)/host/optee_med_test $(BUILD_DIR)/host/optee_med_fuzz_test $(BUILD_DIR)/host/trap_fuzz_test $(BUILD_DIR)/host/data_abort_test $(BUILD_DIR)/host/host_test $(BUILD_DIR)/host/sched_test $(BUILD_DIR)/host/vcpu_state_race_test $(BUILD_DIR)/host/spinlock_test $(BUILD_DIR)/host/hypercall_test $(BUILD_DIR)/host/sbuf_test $(BUILD_DIR)/host/s2_test $(BUILD_DIR)/host/el2_pt_test $(BUILD_DIR)/host/stage2_build_linux_test $(BUILD_DIR)/host/stage2_build_svm_test $(BUILD_DIR)/host/stage2_build_carveout_test $(BUILD_DIR)/host/stage2_build_rk3588_test $(BUILD_DIR)/host/insn_decode_test $(BUILD_DIR)/host/io_req_test $(BUILD_DIR)/host/irq_owner_test $(BUILD_DIR)/host/vcpu_stats_test $(BUILD_DIR)/host/virq_test $(BUILD_DIR)/host/ptdev_test $(BUILD_DIR)/host/iommu_test $(BUILD_DIR)/host/pt_mmio_test $(BUILD_DIR)/host/pt_mmio_claim_test $(BUILD_DIR)/host/pt_mmio_win3_test $(BUILD_DIR)/host/dm_test $(BUILD_DIR)/host/mem_test $(BUILD_DIR)/host/pl031_test $(BUILD_DIR)/host/pci_ecam_test $(BUILD_DIR)/host/ivshmem_test $(BUILD_DIR)/host/xhci_test $(BUILD_DIR)/host/virtio_test $(BUILD_DIR)/host/virtio_mmio_test $(BUILD_DIR)/host/vmmapi_test $(BUILD_DIR)/host/virtio_console_test $(BUILD_DIR)/host/pgpool_test $(BUILD_DIR)/host/npt_test $(BUILD_DIR)/host/ept_test $(BUILD_DIR)/host/vm_memmap_test $(BUILD_DIR)/host/vm_lifecycle_test $(BUILD_DIR)/host/guest_fdt_test $(BUILD_DIR)/host/guest-ref-vm2.dtb $(BUILD_DIR)/host/irq_table_test $(BUILD_DIR)/host/acpi_test $(BUILD_DIR)/host/guest-ref-vm1.dtb $(BUILD_DIR)/host/guest-ref-vm0.dtb $(BUILD_DIR)/host/guest-ref-rk3588-vm0.dtb $(BUILD_DIR)/host/guest-ref-vm1-pt.dtb $(BUILD_DIR)/host/guest-ref-rk3588-vm1-pt.dtb $(BUILD_DIR)/host/board_dtb_qemu_test $(BUILD_DIR)/host/board_dtb_rk3588_test $(BUILD_DIR)/host/qemu-virt-host.dtb $(BUILD_DIR)/host/virtio_block_test $(BUILD_DIR)/host/virtio_net_test $(BUILD_DIR)/host/virtio_vhost_test $(BUILD_DIR)/host/virtio_rnd_test $(BUILD_DIR)/host/virtio_input_test $(BUILD_DIR)/host/virtio_i2c_test $(BUILD_DIR)/host/dm_stall_test $(BUILD_DIR)/host/dm_rng_seed_test $(BUILD_DIR)/host/dm_log_test $(BUILD_DIR)/host/virtio_gpio_test $(BUILD_DIR)/host/dm_fuzz_test $(BUILD_DIR)/host/dm_pci_fuzz_test $(BUILD_DIR)/host/hyper_trace_test $(BUILD_DIR)/host/hsm_ioeventfd_test $(BUILD_DIR)/host/vuart_test $(BUILD_DIR)/host/vuart16550_test $(BUILD_DIR)/host/vwdt_test $(BUILD_DIR)/host/vwdt_esb_test $(BUILD_DIR)/host/lifecycle_model_test $(BUILD_DIR)/host/lifecycle_x86_test $(BUILD_DIR)/host/vits_test $(BUILD_DIR)/host/instr_emul_test $(BUILD_DIR)/host/guest_fetch_test $(BUILD_DIR)/host/x86_pt_test $(BUILD_DIR)/host/hv_timer_test $(BUILD_DIR)/host/vtimer_wake_test $(BUILD_DIR)/host/lapic_conv_test $(BUILD_DIR)/host/mb_mmap_test $(BUILD_DIR)/host/vlapic_test $(BUILD_DIR)/host/vioapic_test $(BUILD_DIR)/host/x86_boot_test $(BUILD_DIR)/host/x86_guest_layout_test $(BUILD_DIR)/host/dm_x86_load_test $(BUILD_DIR)/host/s2_model_test $(BUILD_DIR)/host/stage2_model_test \
    $(BUILD_DIR)/host/pci_core_test $(BUILD_DIR)/host/pci_conf1_test $(BUILD_DIR)/host/vrtc_test $(BUILD_DIR)/host/x86_io_fwd_test \
    $(BUILD_DIR)/host/x86_pci_test $(BUILD_DIR)/host/vm_x86_pt_test $(BUILD_DIR)/host/pci_vdev_test $(BUILD_DIR)/host/pt_pci_test $(BUILD_DIR)/host/pt_pci_root_test $(BUILD_DIR)/host/pci_cfg_fuzz_test $(BUILD_DIR)/host/pci_dwc_test $(BUILD_DIR)/host/x86_ioapic_test $(BUILD_DIR)/host/amdvi_test $(BUILD_DIR)/host/vtd_test \
    $(BUILD_DIR)/host/iommu_order_vtd_test $(BUILD_DIR)/host/iommu_order_amd_test $(BUILD_DIR)/host/smmuv3_test $(BUILD_DIR)/host/smmuv3_order_test $(BUILD_DIR)/host/gic_its_test \
    $(BUILD_DIR)/host/smmuv3_root_test $(BUILD_DIR)/host/gic_its_root_test $(BUILD_DIR)/host/gic_v3_test $(BUILD_DIR)/host/vgic_mmio_test $(BUILD_DIR)/host/vpsci_test $(BUILD_DIR)/host/vgic_sgi_test $(BUILD_DIR)/host/vgic_fuzz_test \
    $(BUILD_DIR)/host/virtio_pci_test $(BUILD_DIR)/host/x86_vmexit_test $(BUILD_DIR)/host/x86_vmx_test $(BUILD_DIR)/host/x86_vintr_test \
    $(BUILD_DIR)/host/x86_storm_test
	$(BUILD_DIR)/host/pause_confirmation_test
	$(BUILD_DIR)/host/data_abort_test
	$(BUILD_DIR)/host/host_test
	$(BUILD_DIR)/host/sched_test
	$(BUILD_DIR)/host/hook_contract_test
	$(BUILD_DIR)/host/id_filter_test
	$(BUILD_DIR)/host/vdebug_test
	$(BUILD_DIR)/host/setway_test
	$(BUILD_DIR)/host/smc_route_test
	$(BUILD_DIR)/host/optee_med_test
	$(BUILD_DIR)/host/optee_med_fuzz_test
	$(BUILD_DIR)/host/trap_fuzz_test
	$(BUILD_DIR)/host/vcpu_state_race_test
	$(BUILD_DIR)/host/spinlock_test
	$(BUILD_DIR)/host/hypercall_test
	$(BUILD_DIR)/host/sbuf_test
	$(BUILD_DIR)/host/s2_test
	$(BUILD_DIR)/host/s2_model_test
	$(BUILD_DIR)/host/stage2_model_test
	$(BUILD_DIR)/host/el2_pt_test
	$(BUILD_DIR)/host/stage2_build_linux_test
	$(BUILD_DIR)/host/stage2_build_svm_test
	$(BUILD_DIR)/host/stage2_build_carveout_test
	$(BUILD_DIR)/host/stage2_build_rk3588_test
	$(BUILD_DIR)/host/insn_decode_test
	$(BUILD_DIR)/host/io_req_test
	$(BUILD_DIR)/host/irq_owner_test
	$(BUILD_DIR)/host/vcpu_stats_test
	$(BUILD_DIR)/host/virq_test
	$(BUILD_DIR)/host/ptdev_test
	$(BUILD_DIR)/host/iommu_test
	$(BUILD_DIR)/host/pt_mmio_test
	$(BUILD_DIR)/host/pt_mmio_claim_test
	$(BUILD_DIR)/host/pt_mmio_win3_test
	$(BUILD_DIR)/host/dm_test
	$(BUILD_DIR)/host/mem_test
	$(BUILD_DIR)/host/pl031_test
	$(BUILD_DIR)/host/pci_ecam_test
	$(BUILD_DIR)/host/ivshmem_test
	$(BUILD_DIR)/host/xhci_test
	$(BUILD_DIR)/host/virtio_test
	$(BUILD_DIR)/host/virtio_mmio_test
	$(BUILD_DIR)/host/vmmapi_test
	$(BUILD_DIR)/host/virtio_console_test
	$(BUILD_DIR)/host/pgpool_test
	$(BUILD_DIR)/host/npt_test
	$(BUILD_DIR)/host/ept_test
	$(BUILD_DIR)/host/vm_memmap_test
	$(BUILD_DIR)/host/vm_lifecycle_test
	$(BUILD_DIR)/host/guest_fdt_test $(BUILD_DIR)/host/guest-ref-vm0.dtb $(BUILD_DIR)/host/qemu-virt-host.dtb \
	    $(BUILD_DIR)/host/guest-dm.dtb $(BUILD_DIR)/host/guest-dm-virtio.dtb $(BUILD_DIR)/host/guest-dm-qemu.dtb \
	    $(BUILD_DIR)/host/guest-ref-rk3588-vm0.dtb
	$(BUILD_DIR)/host/board_dtb_qemu_test $(BUILD_DIR)/host/guest-ref-vm0.dtb
	$(BUILD_DIR)/host/board_dtb_rk3588_test $(BUILD_DIR)/host/guest-ref-rk3588-vm0.dtb
	$(BUILD_DIR)/host/board_dtb_qemu_test --vm1-pt $(BUILD_DIR)/host/guest-ref-vm1-pt.dtb
	$(BUILD_DIR)/host/board_dtb_rk3588_test --vm1-pt $(BUILD_DIR)/host/guest-ref-rk3588-vm1-pt.dtb
	python3 tests/host/guest_fdt_compare.py $(BUILD_DIR)/host/guest-ref-vm2.dtb $(BUILD_DIR)/host/guest-dm.dtb
	python3 tests/host/guest_fdt_compare.py --virtio $(BUILD_DIR)/host/guest-ref-vm1.dtb $(BUILD_DIR)/host/guest-dm-virtio.dtb
	python3 tests/host/guest_fdt_compare.py --host $(BUILD_DIR)/host/qemu-virt-host.dtb $(BUILD_DIR)/host/guest-dm-qemu.dtb
	$(BUILD_DIR)/host/irq_table_test
	$(BUILD_DIR)/host/acpi_test
	$(BUILD_DIR)/host/virtio_block_test
	$(BUILD_DIR)/host/virtio_net_test
	$(BUILD_DIR)/host/virtio_vhost_test
	$(BUILD_DIR)/host/virtio_rnd_test
	$(BUILD_DIR)/host/virtio_input_test
	$(BUILD_DIR)/host/virtio_i2c_test
	$(BUILD_DIR)/host/dm_stall_test
	$(BUILD_DIR)/host/dm_rng_seed_test
	$(BUILD_DIR)/host/dm_log_test
	$(BUILD_DIR)/host/virtio_gpio_test
	$(BUILD_DIR)/host/dm_fuzz_test
	$(BUILD_DIR)/host/dm_pci_fuzz_test
	$(BUILD_DIR)/host/hyper_trace_test
	$(BUILD_DIR)/host/hsm_ioeventfd_test
	$(BUILD_DIR)/host/vuart_test
	$(BUILD_DIR)/host/vuart16550_test
	$(BUILD_DIR)/host/vwdt_test
	$(BUILD_DIR)/host/vwdt_esb_test
	$(BUILD_DIR)/host/lifecycle_model_test
	$(BUILD_DIR)/host/lifecycle_x86_test
	$(BUILD_DIR)/host/vits_test
	$(BUILD_DIR)/host/vgic_mmio_test
	$(BUILD_DIR)/host/vpsci_test
	$(BUILD_DIR)/host/vgic_sgi_test
	$(BUILD_DIR)/host/vgic_fuzz_test
	@mkdir -p $(BUILD_DIR)/host
	@if { $(HOST_TSAN_PROBE); } >/dev/null 2>&1; then \
	    $(MAKE) --no-print-directory $(BUILD_DIR)/host/vgic_race_test \
	        $(BUILD_DIR)/host/irq_shut_race_test $(BUILD_DIR)/host/hcall_race_test \
	        $(BUILD_DIR)/host/vm_vgic_race_test $(BUILD_DIR)/host/optee_med_race_test \
	        $(BUILD_DIR)/host/stage2_race_test && \
	    $(HOST_TSAN_RUN):suppressions=$(CURDIR)/tests/host/vgic_race.supp \
	        $(BUILD_DIR)/host/vgic_race_test && \
	    $(HOST_TSAN_RUN) $(BUILD_DIR)/host/irq_shut_race_test && \
	    $(HOST_TSAN_RUN) $(BUILD_DIR)/host/hcall_race_test && \
	    $(HOST_TSAN_RUN) $(BUILD_DIR)/host/vm_vgic_race_test && \
	    $(HOST_TSAN_RUN) $(BUILD_DIR)/host/optee_med_race_test && \
	    $(HOST_TSAN_RUN) $(BUILD_DIR)/host/stage2_race_test; \
	else \
	    echo "$(if $(GITHUB_ACTIONS),::warning::)SKIP vgic_race_test irq_shut_race_test hcall_race_test" \
	        "vm_vgic_race_test optee_med_race_test stage2_race_test:" \
	        "no ThreadSanitizer here ($(HOST_CC) -fsanitize=thread or setarch -R failed)"; \
	fi
	$(BUILD_DIR)/host/instr_emul_test
	$(BUILD_DIR)/host/guest_fetch_test
	$(BUILD_DIR)/host/x86_pt_test
	$(BUILD_DIR)/host/hv_timer_test
	$(BUILD_DIR)/host/vtimer_wake_test
	$(BUILD_DIR)/host/lapic_conv_test
	$(BUILD_DIR)/host/mb_mmap_test
	$(BUILD_DIR)/host/vlapic_test
	$(BUILD_DIR)/host/vioapic_test
	$(BUILD_DIR)/host/x86_boot_test
	$(BUILD_DIR)/host/x86_guest_layout_test
	$(BUILD_DIR)/host/dm_x86_load_test
	$(BUILD_DIR)/host/pci_core_test
	$(BUILD_DIR)/host/pci_conf1_test
	$(BUILD_DIR)/host/vrtc_test
	$(BUILD_DIR)/host/x86_io_fwd_test
	$(BUILD_DIR)/host/x86_pci_test
	$(BUILD_DIR)/host/vm_x86_pt_test
	$(BUILD_DIR)/host/pci_vdev_test
	$(BUILD_DIR)/host/pt_pci_test
	$(BUILD_DIR)/host/pt_pci_root_test
	$(BUILD_DIR)/host/pci_cfg_fuzz_test
	$(BUILD_DIR)/host/pci_dwc_test
	$(BUILD_DIR)/host/x86_ioapic_test
	$(BUILD_DIR)/host/amdvi_test
	$(BUILD_DIR)/host/vtd_test
	$(BUILD_DIR)/host/iommu_order_vtd_test
	$(BUILD_DIR)/host/iommu_order_amd_test
	$(BUILD_DIR)/host/smmuv3_test
	$(BUILD_DIR)/host/smmuv3_order_test
	$(BUILD_DIR)/host/gic_its_test
	$(BUILD_DIR)/host/smmuv3_root_test
	$(BUILD_DIR)/host/gic_its_root_test
	$(BUILD_DIR)/host/gic_v3_test
	$(BUILD_DIR)/host/x86_vmexit_test
	$(BUILD_DIR)/host/x86_vmx_test
	$(BUILD_DIR)/host/x86_vintr_test
	$(BUILD_DIR)/host/x86_storm_test
	$(BUILD_DIR)/host/virtio_pci_test
	$(MAKE) --no-print-directory dm-x86 DM_X86_CC=$(HOST_CC)    # needs static libc; build.sh rebuilds it
	$(MAKE) --no-print-directory hyper-trace-x86 TRACE_X86_CC=$(HOST_CC)
	sh tests/checks/check_svm_output_test.sh
	sh tests/checks/check_perf_output_test.sh
	sh tests/checks/check_arch_boundary_rule_test.sh
	sh tests/checks/check_arm64_atomics_test.sh
	python3 -B tests/checks/check_s2perm_output_test.py
	python3 -B tests/integration/run_linux_soak.py --self-test

TEST_BUILD_DIR := build/test-svm

test-svm-build:
	$(MAKE) BUILD_DIR=$(TEST_BUILD_DIR) HV_GUEST=svm all svm

TEST_DUAL_BUILD_DIR := build/test-svm-dual

test-svm-dual-build:
	$(MAKE) BUILD_DIR=$(TEST_DUAL_BUILD_DIR) HV_GUEST=svm_dual all svm

# two OP-TEE clients (tee_clients.c); run under TF-A + OP-TEE, which the
# tree does not carry -- not part of make test.
test-svm-tee-clients-build:
	$(MAKE) BUILD_DIR=build/test-svm-tee-clients HV_GUEST=svm_tee_clients all svm

test-qemu: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-basic.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/basic.txt

test-qemu-vtimer: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-vtimer.bin SVM_FORBID=tests/svm/expect/vtimer-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/vtimer.txt

# random accesses to the vGIC's MMIO; the GIC still works afterwards.
test-qemu-vgicfuzz: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-vgicfuzz.bin SVM_FORBID=tests/svm/expect/vgicfuzz-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/vgicfuzz.txt

# alone on its pCPU, the guest's wfi is not trapped.
test-qemu-wfi: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-wfi.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/wfi.txt

test-qemu-traps: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-traps.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/traps.txt

# Guest set/way ops become a clean of the whole VM: two cleans on set/way
# ops (the second and third op are tracked), one on caches on.
test-qemu-setway: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-setway.bin \
	SVM_EXPECT_COUNT="$$(printf '2:vcpu0: set/way: cleaned [1-9][0-9]* KB to PoC\n1:vcpu0: caches on: cleaned [1-9][0-9]* KB to PoC')" \
	sh tests/integration/run_svm_test.sh tests/svm/expect/setway.txt

# TERR traps the ERR* records only where FEAT_RAS exists; cortex-a72
# has none, so this case runs on cortex-a76 (the later -cpu wins). There
# guest exits take the vector table with the branch-history loop.
test-qemu-regtrap: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-regtrap.bin QEMU_EXTRA_ARGS="-cpu cortex-a76" \
	sh tests/integration/run_svm_test.sh tests/svm/expect/regtrap.txt

# FEAT_MOPS needs HCRX_EL2.MSCEn at EL1/EL0; cortex-a72 has neither MOPS
# nor HCRX, -cpu max has both, and FPMR and NMI, which the guest must not see.
test-qemu-mops: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-mops.bin QEMU_EXTRA_ARGS="-cpu max,sve=off,sme=off" \
	sh tests/integration/run_svm_test.sh tests/svm/expect/mops.txt

# a trapped register of a feature the guest does not have UNDEFs at its EL1;
# an access nothing backs takes a synchronous external abort there; its
# AArch32 EL0 code's exits step T32/IT right, and an AArch32 trap UNDEFs
test-qemu-undef: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-undef.bin SVM_FORBID=tests/svm/expect/undef-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/undef.txt

# The IMPDEF registers cortex-a72 has (L2CTLR, CPUACTLR) answer a guest
# unless HCR_EL2.TIDCP traps them; ACTLR_EL1 traps under TACR and works.
# The A72 keeps the vector table without the branch-history loop.
test-qemu-impdef: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-impdef.bin SVM_FORBID=tests/svm/expect/impdef-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/impdef.txt

# The FEAT_FGT trap registers reset UNKNOWN and QEMU resets them to 0:
# pCPU0 starts in a stub that sets them all ones (-cpu max has FEAT_FGT),
# and the traps case must still run with no sysreg trapped by them.
test-qemu-fgt: test-svm-build
	$(CC) -c -o $(TEST_BUILD_DIR)/fgt_dirty.o tests/svm/fgt_dirty.S
	$(OBJCOPY) -O binary $(TEST_BUILD_DIR)/fgt_dirty.o $(TEST_BUILD_DIR)/fgt_dirty.bin
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-traps.bin SVM_FORBID=tests/svm/expect/fgt-forbid.txt \
	QEMU_EXTRA_ARGS="-cpu max,sve=off,sme=off -device loader,file=$(TEST_BUILD_DIR)/fgt_dirty.bin,addr=0x13ff00000,cpu-num=0" \
	sh tests/integration/run_svm_test.sh tests/svm/expect/fgt.txt

test-qemu-mmio-isv0: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-mmio_isv0.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/mmio_isv0.txt

# Guest Stage-1 MMU on, device access VA != IPA: prove the ISV=0 fetch path
# with a real hardware MMU.
test-qemu-mmio-isv0-mmu: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-mmio_isv0_mmu.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/mmio_isv0_mmu.txt

# VM1's SVM RAM is at PA 0xC0200000, a second RAM partition the fetch reads
# through the EL2 window. Run the ISV=0 case as VM1 while VM0 only holds the
# run open.
test-qemu-mmio-isv0-vm1: test-svm-dual-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-mmio_isv0_hold.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-mmio_isv0.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/mmio_isv0_vm1.txt

# the OP-TEE mediator in front of the firmware's smc (optee_med.c).
test-qemu-tee: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-tee.bin SVM_FORBID=tests/svm/expect/tee-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/tee.txt

test-qemu-psci: test-svm-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_BUILD_DIR)/svm/svm-psci.bin SVM_FORBID=tests/svm/expect/psci-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/psci.txt

# the last VM to power off powers the platform off -- VM0 first,
# then VM1, then QEMU exits by itself.
test-qemu-sysoff: test-svm-dual-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-sysoff.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-sysoff_peer.bin \
	SVM_FORBID=tests/svm/expect/sysoff-forbid.txt SVM_EXPECT_EXIT=1 \
	sh tests/integration/run_svm_test.sh tests/svm/expect/sysoff.txt

# VM1 real-time with the PMU passed through (pmu.c); cortex-a76 has
# PMUv3p1, so HPMD is set too.
TEST_PMU_BUILD_DIR := build/test-svm-pmu

test-qemu-pmu:
	$(MAKE) BUILD_DIR=$(TEST_PMU_BUILD_DIR) HV_GUEST=svm_pmu all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_PMU_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_PMU_BUILD_DIR)/svm/svm-basic.bin \
	SVM_BIN2=$(TEST_PMU_BUILD_DIR)/svm/svm-pmu.bin QEMU_EXTRA_ARGS="-cpu cortex-a76" \
	sh tests/integration/run_svm_test.sh tests/svm/expect/pmu.txt

test-qemu-dual: test-svm-dual-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-basic.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-vm1.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/dual.txt

# Like vSPI, the shell scenario writes QEMU serial stdin; it reuses the
# dual-SVM build because the EL2 shell needs NR_VMS=2 but no guest OS.
test-qemu-shell: test-svm-dual-build
	HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-basic.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-vm1.bin \
	SVM_BIN_OFF=$(TEST_DUAL_BUILD_DIR)/svm/svm-sysoff.bin sh tests/integration/run_shell_test.sh

# the hypercall ABI end to end. ONE binary for both VMs -- the guest
# finds its own vmid from HC_VM_QUERY, so the Service branch and the refused
# branch both run from the same image.
test-qemu-hcall: test-svm-dual-build
	HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-hcall.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-hcall.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/hcall.txt

# the Service VM throttles VM1's interrupt injection; VM1 counts
# a storm with and without it. One binary for both VMs, as hcall.
test-qemu-throttle: test-svm-dual-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-throttle.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-throttle.bin SVM_SHOW='vm1 counts' \
	sh tests/integration/run_svm_test.sh tests/svm/expect/throttle.txt

# the Service VM registers pCPU0's trace and log buffers and reads
# them back; VM1 is refused. One binary for both VMs, as hcall.
test-qemu-sbuf: test-svm-dual-build
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-sbuf.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-sbuf.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/sbuf.txt

# ADR-0037: the Service VM resets and restarts a running guest; the
# guest's own SYSTEM_RESET reaches it as a lifeline event. The xvm2 variant
# shares pCPUs, so the paused guest is saved off a core another VM uses.
test-qemu-lifecycle: test-svm-dual-build
	HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-lifecycle.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-lifecycle.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/lifecycle.txt

test-qemu-lifecycle-xvm2:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-lifecycle.bin \
	SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-lifecycle.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/lifecycle.txt

# the Service VM sees every VM's io_req page; a guest is refused.
test-qemu-ioreq: test-svm-dual-build
	HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-ioreq.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-ioreq.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/ioreq.txt

# VM1's unregistered MMIO is forwarded to VM0, which completes it.
test-qemu-mmio-fwd: test-svm-dual-build
	HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-mmio_fwd.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-mmio_fwd.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/mmio_fwd.txt

# external QMP progress oracle. The target's counter must freeze
# while the Service keeps advancing -- a whole-machine stop is not a pass.
test-qemu-pause-confirm: test-svm-dual-build
	python3 -B tests/integration/run_pause_confirm.py --self-test
	HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-pause_confirm.bin \
	SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-pause_confirm.bin \
	PAUSE_CONFIRM_LOG_DIR=build/pause-confirm-logs/dual \
	python3 -B tests/integration/run_pause_confirm.py

# Same oracle on the 2x2-on-2 profile: both VMs share pCPU0/1, so the target
# freezing while the Service advances also covers the shared safe point.
PAUSE_CONFIRM_XVM2_BUILD_DIR := build/test-pause-xvm2
test-qemu-pause-confirm-xvm2:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_confirm.bin \
	SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_confirm.bin \
	PAUSE_CONFIRM_LOG_DIR=build/pause-confirm-logs/xvm2 \
	python3 -B tests/integration/run_pause_confirm.py

# Same hcall scenario on the shared-core profile: pause/resume, reject and
# repeat paths with both VMs time-sharing pCPU0/1.
test-qemu-hcall-xvm2:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-hcall.bin \
	SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-hcall.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/hcall.txt

# Pause scenario 3: two Service vCPUs (CPU_ON) plus pause/resume/reject
# on the shared-core profile. The deterministic CPU_ON/pause interleavings
# stay in the host test; this is the functional QEMU smoke test.
test-qemu-pause-smp:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	@set -e; for r in 1 2 3; do \
	    echo "pause_smp round $$r/3"; \
	    LINUX_IMAGE= HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	    SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_smp.bin \
	    SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_smp.bin \
	    sh tests/integration/run_svm_test.sh tests/svm/expect/pause_smp.txt; \
	done

# Pause scenario 2: timer/block/wake target on the shared-core profile.
# A virtual-timer wake must not bypass the pause entry gate.
test-qemu-pause-timer:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_timer.bin \
	SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_timer.bin \
	PAUSE_CONFIRM_LOG_DIR=build/pause-confirm-logs/timer \
	python3 -B tests/integration/run_pause_confirm.py

# Pause scenario 2: two target vCPUs (the target CPU_ONs its secondary);
# BOTH counters must freeze during HOLD on the shared-core profile.
test-qemu-pause-dual:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	PAUSE_CONFIRM_COUNTERS=2 \
	PAUSE_CONFIRM_LOG_DIR=build/pause-confirm-logs/dual-vcpu \
	HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_dual.bin \
	SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_dual.bin \
	python3 -B tests/integration/run_pause_confirm.py

# Pause controlled red: a rejected PAUSE must make the oracle fail.
test-qemu-pause-fault:
	$(MAKE) BUILD_DIR=$(PAUSE_CONFIRM_XVM2_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	@set -e; \
	if HYPERVISOR_ELF=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/hypervisor.elf \
	    SVM_BIN=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_fault.bin \
	    SVM_BIN2=$(PAUSE_CONFIRM_XVM2_BUILD_DIR)/svm/svm-pause_fault.bin \
	    PAUSE_CONFIRM_ROUNDS=1 \
	    PAUSE_CONFIRM_LOG_DIR=build/pause-confirm-logs/fault \
	    python3 -B tests/integration/run_pause_confirm.py; then \
	    echo "FAIL: oracle passed a rejected PAUSE"; exit 1; \
	else \
	    echo "PASS: rejected PAUSE failed the oracle"; \
	fi

# a guest's own Stage-2 fault parks that vCPU, not the pCPU.
# It runs on the 2x2-on-2 profile because VM1's vCPU0 must share pCPU0 with the
# faulting VM0 vCPU0 -- that is the only way the log proves the pCPU survived.
# VM1 runs the "survivor" case: it prints only at +300 ms, after the fault.
S2FAULT_BUILD_DIR := build/test-s2fault
test-qemu-s2fault:
	$(MAKE) BUILD_DIR=$(S2FAULT_BUILD_DIR) HV_GUEST=svm_xvm2 all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(S2FAULT_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(S2FAULT_BUILD_DIR)/svm/svm-s2fault.bin \
	SVM_BIN2=$(S2FAULT_BUILD_DIR)/svm/svm-survivor.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/s2fault.txt

# a guest SError parks its vCPU, not the pCPU. Same shared-pCPU0
# layout as s2fault; the svm_serror profile adds the EL2 SError hook.
SERROR_BUILD_DIR := build/test-serror
test-qemu-serror:
	$(MAKE) BUILD_DIR=$(SERROR_BUILD_DIR) HV_GUEST=svm_serror all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(SERROR_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(SERROR_BUILD_DIR)/svm/svm-serror.bin \
	SVM_BIN2=$(SERROR_BUILD_DIR)/svm/svm-survivor.bin \
	SVM_FORBID=tests/svm/expect/serror-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/serror.txt

# the release build (no CONFIG_DEBUG_UART). VM0 drives the physical
# PL011 and takes its passed-through SPI; not one hypervisor line may appear.
RELEASE_BUILD_DIR := build/test-release
test-qemu-release:
	$(MAKE) BUILD_DIR=$(RELEASE_BUILD_DIR) HV_GUEST=svm \
	    CONFIG=hypervisor/arch/arm64/configs/qemu_virt_release_defconfig all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(RELEASE_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(RELEASE_BUILD_DIR)/svm/svm-release.bin \
	SVM_FORBID=tests/svm/expect/release-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/release.txt

# VM1 drives an edu device behind the SMMUv3: a DMA inside its
# domain arrives, one aimed at its own backing PA is blocked and reported;
# VM0's edu, whose StreamID nobody was given, is aborted. A second boot
# offers an SMMU without stage 2: refused, VM1 (its device) never starts.
# highmem-ecam=off: the ECAM below 4 GB, inside VM1's device windows.
# The SMMU's stages depend on the QEMU: virt in 9.2 forces nested (stage 2
# included), 8.2 (Ubuntu 24.04, the CI) defaults to stage 1 but takes the
# arm-smmuv3.stage global. For the stage-1-only boot, 9.2 needs virt-9.1 and
# 8.2 has no such machine: its default virt already is stage 1.
# The vITS 3000-random-step fuzz in smmu.txt and smmu-bridge.txt needs more than
# the default 10s timeout on hosted CI runners.
SMMU_S1_MACHINE := $(shell qemu-system-aarch64 -M help 2>/dev/null | grep -q '^virt-9\.1 ' && echo '-machine virt-9.1')
# dma_mask: edu cuts DMA addresses to 28 bits by default.
SMMU_BUILD_DIR := build/test-smmu
SMMU_QEMU_ARGS := -machine iommu=smmuv3,highmem-ecam=off \
    -device edu,addr=2,dma_mask=0xffffffff -device edu,addr=3,dma_mask=0xffffffff
SMMU_BRIDGE_QEMU_ARGS := -machine iommu=smmuv3,highmem-ecam=off \
    -device pcie-root-port,id=rp0,addr=2,chassis=1 -device edu,bus=rp0,dma_mask=0xffffffff \
    -device edu,addr=3,dma_mask=0xffffffff
test-qemu-smmu:
	$(MAKE) BUILD_DIR=$(SMMU_BUILD_DIR) HV_GUEST=svm_smmu all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(SMMU_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(SMMU_BUILD_DIR)/svm/svm-smmu_unassigned.bin \
	SVM_BIN2=$(SMMU_BUILD_DIR)/svm/svm-smmu.bin \
	QEMU_EXTRA_ARGS="-global arm-smmuv3.stage=2 $(SMMU_QEMU_ARGS)" SVM_FORBID=tests/svm/expect/smmu-forbid.txt \
	SVM_TEST_TIMEOUT=30 \
	sh tests/integration/run_svm_test.sh tests/svm/expect/smmu.txt
	@echo "an SMMUv3 with stage 1 only: refused, VM1 is not started"
	LINUX_IMAGE= HYPERVISOR_ELF=$(SMMU_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(SMMU_BUILD_DIR)/svm/svm-smmu_unassigned.bin \
	SVM_BIN2=$(SMMU_BUILD_DIR)/svm/svm-smmu.bin \
	QEMU_EXTRA_ARGS="$(SMMU_S1_MACHINE) $(SMMU_QEMU_ARGS)" \
	SVM_FORBID=tests/svm/expect/smmu-refused-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/smmu-refused.txt
	@echo "VM1's edu behind a PCIe root port, numbered and windowed by the hypervisor"
	$(MAKE) BUILD_DIR=$(SMMU_BUILD_DIR)-bridge HV_GUEST=svm_smmu SMMU_BRIDGE=1 all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(SMMU_BUILD_DIR)-bridge/hypervisor.elf \
	SVM_BIN=$(SMMU_BUILD_DIR)-bridge/svm/svm-smmu_unassigned.bin \
	SVM_BIN2=$(SMMU_BUILD_DIR)-bridge/svm/svm-smmu.bin \
	QEMU_EXTRA_ARGS="-global arm-smmuv3.stage=2 $(SMMU_BRIDGE_QEMU_ARGS)" SVM_FORBID=tests/svm/expect/smmu-forbid.txt \
	SVM_TEST_TIMEOUT=30 \
	sh tests/integration/run_svm_test.sh tests/svm/expect/smmu-bridge.txt

# A function back from a VM is reset before its next owner turns bus
# mastering on (ptreset.c): igb, which has FLR, given to VM1 at run time, and
# VM1's own e1000, its link partner on a QEMU hub with no other port (no frame
# leaves QEMU).
PTRESET_QEMU_ARGS := $(SMMU_QEMU_ARGS) -netdev hubport,id=p0,hubid=0 -netdev hubport,id=p1,hubid=0 \
    -device igb,addr=4,netdev=p0 -device e1000,addr=5,netdev=p1
test-qemu-ptreset:
	$(MAKE) BUILD_DIR=$(SMMU_BUILD_DIR)-ptreset HV_GUEST=svm_smmu SMMU_PTRESET=1 all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(SMMU_BUILD_DIR)-ptreset/hypervisor.elf \
	SVM_BIN=$(SMMU_BUILD_DIR)-ptreset/svm/svm-ptreset.bin SVM_BIN2=$(SMMU_BUILD_DIR)-ptreset/svm/svm-ptreset.bin \
	QEMU_EXTRA_ARGS="-global arm-smmuv3.stage=2 $(PTRESET_QEMU_ARGS)" SVM_TEST_TIMEOUT=15 \
	sh tests/integration/run_svm_test.sh tests/svm/expect/ptreset.txt

# MSIs without end from VM1's edu leave VM0, on the same pCPU, its time, and
# none is lost (msi_storm.c: three sets of 1.9 s at the most, then single
# MSIs). SVM_SHOW: what VM0 ran in each window, for the log.
.PHONY: test-qemu-msi-storm
test-qemu-msi-storm:
	$(MAKE) BUILD_DIR=$(SMMU_BUILD_DIR)-storm HV_GUEST=svm_smmu SMMU_MSI_STORM=1 all $(SMMU_BUILD_DIR)-storm/svm/svm-msi_storm.bin
	LINUX_IMAGE= HYPERVISOR_ELF=$(SMMU_BUILD_DIR)-storm/hypervisor.elf \
	SVM_BIN=$(SMMU_BUILD_DIR)-storm/svm/svm-msi_storm.bin SVM_BIN2=$(SMMU_BUILD_DIR)-storm/svm/svm-msi_storm.bin \
	QEMU_EXTRA_ARGS="-global arm-smmuv3.stage=2 $(SMMU_QEMU_ARGS)" SVM_FORBID=tests/svm/expect/msi_storm-forbid.txt \
	SVM_SHOW='MSTORM[01]: (ran|fewest)' SVM_TEST_TIMEOUT=13 \
	sh tests/integration/run_svm_test.sh tests/svm/expect/msi_storm.txt

# A VM's passed-through function and vITS under pseudo-random use: VM1
# drives edu's configuration space, BAR0, MSI and the vITS, checking each
# result against the PCI and GIC rules, with a driver's rebuild and a real
# MSI every 256 steps; VM0 checks its own edu and RAM (pfuzz.c). A longer
# run: make test-qemu-pfuzz PFUZZ_SEED=7 PFUZZ_STEPS=40000 PFUZZ_SECS=200
# SVM_TEST_TIMEOUT=240.
.PHONY: pfuzz test-qemu-pfuzz
PFUZZ_SEED  ?= 1
PFUZZ_STEPS ?= 2000
PFUZZ_SECS  ?= 20
PFUZZ_BINS  := $(BUILD_DIR)/pfuzz/pfuzz-vm0.bin $(BUILD_DIR)/pfuzz/pfuzz-vm1.bin
PFUZZ_ARGS  := -DPFUZZ_SEED=$(PFUZZ_SEED)UL -DPFUZZ_STEPS=$(PFUZZ_STEPS)UL -DPFUZZ_SECS=$(PFUZZ_SECS)UL
.SECONDARY: $(PFUZZ_BINS:.bin=.elf)
pfuzz: $(PFUZZ_BINS)

# a new seed or length rebuilds the guests
ifneq ($(filter pfuzz,$(MAKECMDGOALS)),)
PFUZZ_STAMP := $(BUILD_DIR)/pfuzz/.args
ifneq ($(PFUZZ_ARGS),$(file < $(PFUZZ_STAMP)))
$(shell mkdir -p $(BUILD_DIR)/pfuzz)
$(file > $(PFUZZ_STAMP),$(PFUZZ_ARGS))
endif
$(PFUZZ_BINS:.bin=.elf): $(PFUZZ_STAMP)
endif

$(BUILD_DIR)/pfuzz/pfuzz-vm%.elf: tests/svm/cases/pfuzz.c $(SVM_COMMON) tests/svm/svm_lib.h tests/svm/svm.lds hypervisor/include/hypercall.h
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -mstrict-align -DXVM_ID=$* $(PFUZZ_ARGS) \
	      -Wl,--no-warn-rwx-segments -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

$(BUILD_DIR)/pfuzz/pfuzz-vm%.bin: $(BUILD_DIR)/pfuzz/pfuzz-vm%.elf
	$(OBJCOPY) -O binary $< $@

PFUZZ_BUILD_DIR := build/test-pfuzz
test-qemu-pfuzz:
	$(MAKE) BUILD_DIR=$(PFUZZ_BUILD_DIR) HV_GUEST=svm_smmu all pfuzz
	LINUX_IMAGE= HYPERVISOR_ELF=$(PFUZZ_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(PFUZZ_BUILD_DIR)/pfuzz/pfuzz-vm0.bin \
	SVM_BIN2=$(PFUZZ_BUILD_DIR)/pfuzz/pfuzz-vm1.bin \
	QEMU_EXTRA_ARGS="-global arm-smmuv3.stage=2 $(SMMU_QEMU_ARGS)" \
	SVM_FORBID=tests/svm/expect/pfuzz-forbid.txt SVM_TEST_TIMEOUT=$${SVM_TEST_TIMEOUT:-30} \
	sh tests/integration/run_svm_test.sh tests/svm/expect/pfuzz.txt

# Firmware-reserved memory: the svm_carveout profile declares VM1's
# RAM firmware's. VM1's Stage-2 build is refused and VM1 left OFF -- its
# program never prints -- while VM0 runs to the end.
CARVEOUT_BUILD_DIR := build/test-carveout
test-qemu-carveout:
	$(MAKE) BUILD_DIR=$(CARVEOUT_BUILD_DIR) HV_GUEST=svm_carveout all svm
	LINUX_IMAGE= HYPERVISOR_ELF=$(CARVEOUT_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(CARVEOUT_BUILD_DIR)/svm/svm-basic.bin \
	SVM_BIN2=$(CARVEOUT_BUILD_DIR)/svm/svm-vm1.bin \
	SVM_FORBID=tests/svm/expect/carveout-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/carveout.txt

# EL2's W^X and its unmapped guest RAM. Each boot runs the AT
# checks, then one access that must kill EL2: independent boots, as s2bounds.
# Pinned ESRs: 0x9600004f data write permission fault (L3), 0x8600000f
# instruction permission fault (L3), 0x96000006 data translation fault (L2),
# 0x96000047 data write translation fault (L3: a stack's guard page).
WX_BUILD_DIR := build/test-wx
WX_BINS := $(addprefix $(WX_BUILD_DIR)/svm/svm-wx-,1.bin 2.bin 3.bin 4.bin 5.bin)

$(BUILD_DIR)/svm/svm-wx-%.elf: tests/svm/cases/wx.c $(SVM_COMMON) tests/svm/svm_lib.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -DWX_PROBE=$* -Wl,--no-warn-rwx-segments \
	    -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

test-qemu-wx:
	$(MAKE) BUILD_DIR=$(WX_BUILD_DIR) HV_GUEST=svm_wx all $(WX_BINS)
	@set -e; for probe in 1 2 3 4 5; do \
	    echo "EL2 W^X probe $$probe (independent QEMU boot)"; \
	    LINUX_IMAGE= HYPERVISOR_ELF=$(WX_BUILD_DIR)/hypervisor.elf \
	    SVM_BIN=$(WX_BUILD_DIR)/svm/svm-wx-$$probe.bin \
	    SVM_FORBID=tests/svm/expect/wx-forbid.txt \
	    sh tests/integration/run_svm_test.sh tests/svm/expect/wx-$$probe.txt; \
	done

# FEAT_S2FWB: the same guest on -cpu max (FWB: the Stage-2 forces
# write-back, so the guest's Device and NC aliases of its RAM read 0xff)
# and on the default cortex-a72 (no FWB: they keep stage 1's type).
FWB_BUILD_DIR := build/test-fwb
test-qemu-fwb:
	$(MAKE) BUILD_DIR=$(FWB_BUILD_DIR) HV_GUEST=svm_fwb all $(FWB_BUILD_DIR)/svm/svm-fwb.bin
	QEMU_EXTRA_ARGS="-cpu max,sve=off,sme=off" LINUX_IMAGE= HYPERVISOR_ELF=$(FWB_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(FWB_BUILD_DIR)/svm/svm-fwb.bin \
	sh tests/integration/run_svm_test.sh tests/svm/expect/fwb.txt
	LINUX_IMAGE= HYPERVISOR_ELF=$(FWB_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(FWB_BUILD_DIR)/svm/svm-fwb.bin \
	SVM_FORBID=tests/svm/expect/fwb-off-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/fwb-off.txt

# independent boots, not several fatal accesses in one guest. Probe 3
# reads its own device window, then the peer VM's.
S2BOUNDS_BUILD_DIR := build/test-s2bounds
S2BOUNDS_BINS := $(addprefix $(S2BOUNDS_BUILD_DIR)/svm/svm-s2bounds-,0.bin 1.bin 2.bin 3.bin)

$(BUILD_DIR)/svm/svm-s2bounds-%.elf: tests/svm/cases/s2bounds.c $(SVM_COMMON) tests/svm/svm_lib.h hypervisor/include/hypercall.h tests/svm/svm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -DS2_BOUNDS_PROBE=$* -Wl,--no-warn-rwx-segments \
	    -T tests/svm/svm.lds -o $@ $< $(SVM_COMMON)

test-qemu-s2bounds:
	$(MAKE) BUILD_DIR=$(S2BOUNDS_BUILD_DIR) HV_GUEST=svm_xvm2 all svm $(S2BOUNDS_BINS)
	@set -e; for probe in 0 1 2 3; do \
	    echo "Stage-2 bounds probe $$probe (independent QEMU boot)"; \
	    LINUX_IMAGE= HYPERVISOR_ELF=$(S2BOUNDS_BUILD_DIR)/hypervisor.elf \
	    SVM_BIN=$(S2BOUNDS_BUILD_DIR)/svm/svm-s2bounds-$$probe.bin \
	    SVM_BIN2=$(S2BOUNDS_BUILD_DIR)/svm/svm-survivor.bin \
	    SVM_FORBID=tests/svm/expect/s2bounds-forbid.txt \
	    sh tests/integration/run_svm_test.sh tests/svm/expect/s2bounds-$$probe.txt; \
	done

# VM1 reads and writes QEMU virt's PL061, a device window of its
# own (board.h); VM0's read of the same page is a Stage-2 fault that parks
# VM0 (s2bounds probe 4), and VM1 still finishes on the shared pCPU0.
test-qemu-mmio-pt:
	$(MAKE) BUILD_DIR=$(S2BOUNDS_BUILD_DIR) HV_GUEST=svm_xvm2 all svm \
	    $(S2BOUNDS_BUILD_DIR)/svm/svm-s2bounds-4.bin
	LINUX_IMAGE= HYPERVISOR_ELF=$(S2BOUNDS_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(S2BOUNDS_BUILD_DIR)/svm/svm-s2bounds-4.bin \
	SVM_BIN2=$(S2BOUNDS_BUILD_DIR)/svm/svm-mmio_pt.bin \
	SVM_FORBID=tests/svm/expect/s2bounds-forbid.txt \
	sh tests/integration/run_svm_test.sh tests/svm/expect/mmio_pt.txt

# Code outside hypervisor/arch/ may reach the architecture only via *_arch_*
# hooks and <arch/xxx.h> (ADR-0015); zero tolerance, no allowlist.
check-arch-boundary:
	CC="$(CC)" CPPFLAGS="$(filter -D% -I%,$(CFLAGS))" sh scripts/check-arch-boundary.sh

# Second-arch check (ADR-0015): the generic code must compile for x86_64 and
# link against arch/x86's hooks (all of them implemented). No weak
# defaults, so a missing hook fails the link. `make test`
# only builds it (the default Linux profile); `make test-x86` below boots
# the svm_xvm2 profile.
# `make test-x86-linux X86=vmx` (and test-x86-dm) builds the Linux profile on the VMX
# backend, in its own directory (the objects differ).
X86_BUILD_DIR := build/test-x86$(if $(filter vmx,$(X86)),-vmx-linux)
# Not the exported CROSS_COMPILE: that one is for the main ARCH.
X86_CROSS_COMPILE ?= $(CROSS_COMPILE_x86)

test-x86-stub:
	$(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig \
	        BUILD_DIR=$(X86_BUILD_DIR) all

# x86 on QEMU (ADR-0032 decision 7): not part of `make test` until the
# AMD-Core exit. QEMU's Multiboot loader takes only elf32, hence the objcopy.
# Two QEMU runs of the svm_xvm2 profile (two VMs' vCPU0 on pCPU0, both
# guests at GPA 16 MB -- VM0 at HPA 16 MB, VM1 at 0x40200000, board.h):
# "basic" runs in both VMs and checks the platform (boot.txt) and
# the SVM guests (svm.txt); "lifecycle" runs as the Service VM,
# which destroys and rebuilds VM1 ("basic"), against lifecycle.txt;
# "npt0" runs as the Service VM editing the NPT of VM1 ("npt1")
# against npt.txt. The svm_x86_pt profile boots twice: on q35 with an
# edu device that VM1 ("pt1") gets and VM0 ("pt0") must
# not see (pt.txt), and on pc without it (pt-absent.txt). A last run boots
# "sysoff" in both VMs on q35: the second power-off turns the platform off
# through ACPI S5 and QEMU must exit by itself (sysoff.txt). The
# default (Linux) profile is link-only in test-x86-stub and boots Linux in
# make test-x86-linux.
.PHONY: test-x86
# `make test-x86 X86=vmx` builds the same profile on the VMX backend
# into its own directory and boots it under KVM (nested VMX), see below.
X86_SVM_BUILD_DIR := build/test-x86-$(if $(filter vmx,$(X86)),vmx,svm)
X86_PT_BUILD_DIR := build/test-x86-pt
# the svm_x86_wx profile on the same backend, its own objects.
X86_WX_BUILD_DIR := $(X86_SVM_BUILD_DIR)-wx
X86_WX_BUILD := $(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_x86_wx \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig BUILD_DIR=$(X86_WX_BUILD_DIR) all && \
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_WX_BUILD_DIR)/hypervisor.elf $(X86_WX_BUILD_DIR)/hypervisor32.elf
# q35's own functions (host bridge, 1f.0/2/3 multi-function), AMD-Vi, edu
# at 0:4.0 for VM1, a second edu behind a root port and a third at
# 0:6.0 that pt0 assigns to VM1 at run time: 9 functions scanned, the root
# port included.
# pt=off: QEMU 9.2's amd-iommu defaults to pt=on, which leaves every
# device's DMA untranslated whatever the device table says. intremap=on:
# without it QEMU drops every MSI of a device whose DTE has IV = 1
# instead of remapping it through the device's table.
# dma_mask: edu cuts DMA addresses to 28 bits by default; VM1's pt1 aims a
# DMA at its own backing address above 1 GB.
X86_PT_DEVICES := -device amd-iommu,pt=off,intremap=on -device edu,addr=4,dma_mask=0xffffffff \
    -device pcie-root-port,id=rp0,addr=5 -device edu,bus=rp0 \
    -device edu,addr=6,dma_mask=0xffffffff
# svm_kick: INITs to a vCPU switched out do not take another VM's time. Both
# VMs at GPA 0 (board.h), and both power off when they are done: 5 s of QEMU
# as a rule, X86_TEST_SECS is for three sets on a busy host.
X86_KICK_BUILD_DIR := $(X86_SVM_BUILD_DIR)-kick
X86_KICK_BUILD := $(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_kick \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig BUILD_DIR=$(X86_KICK_BUILD_DIR) all && \
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_KICK_BUILD_DIR)/hypervisor.elf $(X86_KICK_BUILD_DIR)/hypervisor32.elf
X86_KICK_RUN = X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/kick.bin@0x61000000 $(X86_SVM_BUILD_DIR)/guest/kick.bin@0x41200000" \
	X86_TEST_MACHINE=q35 X86_TEST_EXPECT_EXIT=1 X86_TEST_SECS=25 $(if $(filter vmx,$(X86)),$(X86_VMX_RUN)) \
	sh tests/integration/run_x86_test.sh $(X86_KICK_BUILD_DIR)/hypervisor32.elf tests/x86/expect/kick.txt
# svm_x86_storm: a device that interrupts without end does not take another
# VM's time, on the q35 machine of the passthrough profile. Some 5 s of QEMU
# as a rule, X86_TEST_SECS is for five sets on a busy host.
X86_STORM_BUILD_DIR := $(X86_SVM_BUILD_DIR)-storm
X86_STORM_BUILD := $(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_x86_storm \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig BUILD_DIR=$(X86_STORM_BUILD_DIR) all && \
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_STORM_BUILD_DIR)/hypervisor.elf $(X86_STORM_BUILD_DIR)/hypervisor32.elf
comma := ,
X86_STORM_Q35 = $(if $(filter vmx,$(X86)),X86_TEST_MACHINE=q35$(comma)kernel-irqchip=split \
	X86_TEST_DEVICES="$(X86_VTD_DEVICES)" $(X86_VMX_RUN),X86_TEST_MACHINE=q35 X86_TEST_DEVICES="$(X86_PT_DEVICES)")
X86_STORM_RUN = X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/storm.bin@0x61000000 $(X86_SVM_BUILD_DIR)/guest/storm.bin@0x41200000" \
	X86_TEST_EXPECT_EXIT=1 X86_TEST_SECS=30 $(X86_STORM_Q35) \
	sh tests/integration/run_x86_test.sh $(X86_STORM_BUILD_DIR)/hypervisor32.elf tests/x86/expect/storm.txt
X86_GUESTS := $(addprefix $(X86_SVM_BUILD_DIR)/guest/,storm.bin kick.bin basic.bin lifecycle.bin npt0.bin npt1.bin uart0.bin uart1.bin mmio.bin mmio1.bin irq.bin irq1.bin pt0.bin pt1.bin sysoff.bin)
.SECONDARY: $(X86_GUESTS:.bin=.elf)

.PHONY: test-x86-storm
test-x86-storm: $(X86_SVM_BUILD_DIR)/guest/storm.bin
	$(X86_STORM_BUILD)
	$(X86_STORM_RUN)

$(X86_SVM_BUILD_DIR)/guest/%.elf: tests/x86/guest/boot.S tests/x86/guest/%.S tests/x86/guest/guest.lds
	@mkdir -p $(dir $@)
	$(X86_CROSS_COMPILE)gcc -nostdlib -static -no-pie -Wl,--build-id=none \
	    $(if $(filter vmx,$(X86)),-Dvmmcall=vmcall -DVTD) \
	    -T tests/x86/guest/guest.lds -o $@ tests/x86/guest/boot.S tests/x86/guest/$*.S

$(addprefix $(X86_SVM_BUILD_DIR)/guest/,kick.elf storm.elf): $(X86_SVM_BUILD_DIR)/guest/%.elf: \
    tests/x86/guest/boot.S tests/x86/guest/kick_ap.S tests/x86/guest/%.c \
    tests/x86/guest/smp.h tests/x86/guest/guest.lds
	@mkdir -p $(dir $@)
	$(X86_CROSS_COMPILE)gcc -O2 -Wall -Wextra -Werror -ffreestanding -fno-pic -mno-red-zone -mgeneral-regs-only \
	    -fno-stack-protector -fno-asynchronous-unwind-tables -fcf-protection=none -nostdlib -static -no-pie \
	    -Wl,--build-id=none $(if $(filter vmx,$(X86)),-Dvmmcall=vmcall) -T tests/x86/guest/guest.lds \
	    -o $@ tests/x86/guest/boot.S tests/x86/guest/kick_ap.S tests/x86/guest/$*.c

$(X86_SVM_BUILD_DIR)/guest/%.bin: $(X86_SVM_BUILD_DIR)/guest/%.elf
	$(X86_CROSS_COMPILE)objcopy -O binary $< $@

ifeq ($(X86),vmx)
# Intel VMX under KVM (nested VMX on an Intel host; run it as
# `sg kvm -c ...` if the login lacks the kvm group). The hypercall is VMCALL
# (the guests are built with -Dvmmcall=vmcall). Six scenarios: basic
# (hypercalls, exits, isolation, preemption), uart (port I/O), mmio
# (decode); then npt (the Service VM edits VM1's EPT),
# irq (injection, the window, TPR shadow; the LAPIC timer,
# self-IPIs, the vIOAPIC) and lifecycle (teardown, VPIDs).
# The svm_x86_pt profile runs on VT-d: vmx-pt (q35, the edu
# devices of X86_PT_DEVICES behind intel-iommu) and vmx-pt-absent (pc).
# aw-bits=48: vtd.c builds 4-level tables only (QEMU's default is 39 bits,
# 3 levels). intremap=on: vtd.c refuses a unit without interrupt remapping,
# and QEMU then needs kernel-irqchip=split under KVM
# (its I/O APIC in user space, behind the IOMMU). No caching-mode: no VFIO.
X86_VMX_RUN := X86_TEST_ACCEL=kvm X86_TEST_CPU=host,-hypervisor
X86_VTD_BUILD_DIR := build/test-x86-vmx-pt
X86_VTD_DEVICES := -device intel-iommu,aw-bits=48,intremap=on \
    -device edu,addr=4,dma_mask=0xffffffff -device pcie-root-port,id=rp0,addr=5 \
    -device edu,bus=rp0 -device edu,addr=6,dma_mask=0xffffffff
test-x86: $(X86_GUESTS)
	$(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_x86 \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig \
	        BUILD_DIR=$(X86_SVM_BUILD_DIR) all
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_SVM_BUILD_DIR)/hypervisor.elf $(X86_SVM_BUILD_DIR)/hypervisor32.elf
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/boot.txt tests/x86/expect/vmx.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/uart0.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/uart1.bin@0x40200000" \
	X86_TEST_INPUT=x $(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-uart.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/mmio.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/mmio1.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-mmio.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/npt0.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/npt1.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-npt.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/irq.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/irq1.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-irq.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/lifecycle.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-lifecycle.txt
	$(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_x86_pt \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig \
	        BUILD_DIR=$(X86_VTD_BUILD_DIR) all
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_VTD_BUILD_DIR)/hypervisor.elf $(X86_VTD_BUILD_DIR)/hypervisor32.elf
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/pt0.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/pt1.bin@0x40200000" \
	X86_TEST_MACHINE=q35,kernel-irqchip=split X86_TEST_DEVICES="$(X86_VTD_DEVICES)" X86_TEST_SECS=20 \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_VTD_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-pt.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_VTD_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/vmx-pt-absent.txt
	$(X86_WX_BUILD)
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_WX_BUILD_DIR)/hypervisor32.elf tests/x86/expect/wx.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/sysoff.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/sysoff.bin@0x40200000" \
	X86_TEST_MACHINE=q35 X86_TEST_EXPECT_EXIT=1 \
	$(X86_VMX_RUN) sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf tests/x86/expect/sysoff.txt
	$(X86_KICK_BUILD)
	$(X86_KICK_RUN)
	$(X86_STORM_BUILD)
	$(X86_STORM_RUN)
else
test-x86: $(X86_GUESTS)
	$(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_x86 \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig \
	        BUILD_DIR=$(X86_SVM_BUILD_DIR) all
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_SVM_BUILD_DIR)/hypervisor.elf $(X86_SVM_BUILD_DIR)/hypervisor32.elf
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/boot.txt tests/x86/expect/svm.txt
	# No PIT (port 0x61 floats) and no CPUID 15h (qemu64): calibration
	# says so and halts, instead of hanging or timing with a bogus rate.
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	X86_TEST_MACHINE=pc,pit=off X86_TEST_SECS=5 \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf tests/x86/expect/nopit.txt
	# -m 512M: RAM ends below VM1's at 0x40200000. The memory map check
	# names that range and halts before the hypervisor writes any fixed
	# address (no guest images: QEMU could not load them there).
	X86_TEST_MEM=512M X86_TEST_SECS=5 \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf tests/x86/expect/mmap-small.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/lifecycle.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/lifecycle.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/npt0.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/npt1.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/npt.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/uart0.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/uart1.bin@0x40200000" \
	X86_TEST_INPUT=x sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/uart.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/mmio.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/mmio1.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/mmio.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/irq.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/irq1.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/irq.txt
	$(MAKE) ARCH=x86 CROSS_COMPILE=$(X86_CROSS_COMPILE) HV_GUEST=svm_x86_pt \
	        CONFIG=hypervisor/arch/x86/configs/qemu_pc_defconfig \
	        BUILD_DIR=$(X86_PT_BUILD_DIR) all
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_PT_BUILD_DIR)/hypervisor.elf $(X86_PT_BUILD_DIR)/hypervisor32.elf
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/pt0.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/pt1.bin@0x40200000" \
	X86_TEST_MACHINE=q35 X86_TEST_DEVICES="$(X86_PT_DEVICES)" X86_TEST_SECS=20 \
	sh tests/integration/run_x86_test.sh $(X86_PT_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/pt.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_PT_BUILD_DIR)/hypervisor32.elf \
	    tests/x86/expect/pt-absent.txt
	$(X86_WX_BUILD)
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/basic.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/basic.bin@0x40200000" \
	sh tests/integration/run_x86_test.sh $(X86_WX_BUILD_DIR)/hypervisor32.elf tests/x86/expect/wx.txt
	X86_GUEST_LOADERS="$(X86_SVM_BUILD_DIR)/guest/sysoff.bin@0x1000000 $(X86_SVM_BUILD_DIR)/guest/sysoff.bin@0x40200000" \
	X86_TEST_MACHINE=q35 X86_TEST_EXPECT_EXIT=1 \
	sh tests/integration/run_x86_test.sh $(X86_SVM_BUILD_DIR)/hypervisor32.elf tests/x86/expect/sysoff.txt
	$(X86_KICK_BUILD)
	$(X86_KICK_RUN)
	$(X86_STORM_BUILD)
	$(X86_STORM_RUN)
endif

S2PERM_BUILD_DIR := build/test-s2perm
S2PERM_BINS := $(addprefix $(S2PERM_BUILD_DIR)/svm/svm-s2perm-,0.bin 1.bin)

$(BUILD_DIR)/svm/svm-s2perm-%.elf: tests/svm/cases/s2perm.c $(SVM_COMMON) tests/svm/svm_lib.h hypervisor/include/hypercall.h tests/svm/s2perm.lds
	@mkdir -p $(dir $@)
	$(CC) $(SVM_CFLAGS) -mgeneral-regs-only -DS2PERM_PROBE=$* -Wl,--no-warn-rwx-segments \
	    -T tests/svm/s2perm.lds -o $@ $< $(SVM_COMMON)

.PHONY: test-qemu-s2perm
test-qemu-s2perm:
	$(MAKE) BUILD_DIR=$(S2PERM_BUILD_DIR) HV_GUEST=svm_s2perm all $(S2PERM_BINS) $(S2PERM_BUILD_DIR)/svm/svm-s2perm_survivor.bin
	@set -e; for probe in 0 1; do \
	    HYPERVISOR_ELF=$(S2PERM_BUILD_DIR)/hypervisor.elf \
	    SVM_BIN=$(S2PERM_BUILD_DIR)/svm/svm-s2perm-$$probe.bin \
	    SVM_BIN2=$(S2PERM_BUILD_DIR)/svm/svm-s2perm_survivor.bin \
	    sh tests/integration/run_s2perm_test.sh $$probe $(S2PERM_BUILD_DIR)/s2perm-$$probe.log; \
	done

# out-of-tree guest module + userspace smoke test. Needs a prepared
# kernel tree (HSM_KERNEL_DIR), so it is not part of `make` or `make test`.
HSM_KERNEL_DIR ?=
HSM_BUILD_DIR  := build/hsm

hsm:
	@test -n "$(HSM_KERNEL_DIR)" || { \
	    echo "HSM_KERNEL_DIR=<prepared linux tree> is required"; exit 1; }
	@test -f "$(HSM_KERNEL_DIR)/include/config/auto.conf" || { \
	    echo "$(HSM_KERNEL_DIR): run olddefconfig/modules first"; exit 1; }
	@mkdir -p $(HSM_BUILD_DIR)
	$(MAKE) -C $(HSM_KERNEL_DIR) M=$(abspath guest/hsm) ARCH=arm64 \
	    CROSS_COMPILE=$(CROSS_COMPILE_arm64) modules
	$(CROSS_COMPILE_arm64)gcc -static -O2 -s -Iguest/hsm \
	    -o $(HSM_BUILD_DIR)/hsm_test tests/guest/hsm_test/hsm_test.c
	$(CROSS_COMPILE_arm64)gcc -static -O2 -s -Wall -Wextra -Werror -pthread -Iguest/hsm \
	    -o $(HSM_BUILD_DIR)/hsm_fuzz tests/guest/hsm_fuzz/hsm_fuzz.c
	cp guest/hsm/hsm.ko $(HSM_BUILD_DIR)/hsm.ko

# the Service VM's trace/log collector, static like the DM; the
# x86 one (TRACE_X86_CC: host-test builds it with the host compiler).
TRACE_BUILD_DIR := build/trace
TRACE_SRCS := misc/debug_tools/hyper_trace/hyper_trace.c misc/debug_tools/hyper_trace/sbuf_reader.c
TRACE_DEPS := $(TRACE_SRCS) misc/debug_tools/hyper_trace/sbuf_reader.h guest/hsm/hsm_uapi.h
TRACE_X86_CC ?= $(CROSS_COMPILE_x86)gcc

.PHONY: hyper-trace hyper-trace-x86
hyper-trace: $(TRACE_DEPS)
	@mkdir -p $(TRACE_BUILD_DIR)
	$(CROSS_COMPILE_arm64)gcc -static -O2 -s -Wall -Wextra -Werror -Iguest/hsm \
	    -o $(TRACE_BUILD_DIR)/hyper-trace $(TRACE_SRCS)

hyper-trace-x86: $(TRACE_DEPS)
	@mkdir -p $(TRACE_BUILD_DIR)
	$(TRACE_X86_CC) -static -O2 -s -Wall -Wextra -Werror -Iguest/hsm \
	    -o $(TRACE_BUILD_DIR)/hyper-trace-x86 $(TRACE_SRCS)

# the userspace device model (Service VM), static, no kernel tree;
# -pthread for the virtio-blk and virtio-i2c workers.
DM_BUILD_DIR := build/dm
DM_CORE_SRCS := devicemodel/core/main.c devicemodel/core/dm.c devicemodel/core/vmmapi.c \
    devicemodel/core/mem.c devicemodel/core/virtio.c devicemodel/core/dm_later.c \
    devicemodel/core/virtio_vq.c \
    devicemodel/hw/virtio_console.c devicemodel/core/launch.c devicemodel/core/dm_log.c \
    devicemodel/core/irq.c devicemodel/hw/virtio_block.c devicemodel/hw/virtio_net.c devicemodel/hw/vhost.c devicemodel/hw/virtio_vsock.c devicemodel/hw/xhci.c devicemodel/hw/usb_tablet.c devicemodel/hw/usb_pt.c \
    devicemodel/core/inout.c devicemodel/hw/virtio_rnd.c \
    devicemodel/hw/virtio_i2c.c devicemodel/hw/virtio_gpio.c \
    devicemodel/core/pci_core.c devicemodel/hw/hostbridge.c devicemodel/hw/ivshmem.c \
    devicemodel/hw/virtio_input.c
# each arch links one virtio transport (virtio_attach).
DM_SRCS := $(DM_CORE_SRCS) devicemodel/arch/arm64/launch.c devicemodel/arch/arm64/fdt.c \
    devicemodel/hw/virtio_mmio.c devicemodel/hw/testdev.c devicemodel/hw/pl031.c \
    devicemodel/arch/arm64/pci_ecam.c
DM_HDRS := devicemodel/include/dm.h devicemodel/include/vmmapi.h \
    devicemodel/include/mem.h devicemodel/include/virtio.h \
    devicemodel/include/virtio_mmio.h devicemodel/include/virtio_console.h \
    devicemodel/include/launch.h devicemodel/include/irq.h devicemodel/include/virtio_block.h \
    devicemodel/include/virtio_net.h devicemodel/include/vhost.h devicemodel/include/virtio_vsock.h devicemodel/include/xhci.h devicemodel/include/usb_dev.h \
    devicemodel/include/inout.h devicemodel/include/pl031.h \
    devicemodel/include/virtio_rnd.h devicemodel/include/pci_core.h devicemodel/include/ivshmem.h \
    devicemodel/include/virtio_input.h devicemodel/include/virtio_i2c.h \
    devicemodel/include/virtio_gpio.h guest/hsm/hsm_uapi.h

.PHONY: dm
dm: $(DM_SRCS) $(DM_HDRS) devicemodel/arch/arm64/guest_layout.h \
    devicemodel/arch/arm64/pci_ecam.h devicemodel/include/pci_core.h
	@mkdir -p $(DM_BUILD_DIR)
	$(CROSS_COMPILE_arm64)gcc -static -pthread -O2 -s -Wall -Wextra -Werror \
	    -Idevicemodel/include -Idevicemodel/arch/arm64 -Iguest/hsm \
	    -o $(DM_BUILD_DIR)/hyper-dm $(DM_SRCS)

# the whole DM on the host, for what main.c does and in which order.
$(BUILD_DIR)/host/dm_rng_seed_test: tests/host/dm_rng_seed_test.c tests/host/host_test.h $(DM_SRCS) $(DM_HDRS) \
    devicemodel/arch/arm64/guest_layout.h devicemodel/arch/arm64/pci_ecam.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -O2 -g -Wall -Wextra -Werror $(HOST_SAN) -Dmain=dm_main -pthread -Idevicemodel/include \
	    -Idevicemodel/arch/arm64 -Iguest/hsm -Wl,--wrap=getrandom,--wrap=open,--wrap=ioctl \
	    -o $@ tests/host/dm_rng_seed_test.c $(DM_SRCS)

$(BUILD_DIR)/host/dm_log_test: tests/host/dm_log_test.c tests/host/host_test.h $(DM_SRCS) $(DM_HDRS) \
    devicemodel/arch/arm64/guest_layout.h devicemodel/arch/arm64/pci_ecam.h $(BUILD_DIR)/host/qemu-virt-host.dtb
	$(HOST_CC) -O2 -g -Wall -Wextra -Werror $(HOST_SAN) -U_FORTIFY_SOURCE -Dmain=dm_main -pthread -Idevicemodel/include \
	    -Idevicemodel/arch/arm64 -Iguest/hsm -Wl,--wrap=open,--wrap=ioctl,--wrap=poll,--wrap=usleep,--wrap=write \
	    -DHOST_DTB='"$(BUILD_DIR)/host/qemu-virt-host.dtb"' -o $@ tests/host/dm_log_test.c $(DM_SRCS)

# the same DM for the x86 Service VM, with the hypervisor's
# boot builder compiled as it is (its <types.h> after libc's headers, so
# hypervisor/include shadows none of them). DM_X86_CC: tests/x86/linux/build.sh.
DM_X86_CC ?= $(CROSS_COMPILE_x86)gcc
DM_X86_SRCS := $(DM_CORE_SRCS) devicemodel/arch/x86/launch.c hypervisor/arch/x86/guest/x86_boot.c \
    devicemodel/arch/x86/pci_conf1.c devicemodel/hw/virtio_pci.c devicemodel/hw/vrtc.c

.PHONY: dm-x86
dm-x86: $(DM_X86_SRCS) $(DM_HDRS) devicemodel/arch/x86/guest_layout.h \
    hypervisor/arch/x86/guest/x86_boot.h devicemodel/arch/x86/pci_conf1.h devicemodel/include/pci_core.h \
    devicemodel/include/virtio_pci.h
	@mkdir -p $(DM_BUILD_DIR)
	$(DM_X86_CC) -static -pthread -O2 -s -Wall -Wextra -Werror \
	    -Idevicemodel/include -Idevicemodel/arch/x86 -Ihypervisor/arch/x86/guest -Iguest/hsm \
	    -idirafter hypervisor/include -o $(DM_BUILD_DIR)/hyper-dm-x86 $(DM_X86_SRCS)

hsm-clean:
	rm -rf $(HSM_BUILD_DIR)
	rm -f guest/hsm/*.ko guest/hsm/*.mod guest/hsm/*.mod.c \
	      guest/hsm/.*.cmd guest/hsm/modules.order

test: check-arch-boundary test-x86-stub check-offsets check-offsets-target check-atomics test-qemu test-qemu-vtimer test-qemu-traps test-qemu-setway test-qemu-regtrap test-qemu-mops test-qemu-fgt test-qemu-undef test-qemu-impdef test-qemu-tee test-qemu-mmio-isv0 test-qemu-mmio-isv0-mmu test-qemu-mmio-isv0-vm1 test-qemu-psci test-qemu-dual test-qemu-pmu test-qemu-shell test-qemu-vspi test-qemu-irqinj test-qemu-ctxsw test-qemu-debug test-qemu-preempt test-qemu-xvm test-qemu-kick test-qemu-setway-share test-qemu-glog test-qemu-gfuzz test-qemu-xvm2 test-qemu-hcall test-qemu-ioreq test-qemu-mmio-fwd test-qemu-pause-confirm test-qemu-pause-confirm-xvm2 test-qemu-hcall-xvm2 test-qemu-lifecycle test-qemu-lifecycle-xvm2 test-qemu-pause-smp test-qemu-pause-timer test-qemu-pause-dual test-qemu-pause-fault test-qemu-s2fault test-qemu-serror test-qemu-s2bounds test-qemu-carveout test-qemu-fwb test-qemu-mmio-pt test-qemu-s2perm test-qemu-release test-qemu-sysoff test-qemu-wfi test-qemu-vgicfuzz test-qemu-wx test-qemu-smmu test-qemu-ptreset test-qemu-msi-storm test-qemu-pfuzz test-qemu-throttle test-qemu-sbuf

# the performance baseline. NOT in `test` (ADR-0009): TCG timing is
# no pass/fail. The oracle only guards against rot: each metric must print a
# sane PERF line (tests/checks/check_perf_output.sh); no thresholds. Two boots of
# 10 s each (the guests never power off: timeout's 124 is the normal end):
# svm_dual for hcall/mmio/virq/ioreq, svm_ctxsw for the vCPU switch. Logs
# stay in build/bench/ for the report.
BENCH_LOG_DIR := build/bench
.PHONY: bench
bench: test-svm-dual-build
	$(MAKE) BUILD_DIR=$(CTXSW_BUILD_DIR) HV_GUEST=svm_ctxsw all svm
	@mkdir -p $(BENCH_LOG_DIR)
	LINUX_IMAGE= HYPERVISOR_ELF=$(TEST_DUAL_BUILD_DIR)/hypervisor.elf \
	SVM_BIN=$(TEST_DUAL_BUILD_DIR)/svm/svm-bench.bin SVM_BIN2=$(TEST_DUAL_BUILD_DIR)/svm/svm-bench.bin \
	timeout 10 ./scripts/run-qemu.sh </dev/null >$(BENCH_LOG_DIR)/dual.log 2>&1 || [ $$? -eq 124 ]
	LINUX_IMAGE= HYPERVISOR_ELF=$(CTXSW_BUILD_DIR)/hypervisor.elf SVM_BIN=$(CTXSW_BUILD_DIR)/svm/svm-bench_ctxsw.bin \
	timeout 10 ./scripts/run-qemu.sh </dev/null >$(BENCH_LOG_DIR)/ctxsw.log 2>&1 || [ $$? -eq 124 ]
	cat $(BENCH_LOG_DIR)/dual.log $(BENCH_LOG_DIR)/ctxsw.log | \
	    sh tests/checks/check_perf_output.sh hcall mmio virq ioreq ctxsw

# the AMD SVM/NPT feasibility spike (spikes/svm/). Not hypervisor
# code and not in `test`: builds a standalone program and runs it once on
# QEMU's TCG with SVM + NPT (spikes/svm/run.sh checks the exit code).
SPIKE_SVM_DIR := build/spike-svm
.PHONY: spike-svm
spike-svm:
	@mkdir -p $(SPIKE_SVM_DIR)
	$(CROSS_COMPILE_x86)gcc -O2 -fno-pie -no-pie -fno-stack-protector -mgeneral-regs-only \
	    -mno-red-zone -ffreestanding -nostdlib -static -Wall -Wextra -Werror \
	    -T spikes/svm/linker.ld -o $(SPIKE_SVM_DIR)/svm.elf spikes/svm/boot.S spikes/svm/svm.c
	$(CROSS_COMPILE_x86)objcopy -O elf32-i386 $(SPIKE_SVM_DIR)/svm.elf $(SPIKE_SVM_DIR)/svm32.elf
	sh spikes/svm/run.sh $(SPIKE_SVM_DIR)/svm32.elf

# Linux gate (slice D): two real Linux VMs on the 2x2-on-2 shared-pCPU
# topology in one command. The Image and the initramfs are BUILD PRODUCTS
# (steps: docs/devlog/2026-11-06-linux-gate-rebuild.md) and their sha256 is
# pinned in tests/integration/linux-gate.sha256 so a stale or different pair cannot pass
# silently: line 1 is the Image, line 2 the initramfs (the paths inside the
# pin file are informational -- LINUX_IMAGE/LINUX_INITRD are what gets
# checked, so both stay overridable). NOT in `test`: it needs the two images
# on disk, which a fresh checkout does not have.
LINUX_IMAGE     ?= $(HOME)/Music/virtual/linux-6.12.103/arch/arm64/boot/Image
LINUX_INITRD    ?= /tmp/initramfs.cpio.gz
LINUX_GATE_SHA  := tests/integration/linux-gate.sha256
LINUX_BUILD_DIR ?= build/test-linux
# the SMMUv3 and the low ECAM the linux_smmu build needs, and
# the edu function at 00:02.0 the DM passes to its real-time VM2 (its DMA
# reaches VM2's RAM at 1 GB: not cut to edu's default 28 bits); the
# e1000e whose MSI-X vectors another real-time VM2 takes --
# behind a PCIe root port at 00:04.0, so host 01:00.0, seen by VM2 at 00:04.0;
# and the SR-IOV igb VM1 holds (board.h BOARD_LINUX2_PT), behind the port at
# 00:05.0: host 02:00.0, its VFs from 02:10.0.
# The Service VM's qemu-xhci (board.h BOARD_SERVICE_PT) and its USB
# keyboard, behind the port at 00:0d.0 (INTx line 36, which no lent function
# uses): host 08:00.0; and a USB disk on it, SuperSpeed (its USB 3 bus),
# serial hyper-usb-one (as at every plug of it), whose 4 MiB backing file
# linux-gate-images fills with a known pattern;
# the gate lends it by its port path, unplugs it under the guest it is lent
# to (QMP device_del usbstick) and plugs it in again on its port (usbstick2;
# port=2: QEMU's first free port then is another), then unplugs it again and
# plugs it in (usbstick3) under a DM started on its empty port. A second
# USB disk on port 3 (usbstickb, serial hyper-usb-two), 1 MiB of its own
# pattern: the gate lends both disks to one DM; then unplugs it, lends the
# first by its usbfs node, unplugs that (usbstick3), plugs the second in on
# port 2 (usbstickb2), which the DM refuses, and the first again (usbstick4);
# lent by node once more, the first is unplugged and plugged in on port 4
# (usbstick5), where the DM lends it from.
LINUX_USBDISK   := $(LINUX_BUILD_DIR)/usbdisk.img
LINUX_USBDISK2  := $(LINUX_BUILD_DIR)/usbdisk2.img
LINUX_QEMU_ARGS := -machine iommu=smmuv3,highmem-ecam=off -device edu,addr=2,dma_mask=0xffffffff \
                   -device pcie-root-port,id=rp4,addr=4,chassis=4 -device e1000e,bus=rp4,romfile= \
                   -device pcie-root-port,id=rp5,addr=5,chassis=5 -device igb,bus=rp5,romfile= \
                   -device pcie-root-port,id=rp7,addr=7,chassis=7 -device edu,bus=rp7,dma_mask=0xffffffff \
                   -device pcie-root-port,id=rp9,addr=9,chassis=9 -device x3130-upstream,id=up9,bus=rp9 \
                   -device xio3130-downstream,id=dn0,bus=up9,addr=0,chassis=10,slot=0 \
                   -device edu,bus=dn0,dma_mask=0xffffffff \
                   -device xio3130-downstream,id=dn1,bus=up9,addr=1,chassis=11,slot=1 \
                   -device edu,bus=dn1,dma_mask=0xffffffff \
                   -device pcie-root-port,id=rpd,addr=d,chassis=13 -device qemu-xhci,bus=rpd \
                   -device usb-kbd,bus=usb-bus.0 \
                   -drive if=none,id=usbdisk,format=raw,file=$(LINUX_USBDISK) \
                   -device usb-storage,bus=usb-bus.0,port=2,drive=usbdisk,id=usbstick,serial=hyper-usb-one \
                   -drive if=none,id=usbdiskb,format=raw,file=$(LINUX_USBDISK2) \
                   -device usb-storage,bus=usb-bus.0,port=3,drive=usbdiskb,id=usbstickb,serial=hyper-usb-two
LINUX_GATE_ENV  := HYPERVISOR_ELF=$(LINUX_BUILD_DIR)/hypervisor.elf \
                   GUEST_DTB=$(LINUX_BUILD_DIR)/guest/guest.dtb \
                   GUEST_DTB1=$(LINUX_BUILD_DIR)/guest/guest-vm1.dtb \
                   QEMU_EXTRA_ARGS="$(LINUX_QEMU_ARGS) -qmp unix:$(LINUX_BUILD_DIR)/qmp.sock,server=on,wait=off" \
                   LINUX_QMP=$(LINUX_BUILD_DIR)/qmp.sock LINUX_USBDISK=$(LINUX_USBDISK) \
                   LINUX_USBDISK2=$(LINUX_USBDISK2)
LINUX_GATE_HELP := docs/devlog/2026-11-06-linux-gate-rebuild.md

# The image check and the build, shared by test-linux and test-soak.
linux-gate-images:
	@for f in "$(LINUX_IMAGE)" "$(LINUX_INITRD)"; do \
	    if [ ! -f "$$f" ]; then \
	        echo "ERROR: $$f not found -- build it per $(LINUX_GATE_HELP)"; \
	        exit 1; \
	    fi; \
	done
	@awk 'NR==1{print $$1 "  $(LINUX_IMAGE)"} NR==2{print $$1 "  $(LINUX_INITRD)"}' \
	    $(LINUX_GATE_SHA) | sha256sum -c - || { \
	    echo "ERROR: image hash != $(LINUX_GATE_SHA) -- rebuild both images per $(LINUX_GATE_HELP)"; \
	    exit 1; }
	@$(MAKE) --no-print-directory linux-gate-build

# the hypervisor and the USB disks of the Linux gate, on any images
linux-gate-build:
	$(MAKE) BUILD_DIR=$(LINUX_BUILD_DIR) HV_GUEST=linux_smmu all guest
	seq -w 0 999999 | head -c 4194304 > $(LINUX_USBDISK)    # afresh: the gate writes to it
	yes hyper-usb-two | head -c 1048576 > $(LINUX_USBDISK2)

test-linux: linux-gate-images
	$(LINUX_GATE_ENV) LINUX_IMAGE="$(LINUX_IMAGE)" LINUX_INITRD="$(LINUX_INITRD)" \
	    python3 tests/integration/run_linux_xvm_test.py --self-test
	$(LINUX_GATE_ENV) LINUX_IMAGE="$(LINUX_IMAGE)" LINUX_INITRD="$(LINUX_INITRD)" \
	    python3 tests/integration/run_linux_xvm_test.py
	$(LINUX_GATE_ENV) LINUX_IMAGE="$(LINUX_IMAGE)" LINUX_INITRD="$(LINUX_INITRD)" \
	    python3 -B tests/integration/run_linux_two_dm_test.py

# HSM ioctl fuzz (tests/guest/hsm_fuzz) in the Service VM, fixed seed, then
# leak / unload / VM2-launch checks; longer than test-linux's short round
# and with a reload while a request is held. The gate images carry
# /hsm_fuzz; pass LINUX_IMAGE / LINUX_INITRD for others (a debug kernel).
# NOT in `test`.
HSM_FUZZ_SEED    ?= 1
HSM_FUZZ_SECONDS ?= 60

test-hsm-fuzz: linux-gate-build
	python3 -B tests/integration/run_hsm_fuzz.py --self-test
	$(LINUX_GATE_ENV) LINUX_IMAGE="$(LINUX_IMAGE)" LINUX_INITRD="$(LINUX_INITRD)" \
	    python3 -B tests/integration/run_hsm_fuzz.py --seed $(HSM_FUZZ_SEED) \
	    --seconds $(HSM_FUZZ_SECONDS) --log $(LINUX_BUILD_DIR)/hsm-fuzz.log

# the long-run gate on the same images -- all three VMs loaded for
# SOAK_SECONDS while VM2's disk and hwrng traffic runs through the DM's
# io_req path; health rounds every 60 s. NOT in `test` (30 minutes).
# Console log and summary line in build/soak/.
SOAK_SECONDS ?= 1800
SOAK_DIR     := build/soak

test-soak: linux-gate-images
	@mkdir -p $(SOAK_DIR)
	python3 -B tests/integration/run_linux_soak.py --self-test
	$(LINUX_GATE_ENV) LINUX_IMAGE="$(LINUX_IMAGE)" LINUX_INITRD="$(LINUX_INITRD)" \
	    python3 -B tests/integration/run_linux_soak.py --seconds $(SOAK_SECONDS) --log $(SOAK_DIR)/console.log

# x86 Linux gate: two SMP Linux VMs on the x86 Linux profile --
# console focus, the cross-vCPU IPI wake, and guest reset by port 0xCF9 --
# against the two images tests/x86/linux/build.sh builds, pinned like
# test-linux's (line 1 the bzImage, line 2 the initramfs). NOT in `test`:
# a fresh checkout has no images. X86=vmx boots the same
# images on the VMX backend under KVM (run it as `sg kvm -c ...` if the
# login lacks the kvm group), the same flow and checks (--vmx).
X86_LINUX_IMAGE    ?= $(HOME)/Music/virtual/hv-artifacts/x86-linux-gate/bzImage
X86_LINUX_INITRD   ?= $(HOME)/Music/virtual/hv-artifacts/x86-linux-gate/initramfs.cpio.gz
X86_LINUX_GATE_SHA := tests/integration/x86-linux-gate.sha256
X86_LINUX_HELP     := tests/x86/linux/build.sh

test-x86-linux:
	@for f in "$(X86_LINUX_IMAGE)" "$(X86_LINUX_INITRD)"; do \
	    if [ ! -f "$$f" ]; then \
	        echo "ERROR: $$f not found -- build it with $(X86_LINUX_HELP)"; \
	        exit 1; \
	    fi; \
	done
	@awk 'NR==1{print $$1 "  $(X86_LINUX_IMAGE)"} NR==2{print $$1 "  $(X86_LINUX_INITRD)"}' \
	    $(X86_LINUX_GATE_SHA) | sha256sum -c - || { \
	    echo "ERROR: image hash != $(X86_LINUX_GATE_SHA) -- rebuild both with $(X86_LINUX_HELP)"; \
	    exit 1; }
	$(MAKE) test-x86-stub
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_BUILD_DIR)/hypervisor.elf $(X86_BUILD_DIR)/hypervisor32.elf
	python3 tests/integration/run_x86_linux_test.py --self-test
	X86_HV_ELF=$(X86_BUILD_DIR)/hypervisor32.elf X86_LINUX_IMAGE="$(X86_LINUX_IMAGE)" \
	X86_LINUX_INITRD="$(X86_LINUX_INITRD)" python3 tests/integration/run_x86_linux_test.py $(if $(filter vmx,$(X86)),--vmx$(if $(X86_VMX_OFF), --vmx-off $(X86_VMX_OFF)))

# the AMD-DM exit gate on the same pinned images -- VM0's DM boots
# VM2 to a shell with a virtio-pci console and ext2 disk, through a reboot
# and a power-off; then a real-time VM2 with the host's edu passed
# through, on q35 with AMD-Vi. Not part of make test (minutes, Linux images).
# Its own build (X86_PF_HOLDER=1: VM1 holds the q35 machine's igb PF), so
# test-x86-linux's build/test-x86 stays as it is.
# X86=vmx runs it on the VMX backend under KVM; on q35
# with intel-iommu (VT-d, interrupt remapping: split irqchip) for the passthrough.
X86_PF_BUILD_DIR := $(X86_BUILD_DIR)-pf
test-x86-dm:
	@for f in "$(X86_LINUX_IMAGE)" "$(X86_LINUX_INITRD)"; do \
	    if [ ! -f "$$f" ]; then \
	        echo "ERROR: $$f not found -- build it with $(X86_LINUX_HELP)"; \
	        exit 1; \
	    fi; \
	done
	@awk 'NR==1{print $$1 "  $(X86_LINUX_IMAGE)"} NR==2{print $$1 "  $(X86_LINUX_INITRD)"}' \
	    $(X86_LINUX_GATE_SHA) | sha256sum -c - || { \
	    echo "ERROR: image hash != $(X86_LINUX_GATE_SHA) -- rebuild both with $(X86_LINUX_HELP)"; \
	    exit 1; }
	$(MAKE) test-x86-stub X86_PF_HOLDER=1 X86_BUILD_DIR=$(X86_PF_BUILD_DIR)
	$(X86_CROSS_COMPILE)objcopy -O elf32-i386 $(X86_PF_BUILD_DIR)/hypervisor.elf $(X86_PF_BUILD_DIR)/hypervisor32.elf
	python3 tests/integration/run_x86_dm_test.py --self-test
	X86_HV_ELF=$(X86_PF_BUILD_DIR)/hypervisor32.elf X86_LINUX_IMAGE="$(X86_LINUX_IMAGE)" \
	X86_LINUX_INITRD="$(X86_LINUX_INITRD)" python3 tests/integration/run_x86_dm_test.py $(if $(filter vmx,$(X86)),--vmx$(if $(X86_VMX_OFF), --vmx-off $(X86_VMX_OFF)))

run: $(ELF) $(GUEST_DTB) $(GUEST_DTB1)
	./scripts/run-qemu.sh

clean:
	rm -rf $(BUILD_DIR)

# `make <board>_defconfig` copies hypervisor/arch/$(ARCH)/configs/<board>_defconfig
# to .config; plain `make defconfig` uses the arch's default board.
DEFCONFIG_arm64 := qemu_virt
DEFCONFIG_x86   := qemu_pc
DEFCONFIG       ?= $(DEFCONFIG_$(ARCH))
ARCH_CONFIGS    := hypervisor/arch/$(ARCH)/configs

%_defconfig:
	@test -f $(ARCH_CONFIGS)/$@ || { \
	    echo "ERROR: no $@ for ARCH=$(ARCH). Available:"; \
	    ls $(ARCH_CONFIGS) | sed 's/^/  /'; exit 1; }
	cp $(ARCH_CONFIGS)/$@ .config
	@echo "Wrote .config from $(ARCH_CONFIGS)/$@"

defconfig: $(DEFCONFIG)_defconfig

menuconfig:
	@echo "menuconfig reserved for a later milestone; edit .config by hand."
	@false

help:
	@echo "Targets: all run clean test host-test <board>_defconfig defconfig"
	@echo "Select:  export ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE); make <board>_defconfig; make"
	@echo "Boards for ARCH=$(ARCH): $$(ls $(ARCH_CONFIGS) 2>/dev/null | sed 's/_defconfig$$//' | tr '\n' ' ')"

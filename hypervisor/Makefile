# SPDX-License-Identifier: BSD-3-Clause
hv-objs := \
    boot/main.o \
    lib/string.o \
    lib/print.o \
    common/hypercall/hypercall.o \
    common/vm/vm.o \
    common/vm/vm_configs.o \
    common/vm/vcpu_state.o \
    common/sched/sched_q.o \
    common/sched/sched.o \
    common/timer/hv_timer.o \
    common/percpu.o \
    common/io/mmio.o \
    common/io/io_req.o \
    common/irq/irq_owner.o \
    common/irq/virq.o \
    common/irq/ptdev.o \
    common/mm/pgpool.o \
    common/mm/iommu.o \
    common/pci/pci.o \
    common/pci/pci_vdev.o \
    common/vm/vm_memmap.o \
    common/vm/vm_lifecycle.o \
    dm/vuart.o \
    dm/vwdt.o

# HV-030: the release build (no CONFIG_DEBUG_UART) has no console and no shell;
# HV-032: nor the trace and log buffers.
ifneq ($(filter -DCONFIG_DEBUG_UART=1,$(CONFIG_DEFS)),)
hv-objs += dm/console.o dm/hv_shell.o debug/sbuf.o
endif

# One public header directory. Module-private headers must be included with
# quotes from their own directory, so nothing outside a module (arch/ included)
# can reach into it by search path.
hv-includes := \
    -Ihypervisor/include

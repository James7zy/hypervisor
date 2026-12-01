# SPDX-License-Identifier: BSD-3-Clause
hv-objs := \
    boot/main.o \
    lib/string.o \
    lib/print.o \
    common/hypercall/hypercall.o \
    common/vm/vm.o \
    common/vm/vm_configs.o \
    common/vm/vcpu_state.o \
    common/vm/vcpu_stats.o \
    common/sched/sched_q.o \
    common/sched/sched.o \
    common/percpu.o \
    common/io/mmio.o \
    common/io/io_req.o \
    common/irq/intid_owner.o \
    common/irq/spi_q.o \
    dm/vuart.o \
    dm/console.o \
    dm/hv_shell.o

# One public header directory. Module-private headers must be included with
# quotes from their own directory, so nothing outside a module (arch/ included)
# can reach into it by search path.
hv-includes := \
    -Ihypervisor/include

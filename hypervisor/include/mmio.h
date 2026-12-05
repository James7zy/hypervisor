/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_MMIO_H
#define HV_MMIO_H

#include <types.h>

/*
 * Architecture-neutral MMIO trap-and-emulate bus (ADR-0006; moved out of
 * arch/ by ADR-0015). Device models register guest-physical ranges; each
 * arch decodes its own second-stage translation fault into a struct
 * mmio_access and dispatches it here.
 */

/*
 * A decoded MMIO access handed to a device handler.
 *
 *   addr     - faulting guest-physical address, byte-exact
 *   offset   - addr - region base; what most device handlers actually use
 *              (filled in by mmio_bus_dispatch)
 *   size     - access width in bytes: 1, 2, 4, or 8
 *   is_write - true for a store (guest -> device), false for a load
 *   data     - WRITE: value the guest stored (filled in before the handler).
 *              READ:  value the device returns (handler fills it in).
 */
struct mmio_access {
    u64  addr;
    u64  offset;
    u8   size;
    bool is_write;
    u64  data;
};

/*
 * Device handler. Receives the decoded access and the ctx registered with the
 * region. Returns 0 on success, non-zero to signal an unhandled/failed access
 * (which the trap path treats like "no handler": on the MMIO bus diagnostic +
 * park, on the PIO bus all ones / dropped, HV-053).
 */
typedef int (*mmio_handler_t)(struct mmio_access *acc, void *ctx);

/*
 * XL-012: one bus per VM (struct vm.mmio), so two VMs can have different
 * devices -- or different devices at the same address. A handful of regions
 * each: the interrupt-controller windows (arm64: GICD, GICR), the vuart,
 * a virtio-mmio frame or two. Populated at boot for every slot and kept
 * across destroy/create (the device set is the slot's) -- but for the ECAM
 * window of a PCI function given at run time (HV-037/ARM), which comes and
 * goes with the function while the VM is not running.
 */
#define MMIO_MAX_REGIONS 8

struct mmio_region {
    u64            base;
    u64            len;
    mmio_handler_t handler;
    void          *ctx;
};

struct mmio_bus {
    struct mmio_region regions[MMIO_MAX_REGIONS];
    u32                count;
};

struct vm;

/*
 * Register a device over the guest-physical range [base, base + len) of
 * `m`. Returns 0 on success, -1 if its bus is full. Ranges are not checked
 * for overlap (one author per VM, at boot).
 */
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t handler,
                      void *ctx);

/* Remove the region of m's bus that starts at `base`: 0, or -1 if there
 * is none. Only while none of m's vCPUs runs (dispatch takes no lock). */
int mmio_bus_unregister(struct vm *m, u64 base);

/*
 * Route a decoded access of `m` (acc->addr/size/is_write/data set) to the
 * region of m's bus that covers acc->addr: fills acc->offset and calls its
 * handler. Returns 0 if handled, -1 if no region covers the address or the
 * handler failed.
 */
int mmio_bus_dispatch(struct vm *m, struct mmio_access *acc);

/* HV-053: the same for port I/O (x86 IN / OUT): acc->addr is the port,
 * regions are port ranges on m's PIO bus. */
int pio_bus_register(struct vm *m, u64 port, u64 len, mmio_handler_t handler,
                     void *ctx);
int pio_bus_dispatch(struct vm *m, struct mmio_access *acc);

/* True when a region of m's bus covers `addr`. HV-023b uses this to tell
 * "no handler at all" (forward to the Service VM) from "the handler failed"
 * (fail closed). */
bool mmio_bus_has(struct vm *m, u64 addr);

#endif /* HV_MMIO_H */

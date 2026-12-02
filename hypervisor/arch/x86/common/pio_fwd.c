/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-012/AMD: port I/O to the device model, the arm64 mmio_forward shape
 * (data_abort_mmio.c) for IN / OUT. See pio_fwd.h. */
#include <io_req.h>
#include <vcpu_state.h>
#include <vm_config.h>
#include "pio_fwd.h"

/* Only read while io_wait.active. ponytail: a reset that drops a port wait
 * leaves its width here, harmless while only ports are forwarded; MMIO
 * forwarding (DM-006/AMD) must zero it when it publishes, or its completion
 * would be taken for an IN. */
static u8 pio_pend[NR_VMS][VCPUS_PER_VM];

/* ponytail: only PCI configuration mechanism #1 (CF8-CFF) goes to the DM,
 * the one range it claims. Forwarding every unclaimed port (ACRN's rule:
 * its DM emulates the PIT, RTC...) cost VM2 22 s of boot -- Linux polls the
 * PIT at 0x42 ~140000 times. Widen when the DM emulates a legacy device or
 * PCI0 gets an I/O window. */
#define PIO_FWD_BASE 0xCF8U
#define PIO_FWD_END  0xD00U

bool x86_pio_forward(struct vcpu *v, const struct mmio_access *acc)
{
    struct acrn_pio_request req = {
        .direction = acc->is_write ? ACRN_IOREQ_DIR_WRITE : ACRN_IOREQ_DIR_READ,
        .address = acc->addr,
        .size = acc->size,
        .value = acc->is_write ? (u32)acc->data : 0U,
    };
    struct acrn_io_request *slot;

    if (v->owner->config->load_order != VM_LOAD_POST_LAUNCHED)
        return false;           /* a static VM has no device model */
    if (acc->addr < PIO_FWD_BASE || acc->addr + acc->size > PIO_FWD_END)
        return false;
    slot = io_req_publish_pio(io_req_page_get(v->owner->id), v->vcpu_idx, &req);
    if (slot == NULL)
        return false;
    pio_pend[v->owner->id][v->vcpu_idx] = (u8)acc->size;
    v->io_wait.is_write = acc->is_write;
    v->io_wait.active = true;
    if (vcpu_state_step(&v->state, VCPU_EV_BLOCK_IO) != 0) {
        v->io_wait.active = false;
        pio_pend[v->owner->id][v->vcpu_idx] = 0;
        io_req_release(slot);
        return false;
    }
    v->stats.mmio++;    /* HV-022: a forwarded access counts as I/O handled */
    vm_service_upcall();
    return true;
}

u32 x86_pio_take(struct vcpu *v)
{
    u8 *size = &pio_pend[v->owner->id][v->vcpu_idx];
    u32 s = *size;

    *size = 0;
    return s;
}

u64 x86_pio_in_rax(u64 rax, u32 size, u64 data)
{
    u64 mask = (1ULL << (size * 8U)) - 1U;

    return size == 4U ? data & mask : (rax & ~mask) | (data & mask);
}

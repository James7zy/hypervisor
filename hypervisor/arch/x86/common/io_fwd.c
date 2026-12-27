/* SPDX-License-Identifier: BSD-3-Clause */
/* port and MMIO accesses to the device model, the
 * arm64 mmio_forward shape (data_abort_mmio.c). See io_fwd.h. */
#include <io_req.h>
#include <vcpu_state.h>
#include <vm_config.h>
#include "io_fwd.h"

/* The width of the port access a vCPU waits on, 0 for an MMIO one. Set at
 * every publish, so a wait a reset dropped never leaks into the next. */
static u8 pio_pend[NR_VMS][VCPUS_PER_VM];

/* ponytail: only the ranges the DM claims go to it -- PCI configuration
 * mechanism #1 (CF8-CFF) and the CMOS RTC (70-71). Forwarding every
 * unclaimed port (ACRN's rule: its DM emulates the PIT, RTC...) cost VM2
 * 22 s of boot -- Linux polls the PIT at 0x42 ~140000 times. Widen when
 * the DM emulates another legacy device or PCI0 gets an I/O window. */
static bool dm_port(u64 port, u64 size)
{
    return (port >= 0xCF8U && port + size <= 0xD00U) || (port >= 0x70U && port + size <= 0x72U);
}

/* a real-time VM has no device model at run time, so its ports and
 * MMIO stay empty like a static VM's -- never a wait on a DM that does not
 * serve it (a --bootargs without pci=off still probes CF8). */
bool x86_io_forwards(const struct vcpu *v)
{
    return v->owner->config->load_order == VM_LOAD_POST_LAUNCHED && !v->owner->config->rt;
}

/* Block v on a published slot and raise the upcall; undo on a lost race. */
static bool block_on(struct vcpu *v, struct acrn_io_request *slot, bool is_write, u8 pio_size)
{
    if (slot == NULL)
        return false;
    pio_pend[v->owner->id][v->vcpu_idx] = pio_size;
    v->io_wait.is_write = is_write;
    __atomic_store_n(&v->io_wait.active, true, __ATOMIC_RELAXED);  /* as arm64's */
    if (vcpu_state_step(&v->state, VCPU_EV_BLOCK_IO) != 0) {
        __atomic_store_n(&v->io_wait.active, false, __ATOMIC_RELAXED);
        pio_pend[v->owner->id][v->vcpu_idx] = 0;
        io_req_release(slot);
        return false;
    }
    v->stats.mmio++;    /* a forwarded access counts as I/O handled */
    vm_service_upcall();
    return true;
}

bool x86_pio_forward(struct vcpu *v, const struct mmio_access *acc)
{
    struct acrn_pio_request req = {
        .direction = acc->is_write ? ACRN_IOREQ_DIR_WRITE : ACRN_IOREQ_DIR_READ,
        .address = acc->addr,
        .size = acc->size,
        .value = acc->is_write ? (u32)acc->data : 0U,
    };

    if (!x86_io_forwards(v) || !dm_port(acc->addr, acc->size))
        return false;
    return block_on(v, io_req_publish_pio(io_req_page_get(v->owner->id), v->vcpu_idx, &req),
                    acc->is_write, (u8)acc->size);
}

bool x86_mmio_forward(struct vcpu *v, const struct mmio_access *acc)
{
    struct acrn_mmio_request req = {
        .direction = acc->is_write ? ACRN_IOREQ_DIR_WRITE : ACRN_IOREQ_DIR_READ,
        .address = acc->addr,
        .size = acc->size,
        .value = acc->is_write ? acc->data : 0U,
    };

    if (!x86_io_forwards(v))
        return false;
    return block_on(v, io_req_publish(io_req_page_get(v->owner->id), v->vcpu_idx, &req, 0),
                    acc->is_write, 0);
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

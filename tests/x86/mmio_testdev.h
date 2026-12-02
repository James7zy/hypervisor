/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_MMIO_TESTDEV_H
#define X86_MMIO_TESTDEV_H

/*
 * HV-053 test device, svm_x86 profile only, per VM at GPA 0x3F000000
 * (inside the test guests' 1 GB identity map, outside their RAM):
 *   0x000-0x0FF  scratch, little-endian, each access exactly as wide as
 *                decoded -- a wrong store width changes the neighbouring
 *                bytes the guest checks;
 *   0x100        LAST (read only): the previous scratch access, its size
 *                in bits 3:0 and bit 7 set for a store -- a wrong load
 *                width shows here.
 * Anything else fails (the vCPU is parked).
 */
#include <mmio.h>
#include <vm.h>

#define X86_MMIO_TESTDEV_GPA 0x3F000000ULL
#define X86_MMIO_TESTDEV_LEN 0x101ULL
#define X86_MMIO_TESTDEV_LAST 0x100ULL

struct x86_mmio_testdev_state {
    u8 mem[X86_MMIO_TESTDEV_LAST];
    u8 last;
};
static struct x86_mmio_testdev_state x86_mmio_testdev_st[NR_VMS];

static int x86_mmio_testdev(struct mmio_access *acc, void *ctx)
{
    struct x86_mmio_testdev_state *st = ctx;
    u8 *mem = st->mem;

    if (acc->offset == X86_MMIO_TESTDEV_LAST && acc->size == 1U && !acc->is_write) {
        acc->data = st->last;
        return 0;
    }
    if (acc->offset + acc->size > X86_MMIO_TESTDEV_LAST)
        return -1;
    st->last = (u8)(acc->size | (acc->is_write ? 0x80U : 0U));
    if (!acc->is_write)
        acc->data = 0;
    for (u32 i = 0; i < acc->size; i++) {
        if (acc->is_write)
            mem[acc->offset + i] = (u8)(acc->data >> (8U * i));
        else
            acc->data |= (u64)mem[acc->offset + i] << (8U * i);
    }
    return 0;
}

static inline void x86_mmio_testdev_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (mmio_bus_register(&vm[i], X86_MMIO_TESTDEV_GPA, X86_MMIO_TESTDEV_LEN,
                              x86_mmio_testdev, &x86_mmio_testdev_st[i]) != 0)
            printk("[hv] BUG: MMIO test device: VM%u bus full\n", (unsigned)i);
}

#endif

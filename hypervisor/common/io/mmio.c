/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <mmio.h>
#include <vm.h>

/* XL-012: the bus is per VM (struct vm.mmio); see <mmio.h>. */

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t handler,
                      void *ctx)
{
    struct mmio_bus *b = &m->mmio;

    if (b->count >= MMIO_MAX_REGIONS)
        return -1;

    b->regions[b->count].base    = base;
    b->regions[b->count].len     = len;
    b->regions[b->count].handler = handler;
    b->regions[b->count].ctx     = ctx;
    b->count++;
    return 0;
}

static struct mmio_region *mmio_bus_lookup(struct vm *m, u64 addr)
{
    struct mmio_bus *b = &m->mmio;

    for (u32 i = 0; i < b->count; i++) {
        struct mmio_region *r = &b->regions[i];
        if (addr >= r->base && addr < r->base + r->len)
            return r;
    }
    return NULL;
}

int mmio_bus_dispatch(struct vm *m, struct mmio_access *acc)
{
    struct mmio_region *r = mmio_bus_lookup(m, acc->addr);
    if (r == NULL)
        return -1;   /* caller logs + parks */

    acc->offset = acc->addr - r->base;
    return (r->handler(acc, r->ctx) != 0) ? -1 : 0;
}

bool mmio_bus_has(struct vm *m, u64 addr)
{
    return mmio_bus_lookup(m, addr) != NULL;
}

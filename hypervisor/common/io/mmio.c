/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <mmio.h>
#include <vm.h>

/* XL-012: the bus is per VM (struct vm.mmio), see <mmio.h>; HV-053: the
 * port I/O bus (struct vm.pio) is the same table keyed by port. */

static int bus_register(struct mmio_bus *b, u64 base, u64 len,
                        mmio_handler_t handler, void *ctx)
{
    if (b->count >= MMIO_MAX_REGIONS)
        return -1;

    b->regions[b->count].base    = base;
    b->regions[b->count].len     = len;
    b->regions[b->count].handler = handler;
    b->regions[b->count].ctx     = ctx;
    b->count++;
    return 0;
}

static struct mmio_region *bus_lookup(struct mmio_bus *b, u64 addr)
{
    for (u32 i = 0; i < b->count; i++) {
        struct mmio_region *r = &b->regions[i];
        if (addr >= r->base && addr < r->base + r->len)
            return r;
    }
    return NULL;
}

static int bus_dispatch(struct mmio_bus *b, struct mmio_access *acc)
{
    struct mmio_region *r = bus_lookup(b, acc->addr);
    if (r == NULL)
        return -1;   /* MMIO caller logs + parks; PIO caller reads all ones */

    /* HV-053: x86 allows unaligned accesses -- one may run past the end. */
    if (acc->size > r->base + r->len - acc->addr)
        return -1;
    acc->offset = acc->addr - r->base;
    return (r->handler(acc, r->ctx) != 0) ? -1 : 0;
}

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t handler,
                      void *ctx)
{
    return bus_register(&m->mmio, base, len, handler, ctx);
}

int mmio_bus_unregister(struct vm *m, u64 base)
{
    struct mmio_bus *b = &m->mmio;

    for (u32 i = 0; i < b->count; i++)
        if (b->regions[i].base == base) {
            b->regions[i] = b->regions[--b->count];
            return 0;
        }
    return -1;
}

int mmio_bus_dispatch(struct vm *m, struct mmio_access *acc)
{
    return bus_dispatch(&m->mmio, acc);
}

bool mmio_bus_has(struct vm *m, u64 addr)
{
    return bus_lookup(&m->mmio, addr) != NULL;
}

int pio_bus_register(struct vm *m, u64 port, u64 len, mmio_handler_t handler,
                     void *ctx)
{
    return bus_register(&m->pio, port, len, handler, ctx);
}

int pio_bus_dispatch(struct vm *m, struct mmio_access *acc)
{
    return bus_dispatch(&m->pio, acc);
}

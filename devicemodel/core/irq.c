/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-005/common: the DM's interrupt-line table (irq.h). */
#include <errno.h>
#include "irq.h"

int irq_table_init(struct dm_irq_table *t, uint32_t base, uint32_t count)
{
    if (count == 0 || count > 64)
        return -EINVAL;
    *t = (struct dm_irq_table){ .base = base, .count = count };
    return 0;
}

int irq_reserve(struct dm_irq_table *t, uint32_t gsi)
{
    if (gsi < t->base || gsi - t->base >= t->count)
        return -EINVAL;
    if (t->used & (1ULL << (gsi - t->base)))
        return -EBUSY;
    t->used |= 1ULL << (gsi - t->base);
    return 0;
}

int irq_alloc(struct dm_irq_table *t, uint32_t *gsi)
{
    for (uint32_t i = 0; i < t->count; i++) {
        if (!(t->used & (1ULL << i))) {
            t->used |= 1ULL << i;
            *gsi = t->base + i;
            return 0;
        }
    }
    return -ENOSPC;
}

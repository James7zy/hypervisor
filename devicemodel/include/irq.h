/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-005/common: which of the DM's interrupt lines are taken (ACRN
 * pci_irq_reserve / pirq_alloc_pin, without INTx sharing: virtio-mmio
 * lines are not shared). A line number is the HSM SET_IRQLINE virq, the
 * target VM's own line (ADR-0034); the arch's layout gives the range, and
 * on ARM line n also picks virtio-mmio slot n - base (ADR-0039). */
#ifndef DM_IRQ_H
#define DM_IRQ_H

#include <stdint.h>

struct dm_irq_table {
    uint32_t base, count;   /* lines [base, base + count), count <= 64 */
    uint64_t used;          /* bit i: line base + i is taken */
};

/* -EINVAL if count is 0 or wider than the bitmap. */
int irq_table_init(struct dm_irq_table *t, uint32_t base, uint32_t count);
/* Take line gsi (fixed by a static VM's device tree): -EBUSY if taken,
 * -EINVAL outside the range. */
int irq_reserve(struct dm_irq_table *t, uint32_t gsi);
/* Take the lowest free line: -ENOSPC when none is left.
 * ponytail: no irq_free -- no device is torn down yet; add both together. */
int irq_alloc(struct dm_irq_table *t, uint32_t *gsi);

#endif /* DM_IRQ_H */

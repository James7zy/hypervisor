/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-004: the physical interrupt ownership table (see irq_owner.h). */
#include <types.h>
#include <irq_owner.h>

struct irq_owner_entry {
    u8 owner;
    u8 vmid;
};

static struct irq_owner_entry owners[IRQ_OWNER_MAX];

void irq_owner_reset(void)
{
    for (u32 i = 0; i < IRQ_OWNER_MAX; i++) {
        owners[i].owner = IRQ_OWNER_UNASSIGNED;
        owners[i].vmid  = 0;
    }
}

int irq_owner_claim(u32 irq, u8 owner, u8 vmid)
{
    if (irq >= IRQ_OWNER_MAX || owner > IRQ_OWNER_USER_VM)
        return -1;
    if (owners[irq].owner != IRQ_OWNER_UNASSIGNED)
        return -1;
    owners[irq].owner = owner;
    owners[irq].vmid  = vmid;
    return 0;
}

int irq_owner_release(u32 irq, u8 owner, u8 vmid)
{
    if (irq >= IRQ_OWNER_MAX || owner == IRQ_OWNER_UNASSIGNED ||
        owners[irq].owner != owner || owners[irq].vmid != vmid)
        return -1;
    owners[irq].owner = IRQ_OWNER_UNASSIGNED;
    owners[irq].vmid  = 0;
    return 0;
}

u64 irq_owner_query(u32 irq)
{
    if (irq >= IRQ_OWNER_MAX)
        return ~0ULL;
    return (u64)owners[irq].owner | ((u64)owners[irq].vmid << 8);
}

/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-004: the physical-INTID ownership table (see intid_owner.h). */
#include <types.h>
#include <intid_owner.h>

struct intid_owner_entry {
    u8 owner;
    u8 vmid;
};

static struct intid_owner_entry owners[INTID_OWNER_MAX];

void intid_owner_reset(void)
{
    for (u32 i = 0; i < INTID_OWNER_MAX; i++) {
        owners[i].owner = INTID_OWNER_UNASSIGNED;
        owners[i].vmid  = 0;
    }
}

int intid_owner_claim(u32 intid, u8 owner, u8 vmid)
{
    if (intid >= INTID_OWNER_MAX || owner > INTID_OWNER_USER_VM)
        return -1;
    if (owners[intid].owner != INTID_OWNER_UNASSIGNED)
        return -1;
    owners[intid].owner = owner;
    owners[intid].vmid  = vmid;
    return 0;
}

int intid_owner_release(u32 intid, u8 owner, u8 vmid)
{
    if (intid >= INTID_OWNER_MAX || owner == INTID_OWNER_UNASSIGNED ||
        owners[intid].owner != owner || owners[intid].vmid != vmid)
        return -1;
    owners[intid].owner = INTID_OWNER_UNASSIGNED;
    owners[intid].vmid  = 0;
    return 0;
}

u64 intid_owner_query(u32 intid)
{
    if (intid >= INTID_OWNER_MAX)
        return ~0ULL;
    return (u64)owners[intid].owner | ((u64)owners[intid].vmid << 8);
}

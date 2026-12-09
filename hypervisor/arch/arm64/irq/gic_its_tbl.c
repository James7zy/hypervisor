/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-061/ARM: the physical ITS's command and register encodings (see
 * gic_its.h); no MMIO, so the host tests build it as is. */
#include "gic_its.h"

#define VALID       (1ULL << 63)
#define ADDR_51_8   0x000FFFFFFFFFFF00ULL
#define CMD_MOVI    0x01ULL
#define CMD_SYNC    0x05ULL
#define CMD_MAPD    0x08ULL
#define CMD_MAPC    0x09ULL
#define CMD_MAPTI   0x0AULL
#define CMD_DISCARD 0x0FULL
/* GITS_BASER / CBASER: InnerCache [61:59] write-back read- and
 * write-allocate, Shareability [11:10] inner; OuterCache 0 = as inner. */
#define BASER_ATTR  ((7ULL << 59) | (1ULL << 10))
#define BASER_RO    ((7ULL << 56) | (0x1FULL << 48))   /* Type, Entry_Size */

void its_mapd(struct its_cmd *c, u32 dev, u64 itt, bool valid)
{
    *c = (struct its_cmd){ { CMD_MAPD | (u64)dev << 32, ITS_EVENT_BITS - 1U,
                             valid ? VALID | (itt & ADDR_51_8) : 0ULL, 0ULL } };
}

void its_mapc(struct its_cmd *c, u32 icid, u64 rd)
{
    *c = (struct its_cmd){ { CMD_MAPC, 0ULL, VALID | rd << 16 | (icid & 0xFFFFU), 0ULL } };
}

void its_mapti(struct its_cmd *c, u32 dev, u32 ev, u32 lpi, u32 icid)
{
    *c = (struct its_cmd){ { CMD_MAPTI | (u64)dev << 32, ev | (u64)lpi << 32,
                             icid & 0xFFFFU, 0ULL } };
}

void its_movi(struct its_cmd *c, u32 dev, u32 ev, u32 icid)
{
    *c = (struct its_cmd){ { CMD_MOVI | (u64)dev << 32, ev, icid & 0xFFFFU, 0ULL } };
}

void its_discard(struct its_cmd *c, u32 dev, u32 ev)
{
    *c = (struct its_cmd){ { CMD_DISCARD | (u64)dev << 32, ev, 0ULL, 0ULL } };
}

void its_sync(struct its_cmd *c, u64 rd)
{
    *c = (struct its_cmd){ { CMD_SYNC, 0ULL, rd << 16, 0ULL } };
}

const char *its_unusable(u32 gicd_typer, u64 gits_typer, u32 ncpus)
{
    u32 cid_bits = ((gits_typer >> 36) & 1ULL) != 0ULL ?
                   (u32)((gits_typer >> 32) & 0xFULL) + 1U : 16U;     /* CIL, CIDbits */
    const char *why = NULL;

    if ((gicd_typer & (1U << 17)) == 0U)
        why = "the distributor has no LPIs";
    else if (((gicd_typer >> 19) & 0x1FU) + 1U < ITS_ID_BITS)
        why = "fewer than 14 INTID bits";
    else if ((gits_typer & 1ULL) == 0ULL)
        why = "no physical LPIs";
    else if (((gits_typer >> 8) & 0x1FULL) + 1ULL < ITS_EVENT_BITS)
        why = "fewer than 5 EventID bits";
    else if (((gits_typer >> 13) & 0x1FULL) + 1ULL < 8ULL)
        why = "DeviceIDs do not cover bus 0";       /* ITS_DEV_MIN_BITS */
    else if ((1ULL << cid_bits) < (u64)ncpus)
        why = "fewer collections than pCPUs";
    return why;
}

u32 its_dev_bits(u64 gits_typer)
{
    u32 b = (u32)((gits_typer >> 13) & 0x1FULL) + 1U;

    return b < ITS_DEV_BITS ? b : ITS_DEV_BITS;
}

u64 its_rdbase(u64 gits_typer, u64 gicr_typer, u64 gicr_pa)
{
    return ((gits_typer >> 19) & 1ULL) != 0ULL ? gicr_pa >> 16 : (gicr_typer >> 8) & 0xFFFFULL;
}

u64 its_baser(u64 cur, u32 psz, u64 pa, u32 n, u32 max)
{
    u64 page = psz == 0U ? 0x1000ULL : psz == 1U ? 0x4000ULL : 0x10000ULL;
    u64 pages = ((u64)n * (((cur >> 48) & 0x1FULL) + 1ULL) + page - 1ULL) / page;

    if (psz > 2U || pages == 0ULL || pages * page > max)
        return 0ULL;
    return VALID | BASER_ATTR | (cur & BASER_RO) | (u64)psz << 8 | pa | (pages - 1ULL);
}

u32 its_bind_cmds(struct its_cmd *c, u8 *n_ev, u32 dev, u32 ev, u32 lpi, u32 icid,
                  u64 itt, u64 rd)
{
    u32 n = 0;

    if (*n_ev == 0U)
        its_mapd(&c[n++], dev, itt, true);
    its_mapti(&c[n++], dev, ev, lpi, icid);
    its_sync(&c[n++], rd);
    (*n_ev)++;
    return n;
}

u32 its_unbind_cmds(struct its_cmd *c, u8 *n_ev, u32 dev, u32 ev, u64 rd)
{
    u32 n = 0;

    its_discard(&c[n++], dev, ev);
    (*n_ev)--;
    if (*n_ev == 0U)
        its_mapd(&c[n++], dev, 0ULL, false);
    its_sync(&c[n++], rd);
    return n;
}

u32 its_itt_pick(const struct its_itt *pool, u32 n, u16 dev)
{
    u32 free = n;

    for (u32 i = 0; i < n; i++) {
        if (pool[i].n_ev != 0U && pool[i].dev == dev)
            return i;
        if (pool[i].n_ev == 0U && free == n)
            free = i;
    }
    return free;
}

u32 its_move_cmds(struct its_cmd *c, u32 dev, u32 ev, u32 icid, u64 rd_old)
{
    its_movi(&c[0], dev, ev, icid);
    its_sync(&c[1], rd_old);
    return 2U;
}

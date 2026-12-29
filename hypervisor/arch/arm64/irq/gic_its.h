/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_GIC_ITS_H
#define HV_GIC_ITS_H

/*
 * ADR-0044: the physical GICv3 ITS (IHI0069 chapter 5) as the
 * arm64 MSI remapping table of passed-through PCI functions. MSI slot k is
 * LPI ITS_LPI_BASE + k; the device writes EventID = its vector index to the
 * ITS doorbell, the ITS knows the DeviceID (= host BDF) from the bus, and the
 * device's ITT -- filled only here -- maps the event to that LPI on the
 * collection of the pCPU that runs the vCPU the guest's vITS sends it to
 * (vCPU0 while it sends it nowhere). gic_its_tbl.c holds the
 * encodings (host-tested), gic_its.c the EL2 driver.
 */
#include <types.h>
#include <pci.h>

#define ITS_LPI_BASE    8192U
#define ITS_ID_BITS     14U         /* INTIDs below 16384: PROPBASER.IDbits = 13 */
#define ITS_PROP_SIZE   ((1U << ITS_ID_BITS) - ITS_LPI_BASE)   /* 8 KB, a byte per LPI */
#define ITS_PEND_SIZE   ((1U << ITS_ID_BITS) / 8U)             /* 2 KB, a bit per INTID */
#define ITS_EVENT_BITS  6U          /* EventID = vector index, <= PCI_MSI_IDX */
/* DeviceIDs of up to 16 bits (a host BDF on any bus), as many as
 * GITS_TYPER.Devbits and the Device table's slot allow, at least the
 * root bus's (pci_rid_min_bits). An ITT only for a device with a bound
 * event, from a pool: each holds at least one of the PTDEV_MSI_MAX slots. */
#define ITS_DEV_BITS    16U
#define ITS_DEV_MIN_BITS pci_rid_min_bits()
#define ITS_ITT_MAX     PTDEV_MSI_MAX
#define ITS_ITT_SIZE    1024U       /* 2^6 events x the largest (16-byte) ITT entry */
#define ITS_TABLE_MAX   0x10000U    /* the Collection table: one 64 KB slot */
#define ITS_DEV_TABLE_MAX 0x80000U  /* the Device table: 2^16 8-byte entries */
#define ITS_BATCH       4U          /* the most commands one bind or unbind sends */

#define GITS_BASER_TYPE(b)  (((b) >> 56) & 7ULL)
#define GITS_BASER_DEVICE   1ULL
#define GITS_BASER_COLL     4ULL

/* One ITS command: four little-endian doublewords. */
struct its_cmd {
    u64 w[4];
};

/* The commands (IHI0069 5.3). rd is the RDbase field value (its_rdbase). */
void its_mapd(struct its_cmd *c, u32 dev, u64 itt, bool valid);
void its_mapc(struct its_cmd *c, u32 icid, u64 rd);
void its_mapti(struct its_cmd *c, u32 dev, u32 ev, u32 lpi, u32 icid);
void its_movi(struct its_cmd *c, u32 dev, u32 ev, u32 icid);
void its_discard(struct its_cmd *c, u32 dev, u32 ev);
void its_inv(struct its_cmd *c, u32 dev, u32 ev);
void its_sync(struct its_cmd *c, u64 rd);

/* NULL if GICD_TYPER and GITS_TYPER have what the driver needs for
 * `ncpus` pCPUs, else why not (the ITS is then left alone). */
const char *its_unusable(u32 gicd_typer, u64 gits_typer, u32 ncpus);
/* The RDbase a command names for the redistributor at `gicr_pa`: its
 * address (GITS_TYPER.PTA) or its processor number (GICR_TYPER). */
u64 its_rdbase(u64 gits_typer, u64 gicr_typer, u64 gicr_pa);
/* The GITS_BASER<n> value for a flat table of `n` entries at `pa` (aligned
 * to a 64 KB slot) with page size code `psz` (0 4 KB, 1 16 KB, 2 64 KB),
 * from the register's current value `cur` (its Type and Entry_Size);
 * 0 if the table outgrows its slot of `max` bytes. Inner shareable,
 * write-back. */
u64 its_baser(u64 cur, u32 psz, u64 pa, u32 n, u32 max);
/* the DeviceID bits to use: GITS_TYPER.Devbits + 1, at most
 * ITS_DEV_BITS. */
u32 its_dev_bits(u64 gits_typer);

/* What binding event `ev` of device `dev` to `lpi` on collection `icid`
 * sends, into c[ITS_BATCH]: MAPD with `itt` first if the device has no
 * mapped event yet, MAPTI, INV (the redistributor may have kept the LPI's
 * configuration from its last use), then SYNC to `rd`. Unbinding: DISCARD, MAPD
 * invalid after the device's last event, SYNC. *n_ev counts the device's
 * mapped events; returns the number of commands. */
u32 its_bind_cmds(struct its_cmd *c, u8 *n_ev, u32 dev, u32 ev, u32 lpi, u32 icid,
                  u64 itt, u64 rd);
u32 its_unbind_cmds(struct its_cmd *c, u8 *n_ev, u32 dev, u32 ev, u64 rd);

/* an ITT of the pool, the DeviceID it serves and how many
 * of its events are mapped (free at 0). its_itt_pick: the one `dev`
 * holds, else the first free one, else n. */
struct its_itt {
    u16 dev;
    u8  n_ev;
};
u32 its_itt_pick(const struct its_itt *pool, u32 n, u16 dev);

/* The EL2 driver (gic_its.c, CONFIG_ARM_SMMUV3 builds): set up the ITS
 * and its tables, then this pCPU's redistributor (boot CPU, once); each
 * secondary's own redistributor and collection. */
void gic_its_init(void);
void gic_its_cpu_init(u32 cpu);
/* Map EventID `ev` of DeviceID `dev` to LPI ITS_LPI_BASE + `k` on pCPU
 * `cpu`'s collection (-1: the ITS is off, an argument out of range, or that
 * pCPU's redistributor not up); a slot already mapped moves to `cpu` (MOVI,
 * sent by gic_its_sync) if that pCPU takes LPIs, else stays, and is never
 * refused. 1: mapped or to move, its LPI disabled; 0: nothing changed.
 * Unmap slot `k`. Whether the ITS is in use. */
int gic_its_map(u16 dev, u32 ev, u32 k, u32 cpu);
void gic_its_unmap(u32 k);
bool gic_its_on(void);
/* Under ptdev_lock, `k` mapped: its LPI enabled or not (one that arrives
 * while it is disabled stays pending), and the pCPU it goes to. gic_its_sync
 * ends each change: the moves asked for are made, and on return whatever
 * was sent has taken effect. */
void gic_its_enable(u32 k, bool en);
u32 gic_its_cpu(u32 k);
void gic_its_sync(void);

#endif /* HV_GIC_ITS_H */

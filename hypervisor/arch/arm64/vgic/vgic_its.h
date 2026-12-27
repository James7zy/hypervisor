/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_ITS_H
#define HV_VGIC_ITS_H

/*
 * the virtual ITS (GICv3 ITS, IHI0069) of a post-launched VM --
 * physical LPIs only, no GICv4. The guest's Device, Collection and ITT
 * tables live in its own memory; every access to them is one 8-byte word
 * inside the VM's RAM window (vgic_its.c: its_mem).
 */
#include <types.h>

struct vm;

#define VITS_SIZE        0x20000ULL     /* control + translation frames */
#define GITS_TRANSLATER  0x10040ULL     /* the MSI doorbell, frame offset */
#define VITS_DEVIDS      256U           /* GITS_TYPER.Devbits: bus 0's BDFs */

/* Answers of vits_inject_msi. */
#define VITS_EINVAL (-1)   /* no vITS, or not its doorbell address */
#define VITS_ENODEV (-2)   /* not translated: dropped and counted */

/* A VM the device model launches has a vITS and LPIs; no other does. */
bool vits_present(const struct vm *m);
/* Register the ITS frame on the bus of every VM that has one (boot). */
void vits_mmio_init(void);
/* Reset `m`'s vITS state (VM create; the lock is left alone). */
void vits_vm_init(struct vm *m);
/*
 * The cacheability and shareability a table register reads back: what EL2
 * uses to reach the tables (its_mem: Normal Write-Back, Inner Shareable),
 * so a guest that checks the read-back knows not to bypass the cache.
 * Shareability reads Inner Shareable and OuterCache 0 ("same as inner"),
 * fixed values the architecture allows; an InnerCache of Device-nGnRnE
 * or Non-cacheable reads RaWaWb, a cacheable one as written. Rewriting
 * InnerCache departs from IHI0069's text, as KVM and Xen do. Shareability
 * is [11:10] everywhere; the cache fields move between the frames.
 */
#define VITS_GITS_INNER 59U   /* GITS_CBASER, GITS_BASER<n> */
#define VITS_GITS_OUTER 53U
#define VITS_GICR_INNER 7U    /* GICR_PROPBASER, GICR_PENDBASER */
#define VITS_GICR_OUTER 56U
static inline u64 vits_table_attrs(u64 v, u32 inner, u32 outer)
{
    u64 in = (v >> inner) & 7ULL;

    v &= ~((7ULL << inner) | (7ULL << outer) | (3ULL << 10));
    return v | ((in < 2ULL ? 7ULL : in) << inner) | (1ULL << 10);
}

/* GICR side (vgic_v3_mmio.c, under vgic_lock): the shared PROPBASER. */
u64  vits_propbaser(struct vm *m);
void vits_set_propbaser(struct vm *m, u64 val);
/* A redistributor set EnableLPIs: read the whole configuration table again.
 * No lock held. */
void vits_lpis_enabled(struct vm *m);
/* Cached enable bit of LPI `intid` (VGIC_LPI_BASE..+VGIC_LPI_NR), lock-free. */
bool vits_lpi_enabled(struct vm *m, u32 intid);
/* its priority, [7:2] of the same cached configuration byte. */
u8   vits_lpi_prio(struct vm *m, u32 intid);
/* An MSI from device `devid` -- a write of `data` (the EventID) to `addr`:
 * translate it through the guest's tables and make the LPI pending on the
 * collection's vCPU. 0, VITS_EINVAL or VITS_ENODEV. No lock held. */
int  vits_inject_msi(struct vm *m, u64 addr, u32 data, u32 devid);
/* the vCPU the tables send (devid, event) to now, 0 if they
 * send it nowhere -- where a passed-through MSI's physical LPI should go.
 * A command that may change it calls ptdev_msi_retarget, outside the lock. */
u32  vits_msi_vcpu(struct vm *m, u32 devid, u32 event);
/* the vCPU LPI `intid` (one the vITS keeps state for) was last sent to
 * by MAPTI, MAPI or MOVI; false if none, DISCARDed since, or that vCPU's
 * redistributor has EnableLPIs off. Takes the vITS lock. */
bool vits_lpi_vcpu(struct vm *m, u32 intid, u32 *vcpu);
/* vCPU `from` going off (vgic.c off_move): LPI `intid` pending on it
 * moves, under the vITS lock as an MSI pends, to the vCPU vits_lpi_vcpu
 * names if another; true if one was pending and moved, *to that vCPU.
 * Takes the vITS lock, then spi_locks one at a time. */
bool vits_lpi_off(struct vm *m, u32 intid, u32 from, u32 *to);

#endif /* HV_VGIC_ITS_H */

/* SPDX-License-Identifier: BSD-3-Clause */
/* VT-d formats (see vtd_tbl.h). */
#include <printk.h>
#include "vtd_tbl.h"

/* No memory type (EMT is a scalable-mode field) and no SNP (needs
 * ECAP.SC): a domain is RAM mapped read / write, nothing else. */
const struct npt_fmt vtd_fmt = {
    .leaf = VTD_SL_R, .attrs = VTD_SL_W, .w = VTD_SL_W, .x = 0U, .nx = 0U,
    .type_mask = 0U, .type = { 0U, 0U, 0U }, .publish = vtd_publish,
};

#define CE_P     (1ULL << 0)
#define CE_ADDR  0x000FFFFFFFFFF000ULL
#define CE_AW48  2ULL           /* hi bits 2:0: 4-level table */

void vtd_ctx_attach(u64 ce[2], const u64 *root, u16 did)
{
    ce[0] = ((u64)(uintptr_t)root & CE_ADDR) | CE_P;
    ce[1] = CE_AW48 | ((u64)did << 8);
}

#define IRTE_P      (1ULL << 0)
#define IRTE_SVT_SID (1ULL << 18)           /* hi: verify the full source id */
#define RTE_KEEP    0x1A0FFULL              /* mask 16, trigger 15, polarity 13, vector 7:0 */
#define RTE_REMAP   (1ULL << 48)            /* interrupt format: remappable */

u64 vtd_ir_ioapic(u64 irte[2], u64 rte, u16 idx, u16 sid)
{
    irte[0] = IRTE_P | (((rte >> 11) & 1U) << 2) |     /* DM */
              (((rte >> 15) & 1U) << 4) |              /* TM */
              (((rte >> 8) & 7U) << 5) |               /* DLM */
              ((rte & 0xFFU) << 16) |                  /* vector */
              (((rte >> 56) & 0xFFU) << 40);           /* xAPIC DST: bits 15:8 of the field */
    irte[1] = (u64)sid | IRTE_SVT_SID;
    return (rte & RTE_KEEP) | RTE_REMAP | ((u64)(idx & 0x7FFFU) << 49) |
           ((u64)(idx >> 15) << 11);
}

#define MSI_IR_BASE 0xFEE00010ULL         /* bit 4: remappable format */

u64 vtd_ir_msi(u64 irte[2], u32 apic_id, u32 vector, u16 idx, u16 sid)
{
    /* the IRTE of a fixed, physical, edge, active-high, unmasked RTE */
    (void)vtd_ir_ioapic(irte, (u64)(vector & 0xFFU) | ((u64)(apic_id & 0xFFU) << 56), idx, sid);
    return MSI_IR_BASE | ((u64)(idx & 0x7FFFU) << 5) | ((u64)(idx >> 15) << 2);
}

static u16 rd16(const u8 *p) { return (u16)((u32)p[0] | ((u32)p[1] << 8)); }
static u32 rd32(const u8 *p) { return (u32)rd16(p) | ((u32)rd16(p + 2) << 16); }
static u64 rd64(const u8 *p) { return (u64)rd32(p) | ((u64)rd32(p + 4) << 32); }

#define DMAR_HDR        48U     /* SDT header 36, HAW 1, flags 1, reserved 10 */
#define DRHD_LEN        16U
#define DRHD_PCI_ALL    1U
#define DMAR_DRHD       0U
#define SCOPE_HDR       6U      /* type, length, flags, reserved, enumeration id, start bus */
#define SCOPE_PCI_DEV   1U
#define SCOPE_PCI_SUB   2U
#define SCOPE_IOAPIC    3U
#define PCI_HDR_TYPE    0x0EU
#define PCI_SEC_BUS     0x19U
#define PCI_SUB_BUS     0x1AU

/* Scope entry e's requester (VT-d 8.3.1): from its start bus, each hop of
 * its path but the last is a PCI-to-PCI bridge on the bus so far, whose
 * secondary bus is the next. -1: a hop is not a bridge, or one the
 * firmware has not numbered -- nothing is behind it; *stop is that hop. */
static int bdf_of(const u8 *e, u32 elen, u32 (*cfg_read_fn)(u16, u32, u32), u16 *stop)
{
    u32 bus = e[5];
    int rc = 0;

    for (u32 h = SCOPE_HDR; (rc == 0) && ((h + 2U) < elen); h += 2U) {
        u16 br = (u16)((bus << 8) | ((e[h] & 0x1FU) << 3) | (e[h + 1U] & 7U));

        bus = cfg_read_fn(br, PCI_SEC_BUS, 1U);
        if (((cfg_read_fn(br, PCI_HDR_TYPE, 1U) & 0x7FU) != 1U) || (bus == 0U) || (bus > 0xFFU)) {
            *stop = br;
            rc = -1;
        }
    }
    return (rc == 0) ? (int)((bus << 8) | ((e[elen - 2U] & 0x1FU) << 3) | (e[elen - 1U] & 7U)) : -1;
}

/* The DRHD's device scope [off, end) into d->s; 0, or -1 if malformed. */
static int scopes(const u8 *drhd, u32 off, u32 end, struct vtd_drhd *d,
                  u32 (*cfg_read_fn)(u16, u32, u32))
{
    int rc = 0;

    while ((rc == 0) && (off < end)) {
        const u8 *e = drhd + off;
        u32 elen = ((end - off) < 2U) ? 0U : e[1];
        int bdf;
        u16 stop = 0U;

        if ((elen < SCOPE_HDR) || (elen > (end - off))) {
            rc = -1;
        } else if ((e[0] == SCOPE_PCI_DEV) || (e[0] == SCOPE_PCI_SUB) || (e[0] == SCOPE_IOAPIC)) {
            bdf = (((elen - SCOPE_HDR) % 2U) == 0U) && (elen > SCOPE_HDR) ?
                  bdf_of(e, elen, cfg_read_fn, &stop) : -2;
            if ((bdf == -2) || ((bdf < 0) && (e[0] == SCOPE_IOAPIC))) {
                /* no whole path; or an I/O APIC's that names nothing --
                 * one is always there, and an IRTE checks its source id */
                rc = -1;
            } else if (bdf < 0) {
                /* a function's or bridge's scope behind a bridge that is
                 * not there: it covers nothing (uncovered() still refuses
                 * a unit missing one that is), said in case it does */
                printk("[hv] VT-d: DMAR scope from bus 0x%x left out: %x:%x.%u is not a numbered bridge\n",
                       (unsigned)e[5], (unsigned)(stop >> 8), (unsigned)((stop >> 3) & 0x1FU),
                       (unsigned)(stop & 7U));
            } else if (e[0] == SCOPE_IOAPIC) {
                d->ioapic_sid = (u16)bdf;
                d->n_ioapic++;
            } else if (d->n == VTD_SCOPE_MAX) {
                rc = -1;
            } else {
                d->s[d->n].type = e[0];
                d->s[d->n].bdf = (u16)bdf;
                d->n++;
            }
        } else {
            /* HPET, ACPI namespace: no DMA the hypervisor gives a guest,
             * no interrupt it takes */
        }
        off += elen;
    }
    return rc;
}

int vtd_dmar_parse(const u8 *dmar, struct vtd_drhd *out, u32 (*cfg_read_fn)(u16, u32, u32))
{
    u32 len = rd32(dmar + 4);
    u32 off = DMAR_HDR;
    bool found = false;
    int rc = 0;

    while ((rc == 0) && (off < len)) {
        const u8 *s = dmar + off;
        u32 slen = ((len - off) < 4U) ? 0U : rd16(s + 2);

        if ((slen < 4U) || (slen > (len - off))) {
            rc = -1;
        } else if (rd16(s) == DMAR_DRHD) {
            if (found || (slen < DRHD_LEN) || (rd16(s + 6) != 0U)) {
                rc = -1;
            } else {
                out->base = rd64(s + 8);
                out->all = (s[4] & DRHD_PCI_ALL) != 0U;
                out->n = 0U;
                out->n_ioapic = 0U;
                rc = scopes(s, DRHD_LEN, slen, out, cfg_read_fn);
                found = true;
            }
        } else {
            /* RMRR, ATSR, RHSA, ...: not used (see the spec) */
        }
        off += slen;
    }
    return ((rc == 0) && found && (out->base != 0U)) ? 0 : -1;
}

bool vtd_drhd_covers(const struct vtd_drhd *d, u16 bdf, u32 (*cfg_read_fn)(u16, u32, u32))
{
    bool hit = d->all;
    u32 bus = (u32)bdf >> 8U;

    for (u32 i = 0U; (i < d->n) && !hit; i++) {
        if (d->s[i].bdf == bdf) {
            hit = true;
        } else if (d->s[i].type == SCOPE_PCI_SUB) {
            u32 sec = cfg_read_fn(d->s[i].bdf, PCI_SEC_BUS, 1U);
            u32 sub = cfg_read_fn(d->s[i].bdf, PCI_SUB_BUS, 1U);

            hit = (sec != 0U) && (bus >= sec) && (bus <= sub);
        } else {
            /* a function, not this one */
        }
    }
    return hit;
}

void vtd_fault_decode(u64 lo, u64 hi, struct vtd_fault *out)
{
    out->f      = (hi >> 63) != 0U;
    out->write  = ((hi >> 62) & 1U) == 0U;      /* T: 1 is a read */
    out->reason = (u8)(hi >> 32);
    out->sid    = (u16)hi;
    out->addr   = lo & ~0xFFFULL;
    out->intr   = (out->reason & 0xF0U) == 0x20U;
    out->index  = (u16)(lo >> 48);          /* FI 63:48 of an interrupt fault */
}

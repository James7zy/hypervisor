/* SPDX-License-Identifier: GPL-2.0-only OR BSD-3-Clause */
#ifndef HV_HSM_IOEVENTFD_H
#define HV_HSM_IOEVENTFD_H

/*
 * HSM-010: the pure part of ioeventfd (ACRN drivers/virt/acrn/ioeventfd.c):
 * which registrations are valid, which collide, which guest write matches.
 * Kernel-free so the host test compiles it as it is: the includer supplies
 * bool, EINVAL and hsm_uapi.h.
 */
struct hsm_iofd_key {
    unsigned long long addr;
    unsigned long long data;
    unsigned int len;
    bool datamatch;
};

/* 0, or -EINVAL: a flag other than DATAMATCH / DEASSIGN (no port I/O), a
 * length other than 1/2/4/8, an address not aligned to it -- which also
 * keeps the range from wrapping -- or data wider than the length. */
static inline int hsm_ioeventfd_check(const struct hv_hsm_ioeventfd *a)
{
    if ((a->flags & ~(HV_HSM_IOEVENTFD_FLAG_DATAMATCH |
                      HV_HSM_IOEVENTFD_FLAG_DEASSIGN)) != 0U ||
        (a->len != 1U && a->len != 2U && a->len != 4U && a->len != 8U) ||
        (a->addr & (a->len - 1U)) != 0ULL ||
        ((a->flags & HV_HSM_IOEVENTFD_FLAG_DATAMATCH) && a->len < 8U &&
         (a->data >> (8U * a->len)) != 0ULL))
        return -EINVAL;
    return 0;
}

/* One address unless both match data and the data differ (ACRN's rule
 * without its "same eventfd": a second eventfd there would never fire). */
static inline bool hsm_ioeventfd_conflict(const struct hsm_iofd_key *p,
                                          const struct hsm_iofd_key *q)
{
    return p->addr == q->addr &&
           (!p->datamatch || !q->datamatch || p->data == q->data);
}

/* A guest MMIO write of `size` bytes of `value` at `addr` (ACRN's match). */
static inline bool hsm_ioeventfd_match(const struct hsm_iofd_key *p,
                                       unsigned long long addr,
                                       unsigned long long size,
                                       unsigned long long value)
{
    return p->addr == addr && size <= p->len &&
           (!p->datamatch || p->data == value);
}

#endif /* HV_HSM_IOEVENTFD_H */

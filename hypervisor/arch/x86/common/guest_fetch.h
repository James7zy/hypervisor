/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_GUEST_FETCH_H
#define X86_GUEST_FETCH_H

/*
 * Read a guest's instruction bytes by its linear address (HV-053): TCG has
 * no DecodeAssists, so MMIO decode walks the guest's own page tables.
 * HV-024/x86: MOVS's guest-RAM operand is translated here too. Pure C
 * over a guest-physical read callback; the host test drives it.
 */
#include <types.h>

struct x86_paging {
    u64 cr0, cr3, cr4, efer;
};

/* Copy n bytes of guest-physical memory at gpa (never across a 4 KB page);
 * false if they are not readable RAM. */
typedef bool (*x86_gpa_read_t)(void *ctx, u64 gpa, void *dst, u32 n);

/* Linear -> guest physical: paging off, or four-level long-mode paging
 * with 1 GB, 2 MB and 4 KB leaves; false if not present or if a level
 * forbids the access (a user one, a write). An instruction fetch checks
 * neither: the guest has just run it, so its own checks have passed. */
bool x86_gla2gpa(const struct x86_paging *pg, x86_gpa_read_t rd, void *ctx,
                 u64 gla, bool write, bool user, u64 *gpa);
/* Up to `max` bytes at linear address gla into buf, page by page: paging
 * off, or four-level long-mode paging with 1 GB, 2 MB and 4 KB leaves.
 * Stops at the first byte it cannot translate or read; the count read. */
u32 x86_insn_fetch(const struct x86_paging *pg, x86_gpa_read_t rd, void *ctx,
                   u64 gla, u8 *buf, u32 max);

#endif /* X86_GUEST_FETCH_H */

/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_LAUNCH_H
#define DM_LAUNCH_H

#include <stddef.h>
#include <stdint.h>
#include "vmmapi.h"

/*
 * ADR-0038 / ADR-0039 acceptance: the smallest guest that proves a launched
 * VM runs on the RAM this DM gave it and finds the DM's device tree at x0.
 * Writes into out[] the AArch64 code that stores the 4 bytes at [x0] at
 * guest-physical `addr`, then `magic` (8 bytes, aligned) at addr + 8, and
 * spins; returns the number of instruction words (at most 14).
 */
#define LAUNCH_STUB_WORDS 14
size_t launch_stub(uint32_t out[LAUNCH_STUB_WORDS], uint64_t addr, uint64_t magic);

/* Create ctx->vmid, give it ctx->ram_size bytes at ctx->ram_gpa, put the
 * stub at the kernel entry and our device tree at the DTB address
 * (guest_layout.h), start it, wait (5 s at most) for the magic at the last
 * 8 bytes and check the word before it is the FDT magic, then pause, wait
 * for quiescence and destroy. 0 when all of it worked; one line per step
 * on stdout. */
int launch_test(struct vmctx *ctx);

#endif /* DM_LAUNCH_H */

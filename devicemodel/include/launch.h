/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_LAUNCH_H
#define DM_LAUNCH_H

#include <stddef.h>
#include <stdint.h>
#include "vmmapi.h"

/*
 * ADR-0038 acceptance (DM-004/common): the smallest guest that proves a
 * launched VM runs on the RAM this DM gave it. Writes into out[] the
 * AArch64 code that stores `magic` (8 bytes, aligned) at guest-physical
 * `addr` and spins; returns the number of instruction words (at most 11).
 */
#define LAUNCH_STUB_WORDS 12
size_t launch_stub(uint32_t out[LAUNCH_STUB_WORDS], uint64_t addr, uint64_t magic);

/* Create ctx->vmid, give it ctx->ram_size bytes at ctx->ram_gpa, put the
 * stub at `entry`, start it, wait (5 s at most) for the magic at the last 8
 * bytes, then pause, wait for quiescence and destroy. 0 when all of it
 * worked; one line per step on stdout. */
int launch_test(struct vmctx *ctx, uint64_t entry);

#endif /* DM_LAUNCH_H */

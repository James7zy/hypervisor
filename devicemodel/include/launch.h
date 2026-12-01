/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_LAUNCH_H
#define DM_LAUNCH_H

#include <stddef.h>
#include <signal.h>
#include <stdint.h>
#include "vmmapi.h"

/*
 * ADR-0038 / ADR-0039 acceptance: the smallest guest that proves a launched
 * VM runs on the RAM this DM gave it and finds the DM's device tree at x0.
 * Writes into out[] the AArch64 code that stores the 4 bytes at [x0] at
 * guest-physical `addr`, then `magic` (8 bytes, aligned) at addr + 8, and
 * spins; returns the number of instruction words (at most 17). It first
 * reads the PL011's UARTIFLS with a post-indexed load (ISV=0), so the
 * hypervisor has to fetch that instruction from the DM-supplied RAM.
 */
#define LAUNCH_STUB_WORDS 17
size_t launch_stub(uint32_t out[LAUNCH_STUB_WORDS], uint64_t addr, uint64_t magic);

/* Create ctx->vmid, give it ctx->ram_size bytes at ctx->ram_gpa, put the
 * stub at the kernel entry and our device tree at the DTB address
 * (guest_layout.h), start it, wait (5 s at most) for the magic at the last
 * 8 bytes and check the word before it is the FDT magic, then pause, wait
 * for quiescence and destroy. 0 when all of it worked; one line per step
 * on stdout. */
int launch_test(struct vmctx *ctx);

/* DM-002/ARM: an arm64 Image header (Documentation/arm64/booting.rst) that
 * fits this layout: magic, little-endian, image_size set, text_offset
 * matching the slot's entry. *span is what it occupies once running
 * (bss included); 0, -EINVAL, or -EFBIG if it would reach the DTB. */
#define IMAGE_HDR_SIZE 64
int image_check(const uint8_t *hdr, size_t file_len, uint64_t *span);

/* Create the VM, load the Image (and the ramdisk) at the layout's
 * addresses, build its device tree with bootargs and a virtio-mmio node
 * per line taken in ctx->irqs, start it, and run until *stop -- serving
 * io_reqs into *st when there are devices (st must then be given); then
 * pause to quiescence and destroy. 0 when all of it worked. */
struct dm_stats;
int launch_boot(struct vmctx *ctx, const char *kernel, const char *ramdisk,
                const char *bootargs, struct dm_stats *st, volatile sig_atomic_t *stop);

#endif /* DM_LAUNCH_H */

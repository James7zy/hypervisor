/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_LAUNCH_H
#define DM_LAUNCH_H

#include <stddef.h>
#include <signal.h>
#include <stdint.h>
#include "vmmapi.h"

/* arm64 only (arch/arm64/launch.c; x86 answers -EOPNOTSUPP):
 * ADR-0038 / ADR-0039 acceptance: the smallest guest that proves a launched
 * VM runs on the RAM this DM gave it and finds the DM's device tree at x0.
 * Writes into out[] the AArch64 code that stores the 4 bytes at [x0] at
 * guest-physical `addr`, then `magic` (8 bytes, aligned) at addr + 8, and
 * spins; returns the number of instruction words (at most 23). It first
 * reads the PL011's UARTIFLS with a post-indexed load (ISV=0), so the
 * hypervisor has to fetch that instruction from the DM-supplied RAM.
 * with `dev` (an assigned platform device's base, 0 none) it
 * also stores the 32-bit word at dev + 0xFE0 (AMBA PeripheralID0) at
 * addr + 4, before the magic.
 */
#define LAUNCH_STUB_WORDS 23
size_t launch_stub(uint32_t out[LAUNCH_STUB_WORDS], uint64_t addr, uint64_t magic, uint64_t dev);

/* Create ctx->vmid, give it ctx->ram_size bytes at ctx->ram_gpa, put the
 * stub at the kernel entry and our device tree at the DTB address
 * (guest_layout.h), start it, wait (5 s at most) for the magic at the last
 * 8 bytes and check the word before it is the FDT magic (and print the
 * word ctx->pt_dev[0] answered), then pause, wait for quiescence and destroy. 0 when all of it worked; one line per step
 * on stdout. */
int launch_test(struct vmctx *ctx);

/* arm64 only. An arm64 Image header (Documentation/arm64/booting.rst) that
 * fits this layout: magic, little-endian, image_size set, text_offset
 * matching the slot's entry. *span is what it occupies once running
 * (bss included); 0, -EINVAL, or -EFBIG if it would reach the DTB. */
#define IMAGE_HDR_SIZE 64
int image_check(const uint8_t *hdr, size_t file_len, uint64_t *span);

/* Create the VM, load the Image (and the ramdisk) at the layout's
 * addresses, build its device tree with bootargs and a virtio-mmio node
 * per line taken in ctx->irqs, start it, and run until *stop -- serving
 * io_reqs into *st when there are devices (st must then be given); then
 * pause to quiescence and destroy. 0 when all of it worked. A
 * real-time VM (ctx->rtvm) still running at *stop is left running, one
 * reset by another process is destroyed. */
struct dm_stats;
int launch_boot(struct vmctx *ctx, const char *kernel, const char *ramdisk,
                const char *bootargs, struct dm_stats *st, volatile sig_atomic_t *stop);

/* x86 only: the value of the last tsc_early_khz= token in a command
 * line, 0 if none -- the TSC rate the hypervisor gave the Service VM. */
uint64_t cmdline_tsc_khz(const char *line);
extern const char *launch_cmdline_path;    /* "/proc/cmdline"; the host test's file */

/* The arch's half (arch/<arch>/launch.c), a link-time strategy as the
 * hypervisor's arch/ split: whether ctx fits the arch's guest layout (0 or
 * -EINVAL; serving: someone serves its devices' io_reqs), and putting the
 * kernel, the ramdisk and what the boot protocol needs into its RAM --
 * *klen, *rlen the file sizes, *span what the kernel occupies running; one
 * line per failure. */
int guest_check(const struct vmctx *ctx, int serving);
/* pt INTx: the host interrupt the board wires INTA of PCI function `bdf`
 * to, and the guest line the guest's tables route it to (x86 GSIs, arm64
 * INTIDs); -EINVAL when the layout has none for it; -ENOENT when the
 * function goes without INTx (arm64, behind a root port --
 * the guest sees it elsewhere; MSI only).
 * shortcut: INTA -- the Service VM cannot read the function's Interrupt
 * Pin (the hypervisor owns its configuration space); have HC_DEV_ASSIGN
 * report the pin when a passed-through function uses INTB-INTD. */
int guest_pt_intx(uint64_t bdf, uint32_t *host, uint32_t *virq);
int guest_load(struct vmctx *ctx, const char *kernel, const char *ramdisk,
               const char *bootargs, size_t *klen, size_t *rlen, uint64_t *span);

/* The core's helpers for the arch's half: [gpa, gpa + len) in the VM's RAM
 * without wrapping; a monotonic clock in seconds; create the VM,
 * registered for its power events (ctx->evfd), with its RAM (one line per
 * failure); pause to quiescence if it runs, destroy and hand the RAM back
 * (rc kept unless 0), or -ESTALE with the VM left alone if it is another's
 * by now; ask that, before a START: 0 ours, 1 lost, else no more
 * registration -- launch_stop either way; read a regular file into RAM at
 * gpa, at most max bytes. */
int launch_addr_ok(const struct vmctx *ctx, uint64_t gpa, size_t len);
double launch_now(void);
int launch_create(struct vmctx *ctx);
/* --pt DEV: one more device for launch_create; -EINVAL not a number or
 * 0, -EEXIST given already, -E2BIG DM_PT_MAX given. */
int launch_pt_add(struct vmctx *ctx, const char *dev);
int launch_stop(struct vmctx *ctx, int rc);
int launch_lost(struct vmctx *ctx);
int launch_load_file(struct vmctx *ctx, const char *path, uint64_t gpa, uint64_t max,
                     size_t *len);

/* --reclaim: take back a post-launched VM whose device model died --
 * refused while a model holds its lifeline registration; else attach to
 * its consumer, pause it, serve what it is owed and stop, wait for
 * quiescence, destroy it, so the HSM unpins its RAM. 0 once destroyed;
 * one line per step or refusal (`ver` is the HSM's ABI, for the attach
 * line). A failure frees nothing and can be retried. */
int launch_reclaim(struct vmctx *ctx, unsigned int ver);

#endif /* DM_LAUNCH_H */

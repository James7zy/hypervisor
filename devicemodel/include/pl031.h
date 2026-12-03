/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_PL031_H
#define DM_PL031_H

/* DM-015/ARM: the wallclock of the VM the DM boots -- an ARM PL031 RTC
 * (DDI 0224) whose counter is the Service VM's CLOCK_REALTIME seconds plus
 * an offset the guest sets through RTCLR. The offset lives in this DM
 * process, so it is per VM and the Service VM's clock is never written.
 * No alarm interrupt: RTCRIS and RTCMIS read 0. */
#include <stdint.h>

#define PL031_WINDOW 0x1000U

struct pl031 {
    uint64_t ipa;           /* register window in the guest */
    uint32_t offset;        /* counter - host seconds, modulo 2^32 */
    uint32_t mr, lr, imsc;
};

/* The register at off (32-bit, aligned) when the host clock reads now. */
uint32_t pl031_read(const struct pl031 *s, uint64_t off, uint32_t now);
void pl031_write(struct pl031 *s, uint64_t off, uint32_t v, uint32_t now);

/* Register the RTC's window at ipa: 0 or a register_mem() error. */
int pl031_init(uint64_t ipa);

#endif /* DM_PL031_H */

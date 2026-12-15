/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_VRTC_H
#define DM_VRTC_H

/* the wallclock of the x86 VM the DM boots -- an MC146818 CMOS
 * RTC at ports 0x70 (index) and 0x71 (data), as pl031.h on arm64: the
 * Service VM's CLOCK_REALTIME seconds plus an offset the guest sets by
 * writing the time. The offset lives in this DM process, so it is per VM
 * and the Service VM's clock is never written. Registers A-D, the
 * century at 0x32 and NVRAM; no alarm, periodic or update interrupt. */
#include <stdint.h>
#include <time.h>

#define VRTC_PORT 0x70

struct vrtc {
    int64_t offset;     /* guest seconds - host seconds */
    struct tm set;      /* the time as written while register B's SET is on */
    uint8_t index;      /* the register port 0x70 selected, NMI bit dropped */
    uint8_t reg[128];   /* A, B, the alarms and NVRAM as written */
};

/* Power-on state: the host's time, A 0x26, B 0x02 (24 hour, BCD). */
void vrtc_reset(struct vrtc *s);
/* A byte at port VRTC_PORT or VRTC_PORT + 1 when the host clock reads now. */
uint8_t vrtc_read(const struct vrtc *s, int port, time_t now);
void vrtc_write(struct vrtc *s, int port, uint8_t v, time_t now);

/* Reset this VM's RTC and register its ports: 0 or a register_inout() error. */
int vrtc_init(void);

#endif /* DM_VRTC_H */

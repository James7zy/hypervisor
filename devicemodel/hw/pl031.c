/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-015/ARM: PL031 RTC (see pl031.h; register model as xvisor's
 * emulators/rtc/pl031.c, counter from the host clock instead of a timer). */
#include <time.h>
#include "mem.h"
#include "pl031.h"

#define RTCDR   0x000
#define RTCMR   0x004
#define RTCLR   0x008
#define RTCCR   0x00C
#define RTCIMSC 0x010
#define RTCID   0xFE0   /* PeriphID0-3, PCellID0-3 */

uint32_t pl031_read(const struct pl031 *s, uint64_t off, uint32_t now)
{
    static const uint8_t id[8] = { 0x31, 0x10, 0x14, 0x00, 0x0D, 0xF0, 0x05, 0xB1 };

    if (off >= RTCID && off < PL031_WINDOW)
        return id[(off - RTCID) / 4];
    switch (off) {
    case RTCDR:   return now + s->offset;
    case RTCMR:   return s->mr;
    case RTCLR:   return s->lr;     /* the last value loaded, as the TRM says */
    case RTCCR:   return 1;         /* always counting: the start bit is set */
    case RTCIMSC: return s->imsc;
    default:      return 0;         /* RTCRIS, RTCMIS: no alarm; RTCICR, reserved */
    }
}

void pl031_write(struct pl031 *s, uint64_t off, uint32_t v, uint32_t now)
{
    switch (off) {
    case RTCMR:   s->mr = v; break;
    case RTCLR:   s->lr = v; s->offset = v - now; break;
    case RTCIMSC: s->imsc = v & 1U; break;
    default:      break;    /* RTCDR and the status registers are read-only;
                             * RTCCR's start bit cannot be cleared; RTCICR has
                             * nothing to clear */
    }
}

static int pl031_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                        int size, uint64_t *val, void *arg1, long arg2)
{
    struct pl031 *s = arg1;
    uint64_t off = addr - s->ipa;
    uint32_t now = (uint32_t)time(NULL);

    (void)ctx; (void)vcpu; (void)arg2;
    /* As virtio-mmio: registers are 32-bit and aligned; anything else reads
     * 0 and writes nothing. */
    if (size != 4 || (off & 3) != 0) {
        if (dir == MEM_F_READ)
            *val = 0;
        return 0;
    }
    if (dir == MEM_F_READ)
        *val = pl031_read(s, off, now);
    else
        pl031_write(s, off, (uint32_t)*val, now);
    return 0;
}

int pl031_init(uint64_t ipa)
{
    /* One DM process serves one VM: this is that VM's RTC. */
    static struct pl031 rtc;
    const struct mem_range r = { .name = "pl031", .flags = MEM_F_RW,
                                 .handler = pl031_access, .arg1 = &rtc,
                                 .base = ipa, .size = PL031_WINDOW };
    int rc = register_mem(&r);

    if (rc == 0)
        rtc.ipa = ipa;
    return rc;
}

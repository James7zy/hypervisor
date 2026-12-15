/* SPDX-License-Identifier: BSD-3-Clause */
/* MC146818 CMOS RTC (see vrtc.h; registers as ACRN's vrtc.c, the
 * time from the host clock plus an offset as pl031.c). */
#include <string.h>
#include "inout.h"
#include "vrtc.h"

#define REG_A    0x0A
#define REG_B    0x0B
#define REG_C    0x0C
#define REG_D    0x0D
#define CENTURY  0x32
#define A_UIP    0x80   /* update in progress: never */
#define B_SET    0x80   /* the guest is setting the time: hold it */
#define B_BINARY 0x04
#define B_24H    0x02
#define HOUR_PM  0x80   /* 12-hour mode */
#define D_VRT    0x80   /* valid RAM and time */

static int is_time(uint8_t r)
{
    return r == 0x00 || r == 0x02 || r == 0x04 || r == 0x06 || r == 0x07 || r == 0x08 ||
           r == 0x09 || r == CENTURY;
}

static struct tm current(const struct vrtc *s, time_t now)
{
    time_t t = now + (time_t)s->offset;
    struct tm tm;

    if (s->reg[REG_B] & B_SET)
        return s->set;
    gmtime_r(&t, &tm);
    return tm;
}

static uint8_t enc(const struct vrtc *s, int v)
{
    return (s->reg[REG_B] & B_BINARY) ? (uint8_t)v : (uint8_t)((v / 10) << 4 | v % 10);
}

static int dec(const struct vrtc *s, uint8_t v)
{
    return (s->reg[REG_B] & B_BINARY) ? v : (v >> 4) * 10 + (v & 0xF);
}

static uint8_t time_read(const struct vrtc *s, uint8_t r, const struct tm *tm)
{
    int h = tm->tm_hour, year = tm->tm_year + 1900;

    switch (r) {
    case 0x00: return enc(s, tm->tm_sec);
    case 0x02: return enc(s, tm->tm_min);
    case 0x04:
        if (s->reg[REG_B] & B_24H)
            return enc(s, h);
        return enc(s, h % 12 == 0 ? 12 : h % 12) | (h >= 12 ? HOUR_PM : 0);
    case 0x06: return enc(s, tm->tm_wday + 1);     /* Sunday is 1 */
    case 0x07: return enc(s, tm->tm_mday);
    case 0x08: return enc(s, tm->tm_mon + 1);
    case 0x09: return enc(s, year % 100);
    default:   return enc(s, year / 100);           /* CENTURY */
    }
}

static void time_write(const struct vrtc *s, uint8_t r, uint8_t v, struct tm *tm)
{
    int year = tm->tm_year + 1900;

    switch (r) {
    case 0x00: tm->tm_sec = dec(s, v); break;
    case 0x02: tm->tm_min = dec(s, v); break;
    case 0x04:
        if (s->reg[REG_B] & B_24H)
            tm->tm_hour = dec(s, v);
        else
            tm->tm_hour = dec(s, v & ~HOUR_PM) % 12 + ((v & HOUR_PM) ? 12 : 0);
        break;
    case 0x07: tm->tm_mday = dec(s, v); break;
    case 0x08: tm->tm_mon = dec(s, v) - 1; break;
    case 0x09: tm->tm_year = year / 100 * 100 + dec(s, v) - 1900; break;
    case CENTURY: tm->tm_year = dec(s, v) * 100 + year % 100 - 1900; break;
    default:   break;                               /* the weekday is the date's */
    }
}

/* As pl031's RTCLR: the time written becomes an offset to the host's. */
static void commit(struct vrtc *s, struct tm *tm, time_t now)
{
    tm->tm_isdst = 0;
    s->offset = (int64_t)(timegm(tm) - now);
}

void vrtc_reset(struct vrtc *s)
{
    memset(s, 0, sizeof(*s));
    s->reg[REG_A] = 0x26;   /* 32.768 kHz divider, 1024 Hz */
    s->reg[REG_B] = B_24H;
}

uint8_t vrtc_read(const struct vrtc *s, int port, time_t now)
{
    uint8_t r = s->index;

    if (port == VRTC_PORT)
        return 0xFF;        /* write-only */
    if (is_time(r)) {
        struct tm tm = current(s, now);

        return time_read(s, r, &tm);
    }
    switch (r) {
    case REG_C: return 0;   /* no interrupt is ever pending */
    case REG_D: return D_VRT;
    default:    return s->reg[r];
    }
}

void vrtc_write(struct vrtc *s, int port, uint8_t v, time_t now)
{
    uint8_t r = s->index;

    if (port == VRTC_PORT) {
        s->index = v & 0x7F;    /* bit 7 masks the NMI: no NMI here */
        return;
    }
    if (is_time(r)) {
        struct tm tm = current(s, now);

        if (s->reg[REG_B] & B_SET) {
            time_write(s, r, v, &s->set);
        } else {
            time_write(s, r, v, &tm);
            commit(s, &tm, now);
        }
        return;
    }
    switch (r) {
    case REG_A: s->reg[REG_A] = v & ~A_UIP; break;
    case REG_B:
        if (!(s->reg[REG_B] & B_SET) && (v & B_SET))
            s->set = current(s, now);           /* hold the time while it is set */
        else if ((s->reg[REG_B] & B_SET) && !(v & B_SET))
            commit(s, &s->set, now);
        s->reg[REG_B] = v;
        break;
    default:    s->reg[r] = v; break;   /* C and D read as constants */
    }
}

static int vrtc_io(struct vmctx *ctx, int vcpu, int in, int port, int bytes, uint32_t *eax, void *arg)
{
    struct vrtc *s = arg;
    time_t now = time(NULL);

    (void)ctx; (void)vcpu;
    /* the registers are bytes: a wider access reads all ones, writes nothing. */
    if (bytes != 1) {
        if (in)
            *eax = 0xFFFFFFFFU;
        return 0;
    }
    if (in)
        *eax = vrtc_read(s, port, now);
    else
        vrtc_write(s, port, (uint8_t)*eax, now);
    return 0;
}

int vrtc_init(void)
{
    /* One DM process serves one VM: this is that VM's RTC. */
    static struct vrtc rtc;
    static const struct inout_port p = {
        "rtc", VRTC_PORT, 2, IOPORT_F_INOUT, vrtc_io, &rtc,
    };
    int rc = register_inout(&p);

    if (rc == 0)
        vrtc_reset(&rtc);
    return rc;
}

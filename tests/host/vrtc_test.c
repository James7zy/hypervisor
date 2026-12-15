/* SPDX-License-Identifier: BSD-3-Clause */
/* the x86 guest's MC146818 CMOS RTC at fixed host times -- the
 * index port, BCD and binary, 12 and 24 hour, the century, the status
 * registers, writes as an offset (pl031's semantics) -- then the device
 * through the DM's port I/O table. */
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include "host_test.h"
#include "inout.h"
#include "vrtc.h"

int tests_run;
int tests_failed;

#define IDX  0x70
#define DATA 0x71
/* Wednesday 2026-12-16 21:07:05 UTC */
#define NOW  1797455225LL

static uint8_t rd(struct vrtc *s, uint8_t reg, time_t now)
{
    vrtc_write(s, IDX, reg, now);
    return vrtc_read(s, DATA, now);
}

static void wr(struct vrtc *s, uint8_t reg, uint8_t v, time_t now)
{
    vrtc_write(s, IDX, reg, now);
    vrtc_write(s, DATA, v, now);
}

/* seconds, minutes, hours, weekday, day, month, year, century */
static int time_is(struct vrtc *s, time_t now, const uint8_t want[8])
{
    static const uint8_t regs[8] = { 0x00, 0x02, 0x04, 0x06, 0x07, 0x08, 0x09, 0x32 };
    int ok = 1;

    for (unsigned int i = 0; i < 8; i++)
        ok = ok && rd(s, regs[i], now) == want[i];
    return ok;
}

static void test_defaults(void)
{
    struct vrtc s;

    vrtc_reset(&s);
    /* A: 32.768 kHz divider, 1024 Hz rate, never update-in-progress;
     * B: 24 hour, BCD, no interrupts; C: nothing pending; D: valid RAM and time. */
    TEST_ASSERT(rd(&s, 0x0A, NOW) == 0x26 && rd(&s, 0x0B, NOW) == 0x02);
    TEST_ASSERT(rd(&s, 0x0C, NOW) == 0x00 && rd(&s, 0x0D, NOW) == 0x80);
    /* Out of reset the time is the host's, BCD, 24 hour; Sunday is 1. */
    static const uint8_t bcd[8] = { 0x05, 0x07, 0x21, 0x04, 0x16, 0x12, 0x26, 0x20 };
    TEST_ASSERT(time_is(&s, NOW, bcd));
    /* the index port is write-only: it reads like an empty port. */
    TEST_ASSERT(vrtc_read(&s, IDX, NOW) == 0xFF);
}

static void test_formats(void)
{
    struct vrtc s;

    vrtc_reset(&s);
    /* B's DM bit: binary. */
    wr(&s, 0x0B, 0x06, NOW);
    static const uint8_t bin[8] = { 5, 7, 21, 4, 16, 12, 26, 20 };
    TEST_ASSERT(time_is(&s, NOW, bin));
    /* 12 hour: 21:07 is 9 PM, the PM flag in bit 7, BCD or binary. */
    wr(&s, 0x0B, 0x00, NOW);
    TEST_ASSERT(rd(&s, 0x04, NOW) == 0x89);
    wr(&s, 0x0B, 0x04, NOW);
    TEST_ASSERT(rd(&s, 0x04, NOW) == 0x89);
    /* midnight is 12 AM, noon 12 PM; 11 AM has no flag. 10:00 binary is 10. */
    const time_t midnight = NOW - 21 * 3600 - 7 * 60;
    wr(&s, 0x0B, 0x00, NOW);
    TEST_ASSERT(rd(&s, 0x04, midnight) == 0x12 && rd(&s, 0x04, midnight + 12 * 3600) == 0x92);
    TEST_ASSERT(rd(&s, 0x04, midnight + 11 * 3600) == 0x11);
    wr(&s, 0x0B, 0x04, NOW);
    TEST_ASSERT(rd(&s, 0x04, midnight + 10 * 3600) == 10 && rd(&s, 0x04, midnight + 22 * 3600) == 0x8A);
    /* The 12/24 and DM bits only change how the time reads, not the time. */
    wr(&s, 0x0B, 0x02, NOW);
    static const uint8_t bcd[8] = { 0x05, 0x07, 0x21, 0x04, 0x16, 0x12, 0x26, 0x20 };
    TEST_ASSERT(time_is(&s, NOW, bcd));
}

static void test_index(void)
{
    struct vrtc s;

    vrtc_reset(&s);
    /* Bit 7 of the index is the NMI mask: it selects nothing. */
    vrtc_write(&s, IDX, 0x80 | 0x0D, NOW);
    TEST_ASSERT(vrtc_read(&s, DATA, NOW) == 0x80);
    vrtc_write(&s, IDX, 0x80 | 0x0A, NOW);
    TEST_ASSERT(vrtc_read(&s, DATA, NOW) == 0x26);
    /* The index stays until written again: two reads, one register. */
    TEST_ASSERT(vrtc_read(&s, DATA, NOW) == 0x26);
    /* NVRAM: 0x0E-0x7F hold what is written, the last as 0xFF's. */
    wr(&s, 0x40, 0x5A, NOW);
    wr(&s, 0xFF, 0xC3, NOW);
    TEST_ASSERT(rd(&s, 0x40, NOW) == 0x5A && rd(&s, 0x7F, NOW) == 0xC3 && rd(&s, 0x0E, NOW) == 0);
    /* the alarm registers too; no alarm ever fires (C stays 0). */
    wr(&s, 0x01, 0x30, NOW);
    TEST_ASSERT(rd(&s, 0x01, NOW) == 0x30 && rd(&s, 0x0C, NOW + 3600) == 0);
    /* NVRAM and alarm writes leave the time alone. */
    static const uint8_t bcd[8] = { 0x05, 0x07, 0x21, 0x04, 0x16, 0x12, 0x26, 0x20 };
    TEST_ASSERT(time_is(&s, NOW, bcd));
}

static void test_status(void)
{
    struct vrtc s;

    vrtc_reset(&s);
    /* A's UIP (bit 7) is read-only and stays 0; its other bits hold. */
    wr(&s, 0x0A, 0xA0, NOW);
    TEST_ASSERT(rd(&s, 0x0A, NOW) == 0x20);
    /* C and D are read-only. */
    wr(&s, 0x0C, 0xF0, NOW);
    wr(&s, 0x0D, 0x00, NOW);
    TEST_ASSERT(rd(&s, 0x0C, NOW) == 0x00 && rd(&s, 0x0D, NOW) == 0x80);
    /* B holds its interrupt-enable bits (no interrupt is ever raised). */
    wr(&s, 0x0B, 0x72, NOW);
    TEST_ASSERT(rd(&s, 0x0B, NOW) == 0x72 && rd(&s, 0x0C, NOW + 1) == 0x00);
}

/* As pl031's RTCLR: a time write moves this VM's clock by an
 * offset to the host's, which it then follows. */
static void test_set(void)
{
    struct vrtc s;

    vrtc_reset(&s);
    /* Linux's mc146818_set_time: SET, then the fields, then SET clear. */
    wr(&s, 0x0B, 0x82, NOW);
    wr(&s, 0x00, 0x30, NOW);
    wr(&s, 0x02, 0x45, NOW);
    wr(&s, 0x04, 0x08, NOW);
    wr(&s, 0x07, 0x29, NOW);        /* kept as written until SET clears: Feb 29 before the year */
    wr(&s, 0x08, 0x02, NOW);
    wr(&s, 0x09, 0x28, NOW);
    /* While SET is on the clock reads what was written, not moving. */
    TEST_ASSERT(rd(&s, 0x00, NOW + 5) == 0x30 && rd(&s, 0x08, NOW + 5) == 0x02);
    wr(&s, 0x0B, 0x02, NOW + 5);
    /* 2028-02-29 08:45:30 is a Tuesday (3); 7 s on, it reads :37. */
    static const uint8_t set[8] = { 0x37, 0x45, 0x08, 0x03, 0x29, 0x02, 0x28, 0x20 };
    TEST_ASSERT(time_is(&s, NOW + 12, set));
    /* The weekday is the date's: a written one is ignored. */
    wr(&s, 0x0B, 0x82, NOW + 12);
    wr(&s, 0x06, 0x07, NOW + 12);
    wr(&s, 0x0B, 0x02, NOW + 12);
    TEST_ASSERT(time_is(&s, NOW + 12, set));
    /* The century register: 2128. */
    wr(&s, 0x0B, 0x82, NOW + 12);
    wr(&s, 0x32, 0x21, NOW + 12);
    wr(&s, 0x0B, 0x02, NOW + 12);
    TEST_ASSERT(rd(&s, 0x09, NOW + 12) == 0x28 && rd(&s, 0x32, NOW + 12) == 0x21 &&
                rd(&s, 0x07, NOW + 12) == 0x29 && rd(&s, 0x08, NOW + 12) == 0x02);
    /* A year written alone keeps the century: 2129, not 2029. */
    wr(&s, 0x09, 0x29, NOW + 12);
    TEST_ASSERT(rd(&s, 0x09, NOW + 12) == 0x29 && rd(&s, 0x32, NOW + 12) == 0x21);
    /* Binary, 12 hour: 3 PM. */
    vrtc_reset(&s);
    wr(&s, 0x0B, 0x84, NOW);
    wr(&s, 0x04, 0x80 | 3, NOW);
    wr(&s, 0x0B, 0x06, NOW);
    TEST_ASSERT(rd(&s, 0x04, NOW) == 15 && rd(&s, 0x02, NOW) == 7 && rd(&s, 0x07, NOW) == 16);
    /* 12 AM, BCD, is hour 0. */
    wr(&s, 0x0B, 0x80, NOW);
    wr(&s, 0x04, 0x12, NOW);
    wr(&s, 0x0B, 0x02, NOW);
    TEST_ASSERT(rd(&s, 0x04, NOW) == 0x00);
    /* Without SET a field write lands at once: minutes 07 -> 50. */
    vrtc_reset(&s);
    wr(&s, 0x02, 0x50, NOW);
    TEST_ASSERT(rd(&s, 0x02, NOW + 60) == 0x51 && rd(&s, 0x04, NOW + 60) == 0x21);
    /* A reset goes back to the host's clock. */
    vrtc_reset(&s);
    TEST_ASSERT(rd(&s, 0x02, NOW) == 0x07);
}

/* the device as the guest reaches it: ports 0x70-0x71 in the DM's table. */
static int pio(int write, int port, int bytes, uint32_t val, uint64_t *out)
{
    struct hv_hsm_io_req r = {
        .dir = write ? HV_HSM_IO_DIR_WRITE : HV_HSM_IO_DIR_READ,
        .addr = (uint64_t)port, .size = (uint64_t)bytes, .value = val,
        .type = HV_HSM_IO_TYPE_PORTIO,
    };
    int rc = emulate_inout(NULL, &r);

    if (out)
        *out = r.value;
    return rc;
}

static void test_ports(void)
{
    uint64_t v = 0;

    TEST_ASSERT(vrtc_init() == 0);
    TEST_ASSERT(vrtc_init() == -EEXIST);               /* one RTC per VM */
    TEST_ASSERT(pio(1, IDX, 1, 0x8D, NULL) == 0 && pio(0, DATA, 1, 0, &v) == 0 && v == 0x80);
    /* the host's clock, not 1970: the century register reads 20. */
    TEST_ASSERT(pio(1, IDX, 1, 0x32, NULL) == 0 && pio(0, DATA, 1, 0, &v) == 0 && v == 0x20);
    /* a wider access is not a register: all ones, writes dropped. */
    TEST_ASSERT(pio(0, IDX, 2, 0, &v) == 0 && v == 0xFFFF);
    TEST_ASSERT(pio(1, IDX, 2, 0x0A0B, NULL) == 0 && pio(0, DATA, 1, 0, &v) == 0 && v == 0x20);
    /* nor the next port. */
    TEST_ASSERT(pio(0, 0x72, 1, 0, &v) == -ESRCH);
}

int main(void)
{
    test_defaults();
    test_formats();
    test_index();
    test_status();
    test_set();
    test_ports();
    printf("vrtc %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

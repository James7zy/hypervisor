/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * vgpio: VM2's end of the Linux gate's virtio-gpio check (DM-022), on the
 * gpiochip character device (v1 uAPI: the cross sysroot's headers are 4.20).
 * The gate kernel has no GPIO_SYSFS (it needs EXPERT) and busybox no gpio
 * applets.
 *
 *   vgpio DEV info              print "LABEL LINES"
 *   vgpio DEV in LINE           request LINE as an input, print its value
 *   vgpio DEV out LINE VAL SECS request LINE as an output driving VAL,
 *                               print "out LINE VAL", hold it SECS seconds
 *   vgpio DEV edge LINE SECS    request LINE's edges (both), wait up to SECS
 *                               for one: "edge LINE rising|falling value V",
 *                               or "edge LINE timeout"
 *
 * Exit status 1, with "vgpio: OP: ERROR" on stderr, if the kernel refuses.
 * Build: aarch64-none-linux-gnu-gcc -static -O2 -s.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/gpio.h>

static int fail(const char *op)
{
    fprintf(stderr, "vgpio: %s: %s\n", op, strerror(errno));
    return 1;
}

int main(int argc, char **argv)
{
    struct gpiochip_info info;
    struct gpiohandle_request hr = { .lines = 1, .consumer_label = "vgpio" };
    struct gpioevent_request er = { .consumer_label = "vgpio",
        .handleflags = GPIOHANDLE_REQUEST_INPUT,
        .eventflags = GPIOEVENT_REQUEST_BOTH_EDGES };
    struct gpiohandle_data d;
    struct gpioevent_data e;
    int fd, line;

    if (argc < 3 || (fd = open(argv[1], O_RDWR)) < 0) {
        fprintf(stderr, "usage: vgpio DEV info|in LINE|out LINE VAL SECS|edge LINE SECS\n");
        return 2;
    }
    if (strcmp(argv[2], "info") == 0) {
        if (ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) < 0)
            return fail("info");
        printf("%s %u\n", info.label, info.lines);
        return 0;
    }
    if (argc < 4)
        return 2;
    line = atoi(argv[3]);
    if (strcmp(argv[2], "in") == 0) {
        hr.lineoffsets[0] = (unsigned)line;
        hr.flags = GPIOHANDLE_REQUEST_INPUT;
        if (ioctl(fd, GPIO_GET_LINEHANDLE_IOCTL, &hr) < 0)
            return fail("in");
        if (ioctl(hr.fd, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &d) < 0)
            return fail("get");
        printf("%u\n", d.values[0]);
        return 0;
    }
    if (strcmp(argv[2], "out") == 0 && argc == 6) {
        hr.lineoffsets[0] = (unsigned)line;
        hr.flags = GPIOHANDLE_REQUEST_OUTPUT;
        hr.default_values[0] = (unsigned char)atoi(argv[4]);
        if (ioctl(fd, GPIO_GET_LINEHANDLE_IOCTL, &hr) < 0)
            return fail("out");
        printf("out %d %u\n", line, hr.default_values[0]);
        fflush(stdout);
        sleep((unsigned)atoi(argv[5]));
        return 0;
    }
    if (strcmp(argv[2], "edge") == 0 && argc == 5) {
        er.lineoffset = (unsigned)line;
        if (ioctl(fd, GPIO_GET_LINEEVENT_IOCTL, &er) < 0)
            return fail("edge");
        struct pollfd p = { er.fd, POLLIN, 0 };
        int n = poll(&p, 1, atoi(argv[4]) * 1000);
        if (n < 0)
            return fail("poll");
        if (n == 0) {
            printf("edge %d timeout\n", line);
            return 0;
        }
        if (read(er.fd, &e, sizeof(e)) != (ssize_t)sizeof(e))
            return fail("read");
        if (ioctl(er.fd, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &d) < 0)
            return fail("get");
        printf("edge %d %s value %u\n", line,
               e.id == GPIOEVENT_EVENT_RISING_EDGE ? "rising" : "falling", d.values[0]);
        return 0;
    }
    return 2;
}

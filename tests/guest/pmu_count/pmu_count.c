/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pmu_count: the Linux gate's check that a VM can count with the PMU.
 * It counts its own user-space CPU cycles through perf_event_open over a
 * busy loop and prints
 *
 *   pmu_count: cycles N             (exit 0 if N > 0)
 *   pmu_count: perf_event_open: ... (exit 1: no PMU, e.g. trapped)
 *
 * `pmu_count sample` samples every 100000 cycles instead, which Linux
 * allows only with the PMU's overflow interrupt (EOPNOTSUPP without);
 * the interrupts show in /proc/interrupts as arm-pmu.
 *
 * Only a real-time VM given the PMU (hyper-dm --rtvm --pmu) has one; the
 * hypervisor hides it from every other VM. Build:
 * aarch64-none-linux-gnu-gcc -static -O2 -s -o pmu_count pmu_count.c
 */
#include <errno.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct perf_event_attr a = {
        .type = PERF_TYPE_HARDWARE, .size = sizeof(a),
        .config = PERF_COUNT_HW_CPU_CYCLES,
        .disabled = 1, .exclude_kernel = 1, .exclude_hv = 1,
    };
    uint64_t n = 0;

    if (argc > 1 && strcmp(argv[1], "sample") == 0)
        a.sample_period = 100000;
    int fd = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);

    if (fd < 0) {
        printf("pmu_count: perf_event_open: %s\n", strerror(errno));
        return 1;
    }
    ioctl(fd, PERF_EVENT_IOC_RESET, 0);
    ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
    for (volatile unsigned int i = 0; i < 10000000U; i++)
        ;
    ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
    if (read(fd, &n, sizeof(n)) != (ssize_t)sizeof(n)) {
        printf("pmu_count: read: %s\n", strerror(errno));
        return 1;
    }
    printf("pmu_count: cycles %llu\n", (unsigned long long)n);
    return n == 0;
}

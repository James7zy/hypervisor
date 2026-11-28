// SPDX-License-Identifier: GPL-2.0
/*
 * hsm_test — HSM-001 userspace smoke test, run by the Linux gate under
 * console focus: open /dev/acrn_hsm, ask for the hypervisor ABI version, and
 * verify an unknown ioctl is rejected with ENOTTY. Prints one line the gate
 * matches exactly; any failure exits non-zero.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "hsm_uapi.h"

#define HSM_DEV "/dev/acrn_hsm"

static int fail(const char *vm, const char *what)
{
    printf("HSM: vm%s %s failed: %s\n", vm, what, strerror(errno));
    return 1;
}

int main(int argc, char **argv)
{
    const char *vm = argc > 1 ? argv[1] : "?";
    unsigned int ver = 0;
    int fd;

    fd = open(HSM_DEV, O_RDONLY);
    if (fd < 0)
        return fail(vm, "open");

    if (ioctl(fd, HV_HSM_IOCTL_VERSION, &ver) < 0) {
        close(fd);
        return fail(vm, "version ioctl");
    }

    errno = 0;
    if (ioctl(fd, _IO(HV_HSM_IOCTL_MAGIC, 0x7f), 0) >= 0 || errno != ENOTTY) {
        close(fd);
        return fail(vm, "unknown ioctl");
    }

    close(fd);
    printf("HSM: vm%s version %u.%u\n", vm,
           (ver >> 16) & 0xffffU, ver & 0xffffU);
    return 0;
}

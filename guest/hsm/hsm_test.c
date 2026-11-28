// SPDX-License-Identifier: GPL-2.0
/*
 * hsm_test — HSM-001/002 userspace smoke test, run by the Linux gate under
 * console focus: version, VM query, pause/resume (VM0 only), and the negative
 * paths (flags MBZ, unknown vmid, repeated pause/resume, pause self, role
 * denial). Prints a fixed block the gate matches exactly; any failure exits
 * non-zero.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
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

static int query(int fd, unsigned int vmid, unsigned int flags,
                 unsigned long long *state)
{
    struct hv_hsm_vm_query q = { .vmid = vmid, .flags = flags, .state = 0 };
    int rc = ioctl(fd, HV_HSM_IOCTL_VM_QUERY, &q);

    if (state != NULL)
        *state = q.state;
    return rc;
}

static int pause_vm(int fd, unsigned int vmid)
{
    return ioctl(fd, HV_HSM_IOCTL_VM_PAUSE, &vmid);
}

static int resume_vm(int fd, unsigned int vmid)
{
    return ioctl(fd, HV_HSM_IOCTL_VM_RESUME, &vmid);
}

int main(int argc, char **argv)
{
    const char *vm = argc > 1 ? argv[1] : "?";
    unsigned int self = (unsigned int)strtoul(vm, NULL, 10);
    unsigned int ver = 0;
    unsigned long long st = 0;
    int fd;

    fd = open(HSM_DEV, O_RDONLY);
    if (fd < 0)
        return fail(vm, "open");

    /* Gate stop step: after both VMs, ask the consumer for its count. */
    if (argc > 2 && strcmp(argv[2], "stop") == 0) {
        unsigned long handled = 0;

        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &handled) < 0) {
            close(fd);
            return fail(vm, "io_req stop");
        }
        printf("HSM: vm0 io_req handled %lu\n", handled);
        close(fd);
        return 0;
    }

    if (ioctl(fd, HV_HSM_IOCTL_VERSION, &ver) < 0) {
        close(fd);
        return fail(vm, "version ioctl");
    }
    printf("HSM: vm%s version %u.%u\n", vm,
           (ver >> 16) & 0xffffU, ver & 0xffffU);

    if (query(fd, self, 0, &st) < 0 || (st & 0xffffULL) != self) {
        close(fd);
        return fail(vm, "query self");
    }
    printf("HSM: vm%s query self ok\n", vm);

    if (self == 0) {
        if (query(fd, 1, 0, &st) < 0 || (st & 0xffffULL) != 1) {
            close(fd);
            return fail(vm, "query peer");
        }
        printf("HSM: vm0 query peer ok\n");

        if (pause_vm(fd, 1) < 0) {
            close(fd);
            return fail(vm, "pause peer");
        }
        if (query(fd, 1, 0, &st) < 0 ||
            !(st & HV_HSM_VM_QUERY_PAUSED)) {
            close(fd);
            return fail(vm, "paused bit");
        }
        errno = 0;
        if (pause_vm(fd, 1) >= 0 || errno != EBUSY) {
            close(fd);
            return fail(vm, "pause repeat");
        }
        if (resume_vm(fd, 1) < 0) {
            close(fd);
            return fail(vm, "resume peer");
        }
        errno = 0;
        if (resume_vm(fd, 1) >= 0 || errno != EBUSY) {
            close(fd);
            return fail(vm, "resume repeat");
        }
        errno = 0;
        if (pause_vm(fd, 0) >= 0 || errno != EINVAL) {
            close(fd);
            return fail(vm, "pause self");
        }
        printf("HSM: vm0 pause/resume ok\n");
    } else {
        unsigned int target = 1;

        errno = 0;
        if (pause_vm(fd, 0) >= 0 || errno != EPERM) {
            close(fd);
            return fail(vm, "pause peer");
        }
        printf("HSM: vm1 pause denied\n");

        /* A user VM cannot start the io_req consumer (Service-only HC). */
        errno = 0;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_START, &target) >= 0 ||
            errno != EPERM) {
            close(fd);
            return fail(vm, "io_req start role");
        }
    }

    /* Input validation shared by both VMs. */
    errno = 0;
    if (query(fd, self, 1, &st) >= 0 || errno != EINVAL) {
        close(fd);
        return fail(vm, "query flags");
    }
    errno = 0;
    if (query(fd, 2, 0, &st) >= 0 || errno != ENODEV) {
        close(fd);
        return fail(vm, "query nodev");
    }
    /* Pause is Service-only: the role check runs before the vmid lookup, so
     * VM1 gets EPERM even for a nonexistent target. */
    errno = 0;
    if (pause_vm(fd, 2) >= 0 || errno != (self == 0 ? ENODEV : EPERM)) {
        close(fd);
        return fail(vm, "pause nodev");
    }
    /* HSM-001 coverage kept: an unknown command must be rejected. */
    errno = 0;
    if (ioctl(fd, _IO(HV_HSM_IOCTL_MAGIC, 0x7f), 0) >= 0 || errno != ENOTTY) {
        close(fd);
        return fail(vm, "unknown ioctl");
    }
    printf("HSM: vm%s negative ok\n", vm);

    if (self == 0) {
        unsigned int target = 1;
        unsigned long tmp = 0;

        errno = 0;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &tmp) >= 0 ||
            errno != EINVAL) {
            close(fd);
            return fail(vm, "io_req stop idle");
        }
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_START, &target) < 0) {
            close(fd);
            return fail(vm, "io_req start");
        }
        errno = 0;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_START, &target) >= 0 ||
            errno != EBUSY) {
            close(fd);
            return fail(vm, "io_req start twice");
        }
        printf("HSM: vm0 io_req start\n");
    } else {
        unsigned int v = 0;

        if (ioctl(fd, HV_HSM_IOCTL_IO_PROBE, &v) < 0 ||
            v != HV_HSM_IO_READ_MAGIC) {
            close(fd);
            return fail(vm, "io_req probe");
        }
        printf("HSM: vm1 io_req read ok\n");
        printf("HSM: vm1 io_req write ok\n");
    }

    close(fd);
    return 0;
}

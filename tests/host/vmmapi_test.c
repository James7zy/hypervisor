/* SPDX-License-Identifier: BSD-3-Clause */
/* paddr_guest2host bounds. Guest-controlled (gpa, len) pairs from
 * virtqueues must never resolve outside the mapped guest RAM. */
#define _GNU_SOURCE                     /* memfd_create */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "host_test.h"
#include "vmmapi.h"
#include "launch.h"
#include "virtio.h"
#include "guest_layout.h"

int tests_run;
int tests_failed;

static uint8_t ram[0x4000];

/* the HSM, faked at the ioctl call -- what was asked for and
 * how many bytes the request had (a 1.2 HSM writes only 32). */
static unsigned long last_cmd;
static int destroy_rc;                          /* what VM_DESTROY answers */
static struct hv_hsm_vm_affinity last_aff;
static struct hv_hsm_memseg last_seg;
static struct hv_hsm_mmio_window last_win;
static struct hv_hsm_ptdev_intr last_intr;      /* pt INTx */
static int intr_calls, intr_rc;
static int aff_rc;                               /* the HSM's answer to SET_AFFINITY */
static unsigned long calls[64];                 /* every ioctl since the last reset */
static int ncalls;
static unsigned long fail_cmd;                  /* one more ioctl that fails, */
static int fail_rc;                             /* with this */
static int fail_skip;                           /* after this many of it pass */
static unsigned long long query_state;          /* what VM_QUERY answers, */
static unsigned long long attach_state;         /* from IO_REQ_ATTACH on, if not 0 */
static unsigned long long assigned[4];          /* ASSIGN_DEVICE's devices, in order */
static int nassigned, assign_ok = -1;           /* that many pass, the next -EBUSY; -1 all */

#define LC_CREATED (1ULL << 34)
#define LC_STARTED (2ULL << 34)

/* launch.c's guest reset (test_guest_reset): each start ends in the next
 * lifeline event, the HSM's event fd signalled; the virtio and PCI resets
 * counted where they fall among the ioctls. pci_reset_all also clears the
 * Image's magic, which only a reload after it puts back for the start. */
static struct vmctx *boot;
static const unsigned *boot_ev;                 /* the event each start ends in */
static int boot_fd = -1, starts, stale_starts;
static int vresets, vreset_at, presets, preset_at, presets_seen;
static unsigned boot_seq;

/* launch.c's PCI steps (pci_core.c, not linked): no bus here. */
void pci_vm_created(struct vmctx *ctx) { (void)ctx; }
void pci_reset_all(void)
{
    if (presets++ == 0)
        preset_at = ncalls;
    if (boot != NULL && boot->ram != NULL)
        memset((uint8_t *)boot->ram + 56, 0, 4);
}

static void boot_started(void)
{
    static const uint64_t one = 1;

    if (boot == NULL || boot_ev == NULL)
        return;
    if (memcmp((uint8_t *)boot->ram + 56, "ARM\x64", 4) != 0)
        stale_starts++;
    query_state = LC_STARTED | HV_HSM_VM_QUERY_QUIESCED | (unsigned long long)boot_ev[starts] << 36 |
                  (unsigned long long)(++boot_seq & 0xFFU) << 40;
    starts++;
    (void)!write(boot_fd, &one, sizeof(one));
}

/* guest_dtb reads the Service VM's tree at /sys/firmware/fdt: here QEMU
 * virt's (HOST_DTB, the host-test build's). */
int open(const char *path, int flags, ...)
{
    va_list ap;
    int mode = 0;

    if (flags & O_CREAT) {
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    if (strcmp(path, "/sys/firmware/fdt") == 0)
        path = HOST_DTB;
    return openat(AT_FDCWD, path, flags, mode);
}

int ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;
    struct hv_hsm_io_req *r;

    (void)fd;
    va_start(ap, cmd);
    r = va_arg(ap, struct hv_hsm_io_req *);
    va_end(ap);
    last_cmd = cmd;
    if (ncalls < (int)(sizeof(calls) / sizeof(calls[0])))
        calls[ncalls++] = cmd;
    if (cmd == HV_HSM_IOCTL_IO_REQ_ATTACH && attach_state != 0ULL)
        query_state = attach_state;
    if (cmd == HV_HSM_IOCTL_VM_QUERY)
        ((struct hv_hsm_vm_query *)r)->state = query_state;
    if (cmd == fail_cmd && fail_rc != 0 && fail_skip-- <= 0) {
        errno = -fail_rc;
        return -1;
    }
    if (cmd == HV_HSM_IOCTL_VM_PAUSE)
        query_state |= HV_HSM_VM_QUERY_PAUSED;
    if (cmd == HV_HSM_IOCTL_VM_SET_AFFINITY) {
        last_aff = *(struct hv_hsm_vm_affinity *)r;
        if (aff_rc != 0) {
            errno = -aff_rc;
            return -1;
        }
    }
    if (cmd == HV_HSM_IOCTL_SET_MEMSEG || cmd == HV_HSM_IOCTL_UNSET_MEMSEG)
        last_seg = *(struct hv_hsm_memseg *)r;
    if (cmd == HV_HSM_IOCTL_VM_SET_MMIO_WINDOW)
        last_win = *(struct hv_hsm_mmio_window *)r;
    if (cmd == HV_HSM_IOCTL_SETUP_VM_EVENT_FD)
        boot_fd = ((struct hv_hsm_vm_event_fd *)r)->fd;
    if (cmd == HV_HSM_IOCTL_VM_START)
        boot_started();
    if (cmd == HV_HSM_IOCTL_ASSIGN_DEVICE) {
        if (nassigned == assign_ok) {
            errno = EBUSY;
            return -1;
        }
        if (nassigned < (int)(sizeof(assigned) / sizeof(assigned[0])))
            assigned[nassigned] = ((struct hv_hsm_dev *)r)->dev;
        nassigned++;
    }
    if (cmd == HV_HSM_IOCTL_SET_PTDEV_INTR) {
        last_intr = *(struct hv_hsm_ptdev_intr *)r;
        intr_calls++;
        if (intr_rc != 0) {
            errno = -intr_rc;
            return -1;
        }
    }
    if (cmd == HV_HSM_IOCTL_IO_REQ_WAIT_V10 || cmd == HV_HSM_IOCTL_IO_REQ_WAIT)
        memset(r, 0, _IOC_SIZE(cmd));           /* a 32-byte one leaves type alone */
    if (cmd == HV_HSM_IOCTL_VM_DESTROY && destroy_rc != 0) {
        errno = -destroy_rc;
        return -1;
    }
    return 0;
}

/* ADR-0035 rule 1: a 1.3 DM on a 1.2 HSM uses the 32-byte calls and sees
 * MMIO requests; on a 1.3 HSM the 40-byte ones, type as the HSM wrote it. */
static void test_abi_fallback(void)
{
    struct vmctx ctx = { .fd = 3, .abi_minor = 2 };
    struct hv_hsm_io_req r;

    memset(&r, 0xA5, sizeof(r));
    TEST_ASSERT(vm_wait_ioreq(&ctx, &r) == 0 && last_cmd == HV_HSM_IOCTL_IO_REQ_WAIT_V10);
    TEST_ASSERT(r.type == HV_HSM_IO_TYPE_MMIO && r.reserved == 0 && r.addr == 0);
    TEST_ASSERT(vm_notify_request_done(&ctx, &r) == 0 &&
                last_cmd == HV_HSM_IOCTL_IO_REQ_COMPLETE_V10);
    ctx.abi_minor = 3;
    memset(&r, 0xA5, sizeof(r));
    TEST_ASSERT(vm_wait_ioreq(&ctx, &r) == 0 && last_cmd == HV_HSM_IOCTL_IO_REQ_WAIT);
    TEST_ASSERT(r.type == HV_HSM_IO_TYPE_PORTIO);
    TEST_ASSERT(vm_notify_request_done(&ctx, &r) == 0 &&
                last_cmd == HV_HSM_IOCTL_IO_REQ_COMPLETE);
    TEST_ASSERT(_IOC_SIZE(HV_HSM_IOCTL_IO_REQ_WAIT_V10) == 32 &&
                _IOC_NR(HV_HSM_IOCTL_IO_REQ_WAIT_V10) == _IOC_NR(HV_HSM_IOCTL_IO_REQ_WAIT));
}

/* a launched VM's RAM is zeroed once the VM is destroyed, before
 * the DM lets it go; never while the VM may still run on it, nor a static
 * VM's peer window (launched 0). The RAM is a
 * memfd mapped twice, so the test still sees it after launch_stop unmaps
 * the DM's view. */
static void test_scrub(void)
{
    const size_t len = 0x4000;

    for (int k = 0; k < 3; k++) {
        int fail = k == 1, keep = k != 0;       /* destroy fails / static VM */
        int fd = memfd_create("ram", 0);
        uint8_t *probe;
        struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = k != 2, .ram_size = len };
        size_t dirty = 0;

        TEST_ASSERT(fd >= 0 && ftruncate(fd, (off_t)len) == 0);
        probe = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ctx.ram = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        TEST_ASSERT(probe != MAP_FAILED && ctx.ram != MAP_FAILED);
        memset(probe, 0x5A, len);
        destroy_rc = fail ? -EBUSY : 0;
        TEST_ASSERT(launch_stop(&ctx, 0) == destroy_rc && ctx.ram == NULL);
        for (size_t i = 0; i < len; i++)
            dirty += probe[i] != 0;
        TEST_ASSERT(dirty == (keep ? len : 0));  /* still in use: untouched */
        munmap(probe, len);
        close(fd);
    }
    destroy_rc = 0;
}

/* --cpu_affinity's list, one byte per vCPU in order; anything
 * malformed never reaches the HSM, nor anything to an HSM before 1.8. */
static void test_affinity(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .abi_minor = 7 };
    static const char *const bad[] = { "", ",", "3,", ",3", "3,,2", "3 ,2", "-1", "+3",
                                       "256", "3,2x", "0,1,2,3,4,5,6,7,8" };

    last_cmd = 0;
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_RT) == -ENOSYS && last_cmd == 0);
    ctx.abi_minor = 8;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        TEST_ASSERT(vm_set_affinity(&ctx, bad[i], 0) == -EINVAL && last_cmd == 0);
    aff_rc = -EBUSY;                                /* the hypervisor refuses: */
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", 0) == -EBUSY && last_cmd == HV_HSM_IOCTL_VM_SET_AFFINITY);
    aff_rc = 0;
    TEST_ASSERT(ctx.nr_vcpus == 0U);                /* refused: the configuration's count */
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_RT) == 0 && last_cmd == HV_HSM_IOCTL_VM_SET_AFFINITY);
    TEST_ASSERT(ctx.nr_vcpus == 2U);                /* the guest's tree describes two */
    TEST_ASSERT(last_aff.vmid == 2 && last_aff.nr_vcpus == 2 && last_aff.pcpus == 0x0203 &&
                last_aff.flags == HV_HSM_AFFINITY_RT && last_aff.pad == 0);
    /* the flags go through as given: the PMU with real-time (--pmu) */
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_RT | HV_HSM_AFFINITY_PMU) == 0 &&
                last_aff.flags == (HV_HSM_AFFINITY_RT | HV_HSM_AFFINITY_PMU));
    /* and the TEE (--tee) */
    TEST_ASSERT(HV_HSM_AFFINITY_TEE == 0x4U);
    TEST_ASSERT(vm_set_affinity(&ctx, "3,2", HV_HSM_AFFINITY_TEE) == 0 &&
                last_aff.flags == HV_HSM_AFFINITY_TEE);
    TEST_ASSERT(vm_set_affinity(&ctx, "0,1,2,3,4,5,6,255", 0) == 0 && last_aff.nr_vcpus == 8 &&
                last_aff.pcpus == 0xFF06050403020100ULL && last_aff.flags == 0 &&
                ctx.nr_vcpus == 8U);
}

/* fn(ctx) with stdout in a file: whether it answered rc and printed
 * exactly want (else both shown). */
static int says(int (*fn)(struct vmctx *), struct vmctx *ctx, int rc, const char *want)
{
    char s[256];
    FILE *f = tmpfile();
    int saved, got;
    size_t n;

    fflush(stdout);
    saved = dup(1);
    if (f == NULL || saved < 0 || dup2(fileno(f), 1) != 1)
        return 0;
    got = fn(ctx);
    fflush(stdout);
    if (dup2(saved, 1) != 1 || close(saved) != 0)
        return 0;
    rewind(f);
    n = fread(s, 1, sizeof(s) - 1, f);
    s[n] = '\0';
    fclose(f);
    if (got == rc && strcmp(s, want) == 0)
        return 1;
    printf("got %d \"%s\", want %d \"%s\"\n", got, s, rc, want);
    return 0;
}

static int launch_says(struct vmctx *ctx, int rc, const char *want)
{
    return says(launch_create, ctx, rc, want);
}

/* --reclaim, against an HSM of ABI 1.10 */
static int reclaim(struct vmctx *ctx)
{
    return launch_reclaim(ctx, 0x1000AU);
}

static int reclaim_says(struct vmctx *ctx, unsigned long long state, int rc, const char *want)
{
    ncalls = 0;
    query_state = state;
    return says(reclaim, ctx, rc, want);
}

/* how many of the ioctls since reclaim_says were cmd */
static int count(unsigned long cmd)
{
    int n = 0;

    for (int i = 0; i < ncalls; i++)
        n += calls[i] == cmd;
    return n;
}

/* the ioctls among SETUP_VM_EVENT_FD, ATTACH, PAUSE, STOP and DESTROY, in
 * order, as a string of E A P S D */
static const char *steps(void)
{
    static char s[sizeof(calls) / sizeof(calls[0]) + 1];
    int n = 0;

    for (int i = 0; i < ncalls; i++) {
        char c = calls[i] == HV_HSM_IOCTL_SETUP_VM_EVENT_FD ? 'E' :
                 calls[i] == HV_HSM_IOCTL_IO_REQ_ATTACH ? 'A' : calls[i] == HV_HSM_IOCTL_VM_PAUSE ? 'P' :
                 calls[i] == HV_HSM_IOCTL_IO_REQ_STOP ? 'S' : calls[i] == HV_HSM_IOCTL_VM_DESTROY ? 'D' : 0;
        if (c != 0)
            s[n++] = c;
    }
    s[n] = '\0';
    return s;
}

/* --reclaim: the Service VM and a static VM are refused before the
 * attach, and so is an empty slot, and a VM whose lifeline registration
 * a live device model holds (or that has no upcall line). Otherwise
 * register, attach, pause, stop, wait for quiescence, ask whether the VM
 * is still ours (EE), unregister, destroy -- one PAUSE only and none for a VM paused already (asked again
 * after the attach) or never started; a failed step, the quiesce wait's
 * timeout included, is the command's failure and nothing but the
 * unregister follows it. */
static void test_reclaim(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 0, .abi_minor = 10 };

    aff_rc = -EINVAL;           /* post-launched: PMU without RT is refused */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | (1ULL << 16), -EPERM,
                             "dm: vm0 reclaim: not a post-launched VM\n") &&
                count(HV_HSM_IOCTL_VM_SET_AFFINITY) == 0 && strcmp(steps(), "") == 0);
    ctx.vmid = 1;
    aff_rc = -EPERM;            /* a static VM */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED, -EPERM, "dm: vm1 reclaim: not a post-launched VM\n") &&
                strcmp(steps(), "") == 0);
    /* the probe asks for the PMU without RT: it never takes */
    TEST_ASSERT(last_aff.vmid == 1 && last_aff.flags == HV_HSM_AFFINITY_PMU && last_aff.nr_vcpus == 1);
    ctx.vmid = 2;
    aff_rc = 0;                 /* taken after all: not this hypervisor */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED, -EPROTO, "dm: vm2 reclaim: Protocol error\n") &&
                strcmp(steps(), "") == 0);
    aff_rc = -EINVAL;
    TEST_ASSERT(reclaim_says(&ctx, 0, -ENOENT, "dm: vm2 reclaim: empty, nothing to reclaim\n") &&
                strcmp(steps(), "") == 0);
    /* a live device model holds the lifeline: a real-time VM's never
     * attaches, so it is the registration that tells, before any attach */
    fail_cmd = HV_HSM_IOCTL_SETUP_VM_EVENT_FD;
    fail_rc = -EBUSY;
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED, -EBUSY,
                             "dm: vm2 reclaim: its device model is still running\n") &&
                strcmp(steps(), "E") == 0);
    fail_rc = -ENODEV;          /* no upcall line: no telling, refused */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED, -ENODEV, "dm: vm2 reclaim: No such device\n") &&
                strcmp(steps(), "E") == 0);
    fail_cmd = HV_HSM_IOCTL_IO_REQ_ATTACH;  /* a consumer another file holds */
    fail_rc = -EBUSY;
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED, -EBUSY, "dm: vm2 attach: Device or resource busy\n") &&
                strcmp(steps(), "EAE") == 0);
    fail_rc = 0;
    /* running: one PAUSE, the quiesce wait (a query), the lifeline let
     * go, then the destroy */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | HV_HSM_VM_QUERY_QUIESCED, 0,
                             "dm: vm2 attached, ABI 1.10\ndm: vm2 destroyed\n") &&
                strcmp(steps(), "EAPSEEED") == 0 && count(HV_HSM_IOCTL_VM_QUERY) == 5 &&
                calls[ncalls - 3] == HV_HSM_IOCTL_VM_QUERY);
    /* paused already (a reclaim that stopped short): not paused again */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | HV_HSM_VM_QUERY_PAUSED | HV_HSM_VM_QUERY_QUIESCED, 0,
                             "dm: vm2 attached, ABI 1.10\ndm: vm2 destroyed\n") &&
                strcmp(steps(), "EASEEED") == 0);
    /* paused by the time we attached: the state after the attach counts */
    attach_state = LC_STARTED | HV_HSM_VM_QUERY_PAUSED | HV_HSM_VM_QUERY_QUIESCED;
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | HV_HSM_VM_QUERY_QUIESCED, 0,
                             "dm: vm2 attached, ABI 1.10\ndm: vm2 destroyed\n") &&
                strcmp(steps(), "EASEEED") == 0);
    attach_state = 0;
    /* created, never started: nothing to pause or wait for */
    TEST_ASSERT(reclaim_says(&ctx, LC_CREATED, 0, "dm: vm2 attached, ABI 1.10\ndm: vm2 destroyed\n") &&
                strcmp(steps(), "EASEEED") == 0 && count(HV_HSM_IOCTL_VM_QUERY) == 3);
    /* a failed step is the command's failure, and nothing but the
     * unregister comes after it */
    fail_cmd = HV_HSM_IOCTL_VM_PAUSE;
    fail_rc = -EINVAL;
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | HV_HSM_VM_QUERY_QUIESCED, -EINVAL,
                             "dm: vm2 attached, ABI 1.10\ndm: vm2 pause: Invalid argument\n") &&
                strcmp(steps(), "EAPE") == 0);
    fail_cmd = HV_HSM_IOCTL_IO_REQ_STOP;
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | HV_HSM_VM_QUERY_QUIESCED, -EINVAL,
                             "dm: vm2 attached, ABI 1.10\ndm: vm2 io_req stop: Invalid argument\n") &&
                strcmp(steps(), "EAPSE") == 0);
    fail_rc = 0;
    /* never quiescent: the wait (2 s) times out, no destroy (the query
     * count is past calls[]: the last ioctl is the unregister) */
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED, -ETIMEDOUT,
                             "dm: vm2 attached, ABI 1.10\ndm: vm2 quiesce: Connection timed out\n") &&
                last_cmd == HV_HSM_IOCTL_SETUP_VM_EVENT_FD);
    destroy_rc = -EBUSY;
    TEST_ASSERT(reclaim_says(&ctx, LC_STARTED | HV_HSM_VM_QUERY_QUIESCED, -EBUSY,
                             "dm: vm2 attached, ABI 1.10\n"
                             "dm: vm2 destroy: Device or resource busy (left in place)\n") &&
                strcmp(steps(), "EAPSEEED") == 0);
    destroy_rc = 0;
    aff_rc = 0;
    query_state = 0;
}

/* --tee: launch_create asks for the TEE with the affinity, real-time or
 * not; the hypervisor's refusal (no OP-TEE: EINVAL, a pCPU taken: EBUSY,
 * no room in OP-TEE: ENOSPC, ABI 1.14) is the launch's, and the VM is
 * destroyed. No room is said as such, a pCPU taken as before. */
static void test_tee_launch(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .abi_minor = 13, .launched = 1, .ram_size = 0x4000,
                         .ram_gpa = 0x40000000ULL, .cpu_affinity = "3,2", .tee = 1 };

    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == HV_HSM_AFFINITY_TEE);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    ctx.rtvm = 1;
    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == (HV_HSM_AFFINITY_RT | HV_HSM_AFFINITY_TEE));
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    ctx.rtvm = 0;
    ctx.tee = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == 0);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    ctx.tee = 1;
    aff_rc = -EBUSY;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = -EINVAL;
    TEST_ASSERT(launch_create(&ctx) == -EINVAL && last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = -EBUSY;
    TEST_ASSERT(launch_says(&ctx, -EBUSY, "dm: vm2 affinity 3,2: Device or resource busy\ndm: vm2 destroyed\n") &&
                last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = -ENOSPC;
    TEST_ASSERT(launch_says(&ctx, -ENOSPC, "dm: vm2 affinity 3,2: no room in OP-TEE for another guest\n"
                             "dm: vm2 destroyed\n") &&
                last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    aff_rc = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && last_aff.flags == HV_HSM_AFFINITY_TEE);  /* next launch */
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
}

/* ABI 1.9: the region calls and the window as the HSM gets them;
 * an unmap names no buffer. */
static void test_memseg(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2 };

    TEST_ASSERT(vm_map_memseg_vma(&ctx, 0x100000, 0x10100000ULL, ram) == 0 &&
                last_cmd == HV_HSM_IOCTL_SET_MEMSEG && last_seg.vmid == 2 && last_seg.attr == 0 &&
                last_seg.user_vm_pa == 0x10100000ULL && last_seg.vma_base == (uintptr_t)ram &&
                last_seg.len == 0x100000);
    TEST_ASSERT(vm_unmap_memseg(&ctx, 0x10100000ULL, 0x100000) == 0 &&
                last_cmd == HV_HSM_IOCTL_UNSET_MEMSEG && last_seg.vmid == 2 &&
                last_seg.user_vm_pa == 0x10100000ULL && last_seg.vma_base == 0 &&
                last_seg.len == 0x100000 && last_seg.attr == 0);
    TEST_ASSERT(vm_set_mmio_window(&ctx, 0x10000000ULL, 0x2F000000ULL) == 0 &&
                last_cmd == HV_HSM_IOCTL_VM_SET_MMIO_WINDOW && last_win.vmid == 2 &&
                last_win.base == 0x10000000ULL && last_win.size == 0x2F000000ULL &&
                last_win.flags == 0);
}

/* pt INTx: a launched VM given a PCI function (a BDF) has its INTA bound
 * before the start -- host SPI = guest SPI (arm64) -- and a refused
 * binding destroys the VM; a platform device (an MMIO base) gets none. */
static void test_pt_intx(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = 1, .ram_size = 0x4000,
                         .ram_gpa = 0x40000000ULL, .pt_dev = { 0x10 } };
    uint32_t h = 0, v = 0;

    TEST_ASSERT(guest_pt_intx(0x10, &h, &v) == 0 && h == 37U && v == 37U);
    TEST_ASSERT(guest_pt_intx(0x08, &h, &v) == 0 && h == 36U && v == 36U);
    TEST_ASSERT(guest_pt_intx(0x110, &h, &v) == -ENOENT);       /* behind a root port */
    intr_calls = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 1 &&
                last_intr.vmid == 2 && last_intr.phys == 37 && last_intr.virq == 37 &&
                last_intr.flags == HV_HSM_PTDEV_LEVEL);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0 && ctx.ram == NULL);
    intr_rc = -EBUSY;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && last_cmd == HV_HSM_IOCTL_VM_DESTROY &&
                ctx.ram == NULL);
    /* behind a root port: the hypervisor's line, asked by the BDF */
    intr_rc = 0;
    intr_calls = 0;
    ctx.pt_dev[0] = 0x300;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 1 && last_intr.phys == 0x300 &&
                last_intr.virq == 0 && last_intr.flags == (HV_HSM_PTDEV_LEVEL | HV_HSM_PTDEV_PCI));
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    intr_rc = -ENODEV;                                          /* none (a VF): MSI only */
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 2);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    intr_rc = -EINVAL;                                          /* refused: MSI only too */
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 3);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    intr_rc = 0;
    intr_calls = 0;
    ctx.pt_dev[0] = 0x09030000ULL;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 0);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
}

/* --pt twice (the hypervisor's limit): each device assigned and its INTx
 * bound in turn; a line two bus-0 slots share bound once; one refused --
 * the assign or the binding -- and the destroy gives back all of them,
 * the launch failing. No device three times, nor one twice. */
static void test_pt_two(void)
{
    struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = 1, .ram_size = 0x4000,
                         .ram_gpa = 0x40000000ULL };

    TEST_ASSERT(launch_pt_add(&ctx, "0x282") == 0 && launch_pt_add(&ctx, "640") == 0 &&
                ctx.pt_dev[0] == 0x282 && ctx.pt_dev[1] == 0x280);
    TEST_ASSERT(launch_pt_add(&ctx, "0x283") == -E2BIG && launch_pt_add(&ctx, "0x280") == -EEXIST);
    TEST_ASSERT(launch_pt_add(&ctx, "0") == -EINVAL && launch_pt_add(&ctx, "0x28z") == -EINVAL &&
                launch_pt_add(&ctx, "") == -EINVAL && ctx.pt_dev[1] == 0x280);
    ctx.pt_dev[1] = 0;
    TEST_ASSERT(launch_pt_add(&ctx, "0x282") == -EEXIST && ctx.pt_dev[1] == 0);
    ctx.pt_dev[1] = 0x280;

    /* two VFs behind a root port, no INTx: both assigned, MSI only */
    nassigned = intr_calls = 0;
    intr_rc = -ENODEV;
    TEST_ASSERT(launch_create(&ctx) == 0 && nassigned == 2 && assigned[0] == 0x282 &&
                assigned[1] == 0x280 && intr_calls == 2 && last_intr.phys == 0x280);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    intr_rc = 0;
    /* the second refused: the first given back with the VM, no third call */
    nassigned = 0;
    assign_ok = 1;
    ncalls = 0;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && nassigned == 1 && calls[ncalls - 1] == HV_HSM_IOCTL_VM_DESTROY &&
                ctx.ram == NULL);
    assign_ok = 0;
    nassigned = 0;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && nassigned == 0 && last_cmd == HV_HSM_IOCTL_VM_DESTROY);
    assign_ok = -1;
    /* bus 0, two lines (slots 2 and 1); one line (slots 2 and 6), bound once */
    ctx.pt_dev[0] = 0x10;
    ctx.pt_dev[1] = 0x08;
    intr_calls = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 2 && last_intr.phys == 36U);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    ctx.pt_dev[1] = 0x30;
    intr_calls = 0;
    TEST_ASSERT(launch_create(&ctx) == 0 && intr_calls == 1 && last_intr.phys == 37U);
    TEST_ASSERT(launch_stop(&ctx, 0) == 0);
    /* after a platform device, the function's binding refused: the VM
     * destroyed with both */
    ctx.pt_dev[0] = 0x09030000ULL;
    ctx.pt_dev[1] = 0x08;
    intr_calls = nassigned = 0;
    intr_rc = -EBUSY;
    TEST_ASSERT(launch_create(&ctx) == -EBUSY && nassigned == 2 && intr_calls == 1 &&
                last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL);
    intr_rc = 0;
}

/* ADR-0040's guest reset in launch_boot: paused and reset by the HSM, then
 * the virtio devices and then the PCI bus reset, before the kernel is
 * loaded again for the next start; the guest's power-off then ends it.
 * Only the reset resets the bus: the stop resets virtio alone. */
static void v_reset(void *dev)
{
    if (vresets++ == 0) {
        vreset_at = ncalls;
        presets_seen = presets;
    }
    virtio_reset_dev(dev);
}

static void test_guest_reset(void)
{
    static const unsigned ev[] = { HV_HSM_LIFELINE_GUEST_RESET, HV_HSM_LIFELINE_GUEST_OFF };
    static struct virtio_ops ops = { .name = "vreset", .nvq = 1, .reset = v_reset };
    static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } dev;
    static const struct virtio_where w = { .ipa = 0x0a000000ULL, .irq = 48, .slot = -1 };
    struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = 1, .ram_gpa = GUEST_RAM_BASE,
                         .ram_size = GUEST_INITRD_IPA - GUEST_RAM_BASE + 0x100000 };
    volatile sig_atomic_t stop = 0;
    char path[] = "/tmp/vmmapi-image-XXXXXX";
    uint8_t hdr[IMAGE_HDR_SIZE] = { 0 };
    int fd = mkstemp(path), at;

    hdr[16] = IMAGE_HDR_SIZE;                   /* image_size; text_offset 0, LE */
    memcpy(hdr + 56, "ARM\x64", 4);
    TEST_ASSERT(fd >= 0 && write(fd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr) && close(fd) == 0);
    virtio_linkup(&dev.base, &ops, NULL, NULL, dev.vq);
    TEST_ASSERT(virtio_attach(&dev.base, 4, &w) == 0);
    boot = &ctx;
    boot_ev = ev;
    query_state = HV_HSM_VM_QUERY_QUIESCED;
    ncalls = starts = stale_starts = vresets = presets = 0;
    TEST_ASSERT(launch_boot(&ctx, path, NULL, "", NULL, &stop) == 0);
    TEST_ASSERT(starts == 2 && stale_starts == 0 && presets == 1 && vresets == 2 && presets_seen == 0);
    at = vreset_at;
    TEST_ASSERT(at > 0 && at < (int)(sizeof(calls) / sizeof(calls[0])) && calls[at - 1] == HV_HSM_IOCTL_VM_RESET &&
                preset_at == at);
    /* then the next boot: still ours, the lifeline query and the start */
    TEST_ASSERT(calls[at] == HV_HSM_IOCTL_SETUP_VM_EVENT_FD && calls[at + 1] == HV_HSM_IOCTL_SETUP_VM_EVENT_FD &&
                calls[at + 2] == HV_HSM_IOCTL_VM_QUERY && calls[at + 3] == HV_HSM_IOCTL_VM_START);
    boot = NULL;
    boot_ev = NULL;
    query_state = 0;
    unlink(path);
}

/* A VM another process destroyed takes our registration with it: the
 * drop after the wake answers EINVAL (EPERM: another model's since), or
 * the registration again EBUSY (taken in between). Then nothing of the
 * vmid is touched -- no PAUSE, RESET or DESTROY after the wake -- our RAM
 * is let go and the launch fails. The registration again refused for
 * another reason: still ours, so destroyed. A registration refused at the
 * launch: no start, the VM destroyed, the launch's failure. EEE is the
 * registration and the ask before the start; the stop asks once more. */
static void test_vm_lost(void)
{
    static const unsigned ev[] = { HV_HSM_LIFELINE_GUEST_OFF };
    static const struct { int skip, rc, want; const char *steps; } c[] = {
        { 3, -EINVAL, -ESTALE, "EEE" "E" "EE" }, { 3, -EPERM, -ESTALE, "EEE" "E" "EE" },
        { 4, -EBUSY, -ESTALE, "EEE" "EE" "EE" }, { 4, -ENODEV, -ENODEV, "EEE" "EEE" "PD" },
        { 0, -EBUSY, -EBUSY, "ED" },
    };
    char path[] = "/tmp/vmmapi-image-XXXXXX";
    uint8_t hdr[IMAGE_HDR_SIZE] = { 0 };
    int fd = mkstemp(path);

    hdr[16] = IMAGE_HDR_SIZE;
    memcpy(hdr + 56, "ARM\x64", 4);
    TEST_ASSERT(fd >= 0 && write(fd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr) && close(fd) == 0);
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        struct vmctx ctx = { .fd = 3, .vmid = 2, .launched = 1, .ram_gpa = GUEST_RAM_BASE,
                             .ram_size = GUEST_INITRD_IPA - GUEST_RAM_BASE + 0x100000 };
        volatile sig_atomic_t stop = 0;

        boot = &ctx;
        boot_ev = ev;
        query_state = HV_HSM_VM_QUERY_QUIESCED;
        ncalls = starts = 0;
        fail_cmd = HV_HSM_IOCTL_SETUP_VM_EVENT_FD;
        fail_skip = c[i].skip;
        fail_rc = c[i].rc;
        TEST_ASSERT(launch_boot(&ctx, path, NULL, "", NULL, &stop) == c[i].want);
        TEST_ASSERT(starts == (c[i].skip != 0) && strcmp(steps(), c[i].steps) == 0 &&
                    count(HV_HSM_IOCTL_VM_RESET) == 0 && ctx.ram == NULL && ctx.evfd == 0);
    }
    fail_rc = fail_skip = 0;
    boot = NULL;
    boot_ev = NULL;
    query_state = 0;
    unlink(path);
}

int main(void)
{
    test_abi_fallback();
    test_affinity();
    test_memseg();
    test_pt_intx();
    test_pt_two();
    test_tee_launch();
    test_scrub();
    test_reclaim();
    test_guest_reset();
    (void)alarm(20);        /* a lost VM not noticed waits for ever */
    test_vm_lost();
    (void)alarm(0);
    struct vmctx ctx = { .fd = -1, .vmid = 1 };

    /* Nothing mapped: every lookup fails. */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40000000ULL, 4) == NULL);

    ctx.ram = ram;
    ctx.ram_gpa = 0x40000000ULL;
    ctx.ram_size = sizeof(ram);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40000000ULL, 4) == ram);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40001000ULL, 0x3000) == ram + 0x1000);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40003FFFULL, 1) == ram + 0x3FFF);
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40003FFFULL, 2) == NULL);    /* past end */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x3FFFFFFFULL, 2) == NULL);    /* before */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40004000ULL, 0) == NULL);    /* at end */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40000000ULL, SIZE_MAX) == NULL);
    TEST_ASSERT(paddr_guest2host(&ctx, UINT64_MAX - 1, 4) == NULL);   /* wraps */
    TEST_ASSERT(paddr_guest2host(&ctx, 0x40001000ULL, (size_t)-0x1000) == NULL);

    /* ADR-0038: the launched VM's stub, checked word for word against what
     * the GNU assembler emits for the same instructions. */
    {
        uint32_t w[LAUNCH_STUB_WORDS];
        size_t n = launch_stub(w, 0x47FFFFF0ULL, 0x4B4F4D454D2D4D44ULL, 0);
        static const uint32_t as[] = {
            0xD2800684U,    /* movz x4, #0x34 */
            0xF2A12004U,    /* movk x4, #0x900, lsl #16 */
            0xB8404483U,    /* ldr  w3, [x4], #4 */
            0xB9400002U,    /* ldr  w2, [x0] */
            0xD29FFE01U,    /* movz x1, #0xfff0 */
            0xF2A8FFE1U,    /* movk x1, #0x47ff, lsl #16 */
            0xD289A880U,    /* movz x0, #0x4d44 */
            0xF2A9A5A0U,    /* movk x0, #0x4d2d, lsl #16 */
            0xF2C9A8A0U,    /* movk x0, #0x4d45, lsl #32 */
            0xF2E969E0U,    /* movk x0, #0x4b4f, lsl #48 */
            0xB9000022U,    /* str  w2, [x1] */
            0xD5033F9FU,    /* dsb  sy */
            0xF9000420U,    /* str  x0, [x1, #8] */
            0xD5033F9FU,    /* dsb  sy */
            0x14000000U,    /* b    . */
        };

        TEST_ASSERT(n == sizeof(as) / sizeof(as[0]));
        for (size_t i = 0; i < n; i++)
            TEST_ASSERT(w[i] == as[i]);
        /* Zero halfwords take no movk: an address of 0x40000000 is two words. */
        TEST_ASSERT(launch_stub(w, 0x40000000ULL, 1, 0) == 4 + 2 + 1 + 5);
        /* the device's PeripheralID0 at addr + 4, after the FDT
         * word and before the dsb; 0x9030000 + 0xFE0 is two words. */
        n = launch_stub(w, 0x47FFFFF0ULL, 0x4B4F4D454D2D4D44ULL, 0x9030000ULL);
        static const uint32_t dev[] = {
            0xD281FC06U,    /* movz x6, #0xfe0 */
            0xF2A12066U,    /* movk x6, #0x903, lsl #16 */
            0xB94000C5U,    /* ldr  w5, [x6] */
            0xB9000425U,    /* str  w5, [x1, #4] */
        };
        TEST_ASSERT(n == sizeof(as) / sizeof(as[0]) + 4);
        for (size_t i = 0; i < 11; i++)
            TEST_ASSERT(w[i] == as[i]);
        for (size_t i = 0; i < 4; i++)
            TEST_ASSERT(w[11 + i] == dev[i]);
        for (size_t i = 11; i < sizeof(as) / sizeof(as[0]); i++)
            TEST_ASSERT(w[i + 4] == as[i]);
        TEST_ASSERT(launch_stub(w, 0xFFFFFFFFFFFFFFF0ULL, ~0ULL, 0xFFFFFFFFFFFF0000ULL) ==
                    LAUNCH_STUB_WORDS);
    }

    /* the Image header (booting.rst) against this layout. */
    {
        uint8_t h[IMAGE_HDR_SIZE] = { 0 };
        uint64_t span = 0, v;
        const uint64_t room = GUEST_DTB_IPA - GUEST_KERNEL_IPA;

        memcpy(h + 56, "ARM\x64", 4);
        v = 0x510000;
        memcpy(h + 16, &v, 8);                          /* image_size */
        v = 0xA;
        memcpy(h + 24, &v, 8);                          /* LE, 4K, anywhere */
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == 0 && span == 0x510000);
        TEST_ASSERT(image_check(h, 0x600000, &span) == 0 && span == 0x600000);
        TEST_ASSERT(image_check(h, IMAGE_HDR_SIZE - 1, &span) == -EINVAL);
        v = room;                                       /* just fits */
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == 0);
        v = room + 1;                                   /* bss reaches the DTB */
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EFBIG);
        v = 0x510000;
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, room + 1, &span) == -EFBIG);     /* file too */
        v = 0;                                          /* pre-3.17 */
        memcpy(h + 16, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
        v = 0x510000;
        memcpy(h + 16, &v, 8);
        v = 0x80000;                                    /* entry is fixed */
        memcpy(h + 8, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
        v = 0;
        memcpy(h + 8, &v, 8);
        v = 0xB;                                        /* big-endian */
        memcpy(h + 24, &v, 8);
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
        v = 0xA;
        memcpy(h + 24, &v, 8);
        h[59] = 0x65;                                   /* not "ARM\x64" */
        TEST_ASSERT(image_check(h, 0x4A9000, &span) == -EINVAL);
    }

    printf("vmmapi %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

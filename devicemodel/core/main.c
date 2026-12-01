/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-001: hyper-dm -- serve one statically configured VM's io_reqs until
 * SIGINT/SIGTERM. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dm.h"

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;     /* and the blocking wait returns EINTR */
}

static int usage(void)
{
    fprintf(stderr, "usage: hyper-dm --vmid N [--test-dev]\n");
    return 2;
}

int main(int argc, char **argv)
{
    struct sigaction sa = { .sa_handler = on_signal };  /* no SA_RESTART */
    struct vmctx ctx = { .fd = -1 };
    struct dm_stats st = { 0 };
    unsigned int ver = 0;
    char *end;
    long vmid;
    int rc;

    int test_dev = argc == 4 && strcmp(argv[3], "--test-dev") == 0;

    if ((argc != 3 && !test_dev) || strcmp(argv[1], "--vmid") != 0)
        return usage();
    errno = 0;
    vmid = strtol(argv[2], &end, 10);
    if (errno != 0 || end == argv[2] || *end != '\0' || vmid < 0 || vmid > 0xFFFF)
        return usage();

    setvbuf(stdout, NULL, _IOLBF, 0);
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    rc = vm_open(&ctx, (unsigned int)vmid, &ver);
    if (rc != 0) {
        fprintf(stderr, "dm: open HSM: %s\n", strerror(-rc));
        return 1;
    }
    rc = vm_attach_ioreq_client(&ctx);
    if (rc != 0) {
        fprintf(stderr, "dm: vm%ld attach: %s\n", vmid, strerror(-rc));
        vm_close(&ctx);
        return 1;
    }
    printf("dm: vm%ld attached, ABI %u.%u\n", vmid, ver >> 16, ver & 0xFFFFU);

    /* ABI 1.1 added the RAM window (ADR-0035 rule 1: check the minor). */
    rc = (ver & 0xFFFFU) >= 1 ? vm_setup_memory(&ctx) : -ENODEV;
    if (rc != 0 && rc != -ENODEV)
        fprintf(stderr, "dm: vm%ld guest RAM: %s\n", vmid, strerror(-rc));
    int setup_failed = test_dev && testdev_init(&ctx) != 0;
    if (setup_failed) {
        fprintf(stderr, "dm: test device registration failed\n");
        stop_requested = 1;     /* dm_run stops the consumer and returns */
    }

    rc = dm_run(&ctx, &st, &stop_requested);
    if (rc == DM_STOPPED_ELSEWHERE) {
        printf("dm: vm%ld consumer stopped elsewhere\n", vmid);
        rc = 0;
    } else if (rc != 0) {
        fprintf(stderr, "dm: vm%ld io_req loop: %s\n", vmid, strerror(-rc));
    }
    vm_close(&ctx);
    printf("dm: vm%ld stopped, io_req %llu unhandled %llu hsm %llu\n", vmid,
           st.handled, st.unhandled, st.hsm_handled);
    return rc != 0 || setup_failed;
}

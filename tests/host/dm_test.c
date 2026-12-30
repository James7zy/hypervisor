/* SPDX-License-Identifier: BSD-3-Clause */
/* the device model's main loop against a scripted vmmapi. Each WAIT
 * takes the next script step: a request, or an error the real HSM returns
 * (-EINTR on a signal, -ENODEV once stopped). STOP answers from its own
 * script; COMPLETE can be made to fail. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "host_test.h"
#include "vmmapi.h"
#include "dm.h"
#include "mem.h"
#include "inout.h"

int tests_run;
int tests_failed;

struct step {
    int rc;                     /* 0: deliver req */
    int sets_stop;              /* a signal arrived during this wait */
    struct hv_hsm_io_req req;
};

static volatile sig_atomic_t stop;
static struct step script[8];
static unsigned int script_len, script_pos;
static struct hv_hsm_io_req done[8];
static unsigned int done_len;
static int complete_fail[4];    /* COMPLETE results to return first, 0-ended */
static unsigned int complete_pos, complete_calls;
static int stop_rc[4];          /* STOP results in order; then 0 */
static unsigned int stop_pos, stop_calls;

int vm_wait_ioreq(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    (void)ctx;
    if (script_pos == script_len)
        return -EFAULT;         /* the test ran off its script */
    struct step *s = &script[script_pos++];
    if (s->sets_stop)
        stop = 1;
    if (s->rc == 0)
        *req = s->req;
    return s->rc;
}

int vm_notify_request_done(struct vmctx *ctx, const struct hv_hsm_io_req *req)
{
    (void)ctx;
    complete_calls++;
    if (complete_pos < 4 && complete_fail[complete_pos] != 0)
        return complete_fail[complete_pos++];
    done[done_len++] = *req;
    return 0;
}

int vm_destroy_ioreq_client(struct vmctx *ctx, unsigned long long *handled)
{
    (void)ctx;
    stop_calls++;
    int rc = stop_pos < 4 ? stop_rc[stop_pos++] : 0;
    if (rc == 0)
        *handled = done_len;
    return rc;
}

static void reset(void)
{
    stop = 0;
    script_len = script_pos = done_len = 0;
    memset(complete_fail, 0, sizeof(complete_fail));
    memset(stop_rc, 0, sizeof(stop_rc));
    complete_pos = complete_calls = stop_pos = stop_calls = 0;
}

static int port_7(struct vmctx *ctx, int vcpu, int in, int port, int bytes,
                  uint32_t *eax, void *arg)
{
    (void)ctx; (void)vcpu; (void)in; (void)port; (void)bytes; (void)arg;
    *eax = 7;
    return 0;
}

static void add_req(unsigned int dir, unsigned long long addr,
                    unsigned long long size, unsigned long long value)
{
    unsigned int i = script_len++;

    script[i] = (struct step){ .req = { .slot = i % 2, .dir = dir, .addr = addr,
                                        .size = size, .value = value,
                                        .type = HV_HSM_IO_TYPE_MMIO } };
}

/* ABI 1.3: the same as a port request. */
static void add_pio(unsigned int dir, unsigned long long port, unsigned long long size)
{
    add_req(dir, port, size, 0);
    script[script_len - 1].req.type = HV_HSM_IO_TYPE_PORTIO;
}

static void add_err(int rc, int sets_stop)
{
    script[script_len++] = (struct step){ .rc = rc, .sets_stop = sets_stop };
}

static int source_calls;
static void on_source(void *arg)
{
    char b;

    if (read(*(int *)arg, &b, 1) == 1)
        source_calls++;
}

static int answer42(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                    int size, uint64_t *val, void *arg1, long arg2)
{
    (void)ctx; (void)vcpu; (void)addr; (void)size; (void)arg1; (void)arg2;
    if (dir == MEM_F_READ)
        *val = 42;
    return 0;
}

int main(void)
{
    /* dm_run ppolls the HSM fd before each WAIT: /dev/zero is always
     * readable, so the script alone decides what WAIT returns. */
    struct vmctx ctx = { .fd = open("/dev/zero", O_RDONLY), .vmid = 1 };
    struct dm_stats st;

    TEST_ASSERT(ctx.fd >= 0);

    /* Nothing is registered yet: a read sees an empty bus (all ones, cut to
     * the access width), a write is dropped; both go back to the HSM. A
     * signal then interrupts the wait and the consumer is stopped. */
    reset();
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 1, 0);
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 2, 0);
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 3, 0);
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 4, 0);
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 8, 0);
    add_req(HV_HSM_IO_DIR_WRITE, 0x9010004ULL, 4, 0xA5A5C3C3ULL);
    add_err(-EINTR, 1);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(st.handled == 6 && st.unhandled == 6 && st.hsm_handled == 6);
    TEST_ASSERT(done_len == 6 && stop_calls == 1);
    TEST_ASSERT(done[0].value == 0xFFULL);
    TEST_ASSERT(done[1].value == 0xFFFFULL);
    TEST_ASSERT(done[2].value == 0xFFFFFFULL);
    TEST_ASSERT(done[3].value == 0xFFFFFFFFULL);
    TEST_ASSERT(done[4].value == ~0ULL);
    TEST_ASSERT(done[5].value == 0xA5A5C3C3ULL);   /* write returned as given */
    TEST_ASSERT(done[5].slot == script[5].req.slot && done[5].addr == 0x9010004ULL);

    /* a registered device answers before the empty bus does; an
     * access outside it still misses. */
    struct mem_range dev = { .name = "t", .flags = MEM_F_RW, .handler = answer42,
                             .base = 0x9010000ULL, .size = 4 };
    TEST_ASSERT(register_mem(&dev) == 0);
    reset();
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 4, 0);
    add_req(HV_HSM_IO_DIR_READ, 0x9010004ULL, 4, 0);
    add_err(-EINTR, 1);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(st.handled == 2 && st.unhandled == 1);
    TEST_ASSERT(done[0].value == 42 && done[1].value == 0xFFFFFFFFULL);
    TEST_ASSERT(unregister_mem(&dev) == 0);

    /* a port request goes to the port table only -- an MMIO
     * range at the same number does not answer it, nor a port range an
     * MMIO request, nor either table a type it does not know; a missed
     * read is all ones at its width. */
    struct mem_range low = { .name = "low", .flags = MEM_F_RW, .handler = answer42,
                             .base = 0x60ULL, .size = 4 };
    struct inout_port kbd = { "kbd", 0x60, 1, IOPORT_F_IN, port_7, NULL };
    TEST_ASSERT(register_mem(&low) == 0 && register_inout(&kbd) == 0);
    reset();
    add_pio(HV_HSM_IO_DIR_READ, 0x60, 1);
    add_pio(HV_HSM_IO_DIR_READ, 0x61, 2);
    add_req(HV_HSM_IO_DIR_READ, 0x60ULL, 1, 0);
    add_req(HV_HSM_IO_DIR_READ, 0x60ULL, 1, 0);
    script[script_len - 1].req.type = 2;            /* PCICFG: no table takes it */
    add_err(-EINTR, 1);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(st.handled == 4 && st.unhandled == 2);
    TEST_ASSERT(done[0].value == 7 && done[1].value == 0xFFFFULL && done[2].value == 42 &&
                done[3].value == 0xFFULL);
    TEST_ASSERT(done[0].type == HV_HSM_IO_TYPE_PORTIO && done[2].type == HV_HSM_IO_TYPE_MMIO);
    TEST_ASSERT(unregister_mem(&low) == 0 && unregister_inout(&kbd) == 0);

    /* A signal outside the wait (stop already set) is not lost: the loop
     * stops before waiting at all. */
    reset();
    stop = 1;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(stop_calls == 1 && script_pos == 0);

    /* A request arrives while stopping (STOP: EBUSY): it is served, then
     * the stop goes through -- no vCPU is left blocked on this DM. */
    reset();
    stop = 1;
    stop_rc[0] = -EBUSY;
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 4, 0);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(stop_calls == 2 && done_len == 1 && st.handled == 1);

    /* COMPLETE interrupted by a signal before the HSM took it: retried, the
     * request is completed exactly once. */
    reset();
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 4, 0);
    add_err(-EINTR, 1);
    complete_fail[0] = -EINTR;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(complete_calls == 2 && done_len == 1 && st.handled == 1);

    /* A wakeup with no stop request (EINTR, stop clear) keeps serving. */
    reset();
    add_err(-EINTR, 0);
    add_req(HV_HSM_IO_DIR_WRITE, 0x9010000ULL, 4, 1);
    add_err(-EINTR, 1);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
    TEST_ASSERT(st.handled == 1);

    /* The consumer was stopped from elsewhere: reported, and no STOP. */
    reset();
    add_err(-ENODEV, 0);
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == DM_STOPPED_ELSEWHERE);
    TEST_ASSERT(stop_calls == 0);

    /* Any other WAIT, COMPLETE or STOP failure is passed up. */
    reset();
    add_err(-EFAULT, 0);
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == -EFAULT);
    reset();
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 4, 0);
    complete_fail[0] = -EINVAL;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == -EINVAL);
    TEST_ASSERT(st.handled == 0);
    reset();
    stop = 1;
    stop_rc[0] = -EINVAL;
    TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == -EINVAL);

    /* ADR-0040: a lifeline event on the eventfd ends the loop like a
     * stop -- the request that came with it is served first, the consumer
     * stopped -- and reports DM_VM_EVENT; the HSM's count adds up across
     * attaches instead of being overwritten. */
    int efd = eventfd(0, EFD_NONBLOCK);
    uint64_t one = 1, v;

    TEST_ASSERT(efd >= 0);
    reset();
    add_req(HV_HSM_IO_DIR_READ, 0x9010000ULL, 4, 0);
    TEST_ASSERT(write(efd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    memset(&st, 0, sizeof(st));
    st.hsm_handled = 5;                         /* an earlier attach's */
    TEST_ASSERT(dm_run(&ctx, &st, &stop, efd) == DM_VM_EVENT);
    TEST_ASSERT(done_len == 1 && stop_calls == 1 && st.hsm_handled == 6);
    TEST_ASSERT(read(efd, &v, sizeof(v)) < 0 && errno == EAGAIN);   /* drained */

    /* With nothing to serve: the event wakes the wait, a stop ends it. */
    TEST_ASSERT(write(efd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    stop = 0;
    TEST_ASSERT(dm_wait_event(&stop, efd) == DM_VM_EVENT);
    TEST_ASSERT(read(efd, &v, sizeof(v)) < 0 && errno == EAGAIN);
    stop = 1;
    TEST_ASSERT(dm_wait_event(&stop, efd) == 0);
    close(efd);
    close(ctx.fd);

    /* an event source (a tap's fd) is polled with the rest: when it
     * is readable its callback runs; disabled, it is left alone. */
    {
        int pfd[2];
        char b;

        TEST_ASSERT(pipe(pfd) == 0);
        TEST_ASSERT(dm_add_fd(pfd[0], on_source, &pfd[0]) == 0);
        TEST_ASSERT(write(pfd[1], "x", 1) == 1);
        reset();
        add_err(-EINTR, 1);
        TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
        TEST_ASSERT(source_calls == 0);             /* added disabled */
        dm_enable_fd(pfd[0], 1);
        reset();
        add_err(-EINTR, 1);
        TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
        TEST_ASSERT(source_calls == 1);             /* it drained the byte */
        dm_enable_fd(pfd[0], 0);
        TEST_ASSERT(write(pfd[1], "y", 1) == 1);
        reset();
        add_err(-EINTR, 1);
        TEST_ASSERT(dm_run(&ctx, &st, &stop, -1) == 0);
        TEST_ASSERT(source_calls == 1 && read(pfd[0], &b, 1) == 1 && b == 'y');
        close(pfd[0]);
        close(pfd[1]);
    }

    /* Room for a VM with every device, the NIC and the socket device on
     * vhost with a completion eventfd per ring, a second disk and the virtio
     * core's own: twenty-three sources, the one above among them; a
     * twenty-fourth is refused. */
    for (int i = 1; i < 23; i++)
        TEST_ASSERT(dm_add_fd(1000 + i, on_source, NULL) == 0);
    TEST_ASSERT(dm_add_fd(1023, on_source, NULL) == -ENOSPC);

    printf("dm %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

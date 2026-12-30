/* SPDX-License-Identifier: BSD-3-Clause */
/* The whole DM (main.c and all) launching a VM on an HSM the test plays,
 * while the kernel's random number generator has no seed: --vrnd waits for
 * the seed before the VM exists, never on the loop that serves the guest. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/wait.h>
#include "host_test.h"
#include "vmmapi.h"

#undef main                     /* the Makefile names the DM's own dm_main */
int dm_main(int argc, char **argv);

int tests_run;
int tests_failed;

/* The generator: unseeded until a blocking getrandom waited, which SIGTERM
 * ends once if `sig`; every call fails with `err` if set. */
static int seeded, sig, err;

/* What the DM did goes between its own lines, on stderr: n asked without
 * waiting, w waited, o opened the source (O: a child would inherit it),
 * C created the VM. */
static void did(char c)
{
    fprintf(stderr, "\n#%c\n", c);
}

ssize_t __wrap_getrandom(void *buf, size_t len, unsigned int flags)
{
    did(flags == 0U ? 'w' : flags == GRND_NONBLOCK ? 'n' : '?');
    errno = err;
    if (errno == 0 && !seeded && flags == GRND_NONBLOCK)
        errno = EAGAIN;
    if (errno == 0 && flags == 0U && sig) {
        sig = 0;
        (void)raise(SIGTERM);
        errno = EINTR;
    }
    if (errno != 0)
        return -1;
    seeded |= flags == 0U;
    memset(buf, 0, len);
    return (ssize_t)len;
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...)
{
    if (strcmp(path, "/dev/urandom") == 0)
        did((flags & O_CLOEXEC) ? 'o' : 'O');
    return __real_open(strcmp(path, "/dev/acrn_hsm") == 0 ? "/dev/null" : path, flags);
}

int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;

    (void)fd;
    va_start(ap, cmd);
    if (cmd == HV_HSM_IOCTL_VERSION)
        *va_arg(ap, unsigned int *) = (1U << 16) | 0xFFFFU;
    va_end(ap);
    if (cmd != HV_HSM_IOCTL_VM_CREATE)
        return 0;
    did('C');
    errno = ENODEV;             /* the DM ends here */
    return -1;
}

/* Runs the DM; what it did, in order, m being its line about the wait. "!"
 * alone: it did not end by itself with exit code 1. */
static const char *dm(const char *opt)
{
    static char did_[32], out[4096];
    char *argv[] = { "hyper-dm", "--vmid", "2", "--kernel", "/dev/null", (char *)opt, NULL };
    size_t len = 0, n = 0;
    ssize_t r;
    int p[2], st = 0;
    pid_t pid;

    fflush(NULL);
    if (pipe(p) != 0 || (pid = fork()) < 0)
        return "!";
    if (pid == 0) {
        (void)dup2(p[1], STDOUT_FILENO);
        (void)dup2(p[1], STDERR_FILENO);
        (void)close(p[1]);
        st = dm_main(6, argv);
        fflush(NULL);
        _exit(st);
    }
    (void)close(p[1]);
    while (len < sizeof(out) - 1 && (r = read(p[0], out + len, sizeof(out) - 1 - len)) > 0)
        len += (size_t)r;
    (void)close(p[0]);
    out[len] = '\0';
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 1)
        return "!";
    for (char *s = strtok(out, "\n"); s != NULL && n < sizeof(did_) - 1; s = strtok(NULL, "\n"))
        if (s[0] == '#' || strncmp(s, "virtio_rnd: waiting", 19) == 0)
            did_[n++] = s[0] == '#' ? s[1] : 'm';
    did_[n] = '\0';
    printf("dm %s: %s\n", opt, did_);
    return did_;
}

int main(void)
{
    TEST_ASSERT(strcmp(dm("--vrnd"), "nmwoC") == 0);    /* no seed: says so, waits */
    TEST_ASSERT(strcmp(dm("--vcon"), "C") == 0);        /* no --vrnd: nothing to wait for */
    sig = 1;                                            /* told to stop: no VM to take back */
    TEST_ASSERT(strcmp(dm("--vrnd"), "nmw") == 0);
    sig = 0;
    err = ENOSYS;                                       /* cannot know: no VM on weak numbers */
    TEST_ASSERT(strpbrk(dm("--vrnd"), "oOC!") == NULL);
    err = 0;
    seeded = 1;
    TEST_ASSERT(strcmp(dm("--vrnd"), "noC") == 0);      /* a seed: no wait, no line */

    printf("dm_rng_seed %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * vinput: the Linux gate's two ends of the DM's virtio-input (DM-020).
 *
 *   vinput src NAME         Service VM: create a uinput device -- KEY_A,
 *                           BTN_LEFT, REL_X/Y, ABS_X, LED_NUML/CAPSL,
 *                           INPUT_PROP_POINTER -- print its /dev/input
 *                           node, then on each SIGUSR1 emit a fixed
 *                           sequence, and print every LED event the device
 *                           is sent ("led CODE VALUE") until SIGTERM.
 *   vinput dump DEV COUNT   print DEV's ABS_X info ("abs MIN MAX FUZZ FLAT
 *                           RES"), then COUNT events ("ev TYPE CODE VALUE").
 *   vinput led DEV CODE VAL write one LED event and a SYN_REPORT to DEV.
 *
 * Build: aarch64-none-linux-gnu-gcc -static -O2 -s.
 */
#define _GNU_SOURCE                 /* ppoll */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/uinput.h>

static volatile sig_atomic_t kick, stop;

static void on_signal(int sig)
{
    if (sig == SIGUSR1)
        kick = 1;
    else
        stop = 1;
}

static int emit(int fd, int type, int code, int value)
{
    struct input_event e = { .type = (unsigned short)type, .code = (unsigned short)code,
                             .value = value };

    return write(fd, &e, sizeof(e)) == (ssize_t)sizeof(e) ? 0 : -1;
}

static int src(const char *name)
{
    static const int seq[][3] = {
        { EV_KEY, KEY_A, 1 }, { EV_SYN, SYN_REPORT, 0 }, { EV_KEY, KEY_A, 0 },
        { EV_SYN, SYN_REPORT, 0 }, { EV_REL, REL_X, 5 }, { EV_REL, REL_Y, -3 },
        { EV_SYN, SYN_REPORT, 0 }, { EV_ABS, ABS_X, 512 }, { EV_SYN, SYN_REPORT, 0 },
    };
    struct uinput_setup us = { .id = { BUS_VIRTUAL, 0x1234, 0x5678, 0x0102 } };
    struct uinput_abs_setup abs = { .code = ABS_X, .absinfo = { .minimum = -100,
        .maximum = 1023, .fuzz = 4, .flat = 8, .resolution = 10 } };
    struct sigaction sa = { .sa_handler = on_signal };
    sigset_t block, open_set;
    char sys[64], path[128];
    struct dirent *d;
    DIR *dir;
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);

    snprintf(us.name, sizeof(us.name), "%s", name);
    if (fd < 0 || ioctl(fd, UI_SET_EVBIT, EV_KEY) || ioctl(fd, UI_SET_KEYBIT, KEY_A) ||
        ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) || ioctl(fd, UI_SET_EVBIT, EV_REL) ||
        ioctl(fd, UI_SET_RELBIT, REL_X) || ioctl(fd, UI_SET_RELBIT, REL_Y) ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) || ioctl(fd, UI_SET_ABSBIT, ABS_X) ||
        ioctl(fd, UI_SET_EVBIT, EV_LED) || ioctl(fd, UI_SET_LEDBIT, LED_NUML) ||
        ioctl(fd, UI_SET_LEDBIT, LED_CAPSL) || ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_POINTER) ||
        ioctl(fd, UI_ABS_SETUP, &abs) || ioctl(fd, UI_DEV_SETUP, &us) ||
        ioctl(fd, UI_DEV_CREATE) || ioctl(fd, UI_GET_SYSNAME(sizeof(sys)), sys) < 0) {
        perror("uinput");
        return 1;
    }
    snprintf(path, sizeof(path), "/sys/class/input/%s", sys);
    dir = opendir(path);
    while (dir != NULL && (d = readdir(dir)) != NULL)
        if (strncmp(d->d_name, "event", 5) == 0)
            printf("/dev/input/%s\n", d->d_name);
    if (dir != NULL)
        closedir(dir);
    fflush(stdout);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    /* Signals only inside ppoll: one that lands before it is not lost. */
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGTERM);
    sigprocmask(SIG_BLOCK, &block, &open_set);
    while (!stop) {
        struct pollfd p = { fd, POLLIN, 0 };
        struct input_event e;

        if (kick) {
            kick = 0;
            for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
                if (emit(fd, seq[i][0], seq[i][1], seq[i][2]) != 0)
                    perror("emit");
            printf("sent %zu\n", sizeof(seq) / sizeof(seq[0]));
            fflush(stdout);
        }
        if (ppoll(&p, 1, NULL, &open_set) < 0 && errno != EINTR)
            break;
        while (read(fd, &e, sizeof(e)) == (ssize_t)sizeof(e))
            if (e.type == EV_LED) {
                printf("led %u %d\n", e.code, e.value);
                fflush(stdout);
            }
    }
    ioctl(fd, UI_DEV_DESTROY);
    return 0;
}

static int dump(const char *dev, long count)
{
    struct input_absinfo a;
    struct input_event e;
    int fd = open(dev, O_RDONLY);

    if (fd < 0 || ioctl(fd, EVIOCGABS(ABS_X), &a) != 0) {
        perror(dev);
        return 1;
    }
    printf("abs %d %d %d %d %d\n", a.minimum, a.maximum, a.fuzz, a.flat, a.resolution);
    fflush(stdout);
    for (; count > 0 && read(fd, &e, sizeof(e)) == (ssize_t)sizeof(e); count--) {
        printf("ev %u %u %d\n", e.type, e.code, e.value);
        fflush(stdout);
    }
    return count != 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "src") == 0)
        return src(argv[2]);
    if (argc == 4 && strcmp(argv[1], "dump") == 0)
        return dump(argv[2], strtol(argv[3], NULL, 0));
    if (argc == 5 && strcmp(argv[1], "led") == 0) {
        int fd = open(argv[2], O_WRONLY);

        if (fd < 0 || emit(fd, EV_LED, atoi(argv[3]), atoi(argv[4])) != 0 ||
            emit(fd, EV_SYN, SYN_REPORT, 0) != 0) {
            perror(argv[2]);
            return 1;
        }
        return 0;
    }
    fprintf(stderr, "usage: vinput src NAME | dump DEV COUNT | led DEV CODE VALUE\n");
    return 2;
}

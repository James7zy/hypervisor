/* SPDX-License-Identifier: BSD-3-Clause */
/* hyper-dm -- serve one statically configured VM's io_reqs until
 * SIGINT/SIGTERM. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/virtio_ids.h>
#include "dm.h"
#include "virtio_console.h"
#include "virtio_block.h"
#include "virtio_net.h"
#include "virtio_vsock.h"
#include "virtio_rnd.h"
#include "virtio_input.h"
#include "virtio_i2c.h"
#include "virtio_gpio.h"
#include "ivshmem.h"
#include "usb_dev.h"
#include "xhci.h"
#include "launch.h"
#include "guest_layout.h"
#ifdef GUEST_VIRTIO_BASE
#include "pl031.h"
#include "pci_ecam.h"
#include "virtio_mmio.h"
#else
#include "pci_conf1.h"
#include "virtio_pci.h"
#include "vrtc.h"
#endif

/* VM1's second virtio-mmio slot (its device tree carries the node). */
#define VCON_IPA  0x0b000200ULL
#define VCON_IRQ  98U           /* SPI 66 */

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;     /* and the blocking wait returns EINTR */
    dm_log_wait(0);         /* a line nobody takes does not hold the end */
}

/* Where the next device of the VM we boot goes. arm64: the
 * lowest free line, which picks the virtio-mmio slot. x86: the next PCI
 * slot from 1 (0 is the host bridge); its INTx line follows the slot. */
static int next_where(struct vmctx *ctx, struct virtio_where *w)
{
#ifdef GUEST_VIRTIO_BASE
    uint32_t gsi = 0;
    int rc = irq_alloc(&ctx->irqs, &gsi);

    if (rc == 0)
        *w = (struct virtio_where){ .slot = -1, .irq = gsi, .ipa = GUEST_VIRTIO_BASE +
                                    (gsi - GUEST_VIRTIO_GSI) * GUEST_VIRTIO_STRIDE };
    return rc;
#else
    static int slot;

    (void)ctx;
    *w = (struct virtio_where){ .slot = ++slot };
    return 0;
#endif
}

#ifdef GUEST_VIRTIO_BASE
#define VIRTIO_INTX_USAGE ""                    /* virtio-mmio: no MSI-X to turn off */
#else
#define VIRTIO_INTX_USAGE " [--virtio-intx]"
#endif

static int usage(void)
{
    fprintf(stderr, "usage: hyper-dm --vmid N [--test-dev] [--vcon] [--hold] [--launch-test [--pt DEV]]\n"
                    "       hyper-dm --vmid N --reclaim    (destroys VM N, its device model gone)\n"
                    "       hyper-dm --vmid N --kernel IMAGE [--ramdisk FILE] [--bootargs ARGS] [--vcon]\n"
                    "                [--vblk DISK]... [--vnet TAP[,vhost]] [--vsock CID] [--vrnd] [--vusb] [--vusb-tablet EVDEV] [--vusb-pt USBFS|PORT]... [--vinput EVDEV[,SERIAL]]\n"
                    "                [--ivshmem NAME[,SIZE]] [--vi2c BUS:ADDR[:ADDR...]]\n"
                    "                [--vgpio CHIP:LINE[,LINE...]]" VIRTIO_INTX_USAGE
                    " [--cpu_affinity PCPU,PCPU... [--tee] [--rtvm [--pmu] [--pt DEV [--pt DEV]]]]\n");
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

    int test_dev = 0, vcon = 0, vrnd = 0, vusb = 0, hold = 0, launch = 0, pci = 0, rtc = 0;
    int reclaim = 0;
    const char *kernel = NULL, *ramdisk = NULL, *bootargs = NULL, *vnet = NULL;
    const char *vblk[VIRTIO_BLOCK_MAX];
    unsigned int nvblk = 0;
    const char *ivshmem = NULL, *serial = NULL, *vi2c = NULL, *vgpio = NULL;
    const char *affinity = NULL, *vsock = NULL;
    int rtvm = 0, pmu = 0, tee = 0;
#ifndef GUEST_VIRTIO_BASE
    int vintx = 0;
#endif
    char *vinput = NULL, *tablet = NULL, *usbpt[3];
    int nusbpt = 0;
    struct pci_vdev *shm = NULL, *usb = NULL;

    if (argc < 3 || strcmp(argv[1], "--vmid") != 0)
        return usage();
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--test-dev") == 0 && !test_dev)
            test_dev = 1;
        else if (strcmp(argv[i], "--vcon") == 0 && !vcon)
            vcon = 1;
        else if (strcmp(argv[i], "--vrnd") == 0 && !vrnd)
            vrnd = 1;   /* an entropy device for the VM we launch */
        else if (strcmp(argv[i], "--vusb") == 0 && !vusb)
            vusb = 1;   /* an xHCI controller */
        else if (strcmp(argv[i], "--reclaim") == 0 && argc == 4)
            reclaim = 1;    /* alone: a VM whose device model died, destroyed */
        else if (strcmp(argv[i], "--hold") == 0 && !hold)
            hold = 1;   /* gate hook: take one request, never answer */
        else if (strcmp(argv[i], "--launch-test") == 0 && !launch)
            launch = 1; /* ADR-0038: launch the VM on our RAM, twice */
        else if (i + 1 < argc && strcmp(argv[i], "--pt") == 0) {
            /* a device the launch test's VM reads; a real-time VM's two */
            if ((rc = launch_pt_add(&ctx, argv[++i])) == -EEXIST)
                fprintf(stderr, "dm: --pt %s: that device is given already\n", argv[i]);
            if (rc != 0)
                return usage();
        }
        else if (i + 1 < argc && strcmp(argv[i], "--kernel") == 0 && !kernel)
            kernel = argv[++i];     /* an arm64 Image or x86 bzImage */
        else if (i + 1 < argc && strcmp(argv[i], "--ramdisk") == 0 && !ramdisk)
            ramdisk = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--bootargs") == 0 && !bootargs)
            bootargs = argv[++i];
        else if (i + 1 < argc && strcmp(argv[i], "--vblk") == 0) {
            if (nvblk == VIRTIO_BLOCK_MAX) {
                fprintf(stderr, "dm: --vblk %s: a VM takes %u disks at most\n", argv[i + 1],
                        VIRTIO_BLOCK_MAX);
                return usage();
            }
            vblk[nvblk++] = argv[++i];      /* a disk for the VM we launch: vda, vdb */
        }
        else if (i + 1 < argc && strcmp(argv[i], "--vnet") == 0 && !vnet)
            vnet = argv[++i];       /* a NIC on this tap */
        else if (i + 1 < argc && strcmp(argv[i], "--vsock") == 0 && !vsock)
            vsock = argv[++i];      /* a socket device, this guest CID */
        else if (i + 1 < argc && strcmp(argv[i], "--ivshmem") == 0 && !ivshmem)
            ivshmem = argv[++i];    /* shared memory with the VM we launch */
        else if (i + 1 < argc && strcmp(argv[i], "--vusb-tablet") == 0 && !tablet)
            tablet = argv[++i];     /* and a tablet on its port 1, of this evdev */
        else if (i + 1 < argc && strcmp(argv[i], "--vusb-pt") == 0 &&
                 nusbpt < (int)(sizeof(usbpt) / sizeof(usbpt[0])))
            usbpt[nusbpt++] = argv[++i];    /* and this Service VM USB device (usbfs node or port path,
                                             * as 2-1) on a free port of its speed */
        else if (i + 1 < argc && strcmp(argv[i], "--vinput") == 0 && !vinput)
            vinput = argv[++i];     /* a Service VM evdev for the VM we launch */
        else if (i + 1 < argc && strcmp(argv[i], "--vi2c") == 0 && !vi2c)
            vi2c = argv[++i];       /* a Service VM I2C adapter, allow-listed */
        else if (i + 1 < argc && strcmp(argv[i], "--vgpio") == 0 && !vgpio)
            vgpio = argv[++i];      /* Service VM gpiochip lines, allow-listed */
        else if (i + 1 < argc && strcmp(argv[i], "--cpu_affinity") == 0 && !affinity)
            affinity = argv[++i];   /* vCPU i on the i-th pCPU listed */
        else if (strcmp(argv[i], "--rtvm") == 0 && !rtvm)
            rtvm = 1;               /* and each owns its pCPU */
        else if (strcmp(argv[i], "--tee") == 0 && !tee)
            tee = 1;                /* an OP-TEE client, asked with the affinity */
        else if (strcmp(argv[i], "--pmu") == 0 && !pmu)
            pmu = 1;                /* passed through to the real-time VM */
#ifndef GUEST_VIRTIO_BASE
        else if (strcmp(argv[i], "--virtio-intx") == 0 && !vintx)
            vintx = 1;              /* virtio-pci devices offer INTx only */
#endif
        else
            return usage();
    }
    vusb |= tablet != NULL || nusbpt > 0;
    /* Booting is a mode of its own: no devices, no launch test. Only a VM
     * we boot gets an affinity. */
    if ((kernel == NULL && (ramdisk != NULL || bootargs != NULL || nvblk != 0 ||
                            vnet != NULL || vsock != NULL || vrnd || vusb || ivshmem != NULL || vinput != NULL ||
                            vi2c != NULL || vgpio != NULL || affinity != NULL)) ||
        (kernel != NULL && (launch || test_dev || hold)) ||
        (ctx.pt_dev[0] != 0 && !launch && !(kernel != NULL && rtvm)) ||
        (ctx.pt_dev[1] != 0 && !(kernel != NULL && rtvm)) ||
        (rtvm && affinity == NULL) || (pmu && !rtvm) || (tee && affinity == NULL))
        return usage();
#ifndef GUEST_VIRTIO_BASE
    if (vintx && kernel == NULL)
        return usage();             /* only a VM we boot has virtio-pci */
#endif
    errno = 0;
    vmid = strtol(argv[2], &end, 10);
    if (errno != 0 || end == argv[2] || *end != '\0' || vmid < 0 || vmid > 0xFFFF)
        return usage();
    /* a real-time VM gets nothing this process emulates (ACRN's
     * RTVM: passthrough and the hypervisor's own devices) -- a device of
     * ours puts us on its run-time path, and a stalled DM would stall it.
     * --pt is the device it takes (two at most); the hypervisor answers for
     * each function (its configuration space at its host BDF: x86 ports,
     * arm64 a trapped ECAM the tree describes), so it outlives us.
     * shortcut: only a real-time VM we boot takes --pt -- our PCI bus would
     * have to keep the function's slot free for any other (on arm64 the
     * hypervisor's ECAM window would hide our bus); and the arm64 tree
     * describes a PCI function only, not a platform device. */
    const char *emulated = vcon ? "--vcon" : nvblk ? "--vblk" : vnet ? "--vnet" :
                           vsock ? "--vsock" : vrnd ? "--vrnd" : vusb ? "--vusb" : vinput ? "--vinput" : ivshmem ? "--ivshmem" :
                           vi2c ? "--vi2c" : vgpio ? "--vgpio" : NULL;
    if (rtvm && emulated != NULL) {
        fprintf(stderr, "dm: vm%ld real-time: %s refused, the device model would emulate it\n",
                vmid, emulated);
        return 1;
    }

    dm_log_init();
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    rc = vm_open(&ctx, (unsigned int)vmid, &ver);
    if (rc != 0) {
        fprintf(stderr, "dm: open HSM: %s\n", strerror(-rc));
        return 1;
    }
    if (reclaim) {
        rc = launch_reclaim(&ctx, ver);
        vm_close(&ctx);
        return rc != 0;
    }
    if (kernel != NULL) {
        ctx.launched = 1;
        ctx.ram_gpa = GUEST_RAM_BASE;       /* ADR-0039 layout */
        ctx.ram_size = GUEST_RAM_MAX;
        ctx.cpu_affinity = affinity;
        ctx.rtvm = rtvm;
        ctx.pmu = pmu;
        ctx.tee = tee;
    }
    /* nor the RTC and the PCI bus every other VM we boot gets: no
     * io_req client at all, only the guest's power events. */
    if (kernel != NULL && rtvm) {
        rc = launch_boot(&ctx, kernel, ramdisk, bootargs, NULL, &stop_requested);
        vm_close(&ctx);
        return rc != 0;
    }
#ifdef GUEST_VIRTIO_BASE
    /* the lines our devices may hold, one per virtio-mmio slot. */
    (void)irq_table_init(&ctx.irqs, GUEST_VIRTIO_GSI, GUEST_VIRTIO_SLOTS);
#else
    /* x86: virtio-pci in the VM we boot; no devices for a
     * static VM (its tables have no PCI). */
    if (test_dev || (vcon && kernel == NULL)) {
        fprintf(stderr, "dm: vm%ld: %s not on this architecture yet\n", vmid,
                test_dev ? "--test-dev" : "a static VM's console");
        vm_close(&ctx);
        return 1;
    }
    /* the guest reaches PCI through ports, which come to us as
     * typed requests from ABI 1.3 on. */
    if (kernel != NULL) {
        if ((ver & 0xFFFFU) < 3U)
            rc = -ENOSYS;
        else
            rc = x86_pci_init(&ctx);
        if (rc != 0) {
            fprintf(stderr, "dm: vm%ld PCI: %s\n", vmid,
                    rc == -ENOSYS ? "port I/O needs HSM ABI 1.3" : strerror(-rc));
            vm_close(&ctx);
            return 1;
        }
        pci = 1;
        virtio_pci_use_msix(!vintx);
        /* and the CMOS RTC its tables describe (launch.c), on ports too. */
        rc = vrtc_init();
        if (rc != 0) {
            fprintf(stderr, "dm: vm%ld rtc: %s\n", vmid, strerror(-rc));
            vm_close(&ctx);
            return 1;
        }
        rtc = 1;
    }
#endif
    if (kernel != NULL) {
        /* In this order: console, disks, NIC, vsock, entropy, input, I2C,
         * GPIO (arm64: lines 97-105 and virtio0-8 when all are given; x86:
         * PCI slots from 1). */
        struct virtio_where w;

#ifdef GUEST_VIRTIO_BASE
        /* every VM we boot has the RTC its device tree describes. */
        rc = pl031_init(GUEST_RTC_BASE);
        if (rc != 0) {
            fprintf(stderr, "dm: vm%ld rtc: %s\n", vmid, strerror(-rc));
            vm_close(&ctx);
            return 1;
        }
        rtc = 1;
        /* and the PCI bus 0 behind its ECAM node. */
        rc = arm64_pci_init(&ctx);
        if (rc != 0) {
            fprintf(stderr, "dm: vm%ld PCI: %s\n", vmid, strerror(-rc));
            vm_close(&ctx);
            return 1;
        }
        pci = 1;
#endif
        /* before any device: work left for the next pass (a virtio queue
         * served again) always has its loop source, the pass's first */
        rc = dm_later_init();
        if (rc != 0) {
            fprintf(stderr, "dm: vm%ld next-pass source: %s\n", vmid, strerror(-rc));
            vm_close(&ctx);
            return 1;
        }
        if (vcon) {
            rc = next_where(&ctx, &w);
            if (rc == 0 && (rc = virtio_console_init(&ctx, &w)) != 0)
                fprintf(stderr, "dm: vm%ld console: %s\n", vmid, strerror(-rc));
            else if (rc != 0)
                fprintf(stderr, "dm: vm%ld console: no free line\n", vmid);
            if (rc != 0) {
                vm_close(&ctx);
                return 1;
            }
        }
        for (unsigned int k = 0; k < nvblk; k++) {
            rc = next_where(&ctx, &w);
#ifdef GUEST_VIRTIO_BASE
            w.eventfds = 1;             /* a vCPU's notify no longer waits for the file */
#endif
            if (rc == 0 && (rc = virtio_block_init(&ctx, &w, vblk[k])) != 0)
                fprintf(stderr, "dm: vm%ld disk %s: %s\n", vmid, vblk[k], strerror(-rc));
            else if (rc != 0)
                fprintf(stderr, "dm: vm%ld disk: no free line\n", vmid);
            if (rc != 0) {
                vm_close(&ctx);
                return 1;
            }
        }
        if (vnet != NULL) {
            /* TAP,vhost (ACRN's vhost option): the frames go through
             * the Service VM's vhost-net, not through the DM. */
            char name[32];
            char *opt;
            int tap, vhost = -1;

            snprintf(name, sizeof(name), "%s", vnet);
            opt = strchr(name, ',');
            if (opt != NULL && strcmp(opt, ",vhost") == 0) {
                *opt = '\0';
                vhost = open("/dev/vhost-net", O_RDWR | O_CLOEXEC);
                if (vhost < 0)
                    fprintf(stderr, "dm: vm%ld /dev/vhost-net: %s\n", vmid, strerror(errno));
            }
            tap = opt != NULL && vhost < 0 ? -EINVAL : virtio_net_tap_open(name);
            rc = tap < 0 ? tap : next_where(&ctx, &w);
            w.eventfds = 1;             /* its kicks and interrupts, as the rng's */
            if (tap < 0)
                fprintf(stderr, "dm: vm%ld tap %s: %s\n", vmid, vnet, strerror(-tap));
            else if (rc != 0)
                fprintf(stderr, "dm: vm%ld nic: no free line\n", vmid);
            else if ((rc = virtio_net_init(&ctx, &w, tap, vhost)) != 0)
                fprintf(stderr, "dm: vm%ld nic: %s\n", vmid, strerror(-rc));
            else if (vhost >= 0)
                printf("dm: vm%ld nic %s on vhost-net\n", vmid, name);
            if (rc != 0) {
                if (vhost >= 0)
                    close(vhost);
                if (tap >= 0)
                    close(tap);
                vm_close(&ctx);
                return 1;
            }
        }
        if (vsock != NULL) {
            /* its rings are the Service VM's vhost-vsock's */
            unsigned long long cid = strtoull(vsock, &end, 0);
            int fd = open("/dev/vhost-vsock", O_RDWR | O_CLOEXEC);

            rc = fd < 0 ? -errno : *end != '\0' ? -EINVAL : next_where(&ctx, &w);
            w.eventfds = 1;
            if (rc == 0)
                rc = virtio_vsock_init(&ctx, &w, cid, fd);
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld vsock %s: %s\n", vmid, vsock, strerror(-rc));
                if (fd >= 0)
                    close(fd);
                vm_close(&ctx);
                return 1;
            }
            printf("dm: vm%ld vsock cid %llu on vhost-vsock\n", vmid, cid);
        }
        if (vrnd) {
            int fd = virtio_rnd_open();

            rc = fd < 0 ? fd : next_where(&ctx, &w);
            /* its notifications and interrupts through the HSM's
             * ioeventfd and irqfd. */
            w.eventfds = 1;
            if (rc == 0)
                rc = virtio_rnd_init(&ctx, &w, fd);
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld rng: %s\n", vmid, strerror(-rc));
                if (fd >= 0)
                    close(fd);
                vm_close(&ctx);
                return 1;
            }
        }
        if (vinput != NULL) {
            char *comma = strchr(vinput, ',');      /* ACRN's EVDEV[,SERIAL] */

            if (comma != NULL) {
                *comma = '\0';
                serial = comma + 1;
            }
            int fd = virtio_input_open(vinput);

            rc = fd < 0 ? fd : next_where(&ctx, &w);
            if (rc == 0)
                rc = virtio_input_init(&ctx, &w, fd, serial);
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld input %s: %s\n", vmid, vinput, strerror(-rc));
                if (fd >= 0)
                    close(fd);
                vm_close(&ctx);
                return 1;
            }
        }
        if (vi2c != NULL) {
            uint8_t allow[VIRTIO_I2C_ADDRS];
            char path[32];
            int bus, fd = -1;

            rc = virtio_i2c_parse(vi2c, &bus, allow);
            if (rc == 0) {
                snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
                fd = open(path, O_RDWR | O_CLOEXEC);
                rc = fd < 0 ? -errno : next_where(&ctx, &w);
            }
            if (rc == 0)
                rc = virtio_i2c_init(&ctx, &w, fd, allow);
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld i2c %s: %s\n", vmid, vi2c, strerror(-rc));
                if (fd >= 0)
                    close(fd);
                vm_close(&ctx);
                return 1;
            }
        }
        if (vgpio != NULL) {
            uint8_t allow[VIRTIO_GPIO_LINES];
            char path[32];
            int chip, fd = -1;

            rc = virtio_gpio_parse(vgpio, &chip, allow);
            if (rc == 0) {
                snprintf(path, sizeof(path), "/dev/gpiochip%d", chip);
                fd = open(path, O_RDWR | O_CLOEXEC);
                rc = fd < 0 ? -errno : next_where(&ctx, &w);
            }
            if (rc == 0)
                rc = virtio_gpio_init(&ctx, &w, fd, allow);
            if (fd >= 0)
                close(fd);          /* the line request it made stays open */
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld gpio %s: %s\n", vmid, vgpio, strerror(-rc));
                vm_close(&ctx);
                return 1;
            }
        }
        if (ivshmem != NULL) {
            /* the first free PCI slot (x86: after the virtio ones). */
            rc = -EEXIST;
            for (int slot = 1; slot <= PCI_SLOTMAX && rc == -EEXIST; slot++)
                rc = pci_emul_add(&ctx, slot, &pci_ops_ivshmem, (char *)ivshmem, &shm);
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld ivshmem %s: %s\n", vmid, ivshmem, strerror(-rc));
                vm_close(&ctx);
                return 1;
            }
        }
        if (vusb) {
            /* the next free PCI slot: ivshmem keeps the one it had. */
            rc = -EEXIST;
            for (int slot = 1; slot <= PCI_SLOTMAX && rc == -EEXIST; slot++)
                rc = pci_emul_add(&ctx, slot, &pci_ops_xhci, NULL, &usb);
            if (rc != 0) {
                fprintf(stderr, "dm: vm%ld usb: %s\n", vmid, strerror(-rc));
                vm_close(&ctx);
                return 1;
            }
            printf("dm: vm%ld usb xhci at 00:%02x.0\n", vmid, usb->slot);
            if (tablet != NULL) {
                int fd = virtio_input_open(tablet);     /* opened and grabbed */
                struct usb_dev *u = fd < 0 ? NULL : usb_tablet_new(fd);

                rc = fd < 0 ? fd : u == NULL ? -errno : xhci_attach(usb, 1, u);
                if (rc != 0) {
                    fprintf(stderr, "dm: vm%ld usb tablet: %s\n", vmid, strerror(-rc));
                    vm_close(&ctx);
                    return 1;
                }
                printf("dm: vm%ld usb tablet on port 1 from %s\n", vmid, tablet);
            }
            for (int k = 0; k < nusbpt; k++) {
                struct usb_dev *u = usb_pt_new(usbpt[k]);
                int port = u == NULL ? -errno : xhci_attach_free(usb, u);

                if (port < 0) {
                    fprintf(stderr, "dm: vm%ld usb %s: %s\n", vmid, usbpt[k], strerror(-port));
                    vm_close(&ctx);
                    return 1;
                }
                printf("dm: vm%ld usb %s on port %d%s\n", vmid, usbpt[k], port, u->absent ? ", absent" : "");
            }
        }
        int devices = vcon || nvblk != 0 || vnet != NULL || vsock != NULL || vrnd || vinput != NULL || vi2c != NULL ||
                      vgpio != NULL || pci || rtc;
        rc = launch_boot(&ctx, kernel, ramdisk, bootargs, devices ? &st : NULL, &stop_requested);
        if (vcon) {
            unsigned long long tx, rx, dropped;

            virtio_console_counts(&tx, &rx, &dropped);
            printf("dm: vm%ld hvc0 tx %llu rx %llu", vmid, tx, rx);
            if (dropped)
                printf(" dropped %llu", dropped);
            printf("\n");
        }
        for (unsigned int k = 0; k < nvblk; k++) {
            unsigned long long rd, wr, fl, err;

            virtio_block_counts(k, &rd, &wr, &fl, &err);
            printf("dm: vm%ld vd%c reads %llu writes %llu flushes %llu errors %llu\n", vmid,
                   (int)('a' + k), rd, wr, fl, err);
        }
#ifdef GUEST_VIRTIO_BASE
        if (nvblk != 0) {
            unsigned long long io, kicks, irqfds;

            virtio_mmio_eventfd_counts(VIRTIO_ID_BLOCK, &io, &kicks, &irqfds);
            printf("dm: vm%ld blk notify io_req %llu ioeventfd %llu irqfd %llu\n", vmid,
                   io, kicks, irqfds);
        }
#endif
        if (vnet != NULL) {
            unsigned long long tx, rx, dropped;

            virtio_net_counts(&tx, &rx, &dropped);
            printf("dm: vm%ld net tx %llu rx %llu dropped %llu\n", vmid, tx, rx, dropped);
            unsigned long long io, kicks, irqfds;

#ifdef GUEST_VIRTIO_BASE
            virtio_mmio_eventfd_counts(VIRTIO_ID_NET, &io, &kicks, &irqfds);
#else
            virtio_pci_eventfd_counts(VIRTIO_ID_NET, &io, &kicks, &irqfds);
#endif
            printf("dm: vm%ld net notify io_req %llu ioeventfd %llu irqfd %llu\n", vmid,
                   io, kicks, irqfds);
        }
        if (vsock != NULL) {
            unsigned long long io, kicks, irqfds;

            /* kicks: the event queue's only; the others are vhost's */
#ifdef GUEST_VIRTIO_BASE
            virtio_mmio_eventfd_counts(VIRTIO_ID_VSOCK, &io, &kicks, &irqfds);
#else
            virtio_pci_eventfd_counts(VIRTIO_ID_VSOCK, &io, &kicks, &irqfds);
#endif
            printf("dm: vm%ld vsock notify io_req %llu ioeventfd %llu irqfd %llu\n", vmid,
                   io, kicks, irqfds);
        }
        if (vrnd) {
            unsigned long long bytes, refused;

            virtio_rnd_counts(&bytes, &refused);
            printf("dm: vm%ld rng bytes %llu refused %llu\n", vmid, bytes, refused);
            unsigned long long io, kicks, irqfds;

#ifdef GUEST_VIRTIO_BASE
            virtio_mmio_eventfd_counts(VIRTIO_ID_RNG, &io, &kicks, &irqfds);
#else
            virtio_pci_eventfd_counts(VIRTIO_ID_RNG, &io, &kicks, &irqfds);
#endif
            printf("dm: vm%ld rng notify io_req %llu ioeventfd %llu irqfd %llu\n", vmid,
                   io, kicks, irqfds);
        }
        if (vinput != NULL) {
            unsigned long long events, status, refused;

            virtio_input_counts(&events, &status, &refused);
            printf("dm: vm%ld input events %llu status %llu refused %llu\n", vmid, events,
                   status, refused);
        }
        if (usb != NULL) {
            unsigned long long cmds, events, irqs;

            xhci_counts(usb, &cmds, &events, &irqs);
            printf("dm: vm%ld usb commands %llu events %llu interrupts %llu\n", vmid, cmds,
                   events, irqs);
        }
        if (shm != NULL) {
            unsigned long long maps, unmaps, trapped;

            ivshmem_counts(shm, &maps, &unmaps, &trapped);
            printf("dm: vm%ld ivshmem maps %llu unmaps %llu trapped %llu", vmid, maps, unmaps,
                   trapped);
            if (shm->msix.capoff != 0)      /* the doorbell's MSI-X */
                printf(" msix sent %llu refused %llu", shm->msix.sent, shm->msix.refused);
            printf("\n");
        }
        if (vi2c != NULL) {
            unsigned long long ok, failed, denied, refused;

            virtio_i2c_counts(&ok, &failed, &denied, &refused);
            printf("dm: vm%ld i2c ok %llu failed %llu denied %llu refused %llu\n", vmid, ok,
                   failed, denied, refused);
        }
        if (vgpio != NULL) {
            unsigned long long ok, failed, refused, malformed, events;

            virtio_gpio_counts(&ok, &failed, &refused, &malformed, &events);
            printf("dm: vm%ld gpio ok %llu failed %llu refused %llu malformed %llu events %llu\n",
                   vmid, ok, failed, refused, malformed, events);
        }
        if (devices)
            printf("dm: vm%ld stopped, io_req %llu unhandled %llu hsm %llu\n", vmid,
                   st.handled, st.unhandled, st.hsm_handled);
        vm_close(&ctx);
        return rc != 0;
    }
    if (launch) {
        ctx.launched = 1;
        ctx.ram_gpa = GUEST_RAM_BASE;       /* ADR-0039 layout */
        ctx.ram_size = GUEST_RAM_MAX;
        for (int round = 1; round <= 2 && rc == 0; round++)
            rc = launch_test(&ctx);
        if (rc == 0)
            printf("dm: vm%ld launch test passed twice\n", vmid);
        vm_close(&ctx);
        return rc != 0;
    }

    dm_log_wait(DM_LOG_END_MS);     /* its vCPUs run already */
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
    const struct virtio_where vcon_at = { .ipa = VCON_IPA, .irq = VCON_IRQ, .slot = -1 };
    int setup_failed = 0;
#ifdef GUEST_VIRTIO_BASE
    setup_failed = test_dev && testdev_init(&ctx) != 0;
#endif
    setup_failed = setup_failed ||
                   (vcon && (irq_reserve(&ctx.irqs, VCON_IRQ) != 0 ||
                             virtio_console_init(&ctx, &vcon_at) != 0));
    if (setup_failed) {
        fprintf(stderr, "dm: device registration failed\n");
        stop_requested = 1;     /* dm_run stops the consumer and returns */
    }

    if (hold && !setup_failed) {
        struct hv_hsm_io_req req;

        while ((rc = vm_wait_ioreq(&ctx, &req)) == -EINTR && !stop_requested)
            ;
        if (rc == 0)
            printf("dm: vm%ld holding slot %u\n", vmid, req.slot);
        for (;;)
            pause();    /* until killed: the HSM must re-queue the request */
    }

    dm_log_wait(0);
    rc = dm_run(&ctx, &st, &stop_requested, -1);
    dm_log_wait(DM_LOG_END_MS);
    if (rc == DM_STOPPED_ELSEWHERE) {
        printf("dm: vm%ld consumer stopped elsewhere\n", vmid);
        rc = 0;
    } else if (rc != 0) {
        fprintf(stderr, "dm: vm%ld io_req loop: %s\n", vmid, strerror(-rc));
    }
    if (vcon) {
        unsigned long long tx, rx, dropped;
        virtio_console_counts(&tx, &rx, &dropped);
        printf("dm: vm%ld hvc0 tx %llu rx %llu", vmid, tx, rx);
        if (dropped)
            printf(" dropped %llu", dropped);
        printf("\n");
    }
    vm_close(&ctx);
    printf("dm: vm%ld stopped, io_req %llu unhandled %llu hsm %llu\n", vmid,
           st.handled, st.unhandled, st.hsm_handled);
    return rc != 0 || setup_failed;
}

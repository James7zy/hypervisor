/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_USB_DEV_H
#define DM_USB_DEV_H

/* A USB device behind one of the xHCI controller's root ports: a table of
 * handlers, after ACRN's struct usb_devemu (its ue_request and ue_data),
 * which each emulated or passed-through device fills in. */
#include <stdint.h>

#define USB_SPEED_FULL  1       /* xHCI port speed IDs (PORTSC, slot context) */
#define USB_SPEED_LOW   2
#define USB_SPEED_HIGH  3
#define USB_SPEED_SUPER 4

struct usb_dev;

struct usb_dev_ops {
    /* A control transfer on endpoint 0: `setup` its 8-byte packet, `data`
     * its data stage of `len` bytes (no more than wLength), which an IN
     * request fills and an OUT one reads. Bytes moved, -1 to stall, or
     * -EAGAIN while the device has not answered: it calls wake(u, 0x80)
     * once it has, and the controller asks again with the same setup for
     * the result; cancel(u, 0x80) drops it. */
    int (*request)(struct usb_dev *u, const uint8_t setup[8], uint8_t *data, int len);
    /* A transfer on endpoint `ep` (its address: the number, | 0x80 for
     * IN) of up to `len` bytes: bytes moved, -EAGAIN while the device has
     * nothing to send (a NAK: the transfer waits), or -EPIPE to stall. */
    int (*data)(struct usb_dev *u, int ep, uint8_t *buf, int len);
    /* Optional: the transfer data() last NAKed on endpoint `ep` (-1: on
     * every endpoint) is gone -- the guest stopped, reset or dropped it,
     * or reset the device -- so the device lets go of it. */
    void (*cancel)(struct usb_dev *u, int ep);
    /* Optional: the guest reset the device's port (PORTSC.PR), which
     * resets the device as a bus reset does. 0 once done (detached
     * meanwhile if the device went away or could not be taken back), or
     * -EAGAIN while it waits: it calls wake(u, USB_WAKE_RESET) when it may
     * go on, and the controller asks again. The port's slots run no TD
     * meanwhile, so the transfers the device drops end none. */
    int (*reset)(struct usb_dev *u);
};

#define USB_WAKE_RESET 0x100    /* wake()'s ep for a reset() that waits */

struct usb_dev {
    const struct usb_dev_ops *ops;
    int speed;                  /* USB_SPEED_* */
    /* Set by the device: not there yet (its port empty when lent). The
     * controller leaves its port empty until the device calls attach(u). */
    int absent;
    /* Set by the controller it is attached to: the device calls wake(u,
     * ep) once endpoint ep has data for a transfer it NAKed. */
    void (*wake)(struct usb_dev *u, int ep);
    /* Set by the controller too: the device calls detach(u) once when it
     * is gone (unplugged), and the controller lets go of it. */
    void (*detach)(struct usb_dev *u);
    /* Set by the controller too: the device calls attach(u) when it is
     * back (plugged in again), and the controller puts it on the port it
     * left. */
    void (*attach)(struct usb_dev *u);
    void *hc;
};

/* An emulated HID tablet (after ACRN's usb_mouse.c): high speed, three
 * buttons, absolute X and Y in 0..0x7fff and a wheel. Its input is the
 * Service VM evdev `fd` (as virtio_input_open opens it; -1 for none),
 * which it reads on the DM's loop (dm_add_fd). NULL with errno set. */
struct usb_dev *usb_tablet_new(int fd);

/* A Service VM USB device lent to the guest, whose interfaces it takes
 * from their drivers: `path` its usbfs node (/dev/bus/usb/BBB/DDD; any
 * path with a '/') or its port path (sysfs's name, B-P[.P...]; EINVAL if
 * not one). An empty port lends a device absent, at its root hub's
 * speed, until one is plugged in there. NULL with errno set. */
struct usb_dev *usb_pt_new(const char *path);

/* Gives every device usb_pt_new lent, and not gone, back to its Service
 * VM drivers, once, and lets the keeper go; usb_pt_new registers it with
 * atexit, so it runs on a normal DM exit (on SIGKILL or a crash, the
 * keeper usb_pt_new forked gives them back). */
void usb_pt_release_all(void);

#endif /* DM_USB_DEV_H */

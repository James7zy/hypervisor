// SPDX-License-Identifier: GPL-2.0-only
/*
 * i2c_regchip: the Linux gate's I2C adapter in the Service VM. The
 * gate kernel has no I2C controller, and the in-tree test adapter i2c-stub
 * is SMBus-only (no master_xfer): the DM's virtio-i2c, like ACRN's, needs a
 * plain-I2C adapter because it forwards I2C_RDWR messages. This one has a
 * 256-byte register chip at each `chip_addr` (default 0x50 and 0x51),
 * 24C02-style: a write's first byte sets the chip's pointer and the rest
 * is stored from there; a read returns bytes from the pointer; the pointer
 * increments and wraps. Other addresses NAK. `xfers` counts the messages
 * that reached a chip, so the gate can see that a denied guest request
 * never got here. `delay_ms` (writable) holds every message that long
 * first, a bus that stretches its clock, for the gate's slow-bus step:
 *
 *   insmod i2c_regchip.ko && i2cset -y 0 0x50 0x10 0x5a && \
 *       cat /sys/module/i2c_regchip/parameters/xfers
 *   echo 5000 > /sys/module/i2c_regchip/parameters/delay_ms
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>

#define NCHIPS 2

static unsigned short chip_addr[NCHIPS] = { 0x50, 0x51 };
static int nchips = NCHIPS;
static unsigned int xfers;
static unsigned int delay_ms;

module_param_array(chip_addr, ushort, &nchips, 0444);
module_param(xfers, uint, 0444);
module_param(delay_ms, uint, 0644);

static struct {
	u8 reg[256];
	u8 ptr;
} chip[NCHIPS];

/* The i2c core holds the bus lock around this: no locking of our own. */
static int regchip_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	int i, c;
	u16 j;

	for (i = 0; i < num; i++) {
		struct i2c_msg *m = &msgs[i];
		unsigned int d = READ_ONCE(delay_ms);

		if (d)
			msleep(d);

		for (c = 0; c < nchips && chip_addr[c] != m->addr; c++)
			;
		if (c == nchips || (m->flags & I2C_M_TEN))
			return -ENXIO;
		xfers++;
		for (j = 0; j < m->len; j++) {
			if (m->flags & I2C_M_RD)
				m->buf[j] = chip[c].reg[chip[c].ptr++];
			else if (j == 0)
				chip[c].ptr = m->buf[0];
			else
				chip[c].reg[chip[c].ptr++] = m->buf[j];
		}
	}
	return num;
}

static u32 regchip_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm regchip_algo = {
	.master_xfer = regchip_xfer,
	.functionality = regchip_func,
};

static struct i2c_adapter regchip_adapter = {
	.owner = THIS_MODULE,
	.algo = &regchip_algo,
	.name = "hyper i2c regchip",
};

static int __init regchip_init(void)
{
	int c;

	for (c = 0; c < nchips; c++)
		if (chip_addr[c] < 0x08 || chip_addr[c] > 0x77)
			return -EINVAL;
	return i2c_add_adapter(&regchip_adapter);
}

static void __exit regchip_exit(void)
{
	i2c_del_adapter(&regchip_adapter);
}

module_init(regchip_init);
module_exit(regchip_exit);
MODULE_DESCRIPTION("Plain-I2C test adapter with register chips (Linux gate)");
MODULE_LICENSE("GPL");

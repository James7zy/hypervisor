// SPDX-License-Identifier: GPL-2.0-only
/*
 * mmio_peek: the Linux gate's stand-in for /dev/mem (DM-015/ARM). The gate
 * kernel has neither CONFIG_DEVMEM nor a driver for the DM's PL031, so VM2
 * reaches its registers through this module. Each load does `count`
 * accesses of `size` bytes from `addr` and leaves what it read in the `val`
 * parameter; with write=1 it writes `val` instead:
 *
 *   insmod mmio_peek.ko addr=0x9010fe0 count=8 && \
 *       cat /sys/module/mmio_peek/parameters/val && rmmod mmio_peek
 *   insmod mmio_peek.ko addr=0x9010008 write=1 val=12345 && rmmod mmio_peek
 */
#include <linux/io.h>
#include <linux/module.h>

static unsigned long addr;
static unsigned int size = 4, count = 1;
static bool write;
static unsigned int val[8];
static int nval;

module_param(addr, ulong, 0444);
module_param(size, uint, 0444);
module_param(count, uint, 0444);
module_param(write, bool, 0444);
module_param_array(val, uint, &nval, 0444);

static int __init mmio_peek_init(void)
{
	void __iomem *p;
	unsigned int i;

	/* Device memory faults on an unaligned access: refuse it here. */
	if ((size != 1 && size != 4) || addr % size != 0 || count == 0 ||
	    count > ARRAY_SIZE(val) || (write && nval != count))
		return -EINVAL;
	p = ioremap(addr, size * count);
	if (!p)
		return -ENOMEM;
	for (i = 0; i < count; i++) {
		void __iomem *r = p + i * size;

		if (write && size == 4)
			writel(val[i], r);
		else if (write)
			writeb(val[i], r);
		else
			val[i] = size == 4 ? readl(r) : readb(r);
	}
	nval = count;
	iounmap(p);
	return 0;
}

static void __exit mmio_peek_exit(void)
{
}

module_init(mmio_peek_init);
module_exit(mmio_peek_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Linux gate: guest MMIO reads and writes without /dev/mem");

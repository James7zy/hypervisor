// SPDX-License-Identifier: GPL-2.0-only
/*
 * pnmi_test: the Linux gate's pseudo-NMI check. Another CPU spins 2 s in an
 * IPI handler, interrupts masked, while this one asks every other CPU for a
 * backtrace (sysrq l). Only an NMI -- a GIC interrupt above the priority
 * mask Linux masks interrupts with -- reaches the spinning CPU before
 * "spin done"; the gate reads the order from dmesg. Nothing stays loaded.
 */
#include <linux/module.h>
#include <linux/smp.h>
#include <linux/delay.h>
#include <linux/sysrq.h>
#include <linux/irqflags.h>

static atomic_t spinning = ATOMIC_INIT(0);

static noinline void pnmi_spin(void *unused)
{
	pr_info("pnmi_test: cpu%d spinning, irqs_disabled=%d\n",
		smp_processor_id(), irqs_disabled());
	atomic_set(&spinning, 1);
	mdelay(2000);
	atomic_set(&spinning, 0);
	pr_info("pnmi_test: cpu%d spin done\n", smp_processor_id());
}

static int __init pnmi_init(void)
{
	int i, me = get_cpu();
	int target = cpumask_any_but(cpu_online_mask, me);

	pr_info("pnmi_test: from cpu%d, target cpu%d\n", me, target);
	/* not this CPU: a local call would run here, synchronously. Pinned
	 * until the call is queued, so this task cannot move onto the target. */
	smp_call_function_single(target, pnmi_spin, NULL, 0);
	put_cpu();
	for (i = 0; i < 1000 && !atomic_read(&spinning); i++)
		mdelay(1);
	mdelay(200);
	pr_info("pnmi_test: requesting backtraces (spinning=%d)\n",
		atomic_read(&spinning));
	handle_sysrq('l');		/* backtrace of every other CPU */
	pr_info("pnmi_test: request returned, spinning=%d\n",
		atomic_read(&spinning));
	/* nothing to keep loaded: freeing waits in do_init_module's
	 * synchronize_rcu() until the target leaves its masked spin */
	return -EAGAIN;
}
module_init(pnmi_init);
MODULE_LICENSE("GPL");

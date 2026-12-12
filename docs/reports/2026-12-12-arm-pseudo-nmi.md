# ARM Linux pseudo-NMI 端到端验证

> 2026-12-12。补 [DS 一片](../superpowers/specs/2026-12-12-arm-vgic-ds.md) 与
> [挤出一片](../superpowers/specs/2026-12-12-arm-vgic-lr-evict.md) 的「不做」：门禁内核没开
> `CONFIG_ARM64_PSEUDO_NMI`，pseudo-NMI 本身没在 Linux 下验证过。本报告是一次性证据，不进门禁。

## 结论

在 develop `ade0bf58` 上，VM0 和 VM1 都以 `irqchip.gicv3_pseudo_nmi=1` 启动，Linux 打印
`GICv3: Pseudo-NMIs enabled using relaxed ICC_PMR_EL1 synchronisation`。一个 CPU 关中断忙等 2 秒时，
另一个 CPU 发的 backtrace 请求在忙等期间送达，即 NMI 优先级的 SGI 越过了关中断用的 PMR。

同一套镜像换到 DS 修复之前的 `c4ff9894`（虚拟 `GICD_CTLR.DS` 读 0），两个 VM 都打印
`GICD_CTRL.DS=0`，随后启动停在 `Mountpoint-cache hash table entries` 之后，到不了 shell。
这就是优先级一片「不做」里预言的失效：Linux 按移位编码设优先级和 PMR，虚拟 CPU 接口不移位，
关中断屏蔽不住普通中断。

## 方法

- 内核：门禁内核的源码和 `guest/linux-6.12-qemu_virt.config`，
  只多开 `CONFIG_ARM64_PSEUDO_NMI` 和 `CONFIG_MAGIC_SYSRQ`。门禁镜像不变，`tests/linux-gate.sha256` 仍校验通过。
- initramfs：门禁 initramfs 加一个模块 `pnmi_test.ko`。
- hypervisor：`make test-linux` 同一个 `linux_smmu` 构建和 QEMU 参数，只把两个 guest DTB 的 bootargs
  加上 `irqchip.gicv3_pseudo_nmi=1`（`GUEST_BOOTARGS_BASE` 覆盖）。
- 模块在加载它的 CPU 之外挑一个 CPU，用 `smp_call_function_single` 让它在 IPI 处理函数里
  （中断已关）`mdelay(2000)`。忙等开始 200 ms 后，本 CPU 调 `handle_sysrq('l')`，向其它所有 CPU 发 backtrace 请求。
  只有 NMI 能在忙等期间送达。
- 判据：dmesg 里目标 CPU 的 `NMI backtrace for cpu N` 出现在它的 `spin done` 之前，并且调用栈里有 `pnmi_spin`。

## 结果（develop `ade0bf58`）

```
PNMI: vm0 enabled=1 target=cpu0 backtrace_inside_masked_spin=1
PNMI: vm1 enabled=1 target=cpu0 backtrace_inside_masked_spin=1
PNMI: RESULT PASS
```

VM0 目标 CPU 的现场（节选）：`pstate: 80000005 (Nzcv daif ...)`、`pc : __delay_cycles+0x8/0x18`、`pmr_save: 000000c0`。
被打断时它在 `mdelay` 里，PMR 为关中断的 0xC0（`GIC_PRIO_IRQOFF`），NMI 的 0x80 优先级照样进来。

第一次尝试固定忙等 CPU 1，恰好模块也在 CPU 1 上加载，`smp_call_function_single` 在本地同步执行，
忙等结束后才发请求，看不出区别。改为挑另一个 CPU 后两台 VM 都通过。

## 复现

产物在 `hv-artifacts/pnmi/`（本机私有路径，不随仓库）。步骤：

1. 用门禁内核的源码树和 `.config`，`scripts/config -e ARM64_PSEUDO_NMI -e MAGIC_SYSRQ`，`olddefconfig`，编 `Image modules`。
2. 编下面的外部模块（`obj-m := pnmi_test.o`），放进门禁 initramfs 的根目录。
3. 在一个 worktree 里 `make BUILD_DIR=build/pnmi HV_GUEST=linux_smmu GUEST_BOOTARGS_BASE="... irqchip.gicv3_pseudo_nmi=1" all guest`，
   以 `make test-linux` 的环境变量和 `LINUX_QEMU_ARGS` 启动，用 `tests/run_linux_xvm_test.py` 的 `Qemu` 类
   依次切到 VM0、VM1 执行 `insmod /pnmi_test.ko` 并读 dmesg。

## 模块源码

```c
// SPDX-License-Identifier: GPL-2.0
/* Evidence module: does a backtrace request reach CPU 1 while it spins
 * with interrupts masked? Only a (pseudo-)NMI can. */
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

	put_cpu();
	pr_info("pnmi_test: from cpu%d, target cpu%d\n", me, target);
	/* not this CPU: a local call would run here, synchronously */
	smp_call_function_single(target, pnmi_spin, NULL, 0);
	for (i = 0; i < 1000 && !atomic_read(&spinning); i++)
		mdelay(1);
	mdelay(200);
	pr_info("pnmi_test: requesting backtraces (spinning=%d)\n",
		atomic_read(&spinning));
	handle_sysrq('l');		/* backtrace of every other CPU */
	pr_info("pnmi_test: request returned, spinning=%d\n",
		atomic_read(&spinning));
	return -EAGAIN;		/* nothing to keep loaded */
}
module_init(pnmi_init);
MODULE_LICENSE("GPL");
```

## 不做

- 不进 `make test-linux`：需要换门禁内核（开 pseudo-NMI 后所有 Linux 场景都在新内核下重跑）。DS 读 1 和
  vtimer 的 PMR 用例已在门禁里守住它依赖的前提；要长期守住端到端行为，下次换门禁内核时一并打开。
  已由 [门禁 pseudo-NMI](../superpowers/specs/2026-12-12-arm-gate-pseudo-nmi.md) 补上。
- 只在 QEMU TCG 上验证；RK3588 上未跑（板子暂停）。
- 没测 pseudo-NMI 下的 perf NMI、hardlockup 检测器，只测了 backtrace IPI 这一条 NMI 路径。

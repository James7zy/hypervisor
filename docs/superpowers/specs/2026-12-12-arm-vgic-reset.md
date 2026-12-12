# ARM vGIC：VM 复位时恢复虚拟 GIC 的寄存器

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`guest/vm.c`

## 背景与决定

[优先级一片](2026-12-12-arm-vgic-priority.md) 的评审记下：VM 复位（`vm_reset`，Service VM 的 RESET 和 guest 自己的 SYSTEM_RESET 都走这里）不重置虚拟分发器。重启后的 guest 会看到上一个 guest 留下的 `GICD_CTLR`、使能、分组、优先级、触发方式和路由，重分发器也只清了 LPI 那部分。现在优先级会影响投递，路由也决定直通中断的物理路由，残留状态不再只是“读回不干净”：

- 上一个 guest 使能过的 SPI，新 guest 没使能就可能被投递；
- 优先级和 PMR 的组合可能让新 guest 收不到中断。

Linux 启动时会重写这些寄存器，所以门禁内核看不出来；不重写全部寄存器的 guest（如 SVM 用例、其它 OS）会受影响。

决定（2026-12-12）：作为 vGIC 系列第十三片补上，是评审记下的后续项。时间盒 0.5 天。这推翻了 [ADR-0037](../../adr/0037-vm-lifecycle-state-machine.md) 规则 7 里“vGIC 仿真状态只有 create 重置”的约定，已在该 ADR 加注 2026-12-12 修订，并在 ADR-0040 和 arch hook 合约里同步。

## 设计

- `vgic_v3_mmio.c` 新增 `regs_reset`：把 guest 可写的寄存器恢复到复位值。
  - 分发器：`ctlr`、`igroupr`、`enabled`、`icfgr`、`irouter` 清零；`ipriorityr` 第 0..7 个字为 0（ARE 下 RAZ/WI），其余为 0xA0。
  - 每个重分发器整体恢复：`waker` 为 ProcessorSleep | ChildrenAsleep，优先级 0xA0，其余为 0。
  - 保留 hypervisor 自己的状态：直通绑定 `pt_phys` 和电平线的 `resample` 位。
- `vgic_vm_init`（创建）= 整个分发器清零 + `regs_reset` + vITS 初始化。
- `vgic_vm_lpi_reset` 改名为 `vgic_vm_reset`（复位）：持 `vgic_lock` 调 `regs_reset`，有 vITS 时再在 `its.lock` 下重置 vITS。原来只清 `EnableLPIs` 和 `PENDBASER`，现在包含在重分发器的整体恢复里。
- 调用点不变：`vcpu_arch_reset` 对 vCPU0 调用。它在 `vm_reset` 里先于 `ptdev_reset_vm` 运行，所以重新绑定时直通中断按复位后的路由（vCPU0）配置物理路由。

设计模式：把创建和复位共用的部分抽成一个函数，不新增结构。

## 验证

- QEMU `lifecycle` 用例（含 `-xvm2` 变体）：
  - 第 2 次启动时，guest 写 `GICD_CTLR`，把 SPI 50 设为 Group 1、使能、按字节把优先级设成 0x40、路由到 vCPU1；在自己的重分发器里使能 SGI 5、把它的优先级设成 0x30，并把 WAKER 写成唤醒；
  - 经 SYSTEM_RESET 和 Service VM 的复位后，第 3 次启动读回这些寄存器，全部是复位值，打印 `gic fresh 1`。
- 修复后两个变体都 ALL PASS。
- 变异：只换回 `hypervisor/` 的改动，第 3 次启动打印 `gic fresh 0`，FAIL。

## 不做

- 复位不清 `resample` 位：它属于 virq 的电平线，由 `dm_lines_off` 和 `ptdev_reset_vm` 管理。
- 物理侧只由 `ptdev_reset_vm` 重新绑定，本片不另外处理直通 SPI 的物理使能。

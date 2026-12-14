# ARM：guest 关掉的 vtimer PPI 不送达

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic_v3_mmio.c`

- 来源：[撤回不可投递的已列入中断](2026-12-13-arm-disable-retracts.md) 的审查（vtimer 不经 pending 集合）
- 风险：R2（vtimer 注入）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

vtimer 由物理 PPI 27 转发：EL2 收到后直接列入 LR0（`irq_handler.c`），不看 guest 的虚拟 `ISENABLER0` 第 27 位。guest 写 `GICR_ICENABLER0` 关掉 PPI 27 后，定时器一触发照样送达。真实 GIC 不转发关掉的 PPI；电平线保持拉高，重新使能后才送达。

Linux 在 CPU 下线（`arch_timer_dying_cpu` → `disable_percpu_irq`）和 kexec 等路径会关掉它，通常同时关定时器，所以没出过问题；这是 GIC 语义的补齐。

决定（2026-12-13）：`ICENABLER0` 第 27 位复用已有的每 vCPU 物理屏蔽 `vgic_vtimer_mask(v, pcpu, true)`。`ISENABLER0` 第 27 位原来就调用 `vgic_vtimer_mask(..., false)` 解除屏蔽；`vgic_restore` 按切入的 vCPU 套用。屏蔽期间物理 PPI 不来，电平保持；解除屏蔽后马上来。

## 设计

- `vgicr_write_sgi` 的 `ICENABLER0`：`val` 含第 27 位、写的是自己的帧时，调用 `vgic_vtimer_mask(current_vcpu(), current_vcpu_id(), true)`；写别的 vCPU 的帧只置那个 vCPU 的 `timer_ppi_masked`，下一次切入时由 `vgic_restore` 套用。不能直接屏蔽目标 vCPU 的 pCPU：那里可能正跑着别的 VM 的 vCPU，而且按 pCPU 的缓存只由本 pCPU 写，会失步（`shortcut:`，与 `ISPENDR0`/`ISACTIVER0` 只认自己帧一致；Linux 只写自己的帧）。
- `irq_handler.c`：vtimer PPI 到来时先看当前 vCPU 的 `timer_ppi_masked`；为真就 drop、deactivate、重新屏蔽，不送达。物理 PPI 是按 pCPU 的，别的 vCPU（可能是别的 VM 的）写 `ISENABLER0` 会远程打开它；没有这一检查，已关掉 PPI 27 的 vCPU 仍会收到定时器。别帧写的屏蔽也因此在下一次定时器触发时就生效，不必等切入。
- 已经列在 LR0 里（HW 链接）的那一次不撤回，guest 照常处理（与 HW 槽不撤回的 `shortcut:` 一致）。

设计模式：复用现有的屏蔽接口，不新增结构。

## 验证

- `vtimer` 用例末尾：`ICENABLER0` 关掉 PPI 27 后定时器触发（等 `CNTV_CTL.ISTATUS`），再空转 2M 次不送达；`ISENABLER0` 打开后恰好送达一次。develop 上 FAIL（TDD 的红）。
- 变异：`ICENABLER0` 不屏蔽，该行 FAIL。
- host：`vgic_mmio_test` 的桩原来断言只会解除屏蔽，改为记录两个方向，fuzz 结束时两个方向都要出现；变异后 FAIL。
- host 桩还断言屏蔽只发生在写自己帧、本 pCPU 上：最初直接屏蔽目标 pCPU 的版本 fuzz FAIL。
- `preempt`、`ctxsw`、`psci`、`vgicfuzz` 通过（每 vCPU 屏蔽的现有用例与随机写帧）。
- 门禁与审查经过三轮：
  - 六项门禁在 ce35ed0d 全部 rc=0；gate-② 审查 CHANGES REQUIRED：B1，写别的 vCPU 的帧会屏蔽目标 pCPU 上别的 VM 的定时器并让缓存失步，已改为只记录；ISTATUS 轮询改为有界，桩注释已改。
  - 六项门禁在 6f93a0b5 全部 rc=0；复审 PASS，三条 minor 已改：handler 复查屏蔽标志（别的 VM 远程打开物理 PPI 时不送达）；测试断言定时器确实在关掉期间触发；本 spec 与提交说明补全。
  - 最终结果见 Jira 评论。
- handler 复查只有 host 构建与现有用例覆盖：触发它要两个 VM 共用 pCPU 再远程写 `ISENABLER0`，没有专门用例。

## 不做

- `GICR_ISPENDR0` 读回关掉期间拉高的 vtimer：物理 pending 在物理 GICR，读回不包含它。
- 写别的 vCPU 的帧关掉 PPI 27：那个 vCPU 正在别的 pCPU 上运行时，要等它下一次切入或下一次定时器触发才屏蔽。
- 复位时 `ISENABLER0` 第 27 位为 0 却未屏蔽：guest 从不打开 PPI 27 也会收到定时器。已由 [复位时 vtimer PPI 关闭](2026-12-13-arm-vtimer-reset-disabled.md) 补上。
- `GICD_CTLR` 关闭与 Group 0 对 vtimer 的约束：同上一片，vtimer 不经这些判断。
- RK3588 未跑。

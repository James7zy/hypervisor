# ARM vGIC：手工 pend 的 vtimer 随 vCPU 换下、换回

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic.c`、`include/arch/vm.h`、`irq/irq_handler.c`、`guest/vm.c`、`tests/svm/cases/preempt.c`

- 来源：[CPU_OFF / 重启时丢弃一片](2026-12-13-arm-vtimer-pend-reon.md)「不做」里剩下的 `shortcut:`
- 风险：R3（上下文切换路径；共享 pCPU 上会把中断漏给别的 vCPU，可能跨 VM）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

guest 在 LR0 是 Active 的 HW 槽时写 `GICR_ISPENDR0` 第 27 位，pending 记在物理 PPI 27 上。物理 pending 属于 pCPU，不属于 vCPU。在共享 pCPU 上，vCPU 去激活之前被时间片换下，会出两个问题：

- 换进来的 vCPU 恢复时，`vgic_restore` 按它自己的 `timer_ppi_active=false` 去激活物理中断，锁存随即触发，送到了这个 vCPU；
- 原来的 vCPU 换回后，它的去激活什么也带不回来，手工 pend 丢了。

用例在修复前实测：vCPU1 收到 1 次多余的 timer 中断，vCPU0 收到 0 次。

上一片在 `vgic_cpu_off` 和 `vcpu_arch_load` 各清一次，覆盖不了「换下」，也覆盖不了「没经过自己 CPU_OFF 就停下，之后这个 pCPU 恢复的是另一个已启动的 vCPU」。

决定（2026-12-13）：照 `timer_ppi_active` 的做法，让这个 pending 也跟着 vCPU 走，去掉剩下的 `shortcut:`。

## 设计

- 新增 `vcpu->arch.timer_ppi_pend`，表示这个 vCPU 有一个手工 pend、还在物理 PPI 上、EL2 还没 take 的 vtimer：
  - `vgic_vtimer_set_pending` 在 HW Active 分支写物理 pending 的同时设置或清除它；
  - EL2 take PPI 27 时（`el2_irq_handler`，两条路径都算）清除它，因为 ack 会消耗锁存；
  - `vgic_init` 清除它。
- `vgic_restore` 在写 `timer_ppi_active` 之前，用 `gic_ppi_set_pending(..., timer_ppi_pend)` 写物理 pending：换进来的 vCPU 有，就放回；没有，就清掉上一个上下文留下的。这时 EL2 屏蔽中断，两次写之间不会触发。
- 不在 `vgic_save` 里取下锁存：`vcpu_arch_block` 也调用 `vgic_save`，而阻塞后原地重选的 vCPU 不经过 restore，锁存必须留在硬件上。换下时锁存留在 pCPU 上，下一次 restore 按新 vCPU 的标志处理。
- 上一片的两处清除（`vgic_cpu_off`、`vcpu_arch_load`）删掉：全新加载也走 `vgic_restore`，`vgic_init` 刚把标志清为 false，restore 会清掉锁存；CPU_OFF 之后这个 pCPU 的下一次 restore 也一样。

设计模式：照搬 `timer_ppi_active` 的 save/restore 状态镜像，不新增结构。

## 验证

- QEMU `preempt` 用例（profile `svm_ctxsw`，两个 vCPU 共用 pCPU0）新增一步：
  1. vCPU0 关中断，手工 ack 自己的 timer，再写 `GICR_ISPENDR0`；
  2. 屏蔽中断等时间片把 vCPU1 换进来跑一阵；vCPU1 已经打开 GIC 并解除屏蔽，不能收到 timer 中断；
  3. 回到 vCPU0，去激活后正好收到一次；
  4. 再换出、换回一轮，不再多收。
- `psci` 用例（CPU_OFF 之后重新上线不收到多余中断）、`vtimer` 用例照常通过。
- 变异：
  1. restore 总是清除：`preempt` 新行 FAIL（vCPU0 收不到）；
  2. restore 不写 pending：`preempt` 新行 FAIL，`psci` 也 FAIL；
  3. EL2 take 时不清标志：`preempt` 新行 FAIL（第二轮换回时多收一次）。

## 不做

- 只在 QEMU 上验证过，RK3588（GIC-600）没跑。restore 在换进来的 vCPU 标志为真、物理 PPI 又不 Active 时，会短暂出现只 pending 的状态；EL2 屏蔽中断，真实 GIC 上最多在 eret 时多一次 1023，`el2_irq_handler` 会吸收掉。每次切换多一次 GICR 写（带 `dsb sy; isb`）。`make bench` 的 ctxsw 在 QEMU TCG 上各跑 3 次（D 主机，develop dae168d8）：有这次写入时中位数 1511/1515/1517 tick，去掉它 1502/1557/1490 tick，差别在噪声以内；TCG 不反映真实 GICR 访问的代价，真机开销要在 RK3588 上测。

- 借用的物理 pending 在 `GICR_ISPENDR0` 的读回里仍然看不到（[vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md)「不做」）。已由 [读回一片](2026-12-13-arm-vtimer-pend-readback.md) 补上。
- 阻塞的 vCPU 被换下时，锁存留在 pCPU 上，等它换回时由标志放回；中间的上下文按自己的标志清除。这条路径没有单独的用例。

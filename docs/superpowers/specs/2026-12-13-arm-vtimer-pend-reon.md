# ARM vGIC：CPU_OFF / 重启时丢弃手工 pend 的 vtimer

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic.c`（`vgic_cpu_off`）、`guest/vm.c`（`vcpu_arch_load`）、`tests/svm/cases/psci.c`

- 来源：[vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md)「不做」里「借用的物理 pending」泄漏（gate-② 审查第 1 条）
- 风险：R2（vCPU 全新加载时的物理 PPI 27 状态）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

guest 在 LR0 是 Active 的 HW 槽时写 `GICR_ISPENDR0` 第 27 位，pending 记在物理 PPI 27 上。如果 guest 去激活之前就 CPU_OFF（或整个 VM 关机、重启），这个物理中断停在 Active + Pending。下一次全新加载时，`vgic_restore` 按 `timer_ppi_active=false`（`vgic_init` 清的）去激活物理中断，锁存的 pending 随即触发，新启动的 vCPU 收到一次多余的 timer 中断。即使 pCPU 不和别的 vCPU 共用，这也会发生。

决定（2026-12-13）：在 vCPU 自己 CPU_OFF 时清掉它，全新加载时再兜底一次；剩下的情况仍是 `shortcut:`。

## 设计

两处都调用 `gic_ppi_set_pending(current_vcpu_id(), BOARD_VTIMER_IRQ, false)`，清掉本 pCPU 上物理 PPI 27 的 pending 锁存：

- `vgic_cpu_off`：vCPU 在自己的 pCPU 上 CPU_OFF 时运行。对 Active + Pending 的 PPI 写 ICPENDR 只留下 Active，之后无论是全新加载还是恢复另一个已启动的 vCPU，`vgic_restore` 去激活它时都不会再触发。guest 已经关闭，不会再 pend 它。共享 pCPU 时也成立。
- `vcpu_arch_load`：全新加载在写完 CNTV（IMASK，电平为低）之后、`vgic_restore` 之前清一次，兜底 `vgic_cpu_off` 没有经过的情况：vCPU 没有经过自己的 CPU_OFF 就停下（VM 关机或重启，不论由哪个 pCPU 发起；出错后被停驻）。这时清掉的只可能是手工 pend 留下的锁存。

设计模式：沿用 `vcpu_arch_load` 里「全新加载不继承上一个上下文」的写法，不新增结构。

## 验证

- QEMU `psci` 用例：vCPU1 在关中断的情况下打开 timer，等它被列入 LR0；手工读 IAR 把它 ack 掉，让 LR0 成为 Active 的 HW 槽；关掉 timer，写 `GICR_ISPENDR0` 第 27 位；然后不去激活就 CPU_OFF。vCPU0 让它重新上线后，检查 vCPU1 没有收到 timer 中断，且之前 ack 到的确实是 27。
- 修复前这一行 FAIL（会收到多余的 timer 中断），修复后通过。
- 两处清除只要有一处，这个用例就通过（专用 pCPU 上 CPU_OFF 之后的下一次加载正是全新加载）；两处都去掉才 FAIL。`vgic_cpu_off` 那一处对共享 pCPU 的额外覆盖没有用例。

## 不做

- vCPU 被换下（共享 pCPU 的时间片切换），或没有经过自己的 CPU_OFF 就停下（VM 关机、重启，出错后被停驻）之后，这个 pCPU 先恢复的是另一个已启动的 vCPU：锁存仍会泄漏给那个 vCPU（`shortcut:`）。要在 `vgic_save` 里保存、清除锁存，在 `vgic_restore` 里恢复，但读到的 pending 分不清是锁存还是电平。全新加载时，换下的 vCPU 留下的锁存会被丢掉；它本来也会丢失，所以不是回归。已由 [随 vCPU 换下、换回一片](2026-12-13-arm-vtimer-pend-switch.md) 补上；那一片改由 `vgic_restore` 按 `timer_ppi_pend` 写物理 pending，本片的两处清除随之删掉。
- VM 重启这一路没有单独的用例。

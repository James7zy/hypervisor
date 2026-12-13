# ARM vGIC：撤销已列入 LR0 的 vtimer（GICR_ICPENDR0 第 27 位）

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic.c`、`tests/svm/cases/vtimer.c`

- 来源：[vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md)「不做」里的「`ICPENDR0` 撤不掉已经列进 LR0 的 HW pending」，代码里对应一处 `shortcut:`（gate-② 复审第 1 条）
- 风险：R2（LR0 状态与物理 PPI 27 的去激活）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

timer 触发后，EL2 ack 物理 PPI 27（priority drop，保持 Active），把它以 HW pending 列入 LR0。列入后的 LR 不随电平线回落：guest 关掉 timer 再写 `GICR_ICPENDR0` 第 27 位，仍会收到一次 ISTATUS=0 的 timer 中断。IHI0069 要求撤销后不再 pending；KVM 的 `vgic_hw_irq_cpending`（linux-6.12 `vgic-mmio.c`）清掉 pending latch，虚拟中断不 Active 时同时去激活物理中断。

决定（2026-12-13）：照 KVM 补上，去掉这一处 `shortcut:`。

## 设计

`vgic_vtimer_set_pending(v, false)` 多一支：LR0 是 HW 槽且只 pending 时，把 LR0 置 Invalid（写 `ich_lr[0]` 和 live 寄存器），再 `gic_deactivate(BOARD_VTIMER_IRQ)` 去激活物理 PPI。电平仍高时物理中断随即再次 pending，在 eret 后触发、重新列入，所以不会丢失真实的 timer 电平。

设计模式：沿用 [LR 清除一片](2026-12-11-arm-vgic-lr-clear.md) 里「清空的 HW 槽立刻 deactivate 它的物理中断」的思路（那里清整个槽、经 GICD_ICACTIVER 去激活 SPI；这里只去 Pending 位、对本 PE 的 PPI 用 DIR），不新增结构。

## 验证

- QEMU `vtimer` 用例最后加一步：vtimer 优先级 0xA0、PMR 0x90；打开 timer，等 `GICR_ISPENDR0` 读到它已列入；关掉 timer，写 `GICR_ICPENDR0`，读回不再 pending；打开 PMR，不送达；再打开 timer，正好送达一次（物理中断已去激活）。
- 变异：
  1. 去掉这一支：新行 FAIL（中断仍送达）；
  2. 只去掉 `gic_deactivate`：新行 FAIL（物理 PPI 一直 Active，timer 再也不来）。

## 不做

- 撤销时 timer 仍然打开、电平仍高的情况：按设计它会立即重新列入，没有单独的用例。
- 用例只在 QEMU 上可靠：真实硬件上关掉 timer 后，送到 GIC 的电平可能晚一点才回落，DIR 落在这之前会重新列入一次（hypervisor 行为仍正确，与 KVM 相同）。这个用例要上板跑时，写 ICPENDR0 之前加一段等待。
- 同一 spec 的其他「不做」（借用物理 pending 的泄漏、读回、EOImode=0）不变。

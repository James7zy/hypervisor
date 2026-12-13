# ARM vGIC：手工 pend / 撤销 vtimer（GICR_ISPENDR0 / ICPENDR0 第 27 位）

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`irq/gic_v3.c/.h`、`tests/svm/cases/vtimer.c`、`tests/host/vgic_mmio_test.c`

- 来源：[置位写一片](2026-12-11-arm-vgic-set-writes.md)「不做」里的「vtimer PPI 的 `ISPENDR0` 写忽略」，代码里对应一处 `shortcut:`
- 风险：R2（vGIC 的 LR0 状态，涉及物理 PPI 27 的 pending）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

guest 写 `GICR_ISPENDR0` 的第 27 位（vtimer PPI），这个写被直接丢掉。其他 SGI/PPI 进 pending 集合，flush 时放进 LR1–LR3。vtimer 不能这样走：它只在 LR0 里，同一个 vINTID 不能同时占两个 LR。

GIC 架构要求写 ISPENDR 让中断进入 pending，写 ICPENDR 撤销。Linux 不会这样用 timer，但 KVM 支持：`vgic_mmio_write_spending` 对 HW 映射的中断置 pending latch，同时置物理 active（`linux-6.12` `vgic-mmio.c` 的 `__set_pending`）。

决定（2026-12-13）：补上，作为 LR0 刷新一片之后的收尾。门禁里 `vgicfuzz` 暴露出只补 ISPENDR 不够：fuzz 期间随机写进的手工 pend，被驱动式复位的 `ICPENDR0 = ~0` 清不掉，解除屏蔽后多来一次 timer 中断。所以 ICPENDR 一并补上。

## 设计

`vgic_vtimer_set_pending(v, pending)`（`vgic.c`）在 vgic_lock 下，只处理当前 vCPU 自己的帧（与 `ISACTIVER0` 相同）。`ISPENDR0` 传 true，`ICPENDR0` 传 false。按 LR0 的状态分情况：

| LR0 | ISPENDR0（pending） | ICPENDR0（撤销） |
|---|---|---|
| 空闲（Invalid） | `vgic_inject_sw` 写一个软件 pending 的 LR0，不碰物理 PPI | 无事可做 |
| 软件槽（HW=0） | 加上 Pending 位：Active 变成 Active + Pending | 去掉 Pending 位 |
| HW 槽且只 Active | 用 `gic_ppi_set_pending` 置物理 PPI 27 的 pending（见下） | 清掉物理 PPI 27 的 pending |
| HW 槽且 pending | 已经 pending，不用做 | 不动（`shortcut:`，见「不做」；后来改为置 Invalid 并去激活物理中断） |

HW=1 的 LR 不能同时 Active + Pending，pending 只能留在物理侧。guest 去激活时（EOImode=0 经 HW 链接，EOImode=1 经陷入的 DIR 和 `gic_deactivate`），物理中断变成只 pending，随即再次触发，经原来的 timer 路径（`vgic_inject_hw`）注入。`gic_ppi_set_pending` 照 `gic_ppi_set_active` 带一个布尔参数，置位或清除。

LR0 空闲时不用物理 pending，原因是物理 PPI 的 pending 属于 pCPU：vCPU 离开后它会留给下一个在这个 pCPU 上运行的 vCPU。只有 HW 槽已 Active 时才不得不借用它，见「不做」。

设计模式：沿用 `vgic_activate` 的形态，即 MMIO 写在锁内直接操作当前 vCPU 的 live LR，不新增结构。

## 验证

- QEMU `vtimer` 用例最后加三步：
  1. timer 已关、LR0 空闲时写 `GICR_ISPENDR0` 第 27 位：timer 中断送达，且只到一次；
  2. 打开 timer，在它的 handler 里（此时 LR0 是 Active 的 HW 槽）再写一次：去激活之后它再来一次，总共两次；
  3. 屏蔽中断时手工 pend，读回为 pending；写 `GICR_ICPENDR0` 后读回不再 pending；解除屏蔽后不送达。
- QEMU `vgicfuzz` 用例原样通过：复位后正好 5 次 timer 中断。
- 变异，每个只让对应的行 FAIL：
  1. MMIO 的 ISPENDR0 不调用新函数：前两步都 FAIL；
  2. HW 槽 Active 时不置物理 pending：第 2 步 FAIL；
  3. LR0 空闲时不写 LR0：第 1 步 FAIL，第 3 步也 FAIL（它要先读回 pending）；
  4. MMIO 的 ICPENDR0 不调用新函数：第 3 步 FAIL，`vgicfuzz` 也 FAIL（x1=6）。
- host 测试 `vgic_mmio_test` 给新函数加了桩。

## 不做

- 写别的 vCPU 的 GICR 帧：仍然忽略（`shortcut:`），因为它的 LR0 不在这个 pCPU 上。
- HW 槽 Active 时借用的物理 pending：vCPU 在 guest 去激活之前被换下、CPU_OFF 或 VM 重启，这个 pending 会留给这个 pCPU 上接下来运行的上下文，表现为一次多余的 timer 中断，独占 pCPU 时也会发生（`shortcut:`）。要彻底解决，得在 `vgic_save` 和 `vgic_cpu_off` 里与 active 状态一起保存、清除它。CPU_OFF 和全新加载这两处已由 [CPU_OFF / 重启时丢弃一片](2026-12-13-arm-vtimer-pend-reon.md) 补上；全部情况（包括换下）后来由 [随 vCPU 换下、换回一片](2026-12-13-arm-vtimer-pend-switch.md) 统一补上。
- `ICPENDR0` 撤不掉已经列进 LR0 的 HW pending：列进 LR 的中断不随电平线回落，guest 关掉 timer 后再撤销，仍会收到一次 ISTATUS=0 的 timer 中断（`shortcut:`）。原来 `ICPENDR0` 对第 27 位什么都不做，所以不是回归。KVM（`vgic_hw_irq_cpending`）会清掉它并去激活物理中断，这里要做就是把 LR0 置 Invalid 再 `gic_deactivate`，电平仍高时会在 eret 后重新列入。已由 [撤销已列入的 vtimer 一片](2026-12-13-arm-vgic-vtimer-icpendr-hw.md) 补上。
- HW 槽 Active 时清物理 pending 这一支没有用例，也没有变异；第 3 步走的是软件槽。已由 [读回一片](2026-12-13-arm-vtimer-pend-readback.md) 补上用例。
- 借用的物理 pending 在 `GICR_ISPENDR0` 的读回里看不到：`vgic_ppi_state` 只看 LR。KVM 对 HW 中断会读物理状态。已由 [读回一片](2026-12-13-arm-vtimer-pend-readback.md) 补上。
- 只测了 EOImode=1（DIR 陷入）。EOImode=0 时经 HW 链接去激活物理中断，与 timer 的正常路径相同，没有单独的用例。
- 软件槽加、去 Pending 位时 LR0 原本不空的情况（guest 关着 VENG1 时注入的软件 timer）没有用例。
- guest 用 `ICENABLER0` 关掉 PPI 27 之后，手工 pend 的仍会送达。这与 timer 本身的现状一致：物理 PPI 不随虚拟使能关闭。

# ARM vGIC：读回手工 pend 在物理侧的 vtimer

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic.c`（`vgic_ppi_state`）、`tests/svm/cases/vtimer.c`

- 来源：[vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md)「不做」里的「借用的物理 pending 在 `GICR_ISPENDR0` 的读回里看不到」
- 风险：R2（vGIC 读回语义）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

LR0 是 Active 的 HW 槽时，手工 pend 的 vtimer 只记在物理 PPI 27 上（HW=1 的 LR 不能同时 Active + Pending）。`vgic_ppi_state` 只看 pending 队列和 LR，所以 guest 刚写了 `GICR_ISPENDR0`，读回来第 27 位却是 0。GIC 架构要求读回反映 pending 状态；KVM 对 HW 中断读物理状态。

[随 vCPU 换下、换回一片](2026-12-13-arm-vtimer-pend-switch.md) 已经在 `timer_ppi_pend` 里按 vCPU 记下了这个 pending，读回直接用它就够了。决定（2026-12-13）：补上。

## 设计

`vgic_ppi_state(v, false)` 在 `timer_ppi_pend` 为真时置第 27 位。这个标志属于 vCPU，所以读别的 vCPU 的帧时同样准确，不用去问物理侧。EL2 take 了这个中断后标志清除，读回随之变回只反映 LR。

设计模式：沿用 `vgic_ppi_state` 汇总各处状态的写法，不新增结构。

## 验证

- QEMU `vtimer` 用例：
  - 原来的「Active 时再 pend」那一步，在 handler 里写完 `GICR_ISPENDR0` 后读回，要求第 27 位为 1；
  - 新增一步：handler 里先 pend、读回为 1，再写 `GICR_ICPENDR0`、读回为 0；去激活后不再送达。这一步也覆盖了之前没有用例的「HW 槽 Active 时清除物理 pending」分支。
- 变异：
  1. 读回不加这一位：两行 FAIL；
  2. ICPENDR 在 HW Active 分支里仍然置位：新行 FAIL。

## 不做

- 两个时序上的边角，都与真实投递一致，不另做处理：
  - vCPU CPU_OFF 之后，从别的 vCPU 读它的帧，第 27 位一直是 1，直到 CPU_ON 的 `vgic_init` 把它丢掉，与 `sgi_pending` 相同；
  - guest 去激活之后、EL2 take 之前，读回仍是 1，这时物理中断确实 pending。

- 读回不看物理 PPI 本身：标志与物理 pending 由同一处代码同时写，EL2 take 时清除；不用从别的 pCPU 读 GICR。

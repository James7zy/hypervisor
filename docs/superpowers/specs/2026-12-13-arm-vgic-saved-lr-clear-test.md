# ARM vGIC：用例覆盖清除被换下 vCPU 保存的 LR

日期：2026-12-13 · 架构：ARM64 · 范围：`tests/svm/cases/preempt.c`（只改用例）

- 来源：[LR 清除一片](2026-12-11-arm-vgic-lr-clear.md)「不做」里的「用例没有覆盖保存 LR 的路径」
- 风险：R2（vGIC 测试；产品代码不变）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

`vgic_lr_clear_vcpu` 清一个不在任何 pCPU 上运行的 vCPU 时，对它保存的 LR1..LR3 逐槽做 compare-and-swap。读回（`vgic_ppi_state` 经 `lr_state_bits`）也读这些保存的 LR。当时每个 vCPU 都独占 pCPU，同一个 VM 的另一个 vCPU 几乎总是正在运行，这两条路径都测不到。现在 `preempt` 用例的 profile（`svm_ctxsw`）让两个 vCPU 共用 pCPU0，可以构造出来了。

决定（2026-12-13）：补一个用例，不改产品代码。

## 设计

在 `preempt` 用例最后加一步：

1. vCPU1 屏蔽中断，给自己发 SGI 3，等自己的 `GICR_ISPENDR0` 读到它（已列入 LR），然后屏蔽着中断自旋，等时间片把它换下；
2. vCPU0 读 vCPU1 帧的 `GICR_ISPENDR0`，第 3 位应为 1（读的是保存的 LR）；写 `GICR_ICPENDR0`，再读应为 0；
3. vCPU1 换回后解除屏蔽，等一段时间，不能收到 SGI 3。

设计模式：沿用 `preempt` 现有的标志握手，不新增结构。

## 验证

- `test-qemu-preempt` 在 develop 上通过；`make test` rc=0（D 主机，04ae29d2，`pause_confirmation` 故障注入轮按设计报 FAIL）。
- 变异：把 `vgic_lr_clear_vcpu` 的离核分支改成永远不进：新行 FAIL（SGI 3 仍会送达）。
- 用例本身分不出清除时 SGI 3 在 LR 里还是在 `sgi_pending` 里：今天发给自己的 SGI 在陷入里就被 flush 进 LR，所以走的是保存 LR 的路径，这一点由上面的变异证明。以后若改了自发 SGI 的投递（比如延后到 `sgi_pending`），要重跑这个变异，否则这一行可能改由 `vgic_sgi_clear_pending` 通过。

## 不做

- HW 槽（直通 SPI）和电平线 resample 在保存 LR 上的清除：仍没有用例，要在共享 pCPU 的 profile 里配直通设备。
- compare-and-swap 失败（清除的同时那个 vCPU 正好被换进来）的路径：时序上构造不出来。
  2026-12-26 补：compare-and-swap 已删除（它会丢清除），清除现在记进换出 vCPU 的 `lr_clr`，在它换入时执行；ISPENDR0 读回去掉已记着清除的副本，所以这一步的第二次读仍为 0。上面的变异指的是已删除的分支。见[host 真并发测试](2026-12-26-host-race-test.md)的 T2。

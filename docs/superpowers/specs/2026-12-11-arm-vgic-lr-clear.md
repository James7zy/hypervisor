# ARM vGIC：ICPENDR/ICACTIVER 作用于已在 LR 里的副本

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`

## 背景与决定

前两片（[GICD](2026-12-11-arm-vgic-live-state.md)、[GICR](2026-12-11-arm-vgic-live-ppi.md)）让 pending/active 读回实际状态，并在“不做”里记下两个写的缺口：

- `ICPENDR`（GICD）和 `ICPENDR0`（GICR）只清 pending 集合与 SGI 队列，清不掉已经放进 LR 的副本：guest 取消了的中断仍会送达，读回也仍显示 pending；
- `ICACTIVER`/`ICACTIVER0` 的写被忽略，LR 里 active 的副本不会 deactivate。

决定（2026-12-11，用户在剩余 QEMU 可验证的 ARM 项里选了“剩下的 GIC 小缺口”）：作为 vGIC 系列第九片补上。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

- 纯函数 `vgic_lr_clear(lr, nlr, base, mask, st, hw, nh)`（`vgic_lr_place.c`）：对 vINTID 落在 `base + n`（`mask` 第 n 位）的槽清掉状态位 `st`（Pending 或 Active）。
  - 变成 Invalid 的 HW 槽整体清零，它的 pINTID 交给调用者：EL2 已 ack 了那个物理 SPI，必须 deactivate；
  - 软件槽保留 vINTID 和 EOI，交给 `vgic_lr_completed` 报告 resample，电平线照常重采样。
- `vgic_lr_clear_vcpu`（`vgic.c`），持 VM 的 `vgic_lock` 调用，只处理 LR1..LR3：
  - 当前 vCPU：改 live LR；
  - 不是任何 pCPU 当前 vCPU（`percpu[].cur_vcpu`）的：逐槽 compare-and-swap 保存的 LR，期间被重新保存的槽不动；
  - 其它 pCPU 的当前 vCPU：不动（`shortcut:`），它的 live LR 只属于那个 pCPU。不能看 `state`：BLOCKED、BLOCKED_IO、刚被抢占的 vCPU 仍是当前 vCPU，被唤醒后直接重新选中，不经 restore，live LR 才是它要用的那份；
  - 不再持有的物理 SPI 立刻 `gic_spi_clear_active`；完成的电平线放进 `vgic_post.done[]`，锁外由 `vgic_post_run` 调 `virq_eoi`；有槽被清空时置 `refill`，锁外 `vgic_vm_refill` 把排队的中断补进来。
- 接入点：
  - `GICD_ICPENDR`：原有处理之后，对每个 vCPU 清 Pending；
  - `GICD_ICACTIVER`：对每个 vCPU 清 Active；
  - `GICR_ICPENDR0`：清 SGI 队列之后，对该 vCPU 清 Pending；
  - `GICR_ICACTIVER0`：对该 vCPU 清 Active；
  - `ISACTIVER`/`ISACTIVER0` 的写仍忽略（`shortcut:`）。
- 已知的竞争：一个 vCPU 在 `cur_vcpu` 检查和 compare-and-swap 之间被切入，会带着旧 LR 运行，这次清除就丢了；但物理 SPI 的 deactivate 和电平线的 resample 已经做了，~~结果是一次多余的物理 deactivate 和一次多余的重采样~~。窗口只有几条指令，而且只在 pCPU 分时给别的 vCPU 时存在。
  2026-12-26 补：后果还有 guest 看得到的一面：清掉的中断照样送达（TSan 测试每次都报这对访问）。compare-and-swap 路径已删除，改为记 `lr_clr` 由目标自己的 pCPU 执行，见[host 真并发测试](2026-12-26-host-race-test.md)的 T2。

设计模式：沿用 `vgic_lr_*` 纯函数加 `vgic_post` 锁外动作的既有结构，不新增结构。

## 验证

- host-test：`vgic_lr_place_test.c` 覆盖 mask 选中、HW 槽清零并报告 pINTID、软件槽保留 EOI、SGI 基址、已清的再清无变化。
- QEMU `vtimer` 用例新增两步：

  | 步骤 | 期望 |
  |------|------|
  | 屏蔽 IRQ，SPI 40 和 SGI 3 都已使能，各写一次 `ISPENDR` | 两者都进 LR，读回 pending |
  | 各写一次 `ICPENDR`，再解除屏蔽 | 读回 0，两者都不送达 |
  | SPI 40 的 handler 里写 `GICD_ICACTIVER` | 随即读 `ISACTIVER` 为 0，之后也为 0 |

  修复后 ALL PASS。
- 变异：只换回 `hypervisor/` 的改动，新增的两行 FAIL。

## 不做

- 其它 pCPU 上正在运行的 vCPU 的 LR 不动（`shortcut:`）；需要时让那个 pCPU 自己清。已由 [远程清除一片](2026-12-13-arm-vgic-remote-lr-clear.md) 补上。2026-12-26 补：远程清除与目标自己的挤出、撤回和新 pend 之间原来没有顺序，见 [vGIC 随机测试](2026-12-26-vgic-fuzz.md)的 F3。
- LR0 的 vtimer PPI 不动：它由 EL2 按定时器列入，列入后不随电平回落。EL2 列入的已由 [撤销已列入的 vtimer 一片](2026-12-13-arm-vgic-vtimer-icpendr-hw.md) 补上。guest 手工 pend 的已由 [vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md) 补上（`ICPENDR0` 撤销它）。
- `ISACTIVER`/`ISACTIVER0` 的写、PPI 的 `ISPENDR0` 写仍忽略（`shortcut:`）。已由 [ISACTIVER/PPI 一片](2026-12-11-arm-vgic-set-writes.md) 补上（只对写者自己的 vCPU）。
- 用例没有覆盖保存 LR 的路径（现在的配置里每个 vCPU 独占 pCPU，同 VM 的别的 vCPU 几乎总是它那里的当前 vCPU）、HW 槽（直通 SPI）和电平线的 resample。host-test 只覆盖纯函数：HW 槽清零并报告 pINTID、软件槽保留 EOI；`done[]` 到 `virq_eoi` 的上报没有用例。保存 LR 的路径已由 [保存 LR 清除用例一片](2026-12-13-arm-vgic-saved-lr-clear-test.md) 补上。

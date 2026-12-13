# ARM vGIC：ISACTIVER 和 PPI 的 ISPENDR0 写

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`include/arch/vm.h`

## 背景与决定

前三片（[GICD](2026-12-11-arm-vgic-live-state.md)、[GICR](2026-12-11-arm-vgic-live-ppi.md)、[ICPENDR/ICACTIVER](2026-12-11-arm-vgic-lr-clear.md)）之后，置位一侧还剩两个写被忽略：

- `GICD_ISACTIVER`、`GICR_ISACTIVER0`：guest 把中断置为 Active，读回却仍是 0，随后的 pending 照常送达；
- `GICR_ISPENDR0` 的 PPI 位：guest 置 pending 的 PPI 从不送达。

决定（2026-12-11，用户在剩余 QEMU 可验证的 ARM 项里选了“剩下的 GIC 小缺口”）：作为 vGIC 系列第十片补上。这是一次范围扩大，记在这里。时间盒 0.5 天。

ISACTIVER 只做写者自己的 vCPU。手动置 Active 的只有作为 KVM host 的 Linux，而且只对自己 CPU 上的中断。改别的 vCPU 的 LR 要占一个空槽，逐槽 compare-and-swap 做不到“找空槽并写入”的原子性，代价与收益不成比例。

## 设计

- PPI 走 SGI 的队列：`sgi_pending` 从 `u16` 扩成 `u32`，第 16..31 位是手动置 pending 的 PPI。`vgic_sgi_take`、`vgic_sgi_putback`、`vgic_sgi_clear_pending` 改为 32 位，`vgic_flush` 取已使能的 0..31。`GICR_ISPENDR0` 的 PPI 位与 SGI 位一样 `putback` 后 `drain`；`ISENABLER0` 的补送和 `ICPENDR0`、`vgic_ppi_state` 的读回自然覆盖 PPI。
- vtimer PPI（`BOARD_VTIMER_IRQ`）不进队列：EL2 只把它放在 LR0，同一个 vINTID 不能出现在两个 LR 里（`shortcut:`）。
- 纯函数 `vgic_lr_activate(lr, nlr, base, mask)`：已有槽的 INTID 加上 Active；没有的放进一个空槽（State 0 且没有 EOI；带 EOI 的空槽还欠 `vgic_lr_completed` 一次上报），作为软件 Group 1、优先级 0xA0 的 Active 槽。HW 槽不动（HW 槽不能 Active+Pending），没有空槽的忽略。
- `vgic_activate(base, mask)`：持 `vgic_lock`，对当前 vCPU 的 live LR1..LR3 调用上面的纯函数。
  - `GICD_ISACTIVER`：只取路由到写者自己、且不是直通的 SPI；
  - `GICR_ISACTIVER0`：只在写的是自己的帧时，去掉 vtimer 位。
- 之后排队中的同一 INTID 在 flush 时与这个 Active 槽合并成 Active+Pending（`vgic_lr_place` 的已有规则），guest deactivate 之前不会送达。

设计模式：沿用 SGI 队列和 `vgic_lr_*` 纯函数，不新增结构。

## 验证

- host-test：`vgic_lr_activate` 覆盖：已有槽加 Active、空槽放入 Active-only 槽、HW 槽不动、带 EOI 的空槽不占用、没有槽时忽略。
- QEMU `vtimer` 用例新增两步：

  | 步骤 | 期望 |
  |------|------|
  | 写 `GICD_ISACTIVER` 置 SPI 40，再读 | 1 |
  | 再写 `ISPENDR` | 不送达 |
  | 写 `ICACTIVER` | 送达恰好一次，之后 `ISACTIVER` 读 0 |
  | PPI 23（设 `IGROUPR0`）关闭时写 `GICR_ISPENDR0` | 读回 1 |
  | 写 `ISENABLER0` | 送达恰好一次，之后读回 0 |

  修复后 ALL PASS。
- 变异：只换回 `hypervisor/` 的改动，新增的两行 FAIL。

## 不做

- ISACTIVER 对路由到别的 vCPU 的 SPI、直通 SPI、别的 vCPU 的 GICR 帧都忽略（`shortcut:`）。LR1..LR3 没有空槽时也忽略。
- vtimer PPI 的 `ISPENDR0` 写忽略（`shortcut:`）。已由 [vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md) 补上（本 vCPU 自己的帧，ICPENDR0 一并补上）。
- 用例没有覆盖 ISACTIVER 之后 guest 用 EOIR/DIR deactivate 那个 Active-only 槽（只覆盖 ICACTIVER），也没有覆盖 PPI 在 vCPU OFF 时的 `ISPENDR0`。DIR 一半已由 [DIR 去激活用例一片](2026-12-13-arm-vgic-dir-active-test.md) 补上。

# ARM vGIC：GICR 的 SGI/PPI pending/active 读回实际状态

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`include/arch/vm.h`

## 背景与决定

[GICD 一片](2026-12-11-arm-vgic-live-state.md) 让 SPI 的 pending/active 读回实际状态，并在“不做”里记下：GICR SGI 帧的 `ISPENDR0`/`ISACTIVER0` 仍读回 guest 写入的影子（`ispendr0`、`isactiver0`），是同样的问题。

- 写 `GICR_ISPENDR0` 只改影子，SGI 并不会送达，但读回显示 pending，而且永远不清；
- vtimer PPI 或 SGI 在 LR 里 active 时，读回却是 0。

决定（2026-12-11）：作为 vGIC 系列第八片补上，与上一片配对。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

- 新增 `vgic_ppi_state(v, active)`：
  - pending = 还在排队的 SGI（`sgi_pending`）加 LR0..LR3 的 pending 位；
  - active = LR0..LR3 的 active 位。
- 与 `vgic_spi_state` 共用新的 `lr_state_bits`：当前 vCPU 读 live LR，其它 vCPU 读上次保存的 LR。
- 写 `GICR_ISPENDR0`：SGI 位经 `vgic_sgi_putback` 放进队列，与发送 SGI 同一条路；目标 vCPU 不是 OFF 时由 `drain` 送达（`vgic_post_run` 在 flush 或 kick 之后再 `sched_wake`，唤醒一个 BLOCKED、又不是所在 pCPU 当前 vCPU 的目标；`ISENABLER0` 的补送同样受益）；目标是 OFF 时不 kick，它的 pCPU 停在 EL2 等待，kick 会让那里一直空转。PPI 位忽略（`shortcut:`），因为 PPI 的来源只有 EL2 注入的 vtimer。
- 写 `GICR_ICPENDR0`：照旧从队列里清掉 SGI。
- 写 `GICR_ISACTIVER0`/`ICACTIVER0`：与 GICD 一样忽略。
- 删除影子 `ispendr0`、`isactiver0`。

设计模式：沿用已有的 SGI 队列、`drain` 和 LR 影子，不新增结构。

## 验证

- QEMU `vtimer` 用例（SGI 3，本 vCPU 的 GICR SGI 帧）：

  | 步骤 | 期望 |
  |------|------|
  | 关闭 SGI，写 `ISPENDR0` 后读 `ISPENDR0` | 1 |
  | 写 `ICPENDR0` 后读 `ISPENDR0` | 0 |
  | 再写 `ISPENDR0`，然后 `ISENABLER0` | 恰好送达一次 |
  | handler 里读 `ISACTIVER0` | 1 |
  | 之后读 `ISPENDR0`、`ISACTIVER0` | 都是 0 |

  修复后 ALL PASS。等待用有限次数的循环，丢失时 FAIL 而不是卡死。
- 变异：换回原来的 `vgic_v3_mmio.c` 和 `vm.h`，FAIL（SGI 从不送达，读回那一行缺失）。

## 不做

- PPI 的 `ISPENDR0` 写忽略（`shortcut:`）。已由 [ISACTIVER/PPI 一片](2026-12-11-arm-vgic-set-writes.md) 补上（vtimer PPI 除外，它由 [vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md) 补上）。
- `ICPENDR0` 清不掉已经在 LR 里的 SGI（与原来一样），现在读回会如实显示它仍是 pending。已由 [ICPENDR/ICACTIVER 一片](2026-12-11-arm-vgic-lr-clear.md) 补上（`ISACTIVER` 的写仍忽略）。
- 用例只写本 vCPU 自己的 GICR 帧；写别的 vCPU 的帧（跨 vCPU 的 `drain` 和 `sched_wake`）没有单独的用例。已由 [远程 GICR pend 用例一片](2026-12-13-arm-vgic-gicr-remote-pend-test.md) 补上。
- 跨 pCPU 读晚一次退出、`ISACTIVER0`/`ICACTIVER0` 写不作用于 LR，与 GICD 一片相同。`ICACTIVER0` 已由 [ICPENDR/ICACTIVER 一片](2026-12-11-arm-vgic-lr-clear.md) 补上。

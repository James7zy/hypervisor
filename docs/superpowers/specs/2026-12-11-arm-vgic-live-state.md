# ARM vGIC：GICD 的 pending/active 读回实际状态

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`irq/gic_v3.c/.h`、`include/arch/vm.h`

## 背景与决定

GICD 的 `ISPENDR`/`ICPENDR`、`ISACTIVER`/`ICACTIVER` 原来读回的是 guest 自己写进去的影子（`ispend[]`、`isactive[]`）：

- 用 `ISPENDR` 置过 pending 的 SPI，送达并完成之后读回仍是 1，永远不清；
- 中断在 LR 里 active 时，`ISACTIVER` 读回 0（只要 guest 没写过它）；
- 外设来的 SPI 在等待使能时，`ISPENDR` 读回 0。

Linux 的 `synchronize_irq` / `disable_irq` / `free_irq` 经 `irq_get_irqchip_state` 读 `ISACTIVER`，等中断处理完；`IRQCHIP_STATE_PENDING` 读 `ISPENDR`。影子值让这些读要么看不到真实状态，要么永远看到过期状态。

决定（2026-12-11）：作为 vGIC 系列第七片补上。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

`vgic_spi_state(m, idx, active)` 在 `vgic_lock` 内汇总第 `idx` 个 32 位字（SPI `idx*32..+31`）：

- pending：各 vCPU 的 SPI pending 集合（持 `spi_lock`），加 LR1..LR3 里 pending 位，加直通 SPI 在物理分发器上还没被 EL2 ack 的 pending（新增 `gic_spi_pending`）；
- active：LR1..LR3 里的 active 位；
- 当前 vCPU 读 live LR，其它 vCPU 读影子 `ich_lr`；
- 第 0 字（SGI/PPI）在 ARE 下是 RES0，读 0。

`vcpu_arch_destroy` 现在也清零 vCPU 保存的 LR（`ich_lr`）。复位、重启和销毁都会走这里。原来这份影子只在 vCPU 下次 load 时才由 `vgic_init` 清空，从来不被读。现在读回要看它，而复位后没 CPU_ON 的 vCPU 会一直留着上一个 guest 的 LR，新 guest 读 `ISACTIVER` 就会看到一个假的 Active，Linux 的 `synchronize_irq` 会卡住。

影子 `ispend[]`、`isactive[]` 删除。`ISACTIVER`/`ICACTIVER` 的写改为忽略：原来只改影子，同样不起作用；Linux 只在启动时写 `ICACTIVER` 清线，此时新 guest 的各 vCPU 的 LR 都是空的，本来就不 active。这一点用 `shortcut:` 注明。

设计模式：沿用已有的 pending 集合和 LR 影子，不新增结构。

## 验证

- QEMU `vtimer` 用例（SPI 40）。期望的读回值：

  | 时刻 | 读的寄存器 | 期望 |
  |------|------------|------|
  | 线路关闭时 `ISPENDR` 之后 | `ISPENDR` | 1 |
  | `ICPENDR` 之后 | `ISPENDR` | 0 |
  | handler 里（EOI 之前） | `ISACTIVER` | 1 |
  | 送达并 deactivate 之后 | `ISPENDR`、`ISACTIVER` | 都是 0 |

  修复后 ALL PASS。
- 变异：换回原来的 `vgic_v3_mmio.c` 和 `vm.h`，FAIL（缺少读回那一行）。

## 不做

- 别的 pCPU 上正在运行的 vCPU：读的是它上次保存的 LR，可能晚一次退出（`shortcut:`）。要精确就得让那个 pCPU 回答，等有 guest 在紧循环里轮询别的 CPU 的状态时再做。
- `ISACTIVER`/`ICACTIVER` 的写不作用于 LR（`shortcut:`）。已由 [ICPENDR/ICACTIVER 一片](2026-12-11-arm-vgic-lr-clear.md) 补上（`ISACTIVER` 的写仍忽略）。`ISACTIVER` 已由 [ISACTIVER/PPI 一片](2026-12-11-arm-vgic-set-writes.md) 补上（只对写者自己的 vCPU）。
- 直通 SPI 的物理 pending 只在 EL2 ack 之前的短窗口内可见，用例没有单独覆盖它；读其它 vCPU 保存的 LR、复位后清 LR 也没有单独的用例（复位路径由门禁里 VM2 的复位、重启场景走到）。读其它 vCPU 保存的 LR 已由 [保存 LR 清除用例一片](2026-12-13-arm-vgic-saved-lr-clear-test.md) 补上（`preempt` 里 vCPU0 读被换下的 vCPU1 的 `GICR_ISPENDR0`）。
- GICR 的 `ISPENDR0`/`ISACTIVER0`（SGI/PPI）仍读回 guest 写入的值，是同样的问题，不在本片范围。（已由 [GICR 一片](2026-12-11-arm-vgic-live-ppi.md) 补上。）

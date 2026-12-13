# ARM：读 pending/active 状态时让别的 vCPU 冲刷

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic_v3_mmio.c`

- 来源：HV-3（中断与 vGIC）；去掉 `vgic_spi_state` 的 `shortcut:`
- 风险：R2（vGIC 状态读取，多 pCPU）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

读 `GICD_I{S,C}PENDR`、`GICD_I{S,C}ACTIVER` 时，`vgic_spi_state` 对别的 pCPU 上正在运行的 vCPU 读的是它上次保存的 LR。那个 vCPU 在 guest 里 deactivate 一个中断（写 `ICC_EOIR1`，不退出）之后，只要它不再退出，保存的 LR 就一直是 Active。GICR SGI 帧的 `ISACTIVER0` 等四个寄存器（`vgic_ppi_state`）也一样。

Linux 的 `synchronize_irq` → `__synchronize_hardirq` 用 `irq_get_irqchip_state(IRQCHIP_STATE_ACTIVE)` 轮询 `GICD_ISACTIVER`，等别的 CPU 处理完这个中断。free_irq、disable_irq 都会走这里。处理那个中断的 CPU 如果之后一直在 guest 里空转（不陷入、不来中断），轮询就一直看到 Active，调用方挂住。原来的 `shortcut:` 写的就是这个限制。

决定（2026-12-13）：读这些寄存器时，对状态可能过期的 vCPU 复用写路径已有的冲刷请求：`vgic_post.asked` 经 `vgic_post_flush` 踢它的 pCPU；那边退出到 EL2 冲刷时重新保存 LR。这次读可能仍是旧值，下一次读就是新的。

## 设计

- `state_asked(m, only)`：`only` 里不是当前 vCPU、也不是 OFF 的 vCPU，返回它们的位图。当前 vCPU 读的本来就是 live LR；OFF 的 vCPU 没有在跑。
- `vgicd_mmio_handler` 读 `ISPENDR`..`ICACTIVER` 的非第 0 字时，`post.asked = state_asked(m, 全部)`。第 0 字是 SGI/PPI，读作 0，不必踢。
- `vgicr_mmio_handler` 读 SGI 帧的 `ISPENDR0`/`ICPENDR0`/`ISACTIVER0`/`ICACTIVER0` 时，`post.asked = state_asked(m, 1 << 帧所属 vCPU)`。
- `vgic_post_run` 已经在释放 `vgic_lock` 之后处理 `asked`，读路径不加新的锁或状态。
- 代价：轮询方每读一次，目标 vCPU 多一次退出。只有 guest 轮询这些寄存器时才有，正常的中断路径不受影响。

设计模式：复用写路径的 post 请求（`vgic_post`），不新增结构。

## 验证

- `psci` 用例新增一段，vCPU1 关中断，全程不退出：
  - ack SPI 47（优先级 0xC0），再给自己发 SGI 11（0xA0，可以抢占）并 ack。
  - 写一次自己的 `GICR_ICENABLER0`，借冲刷把两个 Active 槽保存下来。
  - 先 EOI SGI，vCPU0 只轮询 vCPU1 帧的 `ISACTIVER0`；再 EOI SPI，vCPU0 只轮询 `GICD_ISACTIVER1`。每次轮询限时 50 ms。
  - develop 上 FAIL（TDD 的红）。
- 两步分开做，是为了让两条路径各自被覆盖：同时轮询时，任何一次踢都会重新保存整个 LR，两个变异都能通过。分开以后，去掉 GICD 的踢、去掉 GICR 的踢，两个变异各自 FAIL。
- `vgicfuzz`、`xvm` 通过；host `vgic_mmio` 通过。
- 六项门禁在 30e4d2ed 全部 rc=0。gate-② 审查 PASS（R2），两条 minor 已改：
  - 测试要求两个中断确实都被 ack（`g_sync_ok`），且 vCPU1 每一步都到达，否则轮询读到 0 也会误判通过；
  - 文档写明冲刷只重新保存 LR1..LR3。
  - 第三条建议改用 `reprio` 省掉 `state_asked`，未采纳：`reprio` 的语义是重新列入，混用会让读路径看起来像在改状态。

## 不做

- 第一次读就同步（等那个 pCPU 冲刷完再返回）：需要跨 pCPU 等待，读路径不值得；轮询方第二次读就能看到。
- 别的 vCPU 帧上 PPI 27（LR0）的状态：冲刷只重新保存 LR1..LR3，LR0 仍是上次换下时的（`shortcut:`，Linux 只读自己帧的 PPI 状态）。
- 直通 SPI 的物理 active：guest deactivate 后物理侧随即 inactive，原来就不靠保存的 LR。
- RK3588 未跑。

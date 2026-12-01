# HV-042/ARM 第一片：LR1–LR3 动态共享

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-hv042-arm-lr-alloc.md)。

## 做了什么

- 待投 SPI 从“深度 2 的队列”改为每 vCPU 的位图 `spi_pend`（1024 位）：同号合并，永不丢弃。
- `vgic_flush(v)` 是唯一往 LR1–LR3 放东西的地方：取走已使能的 SGI 与 SPI，交给纯函数
  `vgic_lr_place` 放进空 LR，放不下的放回，已占用的 LR 置 EOI 等 guest deactivate 时再 flush。
- LR0 仍归 vtimer（硬件转发）。

## 怎么排查

- 某个中断“到不了”：先看它在不在 `spi_pend` / `sgi_pending` 里（未使能的会一直留在集合里），
  再看 LR1–LR3 是否被三个 active 的中断占满（此时等 EOI 维护中断）。
- 维护中断风暴：检查是否有 state 为 0 却仍带 EOI 的 LR——flush 会把空 LR 写 0，这类风暴意味着
  有路径绕过了 flush 写 LR。

## 为什么这样做

- 同一优先级下按 INTID 从小到大就是 GIC 自己的裁决顺序，guest 看不出差别。
- 取走/放回而不是在锁里放置：`sgi_lock` 与 `spi_lock` 不嵌套，放置只碰本核的活 LR，无需锁。

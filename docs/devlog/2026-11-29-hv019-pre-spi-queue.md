# HV-019 前置：SPI 等待集

> 2026-11-29。设计 [spec](../superpowers/specs/2026-11-29-hv019-ptdev-design.md)，
> 结果 [报告](../reports/2026-11-29-hv019-pre-spi-queue.md)。

## 做了什么

单 LR 多路复用：`spi_q` 等待集、drain（放置带 EOI、忙时不碰 LR）、EOICount=1、
残留 EOI 写零；远端发布只入队，save 读活 LR，publisher-wins 合并删除。

## 关键教训

- EOICount=0 时没有 EOI maintenance；这是「SGI 补槽看起来能用」的假象来源。
- 带 EOI 的 LR deactivate 后 EOI 位仍在，maintenance 是电平 → 必须写零清条件。
- HVC 的 x1 是返回 payload；guest 侧内联汇编要用 `"+r"` 声明 x1。

## 结果

host 19 断言、vspi 3/3、irqinj 双 SPI、make test 全绿、Linux gate 10/10。
阶段二（PTDEV 物理配置/assign）未开始。

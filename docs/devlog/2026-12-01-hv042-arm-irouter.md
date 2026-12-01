# HV-042/ARM 第二片：SPI 按 GICD_IROUTER 路由

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-hv042-arm-irouter.md)。

## 做了什么

- `vm_arch_virq_route` 不再固定返回 vCPU0，改为读 guest 写进分发器影子的 `GICD_IROUTER`
  （`vgicd_spi_target`）。
- guest 改写某条 SPI 的 IROUTER 时，其他 vCPU 上还没进 LR 的该 SPI 被搬到新目标。
- `ISENABLER` 写会刷新所有有 pending SPI 的 vCPU，`ICPENDR` 写在所有 vCPU 上清除，不再只看 vCPU0。

## 怎么排查

- 中断打到了“错的” vCPU：先读影子 `irouter[n-32]`。IRM=1、Aff1–Aff3 非 0、Aff0 越界都会落到
  vCPU0，这是有意的回落，不是 bug。
- 改路由后中断仍在旧 vCPU：它当时已经在旧 vCPU 的 LR 里（active 或已被取走放置），GIC 语义下
  它在原 PE 完成；或者改路由与注入在两个核上同时发生，注入读到了旧路由（见下）。

## 为什么这样做

- 路由读影子而不在通用层缓存：ADR-0033 把“线指向哪个 vCPU”留给 arch，影子是唯一真值。
- 读不加锁：64 位对齐读是单拷贝原子；写在 `vgic_mmio_lock` 下。注入方读到旧值的窗口里，位
  会落在旧 vCPU 的集合里并在那里送达——GIC 也允许改路由前已在途的中断送到旧目标。
- 搬移放到 `vgic_post` 里、锁外执行：投递会 kick，持 `vgic_mmio_lock` 时不能 kick（spinlock 规则）。
- `stats.line` 移到 `vcpu_arch_virq_raise`：搬移复用 `vgic_inject_spi`，在那里计数会把一次注入
  算成两次。

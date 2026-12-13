# ARM：组与分发器使能的写入即投递

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic_v3_mmio.c`

- 来源：[SGI0R 只发 Group 0](2026-12-13-arm-sgi0r-group0.md) 的 gate-② 审查 F1
- 风险：R2（vGIC 中断注入时机）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

中断能否投递由三处决定（`vgicv3_irq_enabled`）：`GICD_CTLR` 的使能位、`IGROUPR`（Group 1）、`ISENABLER`。原来只有 `ISENABLER` 的写入在解锁后补投递（GICR 用 `post->drain`，GICD 用 `post->spi_enabled`）。另外两处写入让挂起的中断变得可投递时，什么也不做：中断要等目标 vCPU 下一次因别的原因 flush（kick、tick、resume、maintenance）才列入 LR。静默的 guest 可能等很久。

走到这条路的情形：`ICC_SGI0R_EL1` 给 Group 0 的 SGI 置的 pending、`ISPENDR` 在 Group 0 或分发器关闭时置的 pending、分发器关闭期间到达的 SPI 与 SGI。Linux 先配组和分发器再使能中断，不受影响；这是 GIC 语义的补齐。

决定（2026-12-13）：三处写入都照 `ISENABLER` 的做法补投递。

## 设计

- `GICR_IGROUPR0`：先存新值，再看新置 1 的位里有没有该 vCPU 挂起的 SGI/PPI，有且 vCPU 不是 OFF 就置 `post->drain`（与 `ISENABLER0` 同序，OFF 判断同 `ISPENDR0`）；
- `GICD_IGROUPR`：有位新置 1，置 `post->spi_enabled`（与 `GICD_ISENABLER` 同，refill 持有挂起 SPI 的 vCPU）；
- `GICD_CTLR`：使能位从全 0 变为非 0，`post->reprio` 置全部 vCPU，复用 `IPRIORITYR` 的「重新列入」路径（flush 每个非 OFF 的 vCPU，SGI 与 SPI 一起）。

设计模式：沿用已有的 `vgic_post` 延后工作表（命令对象），不新增字段与路径。

## 验证

- `vtimer` 用例末尾：SGI 11 改成 Group 0 后经 `ICC_SGI1R_EL1` 置 pending，SPI 40 改成 Group 0 后经 `ISPENDR1` 置 pending，分发器关闭时发 SGI 12；2M 次空转内都不到达。之后依次写回 `GICD_CTLR`、`IGROUPR0`、`IGROUPR1`，每次写后 1000 次空转内只来对应的那一个。develop 上 FAIL（TDD 的红）。
- 变异：三处补投递各去掉一处，该行都 FAIL。
- 六项门禁在 bb405436 全部 rc=0。
- gate-② 审查 PASS（R2）：注释过时（`vgic_sgi.c`）、`IGROUPR0` 先读后存的跨 vCPU 竞争、OFF vCPU 的 kick 三条已改，改后重跑 `vtimer` 与变异。

## 不做

- ~~关闭 `GICD_CTLR`、把位改回 Group 0 或 `ICENABLER` 时撤回已列入 LR 的中断~~：已由 [撤回不可投递的已列入中断](2026-12-13-arm-disable-retracts.md) 补上。
- 唤醒因 WFI 处于 BLOCKED 的其他 vCPU：`reprio` 与 `spi_enabled` 原来就只 flush、不唤醒；BLOCKED 只在 TWI 置位（队列非空）时出现。
- RK3588 未跑。

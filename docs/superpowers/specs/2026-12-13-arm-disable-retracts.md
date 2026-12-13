# ARM：撤回不可投递的已列入中断

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic.c`、`vgic_v3_mmio.c`

- 来源：[组与分发器使能的写入即投递](2026-12-13-arm-group-write-drain.md) 的「不做」
- 风险：R2（vGIC 中断注入语义）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

中断一旦列入 LR（pending 状态），guest 再用 `ICENABLER` 关掉它、把它改回 Group 0 或关闭分发器，它仍留在 LR 里，guest 一开 IRQ 就会取到一个已经关掉的中断。真实 GIC 在关闭生效（`RWP` 清零）后会撤回已转发而未确认的中断；KVM 每次退出都重建 LR，关掉的 pending 中断在下次进入前就从 LR 中剪掉。

Linux 的 lazy disable 能容忍关掉后又来一次，但 `disable_irq` 后不该再收到中断是 GIC 的语义，驱动的掩码路径（如 threaded oneshot 的 `mask`）依赖它。

决定（2026-12-13）：`vgic_flush` 把只处于 pending、软件注入、已不可投递的 LR 撤回 pending 集合（SGI/PPI 回 `sgi_pending`，SPI 回 `spi_pend`），pending 状态保留，重新使能后照常投递。让中断变得不可投递的写入请求对可能列有它的 vCPU 做一次 flush。

## 设计

- `vgic_flush`：放置前扫描 LR1..3，状态恰为 pending（无 active、非 HW）、INTID < 1020、`spi_enabled` 为假的槽清空，INTID 放回 pending 集合；空出的槽本轮就可放别的中断。本轮 `take()` 已取出的 INTID（取时可投递，之后被别的 vCPU 关掉）不撤回，免得同一个 pending 既列入又留在集合里；关掉它的写入请求的 flush 会再撤回。
- 触发（复用 `post->reprio` 的「重新列入这些 vCPU」路径，不新增字段）：
  - `GICD_ICENABLER`：清掉的已使能位所路由到的 vCPU（`spi_targets`，按 `IROUTER`）；
  - `GICD_IGROUPR`：由 1 改 0 的位，同上；
  - `GICR_ICENABLER0`、`GICR_IGROUPR0` 由 1 改 0：该 vCPU；
  - `GICD_CTLR` 使能位在 0 与非 0 之间切换（开为投递、关为撤回）：全部 vCPU。
- 当前 vCPU 的 flush 同步完成，写入返回前就已撤回；其他 pCPU 上的 vCPU 经 kick 异步撤回（`shortcut:` 见不做）。

设计模式：在已有的 flush 放置流程前加一步过滤，触发复用 `vgic_post` 的延后工作表（命令对象）。

## 验证

- `vtimer` 用例末尾五轮，每轮只有一次关闭写入：IRQ 屏蔽时置 pending（置 pending 的 trap 当场把它列入 LR），再由 `GICD_ICENABLER1`（SPI 40）、`GICR_ICENABLER0`、`GICR_IGROUPR0`、`GICD_CTLR`、`GICD_IGROUPR1`（SPI 40）之一关掉；开 IRQ 后 2M 次空转内不到达且仍读 pending，重新使能后恰好到达一次。develop 上 FAIL（TDD 的红）。
- 变异六个都 FAIL：flush 不撤回；五个触发各去掉一个。
- 六项门禁在 de1d8428 全部 rc=0。
- gate-② 审查 PASS（R2）：M1（跨 vCPU 竞争下的重复列入）已在 flush 中跳过本轮已取出的 INTID，M2、M3 文档措辞已改；改后重跑 `vtimer`、变异与 `make test`。

## 不做

- HW 链接的 LR（直通 SPI）不撤回：物理 INTID 已处于 active，撤回要连带处理物理侧；等直通 guest 需要掩掉已到达的线时再做（代码中 `shortcut:`）。
- 其他 pCPU 上的目标 vCPU：kick 之后才撤回，`RWP` 立即读 0，窗口内仍可能取到一次。KVM 对远端目标也不更强：关闭时不 kick，在目标下一次退出时才剪掉。Linux 的 oneshot 掩码与 lazy disable 都在中断路由到的那个 CPU 上执行，走同步撤回。
- 路由改变前列在旧 vCPU 上的 SPI 被关掉：只 flush 当前路由目标，旧 vCPU 上的副本照旧完成（与 reroute 的现有处理一致）。
- vtimer（LR0）与 LPI：前者由 `vgic_vtimer_mask` 物理屏蔽；后者不受 `ICENABLER`/`IGROUPR` 控制，分发器使能不约束 LPI 是本片之前就有的行为（KVM 会约束；Linux 在 ITS 启用后不再关分发器）。
- RK3588 未跑。

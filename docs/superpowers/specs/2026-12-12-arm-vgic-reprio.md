# ARM vGIC：已列入 LR 的中断跟随 guest 改写的优先级

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`

## 背景与决定

LR 里的优先级是放进去那一刻 `vgic_prio` 的值。guest 之后改写 `IPRIORITYR`，已列入、还没取走的那份仍用旧优先级：

- 调高时，若旧优先级被 PMR 屏蔽，它要等到屏蔽打开才进来；
- 与 [LR 挤出](2026-12-12-arm-vgic-lr-evict.md) 一起，旧的低优先级还可能让它被优先级介于新旧之间的中断挤出（该 spec 的「不做」记下了这一点）。

GIC 架构上，改写 pending 中断的优先级会立即生效。KVM 每次进入 guest 都重建 LR，所以天然满足；本实现的 LR 跨进入保留，要显式刷新。

决定（2026-12-12）：作为 vGIC 系列下一片补上，时间盒 0.5 天。

## 设计

- `vgic_flush` 在放置前，把每个**只 pending** 的槽（LR1–LR3）的优先级换成 `vgic_prio` 的当前值。active（含 active + pending）的槽不改：它的运行优先级已在 guest 的 APR 里，GIC 对改写 active 中断的优先级不保证效果。
- `IPRIORITYR` 写之后（锁外 `vgic_post_run`），对相关 vCPU 做一次 flush：GICD 的写对全部非 OFF 的 vCPU（SPI 可能列在任何一个上），GICR 的写只对该重分发器的 vCPU。当前 vCPU 直接 flush，其他 pCPU 上的发 kick，同 pCPU 非当前的在下次恢复时 flush（`vgic_post_flush` 现有规则）。
- LR0 只放 vtimer PPI 27，不刷新（代码里有 `shortcut:` 注释）。

设计模式：沿用 `vgic_post` 的锁外动作和 flush 的现有入口，不新增结构。

## 验证

- QEMU `vtimer` 用例：PMR 0x90 下，自发 SGI 9（0xA0）列入 LR 并被屏蔽；guest 按字节把它的优先级改成 0x80，它必须在屏蔽打开前到达，且只到一次。
- 变异：只换回 `hypervisor/`，SGI 9 等到屏蔽打开才到，该行 FAIL。更窄的两个变异也各自 FAIL：只去掉 `vgic_post_run` 里写后的 flush；只去掉 `vgic_flush` 里的刷新。说明两半都是必需的。

## 不做

- 只覆盖了 GICR（SGI）的路径；GICD（SPI）走同一个 flush，没有单独的 QEMU 用例。已由 [补用例一片](2026-12-12-arm-vgic-reprio-tests.md) 补上。
- 降低优先级同样生效（被 PMR 重新屏蔽），没有单独测。已由 [补用例一片](2026-12-12-arm-vgic-reprio-tests.md) 补上。
- vtimer 所在的 LR0 不刷新。已由 [LR0 刷新一片](2026-12-13-arm-vgic-lr0-reprio.md) 补上。
- LPI 的优先级经 ITS `INV`/`INVALL` 重新载入后，只有 pending 集合里有东西的 vCPU 会 flush（`vgic_vm_refill`）；只把这个 LPI 列在 LR 里的 vCPU 要等下一次 flush 才换成新优先级。Linux 运行时不改 LPI 优先级。需要时让 `INV`/`INVALL` 对所有非 OFF 的 vCPU flush。已由 [INV 刷新一片](2026-12-12-arm-vits-inv-reprio.md) 补上。
- 已知缺口（原有，评审记下）：`gic_kick_pcpu` 写 `ICC_SGI1R_EL1` 前没有 `dsb ishst`，被 kick 的 pCPU 在架构上不保证看到之前的存储；所有 kick 路径都是如此，单独修。已由 [kick dsb 一片](2026-12-12-arm-gic-kick-dsb.md) 补上。

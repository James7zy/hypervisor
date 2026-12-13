# ARM vGIC：LR0 里的 vtimer 也跟随 guest 改写的优先级

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic.c`

- 来源：[已列入 LR 的中断跟随改写的优先级](2026-12-12-arm-vgic-reprio.md)「不做」里的一条，代码里对应一处 `shortcut:` 注释
- 风险：R2（vGIC 的优先级与 list register 状态）。只改 `vgic_flush` 对 LR0 的一次读、改、写；LR0 的放置与注入路径都不变
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

vtimer PPI 27 由 EL2 直接写进 LR0（HW=1）。写入时用的是那一刻的 `vgic_prio(v, 27)`。LR1–LR3 每次 flush 都会把只 pending 的槽刷新为当前优先级，LR0 不会：

- guest 在 timer 已触发、还被 PMR 屏蔽时调高它的优先级，它仍要等到屏蔽打开才进来；
- 调低时同理，它可能在新优先级本该被屏蔽时进来。

GIC 架构要求改写 pending 中断的优先级立即生效。

决定（2026-12-13）：补上，作为 vGIC 优先级系列的收尾。

## 设计

- 把 LR1–LR3 的刷新抽成 `lr_reprio(v, lr)`：只有只 pending 的 LR 才换成 `vgic_prio` 的当前值；active（含 active + pending）的保持不变。
- `vgic_flush` 也对 LR0 调用一次。值有变化才写回 `ICH_LR0_EL2` 和影子 `ich_lr[0]`。
- 写回是安全的：flush 只在该 vCPU 所在的 pCPU 上、EL2 里运行，guest 此时不在跑，LR 的状态不会变。HW=1 的 LR 在物理侧也不会改变状态，物理 INTID 一直 active，直到 guest 去激活。
- `IPRIORITYR` 写之后的 flush 沿用 reprio 一片的 `vgic_post` 路径，不用改。

设计模式：沿用现有的 flush 入口，只把重复的逻辑提成一个函数，不新增结构。

## 验证

- QEMU `vtimer` 用例新增一步：
  1. PMR 设为 0x90，vtimer 的优先级为 0xA0；
  2. 打开 timer，等 `CNTV_CTL_EL0.ISTATUS` 置位，再等 `GICR_ISPENDR0` 读到它 pending（EL2 已把它放进 LR0），此时它应被屏蔽；
  3. guest 用 GICR 字节写把优先级改成 0x80，timer 中断必须在屏蔽打开之前到达，且只到一次。
- 变异：LR0 不刷新（`lr0n = lr0`），新增那一行 FAIL，其余各行都 PASS。

## 不做

- 只测了调高。调低走的是同一个 `lr_reprio`，SGI 的降低用例已经覆盖了这个函数。
- 手工 pend 的 vtimer（`GICR_ISPENDR0` 第 27 位）仍然丢弃（`vgic_v3_mmio.c` 的 `shortcut:`）。补上它要处理 LR0 里 HW=1 的 active + pending，与本片无关。已由 [vtimer ISPENDR 一片](2026-12-13-arm-vgic-vtimer-ispendr.md) 补上。

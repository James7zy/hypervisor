# ARM vGIC：vgic_flush 按优先级取中断

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`

## 背景与决定

`vgic_flush` 每轮最多取 8 个可投递的中断（`VGIC_FLUSH_WANT`），再交给 `vgic_lr_place` 按优先级放进 LR1–LR3。原来是按 SGI → SPI → LPI、编号从小到大的顺序取满 8 个为止（`shortcut:`），所以排在第 8 个之后的高优先级中断这一轮取不到。[LR 挤出一片](2026-12-12-arm-vgic-lr-evict.md) 让高优先级能挤出低优先级的槽，但前提是它先被取到。PMR 屏蔽了队列里的低优先级中断时，guest 不会 deactivate 任何东西，下一轮 flush 可能一直不来，高优先级中断就一直等到屏蔽打开。

决定（2026-12-12）：作为 vGIC 系列下一片补上，时间盒 0.5 天。

## 设计

- 纯函数 `vgic_want_keep(want, prio, n, cap, w, p)`：维护一个最多 `cap` 项、按优先级排好的列表，同优先级保持提交顺序；满了时更好的把最后一项挤出去，相同或更差的被拒。返回掉出列表的那一项（或 `VGIC_WANT_NONE`）。
- `vgic_flush`：
  - SGI/PPI 仍先从 `sgi_pending` 整体取出（`vgic_sgi_take`），逐个提交；掉出的回 `sgi_keep`。
  - `spi_lock` 下扫描 SPI 和 LPI 集合里可投递的位，逐个提交，但**先不清位**；掉出的 SGI 回 `sgi_keep`，掉出的 SPI/LPI 本来就还在集合里，只记 `more`。扫完后把最终选中的 SPI/LPI 从集合里清掉。
  - 优先级在取的时候就算好（`vgic_prio`），放置时直接用。
  - 放回逻辑不再假定 SGI 排在 want 的最前面，按 vINTID 区分 SGI 和 SPI/LPI。
- 代价：每轮扫描全部 pending 位并为每一位查一次优先级，原来取满 8 个就停。pending 位通常很少。

设计模式：没有新增结构，选择逻辑是纯函数，放在 `vgic_lr_place.c` 旁边，由 host 测试覆盖。

## 验证

- host：`vgic_want_keep` 的排序、同优先级保序、满时挤出最后一项、拒绝同优先级。
- QEMU `vtimer` 用例：PMR 设为 0x90，发 11 个 0xA0 的 SGI（3 个进 LR，8 个排队，正好是一轮能取的数量），再用 `ISPENDR1` 让 0x80 的 SPI 40 pending。SPI 40 必须在屏蔽打开前到达，打开后 11 个 SGI 各到一次。
- 变异：只换回 `hypervisor/`，SPI 40 这一轮取不到，该行 FAIL。

## 不做

- 每轮上限仍是 8 个。超过 8 个更高优先级同时 pending 时，第 9 个等下一轮；有 `more` 时 EOI 保持置位，下一轮由 deactivate 触发。
- 大量 pending 时的扫描开销没有优化（例如按优先级分桶）。

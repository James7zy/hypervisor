# ARM vGIC：高优先级中断挤出低优先级的 pending LR

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`

## 背景与决定

[优先级一片](2026-12-12-arm-vgic-priority.md) 让 LR 按 guest 设置的优先级排序，但留了一个 `shortcut:`：LR1–LR3 都被占用时，新到的高优先级中断只能等空槽。三个低优先级中断被 PMR 屏蔽、guest 不会去取时，槽永远腾不出来，高优先级中断也就一直等到屏蔽解除。这正是 Linux pseudo-NMI 的场景：关中断时 PMR 屏蔽普通中断，NMI 优先级的中断必须照样进来。[DS 一片](2026-12-12-arm-vgic-ds.md) 修好了 guest 的优先级编码，剩下的就是这个缺口。

决定（2026-12-12）：作为 vGIC 系列下一片补上，时间盒 0.5 天。

## 设计

- 纯函数 `vgic_lr_place` 多了第四条规则：已在槽里的同号先合并，其次用空槽，再其次挑一个**只 pending**、优先级严格低于新中断的槽，取其中优先级最低的，把它的 vINTID 交给调用方（`ev[]`），新中断占这个槽。
  - active（含 active + pending）的槽属于 guest 正在处理的中断，不挤。
  - 优先级相同不挤，保持到达顺序。
  - wants 按优先级从高到低处理，占了被挤槽的中断不会再被同一轮更低的中断挤走，所以一轮最多挤 `nlr` 个。
  - guest 在中断列在 LR 里时改了它的优先级、它又再次到达：同一轮里它可能先被更高的中断挤出，再凭新优先级占进另一个槽。这时把它从 `ev[]` 里去掉，否则它会既在 LR 里又回到 pending 集合，被投递两次（评审发现）。
  - 有被挤出的，就和“放不下”一样保持 EOI 置位：guest deactivate 时维护中断触发 flush，把它放回来。
- `vgic_flush` 把被挤出的放回原来的集合：SGI 和手动 pend 的 PPI 回 `sgi_pending`，SPI 和 LPI 在 `spi_lock` 下回 `spi_pend` / `lpi_pend`。直通 SPI 的 HW 槽也可以被挤出：放回集合时只记 vINTID，下次取出时 `take` 重新查 pINTID，和 `vgic_lr_cpu_off` 的做法一样。
  2026-12-26 补：挤出的副本若记着另一个 pCPU 请求的清除，现在带着清除离开，不再放回（F3a）；PMU 的 PPI 23 不进 `sgi_pending`，它一直在 `spi_pend[0]` 里（F2，原来按整个 want 字移位，是未定义行为）。见 [vGIC 随机测试](2026-12-26-vgic-fuzz.md)。
- 有挤出且表里有 HW 槽时同样请求 UIE（HW 槽不能带 EOI），被挤出的由 EOI 或下溢维护中断触发的 flush 放回来。
- 被挤出的直通 SPI 在 pending 集合里会跟随 guest 改写的 `IROUTER`，guest 可能在另一个 PE 上 deactivate 它；`irq_handler.c` 里已有的 `ponytail:` 说明覆盖这种情况，本片只是让它更常见。

设计模式：沿用纯函数加调用方放回的现有结构，没有新增结构。

## 验证

- host：`tests/host/vgic_lr_place_test.c` 新增用例。
  - 0xA0 / 0xC0 / 0xB0 三个 pending 槽：0x80 的新中断挤出 0xC0 那个，并保持 EOI；0xC0 的新中断不挤（同优先级）。
  - 两个高优先级新中断面对一个 active 槽：先挤 0xB0、再挤 0xA0，active 槽不动。
  - HW 槽和带重采样 EOI 的电平线槽也能被挤出：`ev[]` 只给 vINTID，新槽重新编码。
  - guest 改了优先级的中断被挤出后又占进槽：`ev[]` 里不再有它（去掉这个处理时该断言 FAIL）。
- QEMU `vtimer` 用例：PMR 设为 0x90，自发 SGI 4、5、6（0xA0）占满三个 LR 并被屏蔽；再发 SGI 7（0x80），它必须在屏蔽打开**之前**到达，打开后 4、5、6 各到一次。
- 变异：只换回 `hypervisor/` 的改动，SGI 7 等不到，该行 FAIL。

## 不做

- `vgic_flush` 一次最多取 8 个、按 SGI→SPI→LPI 的顺序取（`VGIC_FLUSH_WANT` 的 `shortcut:` 不变）：第 9 个以后的高优先级中断要等下一轮。已由 [按优先级取一片](2026-12-12-arm-vgic-take-by-prio.md) 补上。
- LR0 固定给 vtimer PPI 27，不参与挤出。
- guest 改了已在 LR 里的中断的优先级，LR 里那份仍是旧优先级（原有限制）；同一轮里优先级介于新旧之间的中断可能把它挤出，它被放回 pending 集合一次（不丢不重），但要等下一轮 flush 才回来，PMR 屏蔽时可能要等到屏蔽打开。需要时可在合并时刷新只 pending 槽的优先级。已由 [优先级刷新一片](2026-12-12-arm-vgic-reprio.md) 补上。
- Linux pseudo-NMI 端到端没有验证：门禁内核没开 `CONFIG_ARM64_PSEUDO_NMI`。已由 [pseudo-NMI 端到端报告](../../reports/2026-12-12-arm-pseudo-nmi.md) 补上（一次性证据，不进门禁）。
- 已知缺口（原有，本片让它更容易出现）：软件电平线在 pending 集合里时被 `GICD_ICPENDR` 清掉，不会报告重采样，virq 核心里这条线一直是 asserted，设备不先拉低再拉高就不会再来。LR 里的同样情况会报告（`vgic_lr_clear` → completed）。被挤出的电平线也会落到 pending 集合里。修法是 ICPENDR 清 `spi_pend` 里的电平线时也走 `virq_eoi`。已由 [ICPENDR 电平线一片](2026-12-12-arm-vgic-icpendr-level.md) 补上。

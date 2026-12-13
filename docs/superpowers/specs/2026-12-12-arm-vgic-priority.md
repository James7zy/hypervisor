# ARM vGIC：按 guest 设置的优先级投递

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`irq/irq_handler.c`

## 背景与决定

所有虚拟中断原来都以固定优先级 0xA0 放进 LR：guest 写的 `GICD_IPRIORITYR`、`GICR_IPRIORITYR` 只被存下，LPI 配置字节里的优先级也不读。后果是：

- guest 用 PMR 屏蔽低优先级中断时，高优先级中断同样被屏蔽；
- 多个中断同时等待时，投递顺序与优先级无关；
- `IPRIORITYR` 只能按字写，按字节写会覆盖同一个字里另外三个 INTID 的优先级，而 Linux 设置单个中断优先级用的就是字节写（`writeb_relaxed`）。

决定（2026-12-12）：vGIC 系列的小缺口做完后，这是 QEMU 上还能验证的最有用的一项（用户在选择时选了推荐的这一项，之后又说明选择点一律默认取推荐项），作为第十一片补上。用户已授权在选择点直接取推荐项。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

- `vgic_prio(v, intid)`：
  - SGI/PPI 取 v 的重分发器的 `IPRIORITYR`；
  - SPI 取分发器的 `IPRIORITYR`；
  - LPI 取缓存的配置字节的 [7:2]（新增 `vits_lpi_prio`）；
  - 结果截到 `ICH_VTR_EL2.PRIbits` 给出的实现位数（`vgic_probe` 算一次掩码）。
- 纯函数 `vgic_lr_place` 增加 `prio[]`，与 `want[]` 一一对应；传 NULL 时全部是 0xA0。它按优先级从高到低处理，优先级相同的保持原来的顺序，新槽带各自的优先级。`vgic_lr_activate` 同样增加 `prio[]`。
- `vgic_flush` 为取到的每一项算优先级；`vgic_activate` 为 32 个位各算一个。vtimer 的两条 LR0 注入路径改用 `vgic_prio(v, 27)`。
- `IPRIORITYR` 支持按字节访问：字节读返回自己那一道，字节写只替换那一道。两个区间的末端改到最后一个字节。
- 复位值 0xA0（GIC 架构上是 UNKNOWN）：分发器（第 8 个字起；第 0..7 个字在 ARE 下 RAZ/WI，读 0、写忽略）和每个重分发器都在 `vgic_vm_init` 里置成 0xA0。从不设优先级的 guest（如 SVM 用例）行为不变。
- 门禁用的 Linux 6.12 看到 `GICD_CTLR.DS` 为 0，按非安全的移位编码设优先级：普通中断写 0x80，所以合入后 Linux 的中断都以 0x80 进 LR。PMR 平时是 0xF0，不影响投递（test-linux 通过）。

设计模式：沿用 `vgic_lr_*` 纯函数，只多一个并行数组，不新增结构。

## 验证

- host-test：
  - 4 个 want 抢 3 个槽时，优先级最低的留下；
  - 优先级相同时保持原顺序；
  - 槽里的优先级字段正确，有剩余时置 EOI；
  - `vgic_lr_activate` 新槽带上传入的优先级。
- QEMU `vtimer` 用例新增一步：

  | 步骤 | 期望 |
  |------|------|
  | 按字节把 SPI 40 设为 0x80、SGI 3 设为 0xC0 | 字节和字都读回对应的值，同一个字里的 SGI 2 仍是 0xA0 |
  | PMR 设 0xA0，然后置 pending 两者 | 只有 SPI 40 送达，handler 里 RPR 是 0x80；SGI 3 不送达 |
  | PMR 放开到 0xFF | SGI 3 送达 |

  修复后 ALL PASS。原有的“RPR: 0xA0 in the handler”仍然通过，说明复位值生效。
- 变异：只换回 `hypervisor/` 的改动，新增的一行 FAIL。
- gates.sh @03618253 全部 rc=0（含 test-linux）。评审修正之后再跑一次。

## 不做

- LR 都被占用时，新到的高优先级中断要等空槽，不会把已在槽里的低优先级 pending 中断挤回队列（`shortcut:`）。PMR 屏蔽住三个低优先级槽时，高优先级中断会一直等到屏蔽解除。需要真 NMI 语义时再做驱逐。已由 [挤出一片](2026-12-12-arm-vgic-lr-evict.md) 补上。
- `vgic_flush` 一次最多取 8 个，按 SGI、SPI、LPI 的顺序取，排在第 8 个之后的高优先级中断这一轮取不到（`shortcut:`）。已由 [按优先级取一片](2026-12-12-arm-vgic-take-by-prio.md) 补上。
- guest 改了一个已在 LR 里的中断的优先级，那份副本仍用旧的优先级，直到它离开 LR。已由 [LR 优先级刷新一片](2026-12-12-arm-vgic-reprio.md) 补上（LR0 的 vtimer 由 [LR0 刷新一片](2026-12-13-arm-vgic-lr0-reprio.md) 补上）。
- 优先级分组（BPR）和抢占嵌套没有单独的用例；虚拟接口自己按 LR 里的优先级处理。
- Linux 的 pseudo-NMI（`irqchip.gicv3_pseudo_nmi=1`）仍然不能用：虚拟 `GICD_CTLR.DS` 读 0，Linux 按移位编码设优先级和 PMR，而虚拟 CPU 接口不移位，关中断用的 PMR 屏蔽不住 0x80 的普通中断。固定 0xA0 时同样不行，不是回归。修法是像 KVM 一样让 DS 读 1、写忽略，作为下一片。已由 [DS 一片](2026-12-12-arm-vgic-ds.md) 补上。
- VM 复位（`vm_reset`）不走 `vgic_vm_init`，重启后的 guest 在自己写之前沿用上一个 guest 的优先级，与使能、分组等其它分发器状态一样。Linux 启动时会重写全部优先级，门禁内核不受影响。已由 [复位一片](2026-12-12-arm-vgic-reset.md) 补上。
- `tests/svm/cases/release.c` 原来用不对齐的 32 位写设 SPI 33 的优先级，会改到相邻三个 INTID，现在改成字节写。

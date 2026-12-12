# ARM vGIC：GICD_ICPENDR 清掉排队中的电平线时报告重采样

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic_v3_mmio.c`

## 背景与决定

[LR 挤出一片](2026-12-12-arm-vgic-lr-evict.md) 的评审记下一个原有缺口：软件电平线（DM 经 `HC_VM_IRQLINE` 驱动的线）还在 vCPU 的 pending 集合里、没进 LR 时，guest 写 `GICD_ICPENDR` 清掉它，`vgic_spi_clear` 只清 pending 位，不报告重采样。virq 核心里这条线仍是 asserted，`virq_set_level` 只在上升沿投递，所以设备不先拉低再拉高，这条线再也不会来。同样的情况发生在 LR 里时会报告（`vgic_lr_clear` → completed → `virq_eoi`）。挤出让排队中的电平线更常见，这个缺口也就更容易碰到。

决定（2026-12-12）：作为 vGIC 系列下一片补上，时间盒 0.5 天。

## 设计

- `ICPENDR` 的循环里，对非直通的 SPI：若确实从某个 vCPU 的集合里清掉了（`was`），再原子地取下它的 `resample` 位；取下的记进 `vgic_post`（`lvl_base` + `lvl` 位图，一次写最多 32 条）。
- 锁外 `vgic_post_run` 对每一条调 `virq_eoi`：线已拉低就结束；仍拉高就以 `VIRQ_RAISE_RESAMPLE` 再投递一次，重新 pending。这和 GIC 对电平中断的语义一致：线仍有效时，清 pending 不会让它消失。
- 取 `resample` 位用 `__atomic_fetch_and`，与 `vgic_lr_completed` 一样：同一条线在集合和 LR 里各有一份时，只报告一次。
- 边沿线（没有 `resample` 位）和直通 SPI 的行为不变。

设计模式：沿用 `vgic_post` 把锁内发现、锁外执行的做法，不新增结构。

## 验证

- QEMU `throttle` 用例（Service VM 驱动 VM1 的线）新增一步：VM0 把 VM1 的电平线 42 拉高；VM1 保持它未使能，读 `ISPENDR1` 确认它在排队，写 `ICPENDR1` 清掉再写 `ISENABLER1` 使能，200 ms 内必须收到一次（handler 里随即关掉它，免得电平一直触发）。
- 变异：只换回 `hypervisor/`，VM1 收不到，该行 FAIL。

## 不做

- `GICR_ICPENDR0` 的 SGI/PPI 不是 virq 线，不涉及重采样。
- 直通 SPI 的电平语义由物理 GIC 保持，本片不动。

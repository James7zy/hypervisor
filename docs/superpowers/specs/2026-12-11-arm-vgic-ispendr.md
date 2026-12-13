# ARM vGIC：GICD_ISPENDR 让 SPI 真的 pending

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic_v3_mmio.c`、`irq/gic_v3.c/.h`

## 背景与决定

guest 写 `GICD_ISPENDR` 时，原来只把这个值记进分发器影子，SPI 没有进任何 vCPU 的 pending 集合，所以永远不会送达。

Linux 会用这个寄存器：`gic_retrigger` → `gic_irq_set_irqchip_state(PENDING)`，用来补发一个在线路关闭期间到达的边沿中断（`check_irq_resend`）。在本项目里这种补发会静默丢失，驱动只能靠超时恢复。

决定（2026-12-11）：和同日的 [ICC_DIR_EL1](2026-12-11-arm-vgic-dir.md)、[RPR/CTLR](2026-12-11-arm-vgic-rpr-ctlr.md) 两片同一个系列，都是“架构上定义了、但 vGIC 没做对”的寄存器，接着把它补上。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

- 写 `ISPENDR` 时仍然更新影子，另外把这个字对应的 SPI 记到 `vgic_post`（`pend_base` 加 32 位掩码）。
- 放锁后，`vgic_post_run` 处理每个置位的 SPI：
  - 普通（软件）SPI：调 `vgic_inject_spi(路由目标, intid)`，路由目标由 `vgicd_spi_target` 算出。外设经 virq 来的 SPI 也是这条路，所以未使能的 SPI 留在集合里，使能时由已有的 `ISENABLER` → refill 送达。
  - 直通 SPI（`pt_phys != 0`）：用新增的 `gic_spi_set_pending(phys)` 在物理分发器上把它置为 pending，就像设备自己触发了一样。EL2 照常 ack，它就保持 Active，再以 HW=1 链接注入。
  - 直通 SPI 不能走 `vgic_inject_spi`：那样会出现一个链接到“EL2 从未 ack、物理上并不 Active 的 pINTID”的 HW LR。guest deactivate 时会去 deactivate 一个不 Active 的物理中断；若该 LR 正 Active，还会被 OR 成 Active+Pending 的 HW LR，违反 `vgic_lr_place` 的不变式。KVM 对 HW 映射的中断同样保证物理侧 Active。
- 锁外注入有一个已接受的竞争：另一个 vCPU 在锁内紧接着写的 `ICPENDR` 可能先执行，于是多出一次边沿。`IROUTER` 改路由时也有同样的情况。
- 只处理 INTID 32..1019：
  - 第 0 字是 SGI/PPI，在 ARE 下属于 RES0，它们的 pending 在 redistributor 上；
  - 1020..1023 是特殊 INTID，也超出了 `irouter`/`pt_phys` 的下标范围。
- 设计模式：沿用分发器写的“锁内记录、锁外执行”（`vgic_post`），与 `IROUTER`、`ISENABLER` 一致，不新增结构。

## 验证

- QEMU：`vtimer` 用例的最后一个阶段，SPI 40 路由到本 vCPU：
  1. 未使能时写 `ISPENDR`，再写 `ICPENDR` 取消，然后使能：不应送达；
  2. 再写 `ISPENDR`：应送达，且只送达一次。
- QEMU：`irqinj` 用例（直通物理 SPI 100 ↔ VM1 的线 45）。VM1 在第 3 次投递的 handler 里写自己的 `GICD_ISPENDR` 补发，要求出现第 4 次投递（vCPU0）；release 之后不应再有第 5 次。
- 变异：
  - 换回原来的 `vgic_v3_mmio.c`：vtimer 卡在等待 SPI，FAIL；irqinj 缺 `pt cpu0 n=4`，FAIL。
  - 去掉 `ICPENDR` 的清除：vtimer 的“取消后不送达”一项 FAIL。
- QEMU 无法区分“物理置 pending”和“直接注入 HW LR”两种做法：QEMU 对 deactivate 一个不 Active 的物理中断不报错。选择前者依据的是架构和不变式，不是测试。

## 不做

- `ISPENDR`/`ICPENDR` 的读仍然返回 guest 写过的影子值，不是实时的 pending 状态（ADR-0033 已记录 pending 只有一份，即 vCPU 集合加 LR）。要读到实时状态，需要扫各 vCPU 的集合和 LR，等有 guest 依赖读回时再做。已由 [GICD 读回一片](2026-12-11-arm-vgic-live-state.md) 补上。
- `GICR_ISPENDR0`（SGI/PPI 的软件 pending）不在本片范围。已由 [GICR 读回一片](2026-12-11-arm-vgic-live-ppi.md)（SGI）和 [置位写一片](2026-12-11-arm-vgic-set-writes.md)（PPI）补上。
- 直通 SPI 的物理 pending 在 GIC-600（RK3588）上没有验证，要等板子。边沿配置的直通 SPI 也没有用例覆盖（irqinj 的线是电平）。（边沿一项已由 [绑定时清残留 pending](2026-12-12-arm-gic-bind-stale-pending.md) 的补充补上。）
- 直通 SPI 的 `ICPENDR` 只清 vCPU 集合，不清物理 pending：先 `ISPENDR` 再 `ICPENDR`，这次投递仍会到达。（已由 [ICPENDR 一片](2026-12-11-arm-vgic-icpendr.md) 补上。）
- `pt_phys` 在锁外读取：如果 VM 恰好在读和置 pending 之间 release 这条线，pending 会留在已关闭的物理 SPI 上，下一个绑定者会多收一次中断。设备在 unbind 前刚好触发一次边沿，也会造成同样的结果。如需消除，在 `gic_spi_config` 里 disable 之后补一次 `GICD_ICPENDR`。已由 [绑定时清残留 pending](2026-12-12-arm-gic-bind-stale-pending.md) 大部分补上（残留窗口见该 spec「不做」）。
- CPU_OFF 时留在 LR 里的 SPI 会丢失（见 `vgic_post_run` 里的 ponytail 注释），这是下一项候选。已由 [CPU_OFF 转交](2026-12-11-arm-vgic-cpu-off.md) 补上。

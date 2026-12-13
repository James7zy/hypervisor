# ARM vGIC：直通 SPI 上的 GICD_ICPENDR 释放物理中断

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic_v3_mmio.c`、`irq/gic_v3.c/.h`

## 背景与决定

直通 SPI 到达时，EL2 ack 物理中断并只做 priority drop，让它保持 Active，然后把虚拟副本放进目标 vCPU 的 pending 集合。等 guest 通过 HW 链接的 LR 去 deactivate 它。

如果副本还在集合里（例如线路被关闭），guest 却写 `GICD_ICPENDR` 把它丢掉，就再也没有 LR 会去释放这个物理中断。它会一直 Active 到 unbind，设备中断从此送不进来。`vgic_v3_mmio.c` 原来有一条 ponytail 注释记着这个问题，触发条件是“看到 guest 驱动在直通线上用 ICPENDR”。另外，[ISPENDR 一片](2026-12-11-arm-vgic-ispendr.md) 让直通 SPI 的 `ISPENDR` 在物理侧置 pending 之后，`ICPENDR` 也应该在物理侧清掉，两边才对称。

决定（2026-12-11）：作为同日 vGIC 系列的第五片补上，与 ISPENDR 配对。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

`ICPENDR` 写入时，对每个置位的 INTID：

1. 和原来一样，从每个 vCPU 的集合里清除，并记下是否确实清掉了一份副本（`vgic_spi_clear` 的返回值）。
2. 若它是直通 SPI（`pt_phys != 0`，只看 32..1019）：
   - 调新增的 `gic_spi_clear_pending(phys)`，清掉物理侧还没被 ack 的 pending，与 `ISPENDR` 对称；
   - 如果确实丢掉了一份副本，说明 EL2 已经 ack 过、物理侧是 Active，于是调 `gic_spi_clear_active(phys)` 在分发器上 deactivate。
3. 已经在 LR 里的副本不处理，由 guest 的 deactivate 经 HW 链接释放。

在 `vgic_lock` 内对物理分发器做两次写，这两次写本身不取锁。`vgic_spi_clear` 在 `vgic_lock` 里取各 vCPU 的 `spi_lock`，这个嵌套顺序 develop 上的 ICPENDR 早已在用。设计模式：沿用已有的 `gic_spi_*` 辅助函数，不新增结构。

## 验证

- QEMU：`irqinj` 用例。VM1 在第 4 次直通投递的 handler 里、EOIR 之后：
  1. 关闭线 45，写 `ISPENDR`：物理 SPI 100 被置 pending，EL2 ack，副本留在集合里；
  2. 写 `ICPENDR` 丢掉副本；
  3. 重新使能，再写 `ISPENDR`。
  要求出现第 5 次投递；release 之后不应再有第 6 次。
- 变异：
  - 换回原来的 `vgic_v3_mmio.c`：物理 SPI 卡在 Active，VM0 的 `pt physical reroute` 检查 FAIL（它期待物理侧不 Active）；
  - 只去掉 `gic_spi_clear_active`、保留清物理 pending：同样 FAIL。这说明 EL2 在 ICPENDR 之前就 ack 了，用例走的确实是“丢掉副本 → deactivate”这条路径。

## 不做

- `ICPENDR` 清不掉已在 LR 里的 pending（与原来一样）。已由 [ICPENDR/ICACTIVER 作用于 LR 一片](2026-12-11-arm-vgic-lr-clear.md) 补上。
- 物理侧 deactivate 走 `GICD_ICACTIVER`，GIC-600（RK3588）上没有验证。

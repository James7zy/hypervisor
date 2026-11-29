# HSM-005a：虚拟中断注入

> 2026-11-29。设计 [spec](../superpowers/specs/2026-11-29-hsm005-irq-inject-design.md)，
> 结果 [报告](../reports/2026-11-29-hsm005-irq-inject.md)。

## 做了什么

- `HC_VM_INJECT_IRQ`（module IRQ=4，Service-only）+ HSM ioctl；arch hook
  `vm_arch_inject_irq` 复用 `vgic_inject_spi`（投递到目标 vCPU0）。
- 新 SVM 场景 `test-qemu-irqinj`：VM0 注入 SPI 40、VM1 计数；SGI 15 被拒。

## 为什么

- 复用既有 vGIC SPI 路径（影子发布 + 远程 kick），不新增中断状态。
- 裸金属 SVM 场景能精确观测 INTID 与计数；Linux guest 没有该 INTID 的 handler。
- 共享串口导致两 VM 输出交错：VM0 等 UART 字节后才注入，并在自己打印前延迟，
  让 VM1 的计数行单独成行。

## 结果

host 112 断言；`make test` 含 IRQINJ ALL PASS；Linux gate 回归通过。

## 已知限制

仅 SPI、仅 vCPU0、固定优先级 0xA0，无 MSI/ITS；目标 off 不排队。

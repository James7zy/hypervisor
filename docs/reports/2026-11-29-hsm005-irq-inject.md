# HSM-005a：虚拟中断注入 —— 切片报告

> 日期：2026-11-29。Linear [H-141](https://linear.app/jamestam/issue/H-141/hsm-005-中断注入接口)。
> 设计见 [spec](../superpowers/specs/2026-11-29-hsm005-irq-inject-design.md)。

## 交付

- hypercall `HC_VM_INJECT_IRQ`（module IRQ=4，Service-only）：a1=vmid、a2=SPI
  INTID；目标需有在线 vCPU；投递到目标 vCPU0，走既有 `vgic_inject_spi`
  （影子发布、远程 kick/reload）。
- HSM `HV_HSM_IOCTL_INJECT_IRQ`。
- 新增 SVM 场景 `test-qemu-irqinj`（双 VM 裸金属 fixture，从 vspi 骨架派生）：
  VM1 使能 SPI 40 并装 IRQ handler；VM0 注入 40，VM1 计数；负例注入 15（SGI）
  被 `HC_EINVAL` 拒绝。两个 VM 共享串口，用 UART 握手 + 延迟把输出窗口分开。

## 验证

- `make host-test`：hypercall 112 断言（role、INTID 边界 15/40/1020、目标 off）。
- `make test`：26 ALL PASS + 1 VSPI + 1 IRQINJ ALL PASS（受控红 pause_fault 除外）。
- Linux gate：回归 **3/3 PASS**（新注入路径不在 Linux gate 覆盖范围）。
- 本片行为场景 `test-qemu-irqinj` 连续 **10/10 PASS**。

## 已知限制

- 只投递到 vCPU0（静态绑核下控制面中断的既有约定），无按 vCPU 路由。
- 仅 SPI（32..1019），无 MSI/ITS；固定 Group-1、软件注入、优先级 0xA0
  （与 vuart SPI 一致）；guest 未 enable/unmask 时停在 LR pending，不丢失。
- 目标 off 时返回 `HC_ENODEV`，不排队。

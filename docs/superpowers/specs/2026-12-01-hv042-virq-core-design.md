# HV-042/通用：virq 核心实现

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-218](https://linear.app/jamestam/issue/H-218)（父票 HV-042 / H-203）。模型与钩子契约见
> [ADR-0033](../../adr/0033-generic-virq-core.md)。批次 HV-Interrupt-IO（时间盒至 2026-12-21）。

## 目标

按 ADR-0033 在通用层实现“线”：所有权、电平/边沿线状态、路由、电平重采样；合并两个重复的
注入钩子。行为对现有 guest 不变（console 与 `HC_VM_INJECT_IRQ` 仍投到 vCPU0）。

## 设计

- `include/virq.h` + `common/irq/virq.c`。每个 VM 一张线表 `struct virq_line line[VIRQ_MAX]`
  （`VIRQ_MAX = 1024`：覆盖 GIC SPI 号段与 x86 GSI），放在 `struct vm`，由每 VM 的 `virq_lock` 保护。
- 线状态：`owner`（`VIRQ_SRC_NONE / VUART / DM / PTDEV`）、`level`（是否电平线）、`asserted`。
- 通用 API：
  - `virq_claim(m, virq, src, level)`：认领一条线；已被别的来源认领则失败。
  - `virq_set_level(m, virq, src, high)`：电平线；低→高时投递一次，已高时再置高不重复投递。
  - `virq_pulse(m, virq, src)`：边沿投递一次。
  - `virq_eoi(m, virq)`：arch 报告电平线被 EOI；线仍高则再投（重采样）。
  - 来源检查：线未被认领（`NONE`）或由同一来源认领才可投；否则 `-1`。
  - 只能认领 arch 能路由的线（关卡②评审）：否则电平线会停在“已拉高”而从未投递，之后的上升沿都被吞掉。
- arch 钩子（取代 `vcpu_arch_inject_irq`、`vm_arch_inject_irq`）：
  - `vm_arch_virq_route(m, virq)` → 目标 vCPU；号不在本架构的共享线范围内返回 `NULL`。
    ARM：32..1019 → vCPU0（按 IROUTER 路由归 HV-042/ARM）。
  - `vcpu_arch_virq_raise(v, virq, flags)`：ARM 即现有 `vgic_inject_spi`。
- **锁序**：在 `virq_lock` 内决定是否投递，**释放后**再调 `vcpu_arch_virq_raise`（它会取
  vCPU 的 `spi_lock` 并 kick）。这样 arch 将来在持 `spi_lock` 的路径之外回调 `virq_eoi` 不会反向嵌套。
- 调用方：`dm/vuart.c` 启动时 `virq_claim(VUART, 边沿)`，收字符时 `virq_pulse`；
  `HC_VM_INJECT_IRQ` 用 `virq_pulse(..., DM)`。所以 Service VM 不能再往 console 的线注入。
- 选用模式：Bridge（编译期钩子）+ 最小 Observer（`virq_eoi` 单一回调），同 ADR-0033。

```mermaid
sequenceDiagram
    participant S as vuart / HC_VM_INJECT_IRQ
    participant C as virq.c（virq_lock）
    participant A as arm64（vgic）
    S->>C: virq_pulse(m, virq, src)
    C->>C: 校验来源与线状态
    C->>A: vm_arch_virq_route → vCPU0
    C-->>C: 释放 virq_lock
    C->>A: vcpu_arch_virq_raise（vgic_inject_spi）
```

## 不做

- **未认领的线接受任意来源**（关卡②评审，已知缺口）：与本片之前的行为一致，但比 ADR-0033 决策 1
  的“单一注入者”宽。PTDEV 出现后，Service VM 可在认领前向该线注入，且 `virq_pulse` 在锁外读线
  状态，DM 的脉冲可能紧跟在 PTDEV 认领之后落地。HV-019/通用接入时收紧：直通线在 assign 时认领，
  DM 只能投它自己认领的线。
- **并发下电平线的多余投递**（关卡②评审，已知缺口）：投递在释放 `virq_lock` 之后进行，两颗 pCPU
  交错的“拉低再拉高”或 EOI 与拉低交错，可能多投一次或在线已低时投一次。不会丢投递；guest 能容忍
  伪中断，但重复项会占用深度为 2 的 `spi_q`。归 HV-042/ARM：LR 分配器按 virq 去重。
- ARM 侧在 EOI 时回调 `virq_eoi`（属于 sync，归 HV-042/ARM）。本片没有电平线的使用者：
  console 按边沿投递（与现状一致），电平线的第一个使用者是 PTDEV（HV-019/通用）。
- 按 IROUTER 路由、LR 动态分配、`spi_q` 退役（HV-042/ARM）。
- `HC_VM_INJECT_IRQ` 的 ABI 改名（XL-010）。

## 验收

- host-test `tests/host/virq_test.c`：认领冲突、来源拒绝、未认领线可投、电平线不重复投递、
  EOI 重采样（仍高则再投、已低则不投）、路由失败（越界号）、边沿每次都投。
- QEMU：`irqinj` 新增负例——Service VM 往 VM1 的 console 线（33）注入被拒（`HC_EINVAL`）；
  原有 40/41 投递不变。
- `make test`（含 `test-x86-stub`）、`make test-linux` 全绿。
- **可能的假阳性**：只测返回码会漏掉“投递到了错误的 vCPU”或“重复投递”。host 测试的 arch 桩
  记录每次 raise 的目标与次数。

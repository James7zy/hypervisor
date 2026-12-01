# HV-044：钩子契约表补全，去掉 x86 stub 的 Intel 偏置 —— 切片报告

> 日期：2026-12-01。Linear [H-205](https://linear.app/jamestam/issue/H-205)。批次
> HV-Isolation-MultiArch（时间盒至 2026-12-21）。依据 [ADR-0032](../adr/0032-multi-arch-targets-and-selection.md)。
> 产物本身就是参考文档 [arch 钩子契约表](../reference/arch-hook-contract.md)，不另写 devlog。

## 交付

| commit | 内容 |
|---|---|
| `e47841b` | x86 stub 的 `vmcs_pa` → `vmcb_pa`，注释改为 AMD 优先；`cpu.h` 删掉 “VMX preemption timer” 与 RISC-V 说法；stub 注入钩子参数改中性名 |
| docs 提交 | `docs/reference/arch-hook-contract.md`（21 个钩子）；旧 M11 spec 的 5 行表标注“已取代”；ADR-0015 指针更新 |

票面逐项：

- 可移植性表补齐全部 21 个钩子（以 `arch/x86/stub/hooks.c` 为全集），每行有语义、调用上下文、
  锁与前置、ARM 实现、AMD SVM 草案、Intel VMX 是否阻断。表格无空格。RISC-V 列删除（ADR-0032）。
- `arch/x86/include/arch/vm.h`：`vmcs_pa` → `vmcb_pa`，注释“AMD 优先”。
- `include/cpu.h`：删掉 “VMX preemption timer”，timer 与 kick 写成两家共用的 LAPIC 机制。
- `include/vm.h` 的钩子注释：ARM 寄存器名已在 HV-043（`17aac67`）改为中性描述，本片核对无残留。
- `make test-x86-stub` 缺交叉工具链时：**核实已显式失败**，无需改动——
  `make test-x86-stub X86_CROSS_COMPILE=nonexistent-` 输出 `'nonexistent-gcc' not found in PATH`，rc=2。

## 契约表里值得注意的发现

- **`cpu_arch_idle` 的契约在 x86 上不同**：ARM 在中断屏蔽下 `wfi` 仍可被唤醒；x86 的 `hlt` 在 `cli`
  下不会被唤醒，必须 `sti; hlt`，中断会在钩子内被接收。不阻断，但 AMD-Core 实现时调度循环的
  “idle 后 enable/disable 同步”在 x86 上是空操作。
- **`cpu_arch_kick`**：x2APIC 的 ICR 写不是序列化指令，x86 需在发 IPI 前 `mfence`，对应 ARM 的
  `dsb ish`。
- **`cpu_arch_timer_tick_arm`**：AMD 没有 VMX preemption timer，用 host LAPIC TSC-deadline +
  `INTR` 拦截；这与 HV-047（通用 hv_timer）衔接。
- Intel 一列全部“不阻断”，各行注明了对应的 ACRN 机制。

## 验证

- `make test-x86-stub`：通过（`e47841b`）。
- `make check-arch-boundary`：`PASS: arch boundary holds`。
- 完整 gate（`e47841b`）：`make host-test` 全过；`make test` rc=0、30 组 `ALL PASS`（`pause_fault`
  受控红照旧）；`make test-linux`：`Linux XVM PASS`。

## 已知缺口

- 契约表是纸面设计：AMD 列要到 AMD-Core 才被代码验证；`vcpu_arch_inject_irq` /
  `vm_arch_inject_irq` 两行会随 HV-042 合并（ADR-0033）。

## 度量

派发 subagent 0 次：改动为注释、占位字段改名与参考文档，无新逻辑；由 x86 stub 链接与完整 gate 把关。

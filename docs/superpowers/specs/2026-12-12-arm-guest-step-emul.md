# ARM：单步越过 EL2 模拟的指令

> 2026-12-12。**来源**：[guest 自托管调试](2026-12-12-arm-guest-debug.md) 的"不做"第一条，进度记在 epic HV-3。
> **风险**：R2（EL2 返回路径上的一个 SPSR 位；只影响正在单步的 guest）。
> **时间盒**：半天。**状态**：已实现；关卡② PASS with nits。

## 背景与决定

guest 单步一条会陷入 EL2 的指令时（ID 寄存器读、调试寄存器访问、MMIO、WFI/WFE、SMC、set/way……），
这条指令并没有完成，所以硬件存进 SPSR_EL2 的 SS 是 1。hypervisor 模拟完把 ELR 加 4 返回，SS 仍是 1，
单步状态机还处在 active-not-pending，于是 guest 又多执行了下一条指令，单步异常晚了一条。
KVM 在 `kvm_incr_pc` 里跳过指令时清 SS，正是为此。

决定（2026-12-12）：所有"前进 ELR"的地方都改用一个 helper，在前进 ELR 的同时清 SPSR_EL2.SS。
清了之后状态机是 active-pending，返回 guest 时立刻报单步异常，ELR 正好指向被模拟的那条指令之后。

## 设计

设计模式：把 12 处重复的 `elr_el2 += 4` 收拢成一个 inline helper `guest_skip_insn()`（`arch/vm.h`，紧挨
`struct arch_regs`）。没有新结构。调用点：`vmexit.c` 9 处（WFI/WFE、SMC、set/way、TVM、ID 组、调试寄存器、
SGI、GIC 系统寄存器、默认分支），`data_abort_mmio.c` 2 处（MMIO 读写、ISV=0 解码），`vm.c` 的
`vcpu_arch_io_complete` 1 处（交给 DM 的 MMIO 完成时）。HVC 不在其中：它的返回地址由硬件前进，SS 也由硬件处理。

## 验证

- host `data_abort_test`：SPSR 带 SS 进去，MMIO 模拟后 SS 被清、其余位不变（ISV=1 与 ISV=0 两条路径）。
  变异"不清 SS"：23 处断言失败。
- QEMU `test-qemu-debug` 新增一项：单步一条 `mrs x10, id_aa64pfr0_el1`（TID3 陷入、EL2 模拟），单步异常的 ELR
  必须正好是它之后。变异"不清 SS"：这一项失败（单步异常晚了一条）。
  - 第一版用了 `mrs midr_el1`，变异没被抓到：MIDR_EL1 不陷入，EL1 读它时硬件直接返回 VPIDR_EL2。
    改成确定会陷入的 ID_AA64PFR0_EL1 之后变异被抓到。

## 不做

- arm64 目前没有向 EL1 注入异常的路径（abort/undef 注入）；以后加的话，同样要清 SPSR_EL2.SS（照 KVM `enter_exception64`）。已由 [UNDEF 注入一片](2026-12-13-arm-sysreg-undef.md) 补上：新 PSTATE 不带 SS。
  > 已由 [UNDEF 注入](2026-12-13-arm-sysreg-undef.md) 补上：`guest_exc_pstate` 的新 PSTATE 不带 SS。
- x86 后端的同类缺口（[hv053a](2026-12-02-hv053a-x86-pio-vuart-design.md) 里 RFLAGS.TF 的单步 #DB）不在本片。

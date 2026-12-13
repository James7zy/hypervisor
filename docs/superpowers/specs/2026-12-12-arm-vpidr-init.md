# ARM：每个 pCPU 设置 VPIDR_EL2，更正"TID3 陷入 MIDR"的说法

> 2026-12-12。**来源**：[单步越过 EL2 模拟的指令](2026-12-12-arm-guest-step-emul.md) 的关卡② 审查，进度记在 epic HV-3。
> **风险**：R2（每个 pCPU 的 EL2 初始化；guest 看到的 CPU 型号）。
> **时间盒**：半天。**状态**：已实现；关卡② PASS with nits。

## 背景与决定

审查指出 traps 用例第 1 项和 vm.c、vmexit.c 的注释都说"HCR_EL2.TID3 陷入 MIDR/MPIDR"。这是错的：
EL1 读 MIDR_EL1、MPIDR_EL1 从不陷入，硬件直接返回 VPIDR_EL2、VMPIDR_EL2。REVIDR_EL1 只在 TID1 下陷入，而 TID1 没开。
所以 ID 分支里 CRm=0 的三项（MIDR、MPIDR、REVIDR）永远走不到，traps 用例第 1 项实际测的是 VPIDR_EL2。

往下查又发现一个真缺口：VPIDR_EL2 的复位值按架构是 UNKNOWN，而 hypervisor 从没写过它。
- Linux 自己的 EL2 启动代码（`__init_el2_nvhe_idregs`）会写 `vpidr_el2 = midr_el1`，Xvisor 也写。
- QEMU 复位时把 VPIDR 设成 MIDR，所以 QEMU 上一直正常。
- 真机上 guest 读到的 MIDR 只是固件留下的值；RK3588 上目前读到的 0x412fd050（A55）是对的，但没有保证。
- guest 的 Linux 按 MIDR 决定打哪些 errata 补丁，这个值必须可靠。

决定（2026-12-12）：每个 pCPU 在 EL2 初始化时写 VPIDR_EL2 = MIDR_EL1（`VPIDR_EL2_INIT()`，紧跟 `MDCR_EL2_INIT()`，
cpu.c 与 secondary.c 两处）。big.LITTLE 的 RK3588 上，每个核各写自己的 MIDR，跑在 A76 核上的 vCPU 看到 A76。
VMPIDR_EL2 已经按 vCPU 在 load/resume 时写，不变。同时更正注释，删掉 ID 分支里走不到的三项，traps 用例第 1 项如实改名。
[ADR-0019](../../adr/0019-two-layer-state-division.md) 第 16 行"重编 VMPIDR_EL2（TID3 转发活寄存器…）"的结论（load/resume 重写 VMPIDR）
仍然成立，括号里的理由以本 spec 为准：MPIDR_EL1 读的是 VMPIDR_EL2，不陷入。

## 设计

设计模式：照 `MDCR_EL2_INIT()` / `HCRX_EL2_INIT()` 的写法加一个每 pCPU 初始化宏，不引入新结构。

## 验证

- `test-qemu-traps` 通过，第 1 项改名为 `SVM: MIDR_EL1 from VPIDR_EL2 (impl=0x41)`。
- 6 项门禁在 3051cb6c 上全部通过（host-test、test-linux、x86 svm、make test、vmx、rk3588 build）。
- QEMU 测不出"不写 VPIDR"的变异：QEMU 复位时 VPIDR 已经等于 MIDR。所以这一点的依据是架构规定（复位值 UNKNOWN）和 Linux/Xvisor 的做法；
  真机上读到的值本来就对，上板也只能证明没有回归。

## 不做

- FEAT_FGT 的细粒度陷入寄存器（HFGRTR/HFGWTR/HFGITR/HDFGRTR/HDFGWTR/HAFGRTR_EL2）复位值同样 UNKNOWN，hypervisor 没有初始化
  （Linux 的 `__init_el2_fgt` 会写）。HFGRTR_EL2 有 MIDR/MPIDR/REVIDR 的陷入位，脏位会让这些读走 TID3 分支、读回 0。
  RK3588 的 A55/A76 没有 FGT，QEMU 复位为 0，所以目前不会触发；留作下一片。
  > 已由 [FEAT_FGT 陷入寄存器清零](2026-12-12-arm-fgt-init.md) 补上。

- 不虚拟化 MIDR（例如给所有 vCPU 报同一个型号）：guest 应该看到它实际所在核的型号，errata 才对得上。
- 迁移 vCPU 到另一种核（A55↔A76）时 MIDR 会变；vCPU 目前固定在 pCPU 上，不存在这种情况。

# ARM：每个 pCPU 清零 FEAT_FGT 细粒度陷入寄存器

> 2026-12-12。**来源**：[VPIDR_EL2 初始化](2026-12-12-arm-vpidr-init.md) 关卡② 审查指出的缺口，进度记在 epic HV-3。
> **风险**：R2（每个 pCPU 的 EL2 初始化；决定 guest 的哪些访问陷入 EL2）。
> **时间盒**：半天。**状态**：已实现。

## 背景与决定

FEAT_FGT（v8.6）加了一组细粒度陷入寄存器：HFGRTR/HFGWTR/HFGITR/HDFGRTR/HDFGWTR_EL2，有 AMU 时还有 HAFGRTR_EL2；
FEAT_FGT2 再加 HFGRTR2/HFGWTR2/HFGITR2/HDFGRTR2/HDFGWTR2_EL2。它们的复位值都是 UNKNOWN。hypervisor 从没写过它们。
任何一位是 1，guest 的对应访问（MIDR/MPIDR 读、VBAR/SCTLR 写、TLBI、ERET……）就会陷入 EL2，落进默认分支读回 0、写被丢掉，guest 跑不下去。
Linux 的 `__init_el2_fgt` / `__init_el2_fgt2` 在 FEAT_FGT 存在时把它们全部写好，KVM 再按 vCPU 设置。

目前 RK3588 的 A55/A76 没有 FGT，QEMU 又把它们复位为 0，所以一直没暴露；换到 v8.6 以后的核、固件留下脏值时就会出问题。

决定（2026-12-12）：每个 pCPU 在 EL2 初始化时，按 ID_AA64MMFR0_EL1.FGT 写 0：
- FGT≥1 时写 5 个 FGT 寄存器；有 AMU（ID_AA64PFR0_EL1.AMU≠0）时再写 HAFGRTR_EL2。
- FGT≥2 时再写 5 个 FGT2 寄存器。

写 0 就是"不做任何细粒度陷入"。这些寄存器里的 nXXX 位语义相反，写 0 反而会陷入它们的寄存器。
这些位对应的特性 EL2 都不切换状态，多数（SME、S1PIE、S1POE、BRBE、SPE、PMUv3p9）已被 ID filter 隐藏，
所以陷入正合适，不像 Linux 那样按特性置 1。例外见"不做"。

## 设计

设计模式：照 `HCRX_EL2_INIT()` 加一个按特性判断的每 pCPU 初始化宏 `FGT_EL2_INIT()`（`arch/sysreg.h`），
cpu.c 与 secondary.c 各调用一次，紧跟 `HCRX_EL2_INIT()`。寄存器用 S 编码写，和该文件里其他新寄存器一致（老汇编器不认识名字）。

## 验证

- 新 QEMU 场景 `test-qemu-fgt`，加入 `make test`。
  - 运行方式：`-cpu max`（带 FEAT_FGT），pCPU0 先进 `tests/svm/fgt_dirty.S`。这个 stub 把 5 个 FGT 寄存器写成全 1，在 PL011 上打印一行，再跳到 hypervisor 入口。
  - 通过条件：traps 用例的全部输出照常出现（只去掉 MIDR 那一项：`-cpu max` 的 MIDR 厂商号是 0，与 FGT 无关；
    "timer woke" 证明 guest 写 VBAR 和 ICC 寄存器都没被陷入），并且禁止出现 `unhandled sysreg` 和 `TID3: unknown ID reg`。
- 变异"pCPU0 不调用 `FGT_EL2_INIT`"：6 项失败。guest 写 VBAR_EL1、ICC 寄存器都被陷入，MIDR/MPIDR 读回 0，guest 没跑完。
- 只有 pCPU0 被写脏：QEMU 在 PSCI CPU_ON 时复位从核，从核的寄存器又回到 0。secondary.c 这一处的依据是代码审查加构建，
  RK3588 上不会触发（没有 FGT）。
- 6 项门禁在 3a55b353 上全部通过，`make test` 里 `test-qemu-fgt` 通过。
- 关卡② 审查：PASS with nits（nXXX 位的说法、期望文件过窄，已改）。

## 不做

- GCS、THE、LS64_ACCDATA、S2POE 以及几项 FGT2 特性（RASv2 的 ERXGSR、PFAR、Debugv8p9、STEP2、SPMU、PoPS）没被 ID filter 隐藏，
  但写 0 后它们的寄存器会陷入默认分支（读 0、写丢弃）。QEMU 9.2.4 和 RK3588 都没有这些特性，Linux 6.12 guest 也不用。
  换到有它们的核之前，在 ID filter 里隐藏对应字段（代码里有 `shortcut:` 注释）。
  > GCS、THE、PFAR、LS64、S2POE 已由 [ID filter 隐藏](2026-12-12-arm-id-hide-fgt-traps.md) 补上；FGT2 那几项由 [ID 白名单](2026-12-28-id-hidden-features.md)补上（2026-12-28），`shortcut:` 注释已去掉。

- 不按 vCPU 设置细粒度陷入（KVM 用它来隐藏特性、做 NV）：目前没有需要细粒度陷入的特性。
- FGT2 和 HAFGRTR 的写入在 QEMU 9.2.4 上不会执行（`-cpu max` 没有 FGT2 和 AMU），只有构建和代码审查。

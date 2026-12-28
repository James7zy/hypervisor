# ARM：ID filter 隐藏寄存器被 FGT 陷入的特性

> 2026-12-12。**来源**：[FEAT_FGT 陷入寄存器清零](2026-12-12-arm-fgt-init.md) 的"不做"第一条，进度记在 epic HV-3。
> **风险**：R1（ID 寄存器里多藏几个字段；当前目标上这些字段本来就是 0）。
> **时间盒**：两小时。**状态**：已实现；关卡② PASS with nits（FGT1 的 nXXX 位已全部覆盖）。

## 背景与决定

FGT 寄存器写 0 之后，其中的 nXXX 位会把对应特性的寄存器陷入 EL2，落进默认分支（读 0、写丢弃）。
> 2026-12-13 起默认分支对这些寄存器注入 UNDEF，见 [UNDEF 注入](2026-12-13-arm-sysreg-undef.md)。
上一片列出：GCS、THE、PFAR、LS64_ACCDATA、S2POE 这几项没被 ID filter 隐藏。
guest 看到它们存在就可能去用，而它们的寄存器 EL2 既不保存也不切换，读写还会被默默吞掉。

决定（2026-12-12）：在 ID filter 里把这几个字段报成"未实现"：
- ID_AA64PFR1_EL1 的 GCS[47:44]、THE[51:48]、PFAR[63:60]；
- ID_AA64ISAR1_EL1 的 LS64[63:60]（整个 LS64 家族一起隐藏：EL2 也不支持 64 字节设备访问）；
- ID_AA64MMFR3_EL1 的 S2POE[23:20]（guest 用不到 stage-2 权限覆盖）。

只属于 FGT2 的其余几项（RASv2 的 ERXGSR、Debugv8p9 的 MDSELR、STEP2、SPMU、PoPS、SRMASK）不在这一片：
它们要么得把版本号降一级（RAS、DebugVer），要么在 DFR1 等新寄存器里，而当前目标上没有 FGT2。
sysreg.h 的 `shortcut:` 注释只留下这几项。

## 设计

设计模式：沿用 `id_hide[]` 表，只加字段，不改结构。

## 验证

- host `id_filter_test`：140 个断言通过。删掉 GCS、THE+PFAR、LS64、S2POE 任一字段的 4 个变异全部失败。
- QEMU 9.2.4 `-cpu max` 与 RK3588 上这些字段本来就是 0，QEMU 门禁只能证明没有回归。
- 6 项门禁（见 Jira 评论）。

## 不做

- FGT2 那几项（见上）。
  > 2026-12-28 补：已由 [ID 白名单](2026-12-28-id-hidden-features.md)隐藏或封顶；只有 ERXGSR 仍陷入，读 0 就是“没有错误记录”，正确。

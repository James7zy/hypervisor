# ARM：隐藏 LORegions，陷入它的寄存器

日期：2026-12-13 · 架构：ARM64 · 范围：`id_filter.c`、`guest/vm.c`、`arch/sysreg.h`

- 来源：自查 ID filter 时发现（`HCR_EL2` 与 ID 寄存器对照 KVM）
- 风险：R2（vCPU 隔离：一项 EL1 状态在 VM 之间泄漏）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

FEAT_LOR（LORegions）从 Armv8.1 起是必选特性，RK3588 的 Cortex-A76/A55 和 QEMU 的 `cortex-a76`、`max` 模型都实现了。它的 `LORSA_EL1`、`LOREA_EL1`、`LORN_EL1`、`LORC_EL1` 是 EL1 可读写的寄存器，而本项目的 EL2 既不保存也不切换它们，`ID_AA64MMFR1_EL1.LO` 也没有隐藏。结果是一个 VM 写进去的值，同一个 pCPU 上的下一个 VM 能读到，`LORC_EL1.EN` 还会改变后者 LDLAR/STLLR 的排序范围。KVM 的做法是隐藏 `LO`，并置 `HCR_EL2.TLOR` 让这些访问陷入、注入 UNDEF。

决定（2026-12-13）：照 KVM 的做法处理。Linux 不使用 LORegions，所以不需要为它模拟。

## 设计

- `id_hide[]` 加一行：`ID_AA64MMFR1_EL1` 的 `LO[19:16]`；
- 新增 `HCR_EL2_TLOR`（bit 35）。`vcpu_arch_reset` 在 CPU 有 FEAT_LOR 时置位（CPU_ON 的 vCPU 照抄 vCPU0 的 HCR，`vpsci.c`）（没有这一特性时 TLOR 是 RES0），写法与 `TERR` 相同；
- 陷入的 LOR 寄存器访问走 `handle_sysreg_trap` 的默认分支。它们不在「读 0、写丢弃」的范围（调试、RAS、GIC）内，所以打印日志并注入 UNDEF（[UNDEF 一片](2026-12-13-arm-sysreg-undef.md)）。`LORID_EL1` 也一样。

设计模式：沿用 ID filter 的表和「按特性置陷入位」的现有写法，不新增结构。

## 验证

- `regtrap` 用例（`-cpu cortex-a76`，QEMU 的 a76 模型 `ID_AA64MMFR1_EL1` = 0x10212122，LO=1）新增：`LO` 读 0；读 `LORC_EL1`、写 `LORSA_EL1` 各在 EL1 产生一次 UNDEF，并各有一行 `[hv] ... -> UNDEF` 日志。
- develop 上这几行都 FAIL（TDD 的红）。
- 变异 (a)：不置 TLOR，四行 FAIL（访问直接成功）。变异 (b)：不隐藏 LO，`LO reads 0` 那一行 FAIL。
- host：`id_filter_test` 断言 MMFR1 的 LO 被清、其余字段不变，并把 MMFR1 从「不在表里」的遍历中去掉。
- `test-qemu-undef`、`test-qemu-mops`（`-cpu max`）照常通过；六项门禁在 38d24699 全部 rc=0；之后只在用例里加了「目标寄存器未被改写」的检查，`test-qemu-regtrap` 重跑通过。

## 不做

- 不模拟 LORegions（KVM 也不模拟）。
- 再自查其它 v8.x 的 EL1 状态：这一片只处理 LOR。
- RK3588 未跑。A76 有 FEAT_LOR，上板时 TLOR 会生效。

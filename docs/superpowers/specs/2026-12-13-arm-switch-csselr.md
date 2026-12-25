# ARM：vCPU 切换时保存 CSSELR_EL1

日期：2026-12-13 · 架构：ARM64 · 范围：`guest/vm.c`、`arch/vm.h`

- 来源：[LORegions 那一片](2026-12-13-arm-hide-lor.md)的 gate-② 审查顺带列出的候选
- 风险：R2（vCPU 隔离：一项 EL1 状态在共享 pCPU 的 vCPU 之间串）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

`HCR_EL2.TID2` 没有置位，guest 直接读写 `CSSELR_EL1`，不经过 EL2。这个寄存器选择 `CCSIDR_EL1` 报告哪一级缓存。Linux 枚举缓存几何信息时，先写 `CSSELR` 再读 `CCSIDR`。EL2 的 EL1 切换集（`el1_save`/`el1_restore`）里没有它：同一个 pCPU 上的另一个 vCPU（同 VM 或别的 VM）在这两步之间写了 `CSSELR`，前一个 vCPU 读到的就是另一级缓存的几何信息。这一缺口早已记在 [ADR-0019](../../adr/0019-two-layer-state-division.md) 的已知缺口里（触发条件「首个消费者」），[EL1 寄存器对照表](../../debug/m11-b2-el1-halflist.md)没有列它。参考实现：KVM 也按 vCPU 保存它，但做法是置 TID2（有 FEAT_EVT 时置 TID4）陷入、在内存里存选择值并自己构造 `CCSIDR`；Xvisor 不切换；bao 一个 pCPU 一个 vCPU，不切换 EL1 状态。

决定（2026-12-13）：本仓的 vCPU 共享 pCPU，把 `CSSELR_EL1` 加进 EL1 切换集。不照 KVM 置 TID2：TID2 同时陷入 `CTR_EL0`，Linux 每次按地址范围做缓存维护都读它（`read_ctr`）；A76/A55 没有 FEAT_EVT，用不了只陷入 CCSIDR/CSSELR 的 TID4。vCPU 固定在 pCPU 上时，各 vCPU 看到自己所在核的原生 CCSIDR，与裸机一致。

## 设计

- `struct el1_state` 末尾加 `csselr_el1`；`el1_save` 读、`el1_restore` 在 `SCTLR_EL1` 之前写回；
- fresh load 时整块清零后走 `el1_restore`，所以新 vCPU 的 `CSSELR` 是 0（架构上的复位值是 UNKNOWN，0 合法）；
- `el1` 块从 0x90 变成 0x98，结束在 0x208，16 字节对齐的 `fp` 块仍在 0x210，`state`/`launched` 的偏移不变；`check_offsets_target.c` 只改块大小。

设计模式：沿用 EL1 批量保存集（备忘录式的整块快照），不新增结构。

## 验证

- `ctxsw` 用例（两个 vCPU 共享 pCPU0）：vCPU0 写 `CSSELR`=1（L1 指令缓存），vCPU1 写 2（L2），多次切换后各自读回自己的值。
- develop 上 `v0 csselr stamp intact` FAIL（读到 vCPU1 写的 2），即 TDD 的红。
- 变异：只保存不恢复，同一行 FAIL。
- `check-offsets-target` 通过；六项门禁的结果见 Jira 评论。

## 不做

- `AFSR0/1_EL1`、`AMAIR_EL1`：IMPLEMENTATION DEFINED。A76/A55 上是 RES0，QEMU 里是常量 0，切换它们没有可观察的效果，也没法测试。保持对照表里的已知缺口状态，等出现实现了它们的核再处理。
- `ACTLR_EL1`：KVM 用 `HCR_EL2.TACR` 陷入并返回固定值。A76/A55 的 `ACTLR_EL1` 是 RES0，QEMU 的 a72 是常量 0，这一片不处理。2026-12-25 补：现在置 `HCR_EL2.TACR`，读返回物理值、写忽略，同 KVM；板上 A55 / A76 读到的都是 0（[spec](2026-12-25-arm-impdef-sysregs.md)）。
- 不按 KVM 的方式用 TID2/TID4 模拟 CCSIDR/CLIDR/CTR。触发条件：vCPU 在 A76 与 A55 簇之间迁移，或需要给所有 vCPU 一个统一的虚拟缓存拓扑（与 2026-12-03 DM FDT spec 里异构 `compatible` 的已知缺口同属一类）。
- RK3588 未跑。A55 核各有 L2（数据手册），`CSSELR`=2 在两种核上都合法；上板时用 `/sys/devices/system/cpu/cpu*/cache/index2` 确认。

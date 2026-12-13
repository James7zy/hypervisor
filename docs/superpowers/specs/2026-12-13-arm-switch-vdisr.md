# ARM：vCPU 切换时保存 VDISR_EL2

日期：2026-12-13 · 架构：ARM64 · 范围：`guest/vm.c`、`arch/vm.h`、`ctxsw` 用例

- 来源：[LORegions 那一片](2026-12-13-arm-hide-lor.md)的 gate-② 审查列出的候选
- 风险：R3（上下文切换 / vCPU 隔离）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

有 FEAT_RAS 的 CPU（RK3588 的 A76/A55、QEMU 的 `cortex-a76`）上，guest 的 `DISR_EL1` 记录被 ESB 推迟的 SError。`HCR_EL2.AMO` 置位时（本仓的 host 基线一直置位），EL1 对 `DISR_EL1` 的读写实际落在 `VDISR_EL2`。这是 per-pCPU 寄存器，EL2 原来既不保存也不切换它：一个 vCPU 写进去的值（或推迟的 SError 状态），同一个 pCPU 上的下一个 vCPU 能读到。KVM 在有 RAS 时把 `VDISR_EL2` 存为该 vCPU 的 `DISR_EL1`；Xvisor 不处理；bao 一个 pCPU 一个 vCPU，不切换。

决定（2026-12-13）：照 KVM 的做法，在有 RAS 的 CPU 上随 EL1 集保存和恢复 `VDISR_EL2`。EL2 从不注入虚拟 SError（不用 `HCR_EL2.VSE`），所以 `VSESR_EL2` 不涉及。

## 设计

- `vcpu_arch` 新增 `vdisr_el2`，放在 `cntp_cval` 之后，不放进 `el1` 块：`el1` 再加 8 字节会把 16 字节对齐的 `fp` 块从 0x210 推到 0x220，而 `fp.S` 写死了 0x210。新字段落在已有的对齐填充里，`state`/`launched` 的偏移不变。
- `el1_save`/`el1_restore` 在 `hcr_el2` 含 `TERR` 时读写 `VDISR_EL2`（`S3_4_C12_C1_1`）：`TERR` 只在 CPU 有 FEAT_RAS 时置位，所以不必每次切换都多读一次 ID 寄存器；没有 RAS 时这个寄存器不存在。
- fresh load 与 destroy 把它清零，与 `el1` 块一样。

设计模式：沿用 EL1 批量保存集与「按特性置陷入位」的判据，不新增结构。

## 验证

- `ctxsw` 用例改在 `-cpu cortex-a76` 上跑（a72 没有 RAS）。原有各行在 a76 上照常通过。新增：vCPU0 写 `DISR_EL1`=0x11，vCPU1 写 0x80000011，切换后各读回自己的值。
- develop 上 `v0 disr stamp intact` FAIL（读到 vCPU1 的值），即 TDD 的红。
- 变异：只保存不恢复，同一行 FAIL。
- `check-offsets-target` 不变通过；六项门禁在 e0568e03 全部 rc=0。gate-② 审查 PASS（R3），两条备注已写进「不做」。

## 不做

- `bench_ctxsw` 仍在 a72 上跑，测不到这两条访问的开销。
- 有无 RAS 只在建 VM 的 pCPU 上判一次（`TERR`）。若某块板混用有 RAS 和没有 RAS 的核，没有 RAS 的核上访问 `VDISR_EL2` 会在 EL2 陷入；到那时改成按 pCPU 判断。RK3588 的 A76/A55 都有 RAS，不受影响。
- fresh load 的清零没有专门测试（vCPU 在 CPU_OFF/CPU_ON 后重新加载时才有意义），与 `el1` 块的现状相同。
- RK3588 未跑。A76/A55 都有 RAS，上板时这条路径会生效。

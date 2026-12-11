# ARM vGIC：ICC_RPR_EL1 和 ICC_CTLR_EL1 读回真实值

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`vmexit/vmexit.c`

## 背景与决定

`ICH_HCR_EL2.TC=1` 把 guest 的 `ICC_RPR_EL1`、`ICC_CTLR_EL1` 也 trap 到 EL2，由 `vmexit.c` 模拟。原来两处都是占位值：

- `ICC_RPR_EL1` 读回 0，相当于“最高优先级正在 active”，没有中断时应读 0xFF；
- `ICC_CTLR_EL1` 的只读字段（PRIbits、IDbits、SEIS、A3V）读作 0，guest 会以为只实现了 1 位优先级。

现在的 guest 不受影响：gate 内核没开 pseudo-NMI，不读 RPR；Linux 从 CTLR 读 PRIbits，读到 0 时只是少写几个 AP 寄存器。改完后 Linux 的 `gic_cpu_sys_reg_init` 会看到 5 位优先级：它会清 `ICV_AP1R0`（这些写不 trap），`gic_has_group0` 改用 0x08 探测 PMR（经 VMCR 的 VPMR，第 3 位已实现）。这条路径由 `make test-linux`（双 Linux VM 到 shell）验证，gates.sh @95c6a4e2 rc=0。决定（2026-12-11）：和 [ICC_DIR_EL1 那一片](2026-12-11-arm-vgic-dir.md) 同样的理由，即架构上读到了错误的值、改动小、QEMU 可验，接着把这两个读做对。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

- `ICC_RPR_EL1` 读：`vgic_running_prio()` 读当前 vCPU 的 live `ICH_AP0Rn_EL2 | ICH_AP1Rn_EL2`。纯函数 `vgic_ap_running_prio` 取所有寄存器中最低的置位位 n，返回 `n << (8 - PREbits)`；全为 0 时返回 0xFF。KVM 的 `__vgic_v3_get_highest_active_priority` 也是这样算的。PREbits 在 `vgic_probe` 时记下。
- `ICC_CTLR_EL1` 读：在原有的 EOImode/CBPR 之外，按 `ICV_CTLR_EL1` 的定义从 `ICH_VTR_EL2` 取 PRIbits[10:8]、IDbits[13:11]、SEIS[14]、A3V[15]。写仍然只取 EOImode/CBPR。
- 设计模式：不引入新结构。沿用 sysreg trap 的 switch，纯函数和 `vgic_lr_deactivate` 一起放在 `vgic_lr_place.c`，由 host 测试覆盖。

## 验证

- host：`vgic_lr_place_test` 覆盖：空闲读 0xFF、单个 active、被更高优先级抢占后取更高者、第三个 AP 寄存器的位加 7 位 PREbits。
- QEMU：`vtimer` 用例：
  - 进 handler 前 RPR 应为 0xFF（forbid 行 `RPR not idle`）；
  - timer handler 里 IAR 之后 RPR 应为 0xA0；
  - CTLR.PRIbits 应 ≥ 4，即至少 5 位。
- 变异：换回原来的 `vmexit.c`，三项检查都 FAIL。

## 不做

- `ICC_CTLR_EL1` 的 RSS、ExtRange 仍读 0：本项目的 vGIC 只支持 Aff0 ≤ 15，不支持扩展 INTID 范围，读 0 是如实报告。
- 没有测 Group 0 的 active priority：guest 只用 Group 1，但实现里把两组一起算，与架构一致。

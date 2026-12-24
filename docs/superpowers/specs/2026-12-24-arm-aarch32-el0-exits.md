# ARM：32 位用户程序触发的 VM exit

状态：完成（fix `bb07c103`、test `5131a085`（取代 `763f95ce`，只多 31 行 host 测试；门禁跑在 `763f95ce` 上）；门禁结果见[报告](../../reports/2026-12-24-arm-aarch32-el0-exits.md)）。Jira：HV-1（CPU 虚拟化与 VM 管理）。来源：外部 abort 切片的第 3 轮审查。

## 问题

hypervisor 假定 guest 只跑 AArch64 指令。但 64 位内核（HCR_EL2.RW=1）下的 32 位用户程序，其 exit 也走 AArch64 lower-EL 向量（向量按 EL1 的状态选），不会进 `lower_el_park_entry`。

- `guest_skip_insn` 固定跳 4 字节：T32 的 16 位指令会多跳半条，ITSTATE 也不前进（data_abort_mmio.c、handle_wfx 等~~12~~ 13 处调用；更正：develop `1fdfc329` 上是 13 处）。
- ISV=0 时把 A32/T32 指令按 A64 解码。
- 32 位特有的 EC（0x03–0x06、0x08、0x0C 等协处理器访问，0x11–0x13 的 SVC/HVC/SMC）没有处理，走 `default:`，永久停掉 vCPU。

## 要回答

1. 用我们实际设置的陷入位（HCR_EL2、MDCR_EL2、CPTR_EL2、CNTHCTL_EL2、HSTR_EL2），32 位 EL0 能触发哪些 exit；哪些今天会停掉 vCPU。
2. KVM 怎么做（`kvm_skip_instr32`、`kvm_handle_cp15_*`、条件码不成立时的跳过）。
3. 门禁内核没有 CONFIG_COMPAT：裸机 guest 用例能否在 EL0 跑 A32 / T32（cortex-a72 支持）。

## 不做

32 位内核（EL1 为 AArch32）。x86。

## 验证

QEMU 门禁加 RK3588（最多上电 2 次）。时间盒 1 天。

## 决定（2026-12-24，RED 268e6b65 之后）

D 上复现：16 位 T32 的 MMIO 读跳过下一条指令；IT 块状态不前进；A32 LDM 被当成 A64 `ldrsw` 执行，静默改坏 r1/r2；被陷入的 CP14 读（EC 0x05）永久停掉 vCPU。门禁和板上的 Linux 都没开 CONFIG_COMPAT，触发载体是裸机 guest。

- **D1**：跳过指令只有一个入口 `guest_skip_insn(regs, esr)`，按 IL 前进 2 或 4 字节，来自 ~~AArch32~~ T32 时推进 ITSTATE，清 SS。（更正：只有 T32 看 IL 和 ITSTATE；A32 一律 4 字节，PSTATE 不动。）所有调用点同改。
- **D2**：来自 AArch32 且 ISV=0 的访问不解码，走已有的外部 abort 注入。
- **D3**：EC 0x03/0x04/0x05/0x06/0x08/0x0C：条件成立则注入 UNDEF，不成立则跳过。不写 CP14/CP15 模拟。不打日志（EL0 能无限触发）。
- **D4**：每个 pCPU 启动时写 `HSTR_EL2 = 0`，不依赖固件留下的值。
- **D5**：转发给 DM 的访问在完成时才跳过，步长取自当时的 syndrome，不重读 ESR_EL2。
- **不做**：AArch32 EL1；EC 0x07；有符号 MMIO 读没有符号扩展（ISV=1 的 SSE/SF）影响 64 位驱动，单独开下一片。
- **模式**：沿用现有 `inject_undef` 与 `inject_sync`，不引入新结构。

RK3588：svm-undef 裸机用例，看 A55 是否陷入条件不成立的 MRC、T32 访问的 IL；再跑 Linux 全流程回归。

## 最终做法（bb07c103）

- `guest_skip_insn(regs, esr)`：A64、A32 前进 4 字节、PSTATE 不动；T32 按 IL 前进 2 或 4 字节，IT 块里按 ITAdvance 推进 ITSTATE；一律清 SS。所有调用点（13 处加新的 CP 分支）传自己那次 exit 的 ESR。
- `guest_cond_pass(esr, spsr)`：KVM 的 `cc_map`；对 EC 0x03–0x08 和 0x0C 判断，CV=0 时用 IT 块的条件。EC 0x07 在判断范围里，但 `handle_exit` 没有它的 case，仍走 `default:`。
- `handle_exit` 新增 EC 0x03/0x04/0x05/0x06/0x08/0x0C：通过则 `inject_undef`，否则跳过；不打印。
- `mmio_handle_data_abort`：ISV=0 且来自 AArch32 时返回 -1，交给外部 abort 注入。
- 转发：`mmio_forward` 发布请求时存 `vcpu_arch.io_esr`，`vcpu_arch_io_complete` 用它跳过。
- `cpu_arch_init`、`secondary_main`：在 `MDCR_EL2` 之后写 `HSTR_EL2 = 0`。
- RK3588：Linux 回归通过；裸机场景因 `.bss` 计数器未清零只能部分使用；A55 对 16 位 T32 报 IL=0，并且（由 exit 计数推断）会陷入条件不成立的 MRC，所以条件检查在真实硬件上是需要的。
- 门禁、已知缺口见[报告](../../reports/2026-12-24-arm-aarch32-el0-exits.md)。

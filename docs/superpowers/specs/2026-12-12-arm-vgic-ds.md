# ARM vGIC：GICD_CTLR.DS 读 1

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`tests/run_linux_xvm_test.py`

## 背景与决定

[优先级一片](2026-12-12-arm-vgic-priority.md) 的评审发现：虚拟 `GICD_CTLR.DS` 读 0，门禁用的 Linux 6.12 因此认为分发器有安全扩展（`gic_prio_init`）。它能访问 Group 0（虚拟接口总能访问），于是按“PMR 不变、分发器非安全”的方式配置：

- 写进分发器的优先级是移位后的值：普通中断 0xC0 写成 0x80，pseudo-NMI 0x80 写成 0x00；
- PMR 用的是不移位的值。

而虚拟 CPU 接口既不移位优先级也不移位 PMR。开启 pseudo-NMI 时，关中断用的 PMR 屏蔽不住 0x80 的普通中断，Linux 的关中断就失效了。

决定（2026-12-12）：照 KVM 的做法（`vgic-mmio-v3.c`），让 DS 读 1、写忽略。虚拟 `GICD_TYPER.SecurityExtn` 本来就是 0，按 GICv3 规范此时 DS 应为 RAO/WI，原来读 0 与之不一致。guest 只看到一个安全状态，优先级和 PMR 用同一套不移位的值。这是优先级一片评审记下的后续项，作为 vGIC 系列第十二片。时间盒 0.5 天。

## 设计

- `GICD_CTLR` 读：`ctlr | ARE | DS`；写：去掉 DS 后保存，ARE 照旧强制为 1。
- DS=1 时，第 0 位是 EnableGrp0，第 1 位是 EnableGrp1。`vgicv3_irq_enabled` 仍然认任一使能位（`shortcut:`）：不模拟 Group 0，LR 都是 Group 1。Linux 两位都写；SVM 测试库原来只写第 0 位，现在改写第 1 位，与 DS=1 的布局一致。
- 合入后 Linux 写进分发器的普通中断优先级从 0x80 变成 0xC0；PMR 平时是 0xF0，投递不受影响。

设计模式：只改一个寄存器的读写值，不涉及结构。

## 验证

- QEMU `vtimer` 用例：读 `GICD_CTLR`，ARE 和 DS 都是 1；写一次 DS=0 后再读，仍是 1。
- `make test-linux`：VM0、VM1 和 DM 启动的 VM2，dmesg 里都有 `GICD_CTRL.DS=1`（Linux 在 `gic_prio_init` 里打印）。
- 变异：只换回 `hypervisor/` 的改动，两项都 FAIL。

## 不做

- 门禁内核没有开 `CONFIG_ARM64_PSEUDO_NMI`，pseudo-NMI 本身没有在 Linux 下验证；验证的是它依赖的前提，即 DS=1 和不移位的优先级。已由 [pseudo-NMI 端到端报告](../../reports/2026-12-12-arm-pseudo-nmi.md) 补上（一次性证据，不进门禁）。
- Group 0 不模拟：`EnableGrp0` 和 `EnableGrp1` 都当作 Group 1 的使能（`shortcut:`）。
- VM 复位后沿用上一个 guest 的优先级（见优先级一片），不在本片范围。已由 [复位一片](2026-12-12-arm-vgic-reset.md) 补上。

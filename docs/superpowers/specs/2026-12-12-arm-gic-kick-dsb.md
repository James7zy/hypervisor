# ARM GIC：kick SGI 之前加 dsb ishst

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/irq/gic_v3.c`

## 背景与决定

[优先级刷新一片](2026-12-12-arm-vgic-reprio.md) 的评审指出一个原有问题：`gic_kick_pcpu` 直接写 `ICC_SGI1R_EL1` 发 kick SGI，前面没有屏障。kick 的意思是“去看我刚写的东西”（pending 位、优先级、vCPU 状态），而 SGI 是系统寄存器写，DMB 和锁释放（store-release）都不能把它排在这些存储之后，只有 DSB 能。被 kick 的 pCPU 在架构上不保证看到这些存储，可能 flush 时什么也没取到，要等下一次事件。Linux 的 `gic_ipi_send_mask` 为此在发 SGI 前做 `dsb(ishst)`。

决定（2026-12-12）：单独作为一片修掉，时间盒 0.5 天（实际很小）。

## 设计

- `gic_kick_pcpu` 改为 `dsb ishst; msr ICC_SGI1R_EL1; isb`。hypervisor 里写 `ICC_SGI1R_EL1` 的只有这一处，所有 kick 路径都经过它。
- 真正缺屏障的是两条路径：SGI 转发（`vgic_sgi_trap`）和 GICD/GICR 写之后的 flush（`vgic_post_flush`）。调度的 `cpu_arch_kick`
  和 SPI 注入的 `vgic_inject_spi` 原本就在 kick 前做 `dsb ish`，现在与 `gic_kick_pcpu` 里的重复；保留不删，改动只限这一处。

## 验证

- QEMU TCG 按程序顺序执行，看不出差别，没有能失败的 QEMU 用例；验证是门禁不回归，加上反汇编确认 `dsb ishst` 紧挨在 `msr icc_sgi1r_el1` 之前。
- 真机（RK3588，多核乱序）上才可能观察到，板子暂停访问中。

## 不做

- 其他系统寄存器形式的跨核通知：没有了，只有这一处。

> 2026-12-28 补：这里只补了发送一侧。接收一侧也缺：`gic_ack_irq` 读 IAR 后现在有 `dsb sy; isb`，否则两个 kick 合并成一次应答时，随后的读可能早于应答。见[唤醒与使能的内存序](2026-12-28-sched-wake-order.md)。

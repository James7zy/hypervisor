# HV-019 前置阶段：SPI 等待集 —— 切片报告

> 日期：2026-11-29。Linear [H-142](https://linear.app/jamestam/issue/H-142/hv-019-物理中断直通框架ptdev)。
> 设计见 [spec](../superpowers/specs/2026-11-29-hv019-ptdev-design.md)。

## 为什么先做这一步

QEMU 只有 4 个 LR，已被 vtimer/console/SGI×2 占满。直通 SPI 与 console 必须共用
LR1，因此 PTDEV 的前置是**单 LR 多路复用**（等待集 + EOI 维护补槽）。本阶段
范围锁定为等待集，不含物理配置/assign。

## 交付

- `spi_q`（arch-neutral，深度 2）：入队去重、FIFO 取出、按 INTID 移除、满丢弃计数。
- `vgic_spi_drain()`：LR1 空闲时放入队首「guest 已使能」的项，**放置一律带 EOI**；
  LR 忙时完全不碰它。
- `ICH_HCR_EL2.EOICount=1`（此前为 0，EOI maintenance 事件根本不会产生）。
- 已 deactivate 但带 EOI 的 LR1 在 drain 时写零（否则 maintenance 电平条件持续）。
- `vgic_save` 一律读活 LR1；`vgic_reload_spi_lr` 只 drain；GICD 使能后补投递；
  ICPENDR 出队；maintenance 补槽。ADR-0019 的 publisher-wins 合并随之作废。
- irqinj 扩为「两个被屏蔽的 SPI（40/41）→ 使能 → 两个都收到」。

## 过程中修掉的真问题

1. **EOICount=0 ⇒ 无 EOI maintenance**：SGI 补槽此前只是靠 resume/kick 顺带发生；
   SPI 队列必须有该事件。
2. **deactivated LR 的残留 EOI + 电平 maintenance ⇒ 风暴**：guest 启动从 ~1 s
   变成 15 s 超时；drain 写零后恢复。
3. **HVC 返回写 x1**：fixture 的 asm 必须把 x1 声明为 in-out，否则 GCC 复用被清零
   的值，第二次注入打到 VM0。

## 验证

- `make host-test`：`spi_q` 19 断言。
- `make test`：26 ALL PASS + VSPI + IRQINJ（受控红 pause_fault 除外）；vspi 连续
  3/3（console 路径在等待集下稳定）；irqinj 断言两个 SPI 均到达。
- Linux gate（console SPI 走新路径）：连续 **10/10 PASS**。

## 剩余（阶段二）

物理 GICD 配置、`HC_PTDEV_ASSIGN`（assign/release，含 `intid_owner` 的 release）、
IROUTER、level-only、`CONFIG_SVM_PTDEV` 测试触发器。H-142 保持 In Progress。

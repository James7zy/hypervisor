# ARM：复位时 vtimer PPI 关闭

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic.c`、SVM 测试库

- 来源：[guest 关掉的 vtimer PPI 不送达](2026-12-13-arm-vtimer-disable.md) 的「不做」：复位时 `GICR_ISENABLER0`
  第 27 位读 0，vtimer 却照样转发；当时记为“影响依赖现状的固件与用例，单独评估”。Jira 无对应 issue（不新建），
  进展记到 HV-3。
- 风险：R2（vtimer 注入；所有 guest 的定时器都经这里）
- 时间盒：0.5 天（2026-12-13）
- 状态：已完成

## 背景与决定

真实 GIC 的 `GICR_ISENABLER0` 复位为 0，PPI 27 关闭，guest 的定时器驱动要先打开它才收得到中断（Linux 的
arch timer 驱动在每个 CPU 上线时 `enable_percpu_irq`）。我们的 vGIC 在 `vgic_init` 里把 `timer_ppi_masked`
置为 false：一个从没打开 PPI 27 的 guest 也会收到定时器，读回 `ISENABLER0` 却是 0，两者不一致。

评估“依赖现状”的一方：Linux（VM0、VM1、DM 启动的 VM2，QEMU 与 RK3588 都一样）总会打开 PPI 27，不受影响；
vspi 测试 guest 自己打开了；只有 SVM 测试用例靠默认送达。

决定：`vgic_init`（vCPU 复位与每次冷启动的加载都经过它）按这个 vCPU 帧的 `ISENABLER0` 第 27 位设屏蔽：
VM 复位后帧为 0，屏蔽；CPU_OFF 再 CPU_ON 时帧保留，guest 打开过就不屏蔽（真实 GIC 上 PE 下电也不清
redistributor 的使能）。之后的打开、关闭沿用上一片的 `vgic_vtimer_mask`。SVM 测试库的 `svm_gic_el1_init`
像 Linux 一样把 PPI 27 和 SGI 一起打开；`vtimer` 用例改用新的 `svm_gic_el1_init_timer_off`，验证复位状态。

设计模式：不引入新结构，复用上一片的屏蔽标志与 `vgic_vtimer_mask`；初值从帧的使能位推出，而不是另存一份。

## 验证

- QEMU `test-qemu-vtimer`：新步骤在 PPI 27 未打开时让定时器触发、空转三个周期，没有中断、`ISENABLER0`
  第 27 位读 0；打开后中断到达。去掉 `vgic.c` 的改动（恢复默认不屏蔽）时该步骤 FAIL。
- 第一次 `make test` 找出靠默认送达的用例：wfi、traps、fgt、psci、ctxsw、preempt、xvm、xvm2，改测试库后全部通过。
- 门禁 `gates.sh` 六项。

## 不做

- x86：没有对应的 PPI。
- RK3588 未跑（Linux guest 总会打开 PPI 27）。

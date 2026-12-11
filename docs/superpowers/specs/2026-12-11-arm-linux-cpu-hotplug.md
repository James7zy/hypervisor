# ARM：真实 Linux 门禁加 CPU 热插拔

日期：2026-12-11 · 架构：ARM64 · 范围：`tests/run_linux_xvm_test.py`

## 背景与决定

[CPU_OFF 一片](2026-12-11-arm-vgic-cpu-off.md) 和之前的 PSCI 工作都只用 SVM 测试 guest 验证。真实 Linux 下线 CPU 的流程是：迁走中断，经 PSCI `CPU_OFF` 下线；上线时经 `CPU_ON`。`make test-linux` 一直没有覆盖这条路径。

决定（2026-12-11）：在 `test-linux` 的 VM2 直通段落里加一步热插拔，作为 vGIC 系列之后的覆盖补充。这是一次范围扩大，记在这里。时间盒 0.5 天；如果这一步暴露出缺陷，修复另开一片。

## 设计

在 edu 的直通 INTx（GIC INTID 37）上，VM2 依次做三个阶段，每个阶段让 edu 触发一次中断（写 0x60），等 1 秒，再读 `/proc/interrupts`：

1. `smp_affinity` 设为 CPU1：中断应落在 CPU1。
2. `cpu1/online` 写 0，触发，再写 1：Linux 把中断迁到 CPU0，中断应落在 CPU0。
3. `smp_affinity` 再设为 CPU1：中断应回到 CPU1。CPU 下线时，Linux 把非 managed 中断的亲和性改成在线 CPU，上线后不会恢复，所以这一步要显式重新绑定。

期望每阶段的增量依次为 `(0,1)`、`(1,0)`、`(0,1)`，并且 hypervisor 日志里要有 VM2 vCPU1 的 `CPU_OFF` 和 `CPU_ON`。两条正则都带 `(pCPU2)`：VM2 的 vCPU1 固定在 pCPU2 上，别的 VM 不用这个 pCPU，所以 `CPU_ON` 那行虽然不写 VM 号，也只能来自 VM2。

`irq_cpus` 现在同时解析 MSI 行和 INTx（GICv3 Level）行，并在 self-test 里补了 INTx 行的样例。

设计模式：沿用门禁已有的 `q.command` + 解析函数写法，不新增结构。

## 验证

`make test-linux`（D 主机）PASS，输出：`VM2 CPU1 offline and online under its passthrough INTx (IRQ 14): CPU1, CPU0, CPU1 per phase [(0, 1), (1, 0), (0, 1)]`。

## 不做

- 这一步不是 CPU_OFF 转交（`vgic_cpu_off`）的回归测试：Linux 下线前先迁走中断，线路在 CPU_OFF 那一刻没有挂起，所以去掉转交它也能通过。转交本身由 SVM 的 psci 用例覆盖。
- VM1（静态 VM）和 Service VM 的热插拔不做。

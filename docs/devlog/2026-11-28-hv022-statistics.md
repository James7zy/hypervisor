# HV-022：per-vCPU vmexit 与注入统计

> 2026-11-28。实现 commit `8739e66`，测试 `01ab3b5`。报告见
> [切片报告](../reports/2026-11-28-hv022-statistics.md)，设计见
> [spec](../superpowers/specs/2026-11-28-hv022-statistics-design.md)。

## 它做什么

给每个 vCPU 一组轻量诊断计数器，并在 EL2 shell 用 `stats` 查看。H-167 要的是
“vCPU 为什么退出”的分布；H-133 的统计审计先交付这个核心。

## 计数

| 字段 | 含义 |
|---|---|
| `exits[WFX]` | WFI/WFE（同一 EC 0x01） |
| `exits[HVC]` | HVC 调用（含 `HC_GUEST_DONE`） |
| `exits[SMC]` | SMC（TSC 路由） |
| `exits[SYS]` | MSR/MRS trap（vGIC sysreg 等） |
| `exits[DABT]` / `exits[IABT]` | Data/Instruction Abort |
| `exits[OTHER]` | 其它/未识别 EC |
| `mmio` | 本地模拟 **或** 转发成功的 MMIO 次数 |
| `virq_hw` / `virq_sw` | 硬件转发 / 软件注入 |
| `spi` | SPI 注入 |
| `maint` | maintenance PPI |
| `kick` | 跨核 kick SGI（接收侧） |

`mmio` 分开计：本地路径在 `vmexit.c` 的成功分支，转发路径在 `mmio_forward()` 内
（转发成功通过 `hv_restore` 离开，不会返回到 caller）。

## 用法

EL2 shell（Ctrl-T 进入）：

```
hv> stats
VM VCPU WFX HVC SMC SYS DABT IABT OTHER MMIO IRQH IRQS SPI MAINT KICK
0 0 ...
```

表头固定；数值随运行变化。计数是**采样**：字段由单一 pCPU 写，shell 从任意 pCPU
用 relaxed load 读，不保证一致快照。不要把计数当同步原语或行为依据。

## 插入点与不变量

- `handle_exit` 顶部计数：所有同步退出在 park/unwind 前经过这里，不漏计。
- DABT 停车计 `dabt` 但不计 `mmio`；本地/转发成功才计 `mmio`。
- kick 计数在 `cv == NULL || VCPU_OFF` 守卫之后；maintenance 在 `cv != NULL` 内。
- `stats` 追加在 `struct vcpu` 的 `io_wait` 之后，asm 偏移与 check_offsets 不变；
  4 字节对齐静态断言支撑 relaxed 采样。

## 验证

- host：`vcpu_stats PASS (22)` 锁定枚举/EC 映射/表头；`data_abort_test` 断言转发后
  `mmio == 1`。
- QEMU shell 场景：`stats` 表头与 `help` 项固定字符串匹配。
- `make test` 27 组 ALL PASS；`make test-linux` `Linux XVM PASS`。

## 已知限制

- 无速率（时间窗）、LR 高水位、注入耗时、阈值告警、`HC_VM_INTR_MONITOR` 同型调用。
- 客户机 SGI 投递未计数；`IRQS` 只表示软件 vIRQ 注入。
- `WFX` 含 WFI 与 WFE；`printk` 多位数时列不对齐。

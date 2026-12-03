# XL-016 性能基线：报告

> 日期：2026-12-03。分支 `feat/perf-baseline`（基于 develop `0ac715f`）。
> Linear H-216。设计：[spec](../superpowers/specs/2026-12-03-xl016-perf-baseline-design.md)。

## 怎么重测

```sh
make bench          # 两次 QEMU 启动，各 10 s；日志在 build/bench/
```

每个批次结束时连跑三次，把三次的数字追加到本报告末尾的“历次结果”，与上一批对比。
只比较同一台主机、同一个 QEMU 版本的数字；TCG 上的数字只用于相对比较，不代表真机。

## 方法

所有指标都在 guest 里测，用 `isb; mrs CNTVCT_EL0` 两次读数之差（tick），按 CNTFRQ 换算成 ns；没有 hypervisor 钩子。
每个指标丢掉 100 个热身样本后取 2000 个，报 min、median、p99（最近秩）。读数本身的开销包含在每个样本里。

| 指标 | 测的是什么 | 场景 |
|---|---|---|
| `hcall` | `hvc` 调 `HC_VERSION`（`HC_ROLE_ANY`）到返回 | svm_dual，VM1 独占 pCPU2 |
| `mmio` | 读 PL011 FR（`0x09000018`），vuart 在 EL2 模拟 | 同上 |
| `virq` | 虚拟定时器：从 CNTV_CVAL（到期时刻，50 µs 后）到 `svm_irq_handler` 入口；物理 PPI 27 到 EL2，HW 关联注入 | 同上，guest 自旋等待（不 WFI） |
| `ioreq` | 读未登记 IPA `0x09010000`：发布到 io_req 页 → upcall SPI 96 → VM0 在 WFI 中醒来，处理函数填值并 `HC_IO_REQ_DONE` → VM1 恢复 | 同上，VM0 是 Service VM（pCPU0） |
| `ctxsw` | 两个 vCPU 共用 pCPU0 乒乓：一方记时间后 WFI（陷入并让出），另一方从自己的 WFI 返回后取差值 = 一次切换 | svm_ctxsw，VM0 的两个 vCPU |

判定（`tests/check_perf_output.sh`）：五个指标都有一行，`n ≥ 1000`，`0 < min ≤ median ≤ p99`，`freq > 0`；没有绝对阈值。

## 环境

- QEMU 9.2.4（`qemu-system-aarch64`），`-machine virt,virtualization=on,gic-version=3 -cpu cortex-a72 -smp 4 -m 4G`，TCG，未用 `-icount`
  （CNTVCT 跟随主机时间）。CNTFRQ = 62 500 000 Hz（1 tick = 16 ns）。
- 主机：13th Gen Intel Core i5-13400（16 线程），Linux 6.8.0。
- 工具链：arm-gnu-toolchain 13.3.rel1（`aarch64-none-linux-gnu-`），guest 用例 `-O2 -mgeneral-regs-only`。
- **噪声说明**：三次运行时主机上还有其他工作区的构建与 QEMU 在跑（运行后 load average 约 12），尾部（p99）受此影响最大。

## 结果（2026-12-03，连续三次 `make bench`）

单位：tick（括号内 ns）。

| 指标 | 运行 | min | median | p99 |
|---|---|---|---|---|
| hcall | 1 | 97 (1552) | 103 (1648) | 148 (2368) |
| | 2 | 93 (1488) | 103 (1648) | 286 (4576) |
| | 3 | 90 (1440) | 98 (1568) | 172 (2752) |
| mmio | 1 | 102 (1632) | 118 (1888) | 144 (2304) |
| | 2 | 95 (1520) | 101 (1616) | 108 (1728) |
| | 3 | 99 (1584) | 102 (1632) | 105 (1680) |
| virq | 1 | 338 (5408) | 625 (10000) | 919 (14704) |
| | 2 | 346 (5536) | 482 (7712) | 771 (12336) |
| | 3 | 339 (5424) | 470 (7520) | 870 (13920) |
| ioreq | 1 | 1061 (16976) | 1095 (17520) | 1307 (20912) |
| | 2 | 1046 (16736) | 1116 (17856) | 1257 (20112) |
| | 3 | 1047 (16752) | 1081 (17296) | 1312 (20992) |
| ctxsw | 1 | 1051 (16816) | 1276 (20416) | 3478 (55648) |
| | 2 | 1050 (16800) | 1127 (18032) | 1560 (24960) |
| | 3 | 1070 (17120) | 1293 (20688) | 1658 (26528) |

**读法**：

- min 在三次之间最稳（每项差异 ≤ 8%），适合作回归对比的主数；但最终提交上又跑的一次（只改了样本数组大小与注释）hcall/mmio 的 min 为 100/111，
  所以负载下 min 也有约 10–15% 的漂移，单项变化小于 15% 不算回归；median 次之；p99 受主机负载影响大（hcall 148–286，ctxsw 1560–3478），只看量级。
- `virq` 的 median 波动最大（470–625）：起点是 QEMU 定时器的到期时刻，包含 QEMU 宿主定时器的唤醒误差，不只是 hypervisor 的注入路径。
- `ioreq` ≈ 11 × `hcall`：两次跨 pCPU 的 kick、Service VM 从 WFI 唤醒、一次 `HC_IO_REQ_DONE`，加上被阻塞 vCPU 的恢复。
- `ctxsw` 与 `ioreq` 同一量级：两者都要经过一次调度器挑选与 vCPU 全量状态的保存/恢复（含 eager FP，ADR-0020）。

## 门禁与变异

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`check_perf_output PASS (8 checks)` |
| `make test`（4 项静态检查 + 38 个 QEMU 目标，目标列表未改） | 退出码 0；唯一的 FAIL 行是 pause-fault 有意的反向判定 |
| `make bench` × 3 | 三次退出码 0，数字见上表 |
| 变异：删掉 `mmio` 的 `svm_perf_report()` | `make bench` 退出码 2，`FAIL: no PERF mmio line`；已恢复 |
| 变异：VM0 填错 io_req 的值 | `make bench` 退出码 2，VM1 打印 `ioreq returned a wrong value`，`FAIL: no PERF ioreq line`；已恢复 |
| `make test-x86` | 未跑：本片没有改通用代码，Makefile 的改动只涉及 arm64 SVM 用例、`host-test` 与新目标 |

## 已知缺口

1. **x86 没有基线**：AMD/Intel 需要用 TSC（`lfence; rdtsc`）在 x86 测试 guest 里测同样五项；AMD 批次需要对照数字时另开票。
2. **只有 QEMU TCG**：RK3588 真机上的数字等板子可用时重测。
3. **跨 VM 的切换与 `HC_VM_IRQLINE` 注入延迟**没有单独测（需要两个 VM 共享时间戳）；路径分别被 `ctxsw` 与 `ioreq` 的 upcall 覆盖。
4. **读数开销**没有扣除（所有指标同样包含）。

## 历次结果

（每个批次结束时在此追加：日期、提交、主机负载说明、三次运行的表。）

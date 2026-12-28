# ARM：guest 能重复触发的 EL2 日志行限流

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化与 VM 管理）。设计与审查后修订见 [spec](../superpowers/specs/2026-12-24-arm-guest-log-throttle.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/glog/red/scope.md`。fix `386cd78f`，test `c5453f7a`，基于 develop `4d70c5df`。

## 问题

guest 能随意重复 7 种访问，EL2 对每一次都同步打印一行，没有上限：

| 行（现在都以 ` vm=N` 结尾） | 位置 | 计数类 |
|---|---|---|
| `[hv] HVC: unknown func_id=…` | `vmexit.c` `handle_hvc` | `VM_LOG_HVC` |
| `[hv] SVM HVC: done (x1=…) wfi exits …`（`HC_GUEST_DONE`） | 同上 | `VM_LOG_DONE` |
| `[hv] SMC func_id=… denied, returning NOT_SUPPORTED` | `vmexit.c` `handle_smc` | `VM_LOG_SMC` |
| `[hv] PSCI: unknown fn=…` | `vpsci.c` `psci_handle` | `VM_LOG_PSCI` |
| `[hv] EC=0x18 unhandled sysreg … rd/wr`（读作 0、写丢弃） | `vmexit.c` `handle_sysreg_trap` | `VM_LOG_SYSREG` |
| `[hv] EC=0x18 unhandled sysreg … -> UNDEF` | 同上 | `VM_LOG_UNDEF` |
| `[hv] TID3: write to ID reg … dropped`、`TID3: unknown ID reg … read as 0` | 同上 | `VM_LOG_IDREG`（两行同一类） |

printk 在全局 `print_lock` 下逐字节忙等 UART，期间这个 pCPU 关着中断；调试构建还把每行写进 hvlog sbuf。一条重复行会淹没 EL2 其他所有的行，控制台上和日志环里都是。release 构建（没有 `CONFIG_DEBUG_UART`）不输出。

板上的调试串口是 1,500,000 波特，一行约 0.3–0.4 ms（按板上吞吐实测：16 s 约 2 MB）。调查时按 115200 波特推算的“每行 4–5 ms”是错的。

**这是日志卫生，不是隔离修复。** guest 要占住控制台，用自己的 vUART 一样能做到：前台 VM 每个字节、后台 VM 每一行都在同一把 `print_lock` 下同步输出，vUART 也不做发送节流。板上 VM1 往自己的控制台刷屏时，VM0 前台打 300 行照样从 0.02 s 变成 0.11 s。同 pCPU 邻居分到的 CPU 本来就不受这些行影响（见「门禁」）：本片换来的是控制台和日志，不是 CPU 份额。

## 现在的规则

和 Stage-2 fault 报告已经用的规则一样：**每 VM 每类，前 8 行照打，之后每 1024 次打一行**（计数回绕到 0 时也打）。

- 规则只写一份：`include/vm.h` 的 `log_count_prints(u32 *count)`。s2 fault 的 `abort_report_prints` 改成一行调用它，行为不变；新的 `vm_log_ok(m, kind)` 用 `struct vm` 的 `log_count[VM_LOG_KINDS]`（7 类）。
- 每 VM、每类单独计数：一个 VM 不会让另一个 VM 的行消失，一类也不会让另一类消失。以 UNDEF 结束的 sysreg 行单独一类，启动时无害的读零探测用不完它的额度。
- 每条被限流的行末尾带 ` vm=N`，分得清是哪个 VM 的。
- 计数在 `vm_create` 时清零，新 guest 的前 8 行照样打印；guest 自己重启时保留，不能靠重启循环重新刷屏。与 `fault_reports` / `fault_parks` 相同。
- 计数用 relaxed 原子加，同一 VM 的多个 vCPU 并发也不丢。
- **guest 得到的不变**：返回值、注入的 UNDEF，都与这一行打不打印无关。
- x86 没有用它（见「已知缺口」）。

```mermaid
flowchart LR
    G["guest 的未知 HVC / HC_GUEST_DONE / 被拒 SMC /<br/>未知 PSCI / 未处理 sysreg / ID 寄存器"] --> H["EL2 照常处理<br/>（返回值、UNDEF 不变）"]
    H --> C{"vm_log_ok(m, kind)<br/>++log_count[kind]"}
    C -->|"n ≤ 8 或 n % 1024 == 0"| P["printk …… vm=N"]
    C -->|其余| N["不打印"]
```

## 测试（`c5453f7a`）

- **QEMU 场景 `test-qemu-glog`**（新，加入 `make test` 聚合；聚合里的 QEMU 目标从 51 个变成 52 个）：svm_xvm profile，`-cpu cortex-a76`（ERRIDR_EL1 只在 FEAT_RAS 下被 TERR 陷入）。
  - VM0 vCPU0 在 pCPU0 上把 7 种访问各做 2048 次：未知 HVC、`HC_GUEST_DONE`、被拒 SMC、未知 PSCI、EL2 读作 0 的 ERRIDR_EL1、以 UNDEF 结束的 `S3_0_C10_C4_3`、未知 ID 寄存器 `C0_C3_3`；每种必须恰好 10 行（前 8 行，加第 1024、2048 次）。
  - 之后 VM1 vCPU0 用自己的 ID 各做一次，带 ` vm=1` 的行都必须出现：VM0 的刷屏不能让 VM1 的行消失。
  - 与 VM0 共用 pCPU0 的 VM1 vCPU1 打印最长停顿和运行时间，只是信息，不再作为要求。
  - develop 的 hypervisor 上先失败在 VM1 缺 ` vm=1` 的行；把期望文件截短跑一次，计数是 `2048 lines …, want 10`（`green-rv2/glog-develop-hv*.log`）。
- **host 测试**（`tests/host/vm_lifecycle_test.c`，`test_vm_log`）：每 VM 每类的规则、回绕到 0、guest 重启时保留、新 guest 清零。
- **反向验证**（第一轮代码上，D，临时改动，没有提交，`green/mutant-*.diff`）：去掉“每 1024 次一行”得 8 行；不限流得 2048 行；所有类共用一个计数得 4 行；所有 VM 共用 VM0 的计数时 VM1 的行找不到。四次都失败。

## 门禁

`gate/sum` 和 `board/sum` 跑在 fix `386cd78f`、test `9f93acd9` 上；`c5453f7a` 只改了 Makefile 里的一个正则和提交说明，它的 glog 场景在 D 上单独跑过，PASS（`green-rv2/glog-head.log`）。

### D 上的 QEMU

| 项目 | 次数 | 结果 |
|---|---|---|
| `make test` | 2 | 都是 rc=0（803 s、914 s），58 个 `ALL PASS`（57 个加 glog），失败行与 develop 同形。glog 每种恰好 10 行、都带 ` vm=0`，VM1 的行带 ` vm=1`；邻居最长停顿 10 ms，3000 ms 里跑了 2935 / 2931 ms |
| `make test-linux` | 2 | `Linux XVM PASS`，rc=0；transcript 里一条被限流种类的行都没有 |
| `make test-soak` | 1 | rc=0，1821 s，`SOAK PASS seconds=1801 samples=30` |
| OP-TEE `dm_tee` | 1 | rc=0 |
| x86：`test-x86`（SVM、VMX）、`test-x86-linux`（SVM、VMX）、`test-x86-dm`（SVM） | 各 1 | 全部 rc=0 |
| `make host-test` 与静态检查 | 1 | rc=0；`vm_lifecycle` 1556 条断言；check-arch-boundary、check-offsets（含 target） |

### RK3588

2 次上电，linux_smmu：第 1 次 develop（`e2aaa5fb`），第 2 次修复（`4f14d592`，`9f93acd9`）。VM0 vCPU1 跑一个内核模块，16 s 里循环做未知 HVC、被拒 SMC、未知 PSCI、读 ERRIDR_EL1、读 `S3_0_C0_C3_3`；VM1 vCPU1 与它共用 pCPU1 测停顿；VM0 vCPU0 在前台控制台上 `time seq 1 300`。

| 项目 | develop | 修复后 |
|---|---|---|
| 16 s 里循环的次数 | 10417 | 5192704（约 3 µs 一次） |
| 每种行的条数 | 每次一行，10417 | 恰好 8 + 5192704 / 1024 = 5079，都带 ` vm=0` |
| VM0 前台打 300 行（空闲时 0.02 s） | 0.53 s | 0.03 s |
| VM1 vCPU1 最长停顿 / 3000 ms 里跑了 | 10.4 ms / 1486 ms | 10.5 ms / 1496 ms |
| Linux 回归（第 2 次还加了外部 abort 那一步） | rc=0 | rc=0，所有标记都出现 |

- 修复前 guest 每次循环都要等一行打完，所以只跑了 10417 次；修复后几乎不打印，次数涨了约 500 倍。
- 邻居分到的 CPU 两次一样，约一半：刷屏的 VM 在自己的时间片里打印，时间片一到照样让出。所以收益在控制台和日志上，不在 CPU 份额上。
- **vUART 刷屏仍然有效**：第 2 次上电里 VM1 往自己的控制台刷 15 s（33970 行，约 104 KB/s），VM0 前台打 300 行要 0.11 s，同 pCPU 邻居 10.4 ms / 1487 ms。
- 板子不陷入 `S3_0_C0_C3_3`（A55/A76 在硬件上读作 0），所以 `TID3: unknown ID reg` 那一类在板上没有触发。
- 板上没有任何 VM1、VM2 的被限流行，也没有不带 ` vm=` 的被限流行。

## 已知缺口

- **vUART 刷屏**：guest 写自己的 vUART 照样能占住控制台（板上让 VM0 前台 300 行从 0.02 s 变成 0.11 s），没有限流。真要隔离，得在 vUART / print 路径上做。
- **CPU_ON / CPU_OFF 不限流**：门禁精确匹配这两行，所以每次都打印；root EL0 能用 CPU 热插拔循环刷。
- **OP-TEE 和 set/way 的上限是全局的**：两者都是全局计数，64 行之后不再打印，一个 VM 用完了，另一个 VM 的同类行也就没了。
- **计数在 guest 自己重启后保留**：guest 重启多次之后，同类的一个新问题可能已经不在前 8 行里，看不到。
- **x86 的 `HC_GUEST_DONE` 行没有上限**（2026-12-28 补：已限流，见[缺口裁定](../superpowers/specs/2026-12-28-hypercall-gaps.md)）；Service VM 反复分配、释放设备的行也没有上限。
- **写 ID 寄存器那一行哪里都没跑到**：QEMU 上 guest 自己就拿到 UNDEF，到不了 EL2；读未知 ID 寄存器那一行只在 QEMU 上跑到，板上不陷入。

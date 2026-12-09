# HV-040：EL1 物理 timer（CNTP）跨 VM 隔离 —— 切片报告

> 日期：2026-12-01。Linear [H-201](https://linear.app/jamestam/issue/H-201)。批次
> HV-Isolation-MultiArch（时间盒至 2026-12-21）。设计见
> [spec](../superpowers/specs/2026-12-01-hv040-cntp-isolation-design.md)，用法与原理见
> [devlog](../devlog/2026-12-01-hv040-cntp-isolation.md)。

## 交付

| commit | 内容 |
|---|---|
| `f6b8e45` | `test-qemu-xvm` 两边戳记各自的 CNTP，fresh-load 零值、轮转后读回、无 PPI 30；偏移 pin 移动 16 字节 |
| `4c1bd06` | `cntp_ctl`/`cntp_cval` 进 vCPU 上下文：put/block 保存，resume 写回，reset/fresh load 清零 |

票面原写“推断，尚未复现”。本片先复现：两个 VM 共享 pCPU0 时，VM1 首次 load 读到 VM0 的
CNTP（CTL=1、CVAL=0xA1000005），VM0 轮转回来拿到的是 VM1 写的值。

## 验证

- RED（`f6b8e45`，旧实现）：`FAIL: 'XVM1: fresh-load CNTP zero'`、
  `FAIL: 'XVM0: isolation intact (EL1/FP/memory/CNTP)'`。
- GREEN（`4c1bd06`）：
  - `make test-qemu-xvm`：ALL PASS，含上述两行与 `XVM1: isolation intact (EL1/FP/memory/CNTP)`。
  - `make host-test`：全部通过。
  - `make test`：28 组 `ALL PASS`，rc=0。
  - `make test-linux`：`Linux XVM PASS`（survivor timers 前进，console PASS）。

## 关卡② 评审

独立评审结论 **PASS**。逐条核对了所有切换路径（RUNNABLE/BLOCKED_IO 走 put，BLOCKED 走
block，pause、自重选、CPU_OFF、SYSTEM_OFF 杀死后由下一次 resume/load 覆盖），偏移 pin 在
NR_CPUS=2/3/4 下都编译通过；部分破坏（去掉 block 保存或 resume 写回）都会让场景失败，
不存在假阳性。发现（均不阻塞，已写入 spec）：

1. `ppi30 == 0` 检查本身不会失败（EL2 不注入 vINTID 30）；真正的守护是场景能跑完。
2. 设计依赖物理 PPI 30 从复位起未使能。RK3588 固件若留着使能，会有中断风暴：已知缺口，
   随 XL-007（H-175）核实。
3. CNTP 不是唤醒源：已在 spec「不做」。

## 已知缺口

- CNTP 中断不转发给 guest（HV-008 / H-116 跟踪）。
- RK3588 上 PPI 30 的复位状态未核实（XL-007 / H-175）。

## 度量

派发 subagent 1 次（关卡② 评审）；首次 gate 全绿；评审打回 0 次。

## 下一步

HV-Isolation-MultiArch 剩余 Urgent：XL-003/ARM（H-220，设备窗口按 VM 授权）；High：
HV-041（H-202，SError 只停 vCPU）、XL-011 ADR（H-206）、HV-042/通用（H-218，解锁 HV-019/ARM 阶段二）。

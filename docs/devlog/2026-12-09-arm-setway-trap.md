# ARM set/way cache 维护陷入：TSW、TVM 与整 VM clean

> 2026-12-09。结果见[切片报告](../reports/2026-12-09-arm-setway-trap.md)，设计见
> [spec](../superpowers/specs/2026-12-09-arm-setway-trap.md)。来源：路线图 HV-029（Jira HV-272）。

## 做了什么

- 所有 guest 的 `HCR_EL2` 加 `TSW`：DC ISW / CSW / CISW 陷入 EL2（EC 0x18，Op0=1 Op1=0 CRn=7 CRm=6/10/14 Op2=2）。
- 陷入的 set/way 指令不在硬件上执行，而是把整个 VM 的 Normal-WB 内存按 VA clean + invalidate 到 PoC，并给该 vCPU
  打开 `HCR_EL2.TVM`；之后的 set/way 指令什么都不做，直到 guest 开关 cache（KVM 的做法）。
- TVM 陷入的 11 个 EL1 寄存器写（SCTLR、TTBR0/1、TCR、AFSR0/1、ESR、FAR、MAIR、AMAIR、CONTEXTIDR）直接写回硬件；
  `SCTLR_EL1` 的 M&C 变化时再 clean 一次，cache 打开即关 TVM。
- `s2_walk_wb` 按 2 MB 窗口遍历 Stage-2 的 Normal-WB 叶子；`stage2_clean_ram` 每个窗口拿一次 stage-2 表锁，
  空的 1 GB 槽整块跳过。
- ID 过滤隐藏 `ID_AA64MMFR3_EL1` 的 TCRX、SCTLRX、S1PIE、S1POE、AIE：这些特性的寄存器 TVM 也会陷入，但 EL2 不处理。

## 怎么用

guest 不用改。用 set/way 关 cache 的 guest（u-boot、UEFI、部分 RTOS）在 hypervisor 日志里看到：

```
[hv] VM0 vcpu0: set/way: cleaned <N> KB to PoC
[hv] VM0 vcpu0: caches on: cleaned <N> KB to PoC
```

前 64 次 clean 打印，之后一行 `further set/way cleans not logged`。回归：`make test-qemu-setway`
（`run_svm_test.sh` 的 `SVM_EXPECT_COUNT` 数这两类行）。

## 怎么排查

- guest 写 MMU 寄存器后行为异常：看日志有没有 `EC=0x18 unhandled sysreg ... wr`——TVM 打开时，不在表里的寄存器写会被丢弃。2026-12-24 补：这行每 VM 只打前 8 次，之后每 1024 次一次，所以行数不等于发生的次数（[报告](../reports/2026-12-24-arm-guest-log-throttle.md)）。
  新核上出现时，把该寄存器加进 `setway.h` 的表（或在 ID 过滤里隐藏对应特性）。2026-12-24 补：头文件已移到 `hypervisor/arch/arm64/include/arch/setway.h`。
- clean 打印 `no RAM window`：本 pCPU 的 EL2 RAM 窗口被占用（正常路径不会发生）。
- 别的 VM 卡顿：clean 只在每个 2 MB 窗口内持锁；~~陷入的 vCPU 自己的 pCPU 会在 clean 期间不调度（256 MB 在 TCG 上约 1 s）~~。2026-12-24 补：每次陷入最多清 2 MB，两段之间照常调度；一次清理在计数和 trace 里是每 2 MB 一次系统寄存器退出（[set/way 分段报告](../reports/2026-12-24-arm-setway-preempt.md)）。

## 为什么这样做

- set/way 指令只作用于本 PE 的某一级 cache，到不了其他 PE 和系统 cache；虚拟化下 guest 的 vCPU 还会换 pCPU，
  直接执行既不完整也不对。按 VA 整 VM clean 一次就覆盖了 guest 对所有 set、所有 way 的整个循环。
- TVM 让 hypervisor 看到 cache 打开 / 关闭的时刻，这两个时刻需要再 clean，开着时不再需要跟踪。
- stage-2 表锁是全局的（MSI 注入、DM 内存操作都拿），所以按 2 MB 窗口放锁，不让一个 guest 拖住别的 VM。

## 已知缺口

见切片报告：真机（RK3588）上 clean 的效果未验证（QEMU 不模拟 cache）；~~陷入的 pCPU 在 clean 期间不让出~~（2026-12-24 已修，[set/way 分段报告](../reports/2026-12-24-arm-setway-preempt.md)）；
FWB 未做；TCR2 等新核寄存器只靠 ID 过滤挡住。

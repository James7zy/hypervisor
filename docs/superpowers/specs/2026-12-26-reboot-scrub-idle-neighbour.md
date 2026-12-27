# 重启写回遇上空闲的邻居：静态 VM 的重启慢到门禁的等待上限

- 日期：2026-12-26
- 架构：ARM64
- 状态：完成
- Jira：HV-8（追踪与安全）

## 现象

vgicfuzz 门禁的第一次 `make test-linux`（`rk3588-gates/vgicfuzz/gate/lin-1.log`、`lin-1-transcript.log`）停在静态 VM1 的看门狗复位：
- 日志依次是 `[hv] vwdt: VM1 timed out twice - reset`、`VM1: PCI 2:0.0 quiesced`、`SMMUv3: StreamID 0x200 detached`；
- 之后 30 s 什么都没有，没有 `VM1 rebooted from its boot image (0)`，门禁在 `run_linux_xvm_test.py:3203` 的 30 s 等待上超时。

看起来像挂住了。同一棵树重跑两次都通过（lin-2、lin-3），2622cb10 上跑一次也通过。

## 原因

静态 VM 重启时，它的 RAM 由引导 vCPU 所在 pCPU 的调度循环分批写回：每轮约 2 ms（[分批写回](2026-12-13-chunked-reboot-scrub.md)）。还欠着写回时，这个循环不睡，持续轮询。
那份设计假定：Service VM 空闲时，调度循环会连续轮询，几乎不变慢。

实际上，VM1 复位后，pCPU0 上只剩 Service VM 的 vCPU0，队列是空的。按 [idle 直通](2026-12-03-hv034-cpu-idle-design.md)，这时清掉 `HCR_EL2.TWI`：
- 空闲 guest 的 wfi 不陷入，直接在硬件上睡，pCPU 一直留在 guest 里；
- 调度循环只在每个 10 ms 时间片结束时回来一次，每次写回 2 ms。

于是空闲的 Service VM 和一直忙的一样，每 10 ms 只写回 2 ms。在 TCG 上，Linux 门禁 VM1 的 256 MB 要 18–26 s 才写完，主机上有别的负载时更慢，逼近门禁的 30 s。

## 测量

D 上的复位循环：`hv-artifacts/vwdt/vwdt_loop.py`，经 `remote-gate` 运行，日志在 `hv-artifacts/vwdt/`。每一轮让 VM1 的看门狗复位一次，量"复位到 `rebooted from its boot image`"的时间；Service VM 交替空闲和忙。
三棵树（由 D 上的目录名推断）：
- base：2622cb10；
- head：修复前的切片头（vgicfuzz 的 58bad7be）；
- fix：带修复。

两个槽一直同时在跑，所以每次运行都和另一个 QEMU 共用主机（按日志时间推断）。

| 树 | 日志 | Service VM 空闲：轮数，最小 / 中位 / 最大（s） | Service VM 忙：轮数，最小 / 中位 / 最大（s） |
|---|---|---|---|
| base | `base-run1.log` | 12，17.7 / 19.3 / 25.6 | 12，18.0 / 19.1 / 25.7 |
| base | `base-run2.log` | 4，27.3 / 28.8 / 29.4 | 2，25.5 / 25.9 / 26.2 |
| head | `head-run1.log` | 30，18.1 / 25.0 / 28.9 | 30，17.9 / 23.3 / 26.3 |
| head | `head-run2.log` | 2，19.3 / 19.9 / 20.4 | — |
| fix | `fix-run1.log` | 16，3.8 / 8.1 / 8.8 | 16，18.8 / 24.6 / 26.3 |

- 修复前，空闲和忙没有区别；修复后，只有空闲的情况快了。
- `head-run1` 跑完 60 次复位，0 次挂住（`RESULT resets=60 hangs=0`）。
- `base-run1` 在第 24 轮因为循环脚本自己的一条命令超时而中止（`GATE_124`），不是一次复位没完成。
- 门禁本身：修复后两次 `make test-linux` 里，VM1 都在复位后 4.5 s、4.3 s 回来（`fix-test-linux.log`、`fix-test-linux-2.log`）。只带测试提交、不带修复时，同一检查得到 `VM1's RAM back 18.6 s after the reset`，失败（`testonly-test-linux.log`）。

### lin-1 为什么归到这里

这是推断，不是从 lin-1 本身看到的：
- 循环里没有一轮超过 30 s，最长的是 29.4 s；
- lin-1 停下的位置正好是写回期间，日志里也没有别的异常；
- 当时 D 的两个槽都在跑门禁。

lin-1 很可能是一次落在 30 s 之外的慢写回。

## 修复

97da8378：`vcpu_arch_run` 只在调度循环自己也会睡时才清 TWI，判断用已有的 `sched_idle_may_sleep`：队列空，没有欠着的暂停，也没有欠着的重启。
- 欠着写回时，空闲 guest 的 wfi 陷入，阻塞并交还 pCPU；它自己的定时器或中断会唤醒它。写回在两次唤醒之间进行，同一次复位降到 4–9 s。
- 忙的 guest 照旧占满它的时间片。
- 有暂停在等这个 pCPU 时，wfi 也陷入；发起暂停的 kick 照旧把 guest 退出来。

谁重新判断 TWI：
- 每次进入 guest 时，由 `vcpu_arch_run` 判断。
- kick 的处理分支只在有 vCPU 入队时把 TWI 置回去（`irq_handler.c`）。
- 一次重启或写回开始时，这个 pCPU 上正在运行的 guest 要等下一次进入才看到新的判断，至多一个时间片（10 ms）。

7b156d69：Linux 门禁在 VM1 的看门狗复位那一步要求 RAM 在复位后 15 s 内回来，总结行打出实际用时。

## x86

不受影响：x86 的 HLT 一直被拦截（SVM 的 `SVM_EXIT_HLT`，VMX 的 HLT exiting），空闲 guest 总会把 pCPU 交还给调度循环。x86 门禁里静态 VM 从复位到 shell 的中位数是 13.1 s，n=17。这个数字来自协调者，本文没有找到对应的日志。

## 结果

提交（在 2622cb10 上；评审后哈希可能还会变）：
- `97da8378 [arch][fix] arm64: trap an idle wfi while its pCPU owes a reboot scrub`
- `7b156d69 [tests][test] arm64: a watchdog reset reboots an idle static VM in time`

修复后的预跑：`make test` rc=0（`hv-artifacts/vwdt/fix-make-test.log`），`make test-linux` 两次 `Linux XVM PASS`、rc=0。

- D，与其后两片（[vGIC 随机测试](2026-12-26-vgic-fuzz.md)、[VM 事件收尾](2026-12-26-vm-event-after-destroy.md)）叠在一起跑一轮，两种架构全套通过：`make test`、`make test-linux` ×3、`make test-hsm-fuzz`、`make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX）、30 分钟 soak、`dm_tee`，每个提交的 host-test 都是 101 PASS。
  三次 `test-linux` 里，VM1 从看门狗复位到重启完成是 7.4、4.5、7.0 s；CPU0 最长等待 110～120 ms，与以前相当。
- RK3588（同一轮，1 次上电）：Linux 回归通过。VM1 从 sysrq 重启到第一个提示符 1.4 s；以前约 4.1 s，是按重启期间敲进去的行数估算的。
- 独立评审：PASS，留下三处小问题不改，其中包括 15 s 的上限和 1.25 倍的余量。

## 已知缺口

- **忙的邻居**：Service VM 一直忙时，写回仍是每个时间片 2 ms，VM1 的重启要 18–26 s（上表的“忙”一列）。这是[分批写回](2026-12-13-chunked-reboot-scrub.md)已经接受的代价，这一片不动。

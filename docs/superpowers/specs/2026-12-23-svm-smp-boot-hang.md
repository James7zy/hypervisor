# SVM：4 个 vCPU 共享 pCPU 的 VM2 启动时偶发卡住（诊断切片，限时）

状态：完成（诊断，未复现，记为已知缺口）。Jira：HV-1（CPU 虚拟化与 VM 管理）。

## 现象

- **出处**：x86 virtio-pci MSI-X 那一片的 gate ②，svm 跑 test-x86-dm 的第 2 次，rc=2。日志在 `rk3588-gates/xvmsix/gate/`。
- **哪个阶段**：`run_x86_dm_test.py:1160`，"VM2 with 4 vCPUs on pCPUs 2,3,2,3"。DM 用 `--cpu_affinity 2,3,2,3` 启动，不带 virtio，也不带 `--virtio-msix`。
- **guest 那边**：内核最后一行是 `sched_clock: Marking stable`，大约 1.67 秒时。
- **hypervisor 那边**：打出 `SVM: VM2 SIPI vCPU1/2/3` 之后，再没有 `[hv]` 输出。
- **出现频率**：同一个阶段在 svm 的第 1、3 次和 vmx 的 2 次里都通过了，之前的 gate 日志里也没见过这个超时。频率未知。

## 本片要做的

1. **复现和量化**：在 D 上反复跑这个阶段，只跑 svm，同时最多 2 个 slot，统计失败率。要和 vmx 对照，还要用 develop 573a9f89 之前的 DM / 镜像对照，判断问题是不是这次引入的。
2. **定位**：卡住时把 hypervisor 和 guest 的状态抓下来，例如：
   - QEMU monitor 的 `info registers -a`；
   - hypervisor 的调度、vCPU 状态，以及 pending 的 IPI 和定时器（如果有调试接口或 trace 的话）；
   - guest 停在哪里：SMP bring-up、时钟校准，还是 TSC sync 等待。
3. **结论**：
   - 找到根因、能修：写 RED 测试，再修。
   - 修不了，或者是 TCG 的问题：记录证据，作为已知缺口。

## 时间盒

- 一轮工作。到期还没找到根因，就把复现率和已经收集到的证据记下来，作为已知缺口，转回正常的切片节奏。

## 诊断结论与决定（2026-12-23，时间盒到期）

- **复现不了**：
  - ~~svm 单独跑这个阶段 472 次、svm 完整 gate 2 次、IPI 压力测试 8 次启动（12,800 对 static key 翻转），一次也没卡；~~
  - **核对日志后修正**：svm 一共约 494 次启动，一次也没有真正卡住。
    - 单独跑这个阶段：7 个循环日志，共 460 次。
    - IPI 压力测试：12 次启动，共 12,800 对 static key 翻转（`svm-stress-a.log` 8 次 × 1500，`svm-stress-trial.log` 4 次 × 200）。
    - 原来的 472 应该就是这两项之和（460 + 12）。
    - 完整 gate：2 次，各带 10 次重复，共 20 次，另加 gate 阶段本身的 2 次。
  - vmx 跑了 25 次，也没卡；
  - 保留下来的 gate 日志里，svm 通过 37 次、vmx 通过 33 次，只有 xvmsix x86dm-2 那一次失败。
  - 估计 svm 的失败率大约是 1/500。
- **卡在哪里**（从原始日志推断）：
  - 打完 `sched_clock: Marking stable` 之后，`static_branch_enable` 会走到 `text_poke_sync()`，也就是 `on_each_cpu(do_sync_core)`，向除自己以外的所有 CPU 广播 CALL_FUNCTION IPI，然后在 `csd_lock_wait` 里等回应。
  - 只要有一个目标 CPU 不回应，内核是 PREEMPT_VOLUNTARY，正好就是这种完全没有输出的卡死。
  - 4 个 CPU 都已经起来了，所以不是 SMP bring-up 的问题。
- **代码阅读**：在下面这些路径里都没找到丢唤醒的窗口：
  - `deliver_ipi`（vintr.c:310-374）；
  - `x86_exit_hlt` 在 block 之后会再检查一次（vmexit.c:217-235）；
  - `lapic_timer_fire`；
  - SIPI；
  - 调度时间片的重新设置；
  - SVM 的 STI shadow 和 EXITINTINFO 处理。
- **假设，都没有确认**：
  1. 有一个 CALL_FUNCTION 广播 IPI 丢了，或者某个目标 vCPU 一直没被调度到；
  2. QEMU TCG 在 nested SVM 下的竞争。这个问题只在 svm 上出现，也就是只在 TCG 下出现；D 的 QEMU 之前已经修过两个这一类的竞争，见 docs/debug/x86-mttcg-ignne-race.md 和 2026-12-04-x86-vmrun-intr-redeliver.md。
- **决定**：
  - 不开修复切片，记为罕见的 svm 偶发问题（已知缺口）；
  - 重新考虑的条件：再出现一次，并且抓到了卡住时的状态。
- **两个附带发现**（按范围锁，不在本片做）：
  1. **gate 自己会误报**：`run_x86_dm_test.py:850` 的正则 `x86 guest up: (\d+) cpu` 会被插到行中间的 printk 打断，正常启动也会被判成超时，472 次里出现了 1 次。原始失败不是这个原因：它的日志里根本没有 "guest up"。下一片修：只匹配 `x86 guest up: (\d+)`，同时让下一次卡住时能自己留下诊断信息，例如超时的时候 dump QEMU monitor 的 `info registers -a`。
     - 2026-12-23 补：已修复。所有 x86 gate 的「guest up」等待只匹配个数；超时时把每个 CPU 的寄存器写进 gate 的串口记录，下一次真的卡住时就能留下现场（[spec](2026-12-23-x86-guest-up-wait.md)）。
  2. 共享 pCPU 的空闲 vCPU 之间 HLT 来回切换，每个 vCPU 每秒大约 1 万次退出（vmexit.c:222-224，run queue 不空就 yield）。这不是卡死，只是在 TCG 下很耗 D 的 CPU。记为已知问题。
- **证据**：rk3588-gates/xsmp/red/，包括各次循环和压力测试的日志、harness-loop.diff，以及误报那一次的 dump。

## 结果

证据都在 `rk3588-gates/xsmp/red/`：

| 文件 | 内容 | 结果 |
|---|---|---|
| `harness-loop.diff` | 诊断用 harness，没有提交 | 环境变量 `XSMP_LOOP`（只跑这个阶段）、`XSMP_REPEAT`（完整 gate 之后再重复）、`XSMP_STRESS`（每次启动后从一个 CPU 翻转 `sched_schedstats`）。QEMU monitor 开在 unix socket 上；卡住时抓 3 份样本，每份包括 `info cpus`、`info registers -a`、VM2 的 vLAPIC、vCPU 状态、run queue、定时器和 VMCB 的 `xp` 读数，以及 `hv> stats` |
| `svm-a.log`、`svm-b.log` | svm 循环 | `25 runs, 25 up, 0 hung`（各一份） |
| `svm-e.log` | svm 循环 | `60 runs, 60 up, 0 hung` |
| `svm-f.log`、`svm-h.log`、`svm-i.log` | svm 循环 | `90 runs, 90 up, 0 hung`（各一份） |
| `svm-g.log` | svm 循环 | `80 runs, 79 up, 1 hung`。这 1 次是 harness 的误报，见下 |
| `svm-g-transcript.log` | `svm-g` 的完整串口记录 | 第 14065 行是 `[vm2] x86 guest up: 4 [    2.584746] clocksource: …`，正则被插进来的 printk 打断了 |
| `xsmp-hang-53.txt` | 误报那一次（run 53）的 dump | 3 份 monitor 样本加 `hv stats`；guest 当时其实已经起来了 |
| `svm-full-c.log`、`svm-full-d.log` | svm 完整 test-x86-dm 加 `XSMP_REPEAT=10` | 都是 `XSMP gate stage: up`、`10 runs, 10 up, 0 hung`、rc=0 |
| `svm-stress-trial.log` | 压力测试试跑 | `4 runs, 4 up, 0 hung`，每次 `done 200` |
| `svm-stress-a.log` | 压力测试 | `8 runs, 8 up, 0 hung`，每次 1500 对。run 6 的 `done` 行被一行 printk 盖住了，但没有记为卡住 |
| `vmx-a.log` | vmx 循环 | `25 runs, 25 up, 0 hung` |

- **读代码核对**：
  - `run_x86_dm_test.py:850` 的正则是 `x86 guest up: (\d+) cpu`；
  - `:1160` 是 `vm2_shell(q, t7, "[vm2] ", cpus=4)`；
  - `SHARE_DM` 带 `--cpu_affinity 2,3,2,3`，没有 virtio 选项；
  - `vintr.c:310` 是 `deliver_ipi` 的开头；
  - `vmexit.c:217-235` 是 `x86_exit_hlt`：run queue 不空时 yield；block 之后再用 `x86_irq_wakeable` 查一次。
- 以下据协调者转述，我没有核对：
  - 保留下来的 gate 日志里 svm 通过 37 次、vmx 通过 33 次；
  - 失败率约 1/500 的估计；
  - `text_poke_sync` / `csd_lock_wait` 的推断；
  - 其余代码路径的阅读结论；
  - HLT 来回切换每个 vCPU 每秒约 1 万次退出。
- **已知缺口**：svm 上 4 个 vCPU 共享 pCPU 的 VM2 启动偶发卡住，未复现，根因未定。重新考虑的条件见上面的「决定」。

## 补记：复现并抓到现场（2026-12-23）

- **复现**：x86 空闲 HLT 那一片的 soak 里，svm SHARE_DM 启动 800 次，卡死 1 次（`soak-svm-d` 的 run 236），guest 最后一行同样是 `sched_clock: Marking stable`。
- **现场**（`rk3588-gates/xhlt/gate/hang-svm-d-236/`）：这次是新的 gate 在超时时自动 dump 的寄存器，加上 harness 的 3 次采样。
  - pCPU2 停在 guest 的 `RIP ffffffff8116d36a`，IF=1。这个地址在 `smp_call_function_many_cond` 里，`csd_lock_wait` 内联在那里。
  - 其余 pCPU 都在 hypervisor 的 idle 里。
  - VM2 的退出计数在几次采样之间完全不动。
  - 据协调者转述：自旋的是 guest CPU2，等的是共用 pCPU2 的 CPU0。
- **重新考虑的条件已经满足**：再出现了一次，而且抓到了现场。
  - 剩下两种解释：CPU0 BLOCKED 后，IPI 的唤醒丢了；或者 CPU0 是可运行的，但时间片没有抢占正在自旋的 CPU2。
  - 下一步：给 hv shell 加一个查看 vCPU 状态和 run queue 的命令，下次卡死时就能区分这两种情况。
- 详见 [idle-yield-pingpong](2026-12-23-idle-yield-pingpong.md) 的关卡② 一节。

## 补记：可能的原因（2026-12-23）

- 后续的诊断片（[svm-hang-sched-dump](2026-12-23-svm-hang-sched-dump.md)）又跑了 3000 次启动，一次也没有卡死。
- 同一片里，在 CPU 下线和上线时找到了 QEMU 9.2.4 SVM helper 丢掉 `interrupt_request` 的竞争（[调试记录](../../debug/x86-mttcg-ignne-race.md)），D 上 gate 用的 QEMU 已经打了补丁。
- 启动卡死**很可能**也是这个竞争，但没有确认：
  - hang 236 没有采 `info lapic`；
  - 那次 pCPU2 在 guest 里（`HLT=0`），hotplug 卡住时则停在 idle 里。不过如果被等的 vCPU 在 pCPU3 上（vCPU1、vCPU3），而 pCPU3 在 idle 的 `hlt` 里丢了唤醒，也能对上；这只是假设。
  - 打补丁后的 QEMU 上跑了 730 次启动，0 次卡死。这只是计数，不能下结论。
- 仍然记为已知缺口。gate 等 VM2 启动超时时，现在会自动采 `sched` 和 `info lapic`，下次出现时按该 spec 的判据表判读。
- 上面补记里「CPU2 在等 CPU0」和「计数不动说明没有 tick」都只是推断，见该 spec 的更正。

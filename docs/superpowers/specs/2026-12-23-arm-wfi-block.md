# ARM：共享 pCPU 时空闲 vCPU 的 WFI 改为 block

状态：完成（feat `dfb361cb`、test `18818952`，基于 develop `e9cb5bf7`）。Jira：HV-1。前一片：2026-12-23-idle-yield-pingpong（x86，已合入 ff442701）。

## 背景

- `handle_wfx`（arch/arm64/vmexit/vmexit.c）对 WFI 的处理分三种情况：
  1. 有 pending 的中断：直接回 guest；
  2. 队列非空：yield，这就是「B1 yield」；
  3. 只剩自己：block。
- yield 是 B1 协作调度留下来的。761bc39e（ADR-0041 第 5 条，`vtimer_wake_arm`）之后，被切走的 vCPU 照样能被唤醒，yield 的理由已经不成立。CPU_SUSPEND 早就在有兄弟 vCPU 排队时照样 block。
- TWI 只在队列里有别人排队时才打开，所以恰好只有「共享 pCPU 且空闲」这种情况会走到 yield，两个空闲 vCPU 就互相来回让。（2026-12-26 补：欠着暂停或重启时 TWI 也打开，见 [空闲的邻居](2026-12-26-reboot-scrub-idle-neighbour.md)。）
- x86 上同样的问题已经修掉了：IF=1 的 HLT 退出从每秒约 1.5 万次（svm；vmx 是 3.1 万到 3.5 万次）降到 0 到 6 次。

## 设想的改动（RED 调查后定）

> **已被取代**：下面这个「一律 block」的设想在 RED 调查里被否定（会挂住 ctxsw 和 debug 两个桩 guest），最终做法见「调查结论与决定」里的原型 C。

- 去掉 (2) 的 yield 分支。
- block 之后的再检查去掉 `!sched_queue_empty`，否则会自己把自己唤醒，重新进入来回切换。保留 `vgic_spi_any || sgi_pending`。
- 更新注释（vmexit.c、guest/vm.c:36-43 里关于 TWI 的说明）。

## 先要回答的问题

1. **桩 guest 是否依赖 WFI yield**：这对应 x86 上 IF=0 HLT 的问题。
   - arm64 的 guest stub（tests 下的 .S 文件和 boot 路径）有没有在没有中断的情况下用 WFI 交出 pCPU？
   - ARM 的 WFI 即使 PSTATE.I 被屏蔽，有 pending 中断也会唤醒。所以要判断的不是屏蔽位，而是有没有唤醒源。
2. **唤醒源是否齐全**：vtimer（`vtimer_wake_arm`）、SGI、SPI（含直通和 irqfd）、PPI、vPSCI CPU_ON 和暂停/恢复，每一个对 BLOCKED 的 vCPU 都要调用 `sched_wake`。
3. **测量与 RED**：
   - arm64 的哪个 gate 有共享 pCPU 的空闲 vCPU；
   - EL2 shell `stats` 的 WFX 列；
   - 是否先要像 x86 那样把来回让的状态强行制造出来；
   - develop 上的实测速率。
4. **风险**：
   - ~~RK3588 的板级行为。这一片只在 QEMU 上验证，上板记为已知缺口；~~ 更正：用户 2026-12-23 要求上板，已在 RK3588 上验证，见「关卡② 结果」。
   - RT VM；
   - vtimer 软件定时器的精度。

## 调查结论与决定（RED test 3e2ee701）

调查报告：rk3588-gates/awfi/red/scope.md。

**结论**
- **桩 guest 依赖 WFI 交出 pCPU**：原型 A（一律 block）在 `make -k test` 里会让 ctxsw 和 debug 卡死。
  - debug.c:177 在没有 GIC、也没有定时器的情况下执行 WFI。
  - ctxsw.c:265 在自己的 CNTV 已经关掉之后执行 WFI，等的是兄弟 vCPU 的定时器。另外，它的 GPR 轮转阶段（:228-240）既不用 vGIC 也不设 CNTV，同样只靠 WFI 轮流（scope.md）。
  - 原型 B（只看 VENG1）仍然救不了 ctxsw。
- **唤醒源都齐全**：表格见 scope.md。vtimer 被切走后由 `vtimer_wake_arm` 唤醒，CNTHP 用的是绝对截止时间。CNTP 没有覆盖，Linux 不用它（2026-12-29：已加入，要 PPI 30 已使能，见 [arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md)）。
- **develop 不需要强制也会来回切换**：每个 vCPU 约 6500 次 WFX/s，四个 vCPU 都是这样。不强制时是 6455/6484/6454/6484（develop-nobusy-probe.log），强制后是 6551/6577/6551/6577。

**决定：原型 C**
- 只有在队列非空、并且这个 vCPU **没有自己的唤醒源**时才 yield，其余一律 block。
- 「有自己的唤醒源」要同时满足：
  - VENG1=1（复用 irq_handler.c 里的 `guest_veng1()`，不要再读一遍 ICH_VMCR）；
  - CNTV ENABLE=1 且 IMASK=0；
  - `timer_ppi_masked` 为假。
- block 之后的再检查去掉 `!sched_queue_empty`，保留 `vgic_spi_any || sgi_pending`。
- 用 `ponytail:` 注释写明上限：一个 vCPU 的定时器停了（NOHZ 下 ENABLE=0），或者 guest 只靠 SPI/SGI 唤醒（定时器关着、VENG1=1），这种 vCPU 仍然会 yield，两个都这样时还会来回切换。只有能证明它确实没有唤醒源时，才能把它改成 block。
- **测试**：wfx helper 移到 run_linux_xvm_test.py，x86 和 arm64 共用。arm64 gate 在两个 VM 都到 shell 之后断言 WFX 小于 500/s。
- **证据**：develop 6551/6577 次/s，FAIL；原型 C 为 0/0/0/0，PASS，`make -k test` 58/58 通过；x86 svm 在 helper 移动之后仍然 PASS。
- **已知缺口**：CNTP 不在唤醒源里（2026-12-29：已加入，要 PPI 30 已使能，见 [arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md)）；~~RK3588 上没有验证~~（已在板上验证，见下一节）。

## 关卡② 结果（门禁跑在 feat 1dd04642、test 455d616f；之后只改了注释并 rebase）

- **提交的演变**：
  - 门禁：feat `1dd04642`、test `455d616f`，基于 `ff442701`。
  - 并入 N4：feat `ed13562d`、test `d062d615`。
  - rebase 到 develop `e9cb5bf7`：feat `dfb361cb`、test `18818952`。
  - 核对：`1dd04642..dfb361cb` 在 hypervisor/ 下的差别只有 vmexit.c 里那段注释；`ed13562d` 和 `dfb361cb` 的 hypervisor/ 完全相同。rebase 带进来的两个提交（`da4e12bd`、`e9cb5bf7`）只动 DM 和文档。
  - 二进制逐字节相同，据协调者转述，我没有重新构建。

- **审查**：PASS with nits，无 Major、无 Minor。
  - N4（注释里的旧标签）并入 feat，只改注释。
  - 接受不改：N1，定时器 PPI 仍 Active 且 deadline 已过时执行 WFI，会反复 block 又立刻被唤醒，只耗 CPU，不会卡死；N2，共用 helper 的 self-test 只在 arm64 gate 里跑；N3，`guest_veng1` 仍定义在 irq_handler.c。
- **D 上的 QEMU**（`rk3588-gates/awfi/gate/sum`）：
  - make test 2 次，每次 58 个场景 ALL PASS；
  - test-linux 3 次，WFI 速率都是 0/0/0/0；
  - test-soak 1 次，`SOAK PASS seconds=1801 samples=30`（make 总耗时 1827 秒）；
  - x86 svm test-x86-linux 1 次，PASS；
  - OP-TEE tee / tee_clients / xtest2 / dm_tee 各 1 次，修好脚本后的重跑都通过，首轮的情况见下面。
- **本机**（`sum.local`）：
  - a64 `9aeaf6b3`、rk `3a21ef1f` 变了；x86 四个二进制不变（svm `7afead28`、vmx `6e931ab3`、pf `010a7c54`、pfsvm `59375cdf`）。
  - host-test rc=0，五个 Python 自检 PASS，两个提交的 commit-msg 检查 rc=0。
- **RK3588（用户 2026-12-23 要求上板）**：linux_smmu 变体，2 次断电重启，只换 hypervisor.bin。
  - 基线 ff442701（88f9f7ac）：每个 vCPU 47429 / 47470 / 47429 / 47470 次 WFX/s。我用日志里两次 `stats` 的差值除以 3.08 秒复算过，数字一致。
  - 本片 455d616f（2dae74ac）：0/0/0/0，两次 `stats` 之间 VM0 和 VM1 的 WFX 列一次也没有增加。
  - 板上的空转比 QEMU 严重得多：develop 在 QEMU 上大约每个 vCPU 6500 次/s，在板上是 4.7 万次/s。
  - 两次都走到全部通过标记：VM0、VM1 应答，VM2 PMU 采样正常。
  - 日志：hv-artifacts/rk3588/board-linux-20261223-041539-awfi-base.log、board-linux-20261223-041749-awfi-feat.log。
  - 板上现在留的是本片的版本。前面「RK3588 上没有验证」这条缺口就此关闭。
- **OP-TEE 首轮失败是仓库外脚本的问题**：目录调整后 optee-run.sh 里有两个旧路径（check_svm_output.sh、hsm_test.c），xtest2 首轮还用错了固件 flash.bin。修好后重跑全部通过。
  - 首轮的结果：tee、tee_clients rc=2，dm_tee rc=1。xtest2 返回 rc=0，但其实有 4 个子测试失败（regression_1006/1008.2/1016 报 `TEEC_ERROR_OUT_OF_MEMORY`），这是 flash.bin 的已知限制，基线固件是 flash-g2.bin。
  - 首轮的日志另存为 `optee-*.stale-path.log` 和 `optee-xtest2.flash-bin.log`。
- **已知缺口**：CNTP 不在唤醒源里（2026-12-29：已加入，同上）；`ponytail:` 注释写明的 yield 残余；optee-run.sh 对 xtest2 总是返回 0，失败只能看日志。
  - 2026-12-28 补：yield 残余已修。板上和 QEMU 上都看到两个停了定时器的空闲 vCPU 来回让，现在只看 VENG1，`ponytail:` 注释已删（[wfx-exit-jump](2026-12-28-wfx-exit-jump.md)）。

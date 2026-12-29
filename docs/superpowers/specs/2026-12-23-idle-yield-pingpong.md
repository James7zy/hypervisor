# 共享 pCPU 时空闲 vCPU 的 HLT/WFI 来回 yield（先调查范围）

状态：完成，已合入（x86；ARM 另开一片，见文末「后续」）。Jira：HV-1（CPU 虚拟化与 VM 管理）。来源：2026-12-23-svm-smp-boot-hang 的附带发现 2。

## 现象

- **x86**：两个空闲的 vCPU 共享一个 pCPU 时，每个 vCPU 每秒大约有 1 万次 HLT 退出。xsmp 诊断时 hv `stats` 实测过，VM0、VM1、VM2 都是这样。
- **原因**：
  - `x86_exit_hlt`（arch/x86/common/vmexit.c:217-235）在 run queue 非空时选择 yield，不 block。
  - 空闲的兄弟 vCPU 也一样 yield 回来，于是两个 vCPU 一直来回切换，pCPU 一直在忙转。
- **ARM**：`arch/arm64/vmexit/vmexit.c:155-200` 的 WFI 处理是同一个设计，叫「(2) B1 yield」。TWI 只在有其他 vCPU 排队时才打开，所以同样的情况在 ARM 上也会出现。
- **影响**：TCG 下会吃掉 D 的 CPU。真机上则是空转浪费功耗和 CPU 时间。对比 ACRN：HLT 一律让 vCPU 睡眠，不 yield。

## 先要回答的问题（交给 RED 调查）

1. **为什么当初选 yield**：
   - 查 git log、M11 调度器的 spec（2026-10-04-m11-arch-boundary-alignment 以及原始设计）和相关 ADR。
   - 对 ARM，可能的原因是：vtimer 只有 load 在 pCPU 上时才能硬件触发。vCPU block 之后，同一个 pCPU 上跑的是别的 vCPU，它自己的 vtimer 就不会触发，也就没人唤醒它。要核实这一点。
2. **x86 上改成一律 block 是否安全**：
   - 所有唤醒源能否覆盖一个 BLOCKED vCPU：
     - LAPIC 定时器是软件实现的（hv_timer）；
     - IPI（`deliver_ipi`）；
     - DM 和 HSM 注入的 INTx 和 MSI；
     - 直通中断（VT-d / AMD-Vi remap 之后投递）；
     - NMI 和 SIPI；
     - 暂停和恢复。
   - 对每一个唤醒源，确认它是否对 BLOCKED 调用 `sched_wake`。
3. **ARM 上要做什么**：
   - 如果确实是 vtimer 的原因，需要在 block 时为 vtimer 的到期时间挂一个软件定时器（参考 xvisor 或 KVM 的 `kvm_timer_schedule`）。
   - 估算改动规模，判断是不是单独一片。
4. **能观察到什么**：
   - 每个 vCPU 的 HLT/WFI 退出率（hv `stats`、trace 计数）；
   - 有没有现成的 gate 能断言「空闲时的退出率低于某个阈值」；
   - 怎么写一个 develop 上会失败的 RED。
5. **风险**：
   - 实时 VM 的延迟；
   - 调度时间片；
   - 唤醒丢失（block 之后的再检查）；
   - xsmp 那次罕见卡死（会不会更容易出现，或者反而消失）。

## 调查结论与决定（2026-12-23）

调查报告：rk3588-gates/xhlt/red/scope.md。

**结论**
- **当初为什么 yield**：
  - B1 的决定（2026-08-10-m11-decision-record Q11）是协作调度，把 WFI 当作让出点。
  - fc605b07 加了 WFI 的三路处理：当时只有 vCPU 单独占着 pCPU 时，block 才安全，因为它的 CNTV 还 load 在硬件上。
  - 761bc39e（ADR-0041 第 5 条，`vtimer_wake_arm`）之后，block 之后被切走的 vCPU 也能被软件定时器叫醒，这个理由已经不成立了。ARM 的 CPU_SUSPEND 早就在有兄弟 vCPU 排队的情况下照样 block，靠的就是这一机制。所以 yield 这条腿只是 B1 留下来的遗留。
  - x86 是照抄 ARM 的三路处理（f4a9ac34、72677f1b）。x86 的 LAPIC 定时器从一开始就是 pCPU 上的软件 hv_timer，不存在 vtimer 这个问题。
- **x86 一律 block 是安全的**，每个唤醒源对 BLOCKED 的 vCPU 都会调用 `sched_wake`：
  - LAPIC 定时器；
  - IPI、NMI、INIT（SIPI 的目标是 OFF，不是 BLOCKED）；
  - DM/HSM 的 INTx 和 MSI；
  - 直通 MSI/INTx；
  - VMX posted interrupt 只通知 RUNNING 的目标，BLOCKED 的走 `sched_wake`；
  - 暂停/恢复不变。
  - block 之后的再检查保留。
- **D 上的探测**：forced 场景下，每个 vCPU 每秒的 HLT 退出次数从 svm 约 1.57 万、vmx 3.1 万到 3.5 万，降到 0 到 6 次；原型在 svm 和 vmx 上跑完整的 test-x86-dm 都通过。
- **这是一个吸收态**：两个兄弟 vCPU 一旦都可运行之后又都空闲下来，就会一直互相让出。所以 RED 必须先把这个状态制造出来。

**决定（按顺序）**
1. **本片只做 x86**：`x86_exit_hlt` 去掉 yield 那条分支，一律 block，再检查保留。
   - RED 写在 `run_x86_linux_test.py`：reboot 之后在 VM0 和 VM1 的每个 CPU 上忙转 4 秒，然后等 6 秒，进 hv shell 取两次 `stats`，间隔 3 秒，断言每个 vCPU 的 WFX 次数低于 500/s。
   - 加一个解析辅助函数，并附 self-test。
   - 不需要换镜像。
2. **x86 soak**：GREEN 之后，用 xsmp 的 harness 循环跑 svm 的 SHARE_DM 阶段大约 200 次，再跑大约 25 次 vmx 启动，确认那个 1/500 的卡死没有变得更容易出现。
3. **ARM 另开一片**：
   - `handle_wfx` 去掉 yield 那条腿；
   - block 之后的再检查去掉 `!sched_queue_empty`（否则会自己把自己唤醒，重新进入来回切换），保留 `vgic_spi_any || sgi_pending`；
   - 更新 TWI 的注释；
   - RED 用 EL2 shell `stats` 的 WFX 列；
   - 门禁要跑 arm64 的 test-linux 和 RK3588。
4. 不需要写新的 ADR。B1 的历史和它不再成立的原因记在这份 spec 里。

**设计模式**：不涉及，只是删掉一条分支。

## RED 修正（test fd37201b）

- **一律 block 不行**：桩 guest（basic.S、lifecycle.S、npt0/npt1.S、uart0.S）运行时 IF=0（boot.S 里没有 `sti`），它们约定"HLT 就是让给排队的兄弟 vCPU"。IF=0 的 HLT 没有中断能把它唤醒，一旦 block 就永远醒不来，svm 和 vmx 的 `make test-x86` 都失败。
- **决定：采用变体 B**。只有 IF=0 并且队列不空时才 yield，其余一律 block。
  - Linux 的 idle 是 `sti; hlt`（IF=1），会 block，靠定时器或 IPI 唤醒。
  - IF=0 的 HLT 保持原来的行为。真机上 IF=0 的 HLT 本来就只能被 NMI、INIT、SMI 唤醒；Linux 只在 CPU 停止或 panic 时才用这种 HLT。
  - `RFLAGS_IF` 现在在 vmx.c:124 和 vintr.c:54 各定义了一份，要提到共享头文件里，去掉这两处重复。
    - 更正（核对 develop `1df8a9ba`）：其实有 4 份，另外两份在 svm.c:61 和 vmx_irq.c:9。feat 把 4 份都删掉了，改放在 `common/x86.h`。
- **测试**（只改了 run_x86_linux_test.py）：
  - 新增 `wfx_counts`、`wfx_rates`、`idle_wfx`，并配了 self-test；
  - reboot 之后让 CPU 0 和 1 各忙转 4 秒，再空闲 6 秒，取两次 `stats`，间隔 3 秒，断言每个 vCPU 低于 500/s。
- **证据（D 上每项跑一次）**：
  - develop 的 test-x86-linux：svm 约 1.53 万/s、vmx 3.1 万到 3.5 万/s，都 FAIL。
  - 变体 B：svm、vmx 的 `make test-x86` 都 PASS；svm、vmx 的 test-x86-linux 也 PASS，速率在 0 到 6/s 之间。
- **需要留意**：proto-block 在 svm Linux 上第 1 次跑时，DM#2 段的 grep 超时，`GATE_166_END` 那一行丢了，看起来是控制台丢字节。重跑 2 次都通过，但还不能断定和这次改动无关。实现关卡里 svm Linux 要多跑几次。

## 关卡② 结果与修正（feat 461daf78，test 321fdec2）

- **审查**：PASS with nits，无 Major。
  - 逐个核实了唤醒源；`sti; hlt` 在两种厂商实现上读到的 IF 都对；BLOCKED 之后切到兄弟 vCPU 的状态保存也正确。
  - M1：IF=0 的 yield 分支补了 `ponytail:` 注释。限制是两个 IF=0 的 halter 共用一个 pCPU 时仍会来回切换，例如下线的 Linux vCPU、`stop_this_cpu`。
  - N1：printk 把 stats 行拆开时，再取一对快照。
  - N2：self-test 固定 16 列。
  - N3：去掉多余的空行。
- **提交的演变**：
  - feat 最初是 `ffa59c2f`，并入 M1（IF=0 那条分支的 `ponytail:` 注释）和 N3（`vmx_irq.c` 多余的空行）后成为 `461daf78`。
  - test 是 `fd37201b`（RED）→ `0aafc2c9`（基于 `ffa59c2f`）→ `321fdec2`（并入 N1、N2 和 `nmi_idle` 的放宽，只改 `run_x86_linux_test.py`）。
- **门禁 r1 @0aafc2c9**（`rk3588-gates/xhlt/gate/sum`）：
  - test-x86：svm/vmx 各 2 次，13/13、11/11 PASS。
  - test-x86-dm：svm/vmx 各 2 次，都是 `x86 DM PASS`。
  - test-x86-linux：
    - vmx 2 次，PASS；
    - svm 5 次：第 1–3 次和第 5 次（重跑）PASS；第 4 次（xlin-svm4）rc=2，39 s，就是下面说的 `nmi_idle` 测试侧偶发失败。
    - **核对后修正**：原来写的是「svm 4 次全部通过」。
- **门禁 r2 @321fdec2**（`sum` 末尾）：test-x86-linux svm 2 次、vmx 1 次，都是 PASS。
- **二进制**（`sum.local`）：svm `7afead28`、vmx `6e931ab3`、pf `010a7c54`、pfsvm `59375cdf`，都变了；arm64 `e7e4f105`、rk3588 `28e6d9ee` 不变。r1 和 r2 相同。
  - 本机检查：host-test rc=0（98 条 PASS、0 条 FAIL）；两个 parser 自检 PASS；四个提交的 commit-msg 检查都 rc=0。
  - 空闲 HLT 退出降到每 vCPU 每秒 0 到 6 次：门禁里 9 次通过的 Linux 运行，`HLT exits per second` 那一行全在这个范围内。
  - 耗时下降：和上一次门禁（xmsixd，`39730712`）相比，
    - svm 的 DM gate 424/428 秒 → 404/403 秒；
    - vmx 的 DM gate 219/216 秒 → 187/187 秒；
    - svm 的 Linux gate 333/328 秒 → 313/308/310 秒；
    - vmx 的 Linux gate 177/172 秒 → 144/145 秒。
  - RED 原型那次控制台丢字节没有再出现。
- **测试侧偶发失败**：xlin-svm4 的 `nmi_idle` 只接受 `default_idle+`，而这次 CPU1 刚从 HLT 醒来，RIP 停在 `do_idle+0xad`。现在也接受 swapper 任务、RIP 在 `do_idle+` 或 `cpuidle_idle_call+` 的情况，正例和反例都有 self-test。
- **soak**：svm SHARE_DM 启动 800 次，卡死 1 次；vmx 125 次，0 次。基线约 1/500，没有看出变差。
  - 出处：`soak-svm-a/b`（各 100 次）、`soak-svm-c/d`（各 300 次）；`soak-vmx-a`（25 次）、`soak-vmx-b`（100 次）。卡死是 `soak-svm-d` 的 run 236，guest 最后一行同样是 `sched_clock: Marking stable`。
  - 这次卡死的现场抓到了：VM2 的 guest CPU2 在 pCPU2 上的 `csd_lock_wait` 里自旋，IF=1，等的是同一个 pCPU 上的 CPU0。CPU0 一直没再运行，VM2 的退出计数在几次采样之间完全不动。
  - 我在快照里核对过的部分：
    - QEMU 的 `info registers -a` 采了 4 次（`[gate] VM2 not up` 一次，`XSMP run 236 sample 0–2` 三次），每次都是 CPU#2 在 guest 地址 `RIP=ffffffff8116d36a`，`RFL=00000202`（IF=1），`HLT=0`；其余 3 个 pCPU 都停在 hypervisor 的 idle（`RIP=000000000010f996`，`HLT=1`）。
    - 对照 gate 内核 `e3b64320` 的 System.map（`hv-artifacts/xvsock/linux-build`），这个地址落在 `smp_call_function_many_cond` 里（+0x1fa），`csd_lock_wait` 就内联在这个函数里。
    - 两次 hv `stats` 之间，VM2 四个 vCPU 的每一列都没有变；VM0 vCPU0 和 VM1 vCPU1 的 WFX 在增长，说明 stats 本身是新的。
    - SHARE_DM 是 `--cpu_affinity 2,3,2,3`，所以 vCPU0 和 vCPU2 共用 pCPU2。
    - 自旋的是 guest 的 CPU2、等待的是 CPU0，这两点据协调者转述，快照里只有寄存器，我没有解码。
  - 只剩两种解释：CPU0 BLOCKED 后，跨核函数调用 IPI 的唤醒丢了；或者 CPU0 是可运行的，但时间片没有抢占正在自旋的 CPU2。
  - svm-smp-boot-hang spec 里写的「再出现并抓到状态就重新考虑」的条件已经满足。这是已有问题，不在本片范围内（范围锁），交给下一片：先给 hv shell 加一个查看 vCPU 状态和 run queue 的命令，下次卡死时就能区分上面两种情况。
  - 日志：rk3588-gates/xhlt/gate/hang-svm-d-236/。

## 后续

- 2026-12-24 补：空闲 HLT 改为 block 之后，`run_x86_linux_test.py` 的调度 picks 检查有一个过时假设：它要求 2 s 窗口里 VM1 vCPU0 至少被挑一次。VM1 是 NO_HZ 空闲、CPU0 上没有排定时器时，可以正当地睡 14.1 s（临时探针 `rk3588-gates/sdma/gate2/xidle-1.log`；之后 0.36 s 内应答，不是丢了唤醒）。测试现在在窗口里给 VM1 一个 sleeper，见 [IOMMU 故障节流报告](../../reports/2026-12-24-iommu-fault-throttle.md)。

- ~~**ARM 的 WFI（下一片 ARM）**：`arch/arm64/vmexit/vmexit.c` 的 `handle_wfx` 里那条「(2) B1 yield」腿，是同样的遗留。这一片不改代码。~~
  - 2026-12-23 补：已完成，见 [arm-wfi-block](2026-12-23-arm-wfi-block.md)。没有照「决定」第 3 条一律 block：桩 guest 确实靠 WFI 交出 pCPU。最后的做法是，只有 vCPU 没有自己的唤醒源时才 yield。QEMU 和 RK3588 上空闲 WFI 都降到 0/s。2026-12-28 补：唤醒源的判断后来改成只看 VENG1，见 [wfx-exit-jump](2026-12-28-wfx-exit-jump.md)。
  - 下面这条提醒在那一片里得到了回答：ctxsw 和 debug 依赖 yield。
  - 要注意：x86 这边发现了 IF=0 的问题（见「RED 修正」），ARM 的 RED 之前要先确认桩 guest 的 WFI 是不是也靠 yield 交出 pCPU，也就是 PSTATE.I 屏蔽时的 WFI 会不会醒不来。
- **svm 共享 pCPU 启动卡死**（[svm-smp-boot-hang](2026-12-23-svm-smp-boot-hang.md)）：下一片先给 hv shell 加一个能看 vCPU 状态和 run queue 的命令，下次卡死时就能区分「唤醒丢了」和「没有抢占」。
- **IF=0 的 HLT**：两个 IF=0 的 halter 共用一个 pCPU 时仍会来回切换（代码里的 `ponytail:`）。等桩 guest 改用别的方式交出 pCPU，再改成一律 block。


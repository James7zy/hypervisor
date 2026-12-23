# hv shell 查看 vCPU 状态与 run queue，并定位 svm 共享 pCPU 卡死

状态：完成。`sched` 命令和卡死时的自动 dump 已合入（feat `ffc86820`、test `ef567dd7`）；CPU 下线卡住的根因在 QEMU，D 上的 gate QEMU 已经打补丁；启动卡死仍是已知缺口（新 QEMU 上 730 次启动 0 次卡死，但这只是计数，不能说明 hang 236 的原因）。Jira：HV-1。来源：2026-12-23-svm-smp-boot-hang 的补记（现场已抓到，重新考虑的条件已满足）。

## 问题

svm 上 4 个 vCPU 共享 pCPU 2、3 的 VM2（`--cpu_affinity 2,3,2,3`）启动时偶发卡死，约 1/500 到 1/800。
现场是 pCPU2 上的 guest 在 `csd_lock_wait` 里自旋，IF=1，VM2 的退出计数完全不动。

~~已知的一条线索：退出计数不动，说明 pCPU2 连时间片定时器的中断都没有收到。~~

> 更正（RED 调查，scope.md §1）：这条线索不成立。svm 上物理中断引起的 `SVM_EXIT_INTR` 不计入 `stats`（svm.c:636-639 只有 `sti; nop; cli`），时间片到期、队列里又没有别人时，pick 回来的还是同一个 vCPU，也不留计数。所以计数不动，既可能是没有 tick，也可能是有 tick 但队列为空。能区分两者的是每个 pCPU 的 `x86_ticks[]`，新的 `sched` 命令会打印它。

原来待区分的两种情况（审计后又加了 (c)(d)，见下面的判据表）：

1. 被等的 vCPU 是 BLOCKED，IPI 的唤醒丢了，队列是空的，所以没有时间片中断；
2. 被等的 vCPU 已经在队列里，但时间片定时器没有设上，或者设上后丢了。

## 做

1. **诊断命令**：hv shell 增加一个只读命令，打印每个 vCPU 的状态、所在 pCPU、是否在 run queue 里、是否有 pending 中断；再打印每个 pCPU 当前的 vCPU、队列内容、时间片 deadline 和定时器是否已设。
   - 沿用 `stats`、`vm_list` 的写法和命令表，不引入新抽象。
   - 只做采样，不拿可能被卡住的 pCPU 长期持有的锁。
2. **代码审计**：沿 `deliver_ipi` → `sched_wake` → 入队 → 设时间片这条路径，找能造成上面两种情况的窗口。
3. **复现**：用 xhlt 的 soak harness 循环跑 svm SHARE_DM，卡死时自动执行新命令。

## 时间盒与范围

- 复现最多用 D 上 4 小时。到时间还没有复现，就合入诊断命令和 harness 的 dump，卡死仍记为已知缺口。
- 找到根因并且修复是局部改动，就在本片修；需要改调度器设计的话，另开一片。

**设计模式**：命令表（已有）。

## 调查结论与决定（2026-12-23）

调查报告：rk3588-gates/sdump/red/scope.md。

- **没有复现**：svm SHARE_DM 启动 3000 次（2 个 slot，约 3.5 小时），卡死 0 次。加上之前的 800 次，约 3800 次只卡过 1 次。
- **根因未定**。读代码没有找到唤醒丢失或时间片丢失的窗口。
- **更正「问题」一节的线索**：svm 上的物理中断退出不计入 `stats`，所以退出计数不动，不能说明 pCPU2 没收到时间片中断。自旋的是 CPU2、等的是 CPU0，同样只是推断。
- **还有两个候选**：被等的 vCPU 处于 BLOCKED_IO，而 DM 的完成没有到（DM 一侧没有审完）；QEMU TCG 嵌套 SVM 丢了中断。
- **决定（时间盒到期）**：
  1. 合入只读的 `sched` 命令，两种架构都有。
  2. x86 gate 等 guest 启动超时时，除了已有的寄存器 dump，再自动取两次 `sched` 和 `info lapic`，完整写进日志。
  3. 卡死仍是已知缺口。再次出现时，按 scope.md §2 的判据表判读；判据表收进本 spec（见下一节）。
- 不加延时扩大窗口，因为没有足够强的候选。

## 判据表（按合入的 `sched` 实际打印的字段）

scope.md §2 的表是按原型写的，下面按合入的命令改过。两次 `sched` 相隔 3 秒，再加上 `info lapic`，都由 gate 在等 VM2 启动超时的时候自动采。

- **pCPU 行**：`pCPU p cur <vm.vcpu|-> idle 0/1 queue <按 pick 顺序|-> slice <us|late us|-> due 0/1 preempt 0/1 next <us|late us|-> ticks N`。
  - `slice -` 有两种可能：从没设过，或者已经到期。要看 `due` 和 `preempt` 来区分。
  - `ticks` 只有 x86 才有（`x86_ticks[]`）。arm64 不追加字段。
- **vCPU 行**：`vCPU v.i pCPU p <OFF|ON_PENDING|RUNNABLE|RUNNING|BLOCKED|BLOCKED_IO> queued 0/1 io <state> pending <vec|-1> if 0/1 nmi N init 0/1 sipi <vec|-1>`。
  - `io` 只有 DM 拉起的 VM 有。0 = PENDING，1 = COMPLETE，2 = PROCESSING，3 = FREE。
  - `pending` 往后的字段只有 x86 有，读法和 `x86_irq_wakeable` 一样。
- **更正**：scope.md 说新命令会打印 kick 数 `x86_kicks[]`。合入的版本没有这个字段，kick 数仍然只在 S5 关机时打印。

| 候选 | 能证实它的现场 | 能推翻它的现场 |
|---|---|---|
| (a) 唤醒丢失 | 被等的 vCPU 是 `BLOCKED`、`queued 0`，同时 `pending >= 0` 且 `if 1`（或者 `nmi` > 0、`init 1`）：有能接收的中断，却没有被唤醒 | 被等的 vCPU 是 `RUNNABLE`，并且在它那个 pCPU 的 `queue` 里 |
| (b) 时间片丢失 | 被等的 vCPU 在 `queue` 里；`slice late N` 越来越大，或者 `slice -` 但 `due 0 preempt 0`；`ticks` 不动；`info lapic` 里 LVTT 被屏蔽，或者既不在计数也没有挂起 | `ticks` 在涨，并且 `slice` 是正数 |
| (c) IO 完成丢失 | 被等的 vCPU 是 `BLOCKED_IO`，`io 0` 或 `io 2` | `io 3`（没有 IO 在等） |
| (d) QEMU 丢了中断请求 | `ticks` 在两次采样之间不动；`slice`/`next` 是 `late` 而且越来越大；`info lapic N` 显示 `current_count = 0`、`IRR 32`；QEMU 寄存器里这个 CPU 是 `HLT=1`、IF=1；往 VM 串口发一个换行（kick）之后就恢复 | `ticks` 在涨 |

## CPU 下线卡住：根因在 QEMU 9.2.4（2026-12-23）

详见 scope.md §6。

- 原型第一次跑 svm test-x86-dm 时，VM2 第二轮 CPU 下线卡住。用 gate 自己的 `cpu_hotplug` 循环，约 100 轮就能复现一次。
- **不是 5984c3db（HLT 改为 block）的回归**：撤掉那处改动的对照版本同样卡住；而且卡住的 pCPU 队列为空，两个版本走的是同一条路径。
- **根因**：QEMU 9.2.4 的 svm_helper.c:406 和 :830 修改 `interrupt_request` 时既不拿锁也不是原子操作，会冲掉另一个线程刚置的定时器中断请求。
  - 更正：只有 :406（`helper_vmrun`）是不持 BQL 的。:830 在 `do_vmexit` 里，而 `do_vmexit` 只经 `x86_cpu_do_interrupt`（seg_helper.c:120）进入，后者由 `cpu_handle_exception` 在 `bql_lock()` 里调用（accel/tcg/cpu-exec.c:751-752），所以 :830 本来就持 BQL。真正的竞争在 :406；补丁把 :830 也改成原子操作，只是无害的预防。
  - 现场：pCPU2 停在 hypervisor 的 idle `hlt`，IF=1，LAPIC 的 IRR 里挂着定时器向量，`ticks` 不再增加。
  - 往 VM2 串口发一个字符，IPI 到达后立刻恢复。
- **决定**：只给 D 上 gate 用的 QEMU 9.2.4 补这两处原子操作，做法和以前的 ignne 补丁一样，旧二进制留备份。
  - 不切到 11.1.4：test-x86-dm 在它上面还有未解决的 IOMMU 日志预算失败（见 docs/reports/2026-12-22-guest-test-layout.md）。
  - GitHub CI 和本机的 QEMU 不动。
  - 验收：`cpu_hotplug` 方式跑 600 轮，0 次卡住；未打补丁时预期约 6 次。
    - 2026-12-23 补，结果见「关卡② 结果」：打补丁后 600 轮 0 次。未打补丁的对照一共卡了 2 次，但每次对照遇到第一次卡住就停了，实际只跑了大约 160 轮。按这个速率，600 轮预期约 7 次，和原来估的 6 次相近。
- 启动卡死（hang 236）可能是同一个原因，但当时没有采 LAPIC 状态，不能确认，仍记为已知缺口。
  - 和 hotplug 卡住有一处不同：hotplug 卡住时，卡住的 pCPU 停在 hypervisor 的 idle `hlt` 里（`HLT=1`）；hang 236 里 pCPU2 却在 guest 里自旋（`HLT=0`），其余 pCPU 才在 idle 里。
  - 所以如果真是同一个竞争，丢的可能是 pCPU2 在跑 L2 时的定时器请求，hotplug 里没有观察到这种形态。
  - 这一处不同不一定排除这个竞争（**假设**，没有证据）：被等的 vCPU 可能在 pCPU3 上，pCPU3 当时正停在 hv idle 的 `hlt` 里（`HLT=1`），可能就是它丢了唤醒。VM2 的 vCPU1 和 vCPU3 都在 pCPU3 上。

## 关卡② 结果（feat ffc86820、test ef567dd7，develop 6147080f）

- **审查**：PASS with nits。M1–M3、N1–N4 都已并入（据协调者转述）。
- **D 上的 gate**（`rk3588-gates/sdump/gate/sum`）：
  - QEMU 按 `sum` 的顺序，在 b0ac6e0e 换装之后跑。
  - 下面每项都是 rc=0：
    - `make test` 1 次，58 个场景 ALL PASS；
    - `make test-linux` 1 次，`Linux XVM PASS`；
    - test-x86：svm 13/13、vmx 11/11；
    - test-x86-dm：svm 2 次、vmx 1 次，都是 `x86 DM PASS`；
    - test-x86-linux：svm、vmx 各 1 次，PASS。
  - **强制超时**（`forced-svm`）：在 ef567dd7 的临时副本里，让 `guest_up` 等一个永远不会出现的字符串。结果 rc=2，最后抛出的是原来那个 `TimeoutError`。dump 齐全：
    - `info registers -a`（4 个 CPU）；
    - 两次 `sched`，每次 4 行 pCPU、6 行 vCPU，格式和上面的一致；
    - 8 份 `info lapic`；
    - 没有 `no dump`。
- **本机**（`sum.local`）：host-test rc=0（98 行 PASS、0 行 FAIL、san=0）；五个 Python 自检 rc=0；两个提交的 commit-msg 检查 rc=0。
- **QEMU 补丁**（`hv-artifacts/qemu-ignne-fix/virqrace-svm-interrupt-request.patch`）：
  - `svm_helper.c:406`（`helper_vmrun`）的 `|= CPU_INTERRUPT_VIRQ` 改成 `qatomic_or`；
  - `:830`（`do_vmexit`）的 `&= ~CPU_INTERRUPT_VIRQ` 改成 `qatomic_and`。这一处本来就持 BQL，改它只是预防，竞争在 :406。
- **D 的二进制**：
  - 旧的是 `aac74195`，留成 `.pre-virqrace`。核对过，它的源码树正好是 pristine 9.2.4 加上 ignne-fix-only、h317、amdvi-busnum 三个补丁（`qemu/accounting.txt`）。
  - 新的是 `b0ac6e0e`，在同样三个补丁上再加这一个，源码树和旧的只差这两行。
- **hotplug 验收**（gate 自己的 `cpu_hotplug`，`gate/hp/`）：

| 运行 | QEMU | 轮数 | 卡住 |
|---|---|---|---|
| control-200a | aac74195 | 计划 200，卡住即停，约 146 | 1（第 458 条命令后），没留 LAPIC dump |
| control-200b | aac74195 | 计划 200，卡住即停，约 13 | 1（GATE_60 后）：`info lapic 2` 显示 LVTT 向量 32、`current_count 0`、`IRR 32`，4 个 CPU 都是 `HLT=1`、RFL=0x202，换行 kick 之后恢复（`GATE_61_END:0`） |
| patched-600 | b0ac6e0e | 600 | 0 |

  - control 用的 harness 树（`6f4cf4ef`）是测试先于 feat 的版本，还没有 `sched` 命令，所以 dump 里是 `Invalid command`。
  - 轮数是按 patched-600 折算的：600 轮共 1820 条命令，约 20 条准备命令，之后每轮 3 条。所以对照大约 160 轮卡了 2 次。
  - 把 RED 期间 gate 方式的数据（约 294 轮卡 3 次）合起来，9.2.4 上大约 450 轮卡了 5 次。按这个速率，600 轮一次都不卡的概率约 e^-6.6 ≈ 0.14%。这仍然是统计证据，不是证明。
- **启动 soak**（`gate/bsoak/`，QEMU b0ac6e0e）：svm SHARE_DM 启动 430 + 300 = 730 次，0 次卡死（`XSMP SVM: 430 runs, 430 up, 0 hung`、`300 runs, 300 up, 0 hung`）。
  - 这只是计数。按 hang 236 以来的速率（约 1/3800），730 次本来就预期不会卡，所以它不能说明 hang 236 是不是这个竞争。
- **已知缺口**：
  - 启动卡死没有确认是不是这个 QEMU 竞争，只是很可能吻合；
  - `remote-gate/rootfs-setup.sh`（2026-12-17 起）编译的是 QEMU 11.1.4，带 ignne、h317、amdvi-legacy-pt 三个补丁；VIRQ 的修复在 11.1.4 上游已经有了。所以用这个脚本重建 D 的容器，会把验证过的 9.2.4 gate QEMU 整个换成 11.1.4，而不是退回 `aac74195`。
    - 脚本没有改。把 gate 换到 11.1.4 是另一件事，被 test-x86-dm 的 IOMMU 日志预算失败挡着（docs/reports/2026-12-22-guest-test-layout.md）。
    - 离线核对过（据 `sum`）：pristine 9.2.4 依次打 ignne-fix-only、h317、amdvi-busnum、virqrace 都能干净打上，四个改动文件和 D 上 build-virqrace 的一致。
  - 本机和 GitHub CI 的 QEMU 都没动。

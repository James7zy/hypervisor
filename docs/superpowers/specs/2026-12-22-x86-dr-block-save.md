# x86 vCPU block 时保存调试寄存器：补上门禁覆盖

状态：完成（文档切片：结构上不可达，记为已知缺口）。Jira：HV-1（CPU 虚拟化）。只涉及 x86，SVM 和 VMX 两边都要覆盖。

## 背景

- 调试寄存器那一片（2026-12-22-x86-debug-regs）留下了一个已知缺口：`noblocksave` 变异体存活。这个变异体去掉的是 block 路径里的 `x86_dr_save`，即 svm.c 和 vmx.c 里 `vcpu_arch_block` 调用的那一次。
- 它能存活，是因为 stub 场景里从来没有出现过这样的顺序：一个 vCPU 写了 DR，接着进入 block（HLT），在它 block 期间另一个 VM 在同一个 pCPU 上运行并写了 DR，然后它被唤醒，再读回 DR。

## 设计（候选，由 RED 定）

1. **测试**：在 x86 stub 场景里构造上面这个顺序。
   - 优先复用现有共享 pCPU 的两个 VM 和时间片调度。
   - 第一个 VM 写一个特征值到 DR0，然后 HLT，靠定时器唤醒。
   - 另一个 VM 在同一个 pCPU 上写入不同的 DR0 值。
   - 第一个 VM 醒来后检查 DR0 仍然是自己的值，失败时记一个新的失败位。
2. 读代码看，develop 的实现应当是正确的，所以预计这一片只补测试。如果 RED 发现测试失败，就转成修复。

## 不做

- 懒切换（MOV-DR exiting）。
- 除 DR0 以外的寄存器。DR0–3 和 DR6 走的是同一条保存路径，测 DR0 一个就够了。

## 验证

- **RED**：`noblocksave` 变异体在 svm 和 vmx 上都必须被杀掉。
- **关卡②**：如果只补了测试，只跑受影响的 target，两个架构各跑 2 次，另加 host-test 和 self-test。

## RED 结论与决定（2026-12-22）

- **结论：stub 场景走不到 block 之后让出 pCPU 的那条路径，所以没有测试提交。**
- **路径**：`x86_exit_hlt` 在 pCPU 的运行队列不为空时 yield，走 put，put 会保存 DR；只有队列为空时才 block。调度切换时不会 put 一个处于 BLOCKED 的 prev，因为 block 那一步已经保存过了。`noblocksave` 只在这里看得出来。
- **为什么到不了**：同一个 pCPU 上的两个 vCPU X 和 Y，X 能 block，说明 Y 不在队列里。在 stub 场景里，Y 回到队列的方式只有两种：Service VM 的 START/RESUME，这两者会立刻把 Y 入队；或者 DM 完成 IO，可 DM 所在的就是已经 block 的 X。所以任何时候最多只有一个 vCPU 处于 BLOCKED，而它醒来时选中的是它自己（`v == prev`）。
- **为什么没有外部触发**：
  - stub VM 的内存从 16 MB 开始，用 SIPI 拉起的 AP 进不了实模式；
  - stub VM 的 `boot_len = 0`，0xCF9 不会触发 hypervisor 重启它。
- **探针**：在 D 上给 block 和切换加 printk，svm 和 vmx 的 test-x86 都通过。两边各有 7 次 block，都是 VM0 vCPU0：5 次在 irq 场景（irq.S 的定时器 HLT），2 次在 pt 和 pt-absent 场景（pt0.S 在 GUEST_DONE 之后的空闲 `hlt` 循环）；从 BLOCKED vCPU 切走的次数是 0。（核对日志后修正：原先写的是 7 次全部来自 irq.S。）日志在 rk3588-gates/xdrblk/red/probe-{svm,vmx}.log。
- **block 时的保存仍然需要**：Linux profile 里，Service VM 和 VM1 共用 pCPU {0,1}，block 之后由兄弟 vCPU 接着运行是常态，Linux gate 也确实走这条路径。只是 Linux gate 没有检查 DR。
- **决定：按范围锁，不扩大本片。** `noblocksave` 记为「stub 门禁结构上到达不了」的已知缺口，block 时的保存保留。
  - 什么情况下重新考虑：
    - stub VM 有了低端内存和 AP 支持（SIPI 加 16 位到 64 位的跳板）；
    - 或者 x86 Linux gate 加了一个会用 DR 的测试（ptrace/perf 硬件断点，sleep 之后检查），这需要换镜像。
- 本片只出一个 docs 提交：这份 spec，加上 debug-regs spec 里对应缺口的更新。

## 核对（2026-12-22）

- **探针**（`rk3588-gates/xdrblk/red/probe.diff`）：只加了 printk，三处。
  - svm.c 和 vmx.c 的 `vcpu_arch_block` 开头各打一行 `[probe] block VM%u vCPU%u`。
  - sched.c 在 `v != prev` 分支里，prev 的状态为 `VCPU_BLOCKED` 时打 `[probe] pCPU%u: VM%u vCPU%u runs, VM%u vCPU%u blocked`。这正是 `noblocksave` 唯一看得出来的那一步：BLOCKED 的 prev 在这里不做 put。
- **日志**（`probe-svm.log`、`probe-vmx.log`）：
  - svm 13 条 `x86 test: PASS`，vmx 11 条，都是 0 条 FAIL，rc=0。
  - `[probe] block VM0 vCPU0` 两边都恰好 7 行，没有其他 VM 或 vCPU 的 block 行。
    - svm：5 行在 `PASS irq.txt` 之前，1 行在 `PASS pt.txt` 之前，1 行在 `PASS pt-absent.txt` 之前。
    - vmx：同样是 irq、pt、pt-absent 三个场景里分别 5、1、1 行。
    - pt 那两次 block 之后紧跟 `qemu-system-x86_64: terminating on signal 15 … (timeout)`。也就是说，pt0 交了结果之后停在空闲 HLT 上，一直到这次运行结束。
  - `runs, VM… blocked` 两边都是 0 行。
- **读代码核对**：
  - `x86_exit_hlt` 在 `!sched_queue_empty()` 时 `sched_yield_cur()`，否则才调 `vcpu_arch_block`。
  - `sched.c` 在 `v != prev` 时只对 `VCPU_RUNNABLE` 和 `VCPU_BLOCKED_IO` 的 prev 做 `vcpu_arch_put`，注释写明 BLOCKED 已经保存过。
  - 这两点和上面的「路径」一致。
- 以下据协调者转述，我没有逐一核对：
  - Y 回到队列只有 START/RESUME 和 DM 完成 IO 两种方式；
  - stub VM 的 AP 进不了实模式，`boot_len = 0` 时 0xCF9 不触发重启；
  - Linux gate 里 block 之后由兄弟 vCPU 接着运行是常态。


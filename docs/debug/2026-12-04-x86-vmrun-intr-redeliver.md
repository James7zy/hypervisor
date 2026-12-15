# x86：VM2 在 hyper-trace 时崩在 ENTRY_TRAMPOLINE（QEMU 把 VMRUN 注入的中断又投递了一次）

**Linear**：H-317。**结论**：根因在 QEMU 9.2.4 的 TCG SVM 模拟，不在 hypervisor。`helper_vmrun`
处理 EVENTINJ 的 INTR 类型时，先把 `cs->exception_index` 设成向量号，再当场调用
`do_interrupt_x86_hardirq` 投递，投递完却不把它清回 -1。之后只要这个 vCPU 线程在别的事件清掉它之前
碰到一次 `exit_request`，`cpu_exec` 就把这个残留的“异常”再投递一次，而且不看 guest 的 IF。
中断从用户态进来时，第二次投递落在入口桩的第一条指令上：CPL 已是 0、`swapgs` 还没执行，
Linux 用用户的 GS 去读 per-CPU 变量，递归缺页，打穿 entry trampoline 栈的保护页。修复是 QEMU 里
一行 `cs->exception_index = -1;`，与 H-260 的 IGNNE 修复一起放进 gate 用的 QEMU。hypervisor 不改。
upstream master（2026-12-04）同一处仍未修。

## 现象

`make test-x86-linux` 跑到 GATE_68（Service VM 里 `hyper-trace`）时，DM 拉起的 VM2 的 Linux 崩溃，
gate 超时。12-04 develop 21a0e57 前后约 3 次里出现 2 次；同一天更早的几次合并都通过。

```
BUG: ENTRY_TRAMPOLINE stack guard page was hit at ...
Oops: stack guard page: 0000 [#1] PREEMPT SMP NOPTI
CPU: 1 UID: 0 PID: 215 Comm: sh
RIP: 0010:error_entry+0x10/0x170
```

调用栈最里面三帧（`fail-0f38a5e.log`）：

```
RIP: 0010:irqentry_enter+0xd           <- 第一次 %gs: 访问缺页，之后 exc_page_fault 里的 %gs: 访问一层层再缺页
 sysvec_apic_timer_interrupt+0xe
 asm_sysvec_apic_timer_interrupt+0x1a
RIP: 0010:asm_sysvec_apic_timer_interrupt+0x0   RSP: fffffe000003dfd8  EFLAGS: 00010046
RIP: 0033:0x57fa07                      RSP: 002b:00007ffe1d26ccd0  EFLAGS: 00010246
```

## 定位过程

1. **读栈**。用户态（CS 0x33，IF = 1）进来一次 0xEC（LOCAL_TIMER_VECTOR），CPU 换到 TSS.sp0，
   也就是 entry trampoline 栈：栈顶 `fffffe000003e000` 压 5 个字之后正好是 `fffffe000003dfd8`。
   紧接着在 `asm_sysvec_apic_timer_interrupt+0`、IF = 0、CS 0x10 上又进来一次 0xEC，RSP 没动。
   也就是说：**同一个向量连续投递两次，中间 guest 一条指令都没执行，第二次无视 IF = 0**。
   第二次看到的是 CPL 0，`error_entry` 不做 `swapgs`，GS 还是用户的（基址 0），`irqentry_enter`
   的 `%gs:` 读缺页；`exc_page_fault` 开头同样读 `%gs:`，于是递归，直到碰到保护页。
   两帧的 RFLAGS 都带 RF：QEMU 的 `do_interrupt64` 对所有非 INTn 的投递都置 RF，不说明问题。
2. **能无视 IF 投递的只有两条路**：hypervisor 写 EVENTINJ，或模拟器自己的异常路径。
   - `irq_flush` 只在 VMCB 里 RFLAGS.IF = 1、无中断影子、EVENTINJ 空闲时注入（`vlapic_flush`）；
   - EXITINTINFO 回注只在“投递途中退出”时有效，而 QEMU 在投递完成后会清掉 EVENTINJ.V，
     `#VMEXIT` 时把它拷进 EXITINTINFO，所以投递完成后的退出不会回注。
   - hypervisor 的 host 向量是 0x20 / 0x30–0x47 / 0xF0 / 0xFF，不会是 0xEC。
   这两条都不会产生“同一向量、IF = 0、背靠背”。
3. **读 QEMU**（`target/i386/tcg/sysemu/svm_helper.c`）。`helper_vmrun` 的 INTR 分支：

   ```c
   case SVM_EVTINJ_TYPE_INTR:
       cs->exception_index = vector;
       ...
       do_interrupt_x86_hardirq(env, vector, 1);   /* 当场投递 */
       break;                                      /* exception_index 仍是 vector */
   ```

   NMI / 异常 / 软中断三个分支都 `cpu_loop_exit()`，由 `cpu_handle_exception` 投递并清回 -1；
   只有 INTR 分支在 helper 里直接投递、留下了残值。`accel/tcg/cpu-exec.c` 的 `cpu_handle_interrupt`
   末尾：

   ```c
   if (qatomic_read(&cpu->exit_request) || ...) {
       qatomic_set(&cpu->exit_request, 0);
       if (cpu->exception_index == -1)
           cpu->exception_index = EXCP_INTERRUPT;
       return true;               /* 残值 0xEC 原样保留 */
   }
   ```

   回到外层循环，`cpu_handle_exception` 把 0xEC 当成待投递的异常，`x86_cpu_do_interrupt` →
   `do_interrupt_all(0xEC, is_int = 0, ...)`，不检查 IF。残值在下面任一事件之前一直有效：guest 自己
   触发异常、处理了一个真正的中断请求（`cpu_exec_interrupt` 返回 true 时清 -1）、`#VMEXIT`。
   `exit_request` 来自别的线程的 `qemu_cpu_kick`（`async_run_on_cpu`、TB 缓存满时的 `tb_flush` 等），
   与 guest 无关，所以是偶发的。
4. **为什么是 hyper-trace**。这一步 6 个 pCPU 都在频繁写 trace、Service VM 大量读写，QEMU 线程间的
   kick 多，命中窗口的概率高。窗口本身只要求“VMRUN 注入了中断、guest 还没执行完能清残值的事件”，
   与 VM2 无关，任何 VM 都可能中。中断从内核态进来时，第二次投递只是一次多余的定时器中断，
   通常不致命（vLAPIC 会多收一次 EOI）；只有从用户态进来、落在 `swapgs` 之前才会崩。

```mermaid
sequenceDiagram
    participant HV as hypervisor (pCPU5)
    participant Q as QEMU vCPU 线程 (helper_vmrun / cpu_exec)
    participant G as VM2 vCPU1 Linux
    participant O as 其他 QEMU 线程
    HV->>Q: EVENTINJ = 0xEC | V，VMRUN
    Q->>Q: exception_index = 0xEC
    Q->>G: do_interrupt_x86_hardirq(0xEC)：CPL3→0，换到 trampoline 栈，IF = 0
    Note over Q: exception_index 仍为 0xEC
    O->>Q: qemu_cpu_kick → exit_request = 1
    Q->>Q: cpu_handle_interrupt：exit_request，残值不是 -1，原样返回
    Q->>G: cpu_handle_exception：再投递 0xEC（不看 IF），RIP = 入口桩 +0，CPL 0
    G->>G: error_entry 不 swapgs → %gs: 读缺页 → 递归缺页 → 保护页
```

## 复现：人为制造 exit_request

在作业目录外的一份 QEMU 9.2.4 副本里（`hv-artifacts/h317/qemu-src`，分支 `detect`）加了两处、
都由环境变量控制的插桩：

- `x86_cpu_do_interrupt`：`exception_index >= 32` 且不是 INTn 时打印一行 `H317 stale redeliver`。
  正常路径里 32 以上的向量只会以 INTn 形式走到这里（`helper_vmrun` 对 32 以上的 EXEPT 直接报
  `SVM_EXIT_ERR`），所以每一行都是一次残值重投；
- `helper_vmrun` 的 INTR 分支：`H317_KICK=N` 时每第 N 次注入后置 `exit_request`，
  `H317_FIX=1` 时清回 -1（即修复）。

gate 流程与 hypervisor 都不变（develop 21a0e57），只换 QEMU：

| QEMU | 结果 |
|---|---|
| `H317_KICK=1`，不修 | 32 s 内 VM0 / VM1 都崩：同样的 `ENTRY_TRAMPOLINE stack guard page was hit`，`Kernel panic`；`H317 stale redeliver` 5148 行，全是 `vec=0xec`、`cpl=0`、`rip=ffffffff81801470`（`asm_sysvec_apic_timer_interrupt+0`） |
| `H317_KICK=1`，修 | gate 通过（241 s），0 行 |
| 不放大，不修（多线程 TCG） | gate 通过（235 s），0 行：这一次没有撞上窗口 |
| 不放大，不修，`-accel tcg,thread=single` | 36 s 内 87 行（多数 `vec=0xec`，也有 `0xfb`），gate 在 GATE_1 超时（stderr 的打印夹进了控制台输出，没有等到崩溃） |
| 不放大，修，`-accel tcg,thread=single` | 0 行；越过 GATE_68 的 `hyper-trace`，跑到 GATE_92（`od \| awk \| sort` 处理 trace）超时，没有 Oops / panic |

偶发变成了必现，现场和 gate 里抓到的一致。单线程 TCG 用周期性的 `exit_request` 在 vCPU 之间轮转，
不加任何放大就天然地大量命中，修复后归零。多线程下要靠别的线程恰好 kick，所以不放大的一次运行
没有命中，这与 gate 里“偶发”的观察一致。

## 修复

QEMU 一侧（`target/i386/tcg/sysemu/svm_helper.c`），补丁在 `hv-artifacts/h317/h317-qemu-vmrun-intr.patch`：

```c
             do_interrupt_x86_hardirq(env, vector, 1);
+            /* Delivered here, not by cpu_exec: a stale index would be
+             * delivered again at the next exit_request, whatever IF. */
+            cs->exception_index = -1;
             break;
```

gate 用的 QEMU 必须同时带 H-260 的 `cpu_clear_ignne` 修复和这一行（2026-12-16 起还要带 amd-iommu 过时总线号的修复，见 [2026-12-16-qemu-amdvi-stale-bus-num.md](2026-12-16-qemu-amdvi-stale-bus-num.md)；现在三个补丁与二进制都在 `hv-artifacts/qemu-ignne-fix/`）。两处都打好的二进制在
`hv-artifacts/h317/qemu-system-x86_64.fixed`，包装脚本在 `hv-artifacts/h317/bin-fixed/`，
用法与 `qemu-ignne-fix/bin` 相同（放在 `PATH` 最前面）。

没有采用的做法：
- **hypervisor 改用 V_IRQ（虚拟中断）注入**：QEMU 走 `cpu_exec_interrupt` 投递 V_IRQ，会清残值，
  能绕开。但这样要在退出时判断 V_IRQ 有没有被取走、把已 ack 的向量退回 IRR，改动整个注入模型，
  偏离 KVM（无 AVIC 时用 EVENTINJ）和 ACRN 的做法；而现在的写法在真实硬件上是对的。
- **EVENTINJ 改用 SOFT 类型**：走 `cpu_loop_exit` 不留残值，但软中断要检查门的 DPL，
  用户态时对 DPL 0 的门会 #GP，语义错误。
- **gate 失败就重跑**：会把真正的回归一起掩盖。

## 与 H-260 “未解决”一项的关系

H-260 记录过：`-accel tcg,thread=single` 下 guest 在 `exc_page_fault` 里 `%gs:` 递归缺页、
`ENTRY_TRAMPOLINE stack guard page was hit`，没有追查。单线程 TCG 用一个周期性的 kick 定时器在
vCPU 之间轮转，它就是通过 `exit_request` 实现的，命中这个窗口的机会多得多。在 `thread=single` 下
复跑（上表后两行）：不修时 36 s 内天然出现 87 次重投，修复后 0 次，并越过了原来崩溃的步骤。
修复后剩下的 GATE_92 超时没有 Oops，推测是单线程 TCG 太慢、超过了这一步的等待时间，没有验证；
gate 本来就不用单线程 TCG。

## 验收

develop 21a0e57，hypervisor 不改，`PATH` 最前面放 `hv-artifacts/h317/bin-fixed`：

- 放大器打开（`H317_KICK=1`）时修复前 32 s 必崩、修复后整个 gate 通过，这是修复有效的主要证据；
- `make test-x86-linux` 连续 5/5 通过。多线程下不放大时命中率本来就低（上表），这 5 次只说明修复
  没有带来回归，不能单独证明问题消失；
- `make test-x86` 9/9、`make test-x86-dm` 通过。

## 教训

- guest 栈上出现“同一向量、背靠背、第二次无视 IF”的两帧，先看 RSP：没动就说明中间一条指令都没
  执行，问题在投递路径（hypervisor 的注入或模拟器），不在 guest。
- QEMU 里在 helper 中“当场投递”而不走 `cpu_loop_exit` 的路径，要检查 `exception_index` 有没有清回 -1。
- 偶发、依赖别的线程时序的问题，找到让窗口必中的那个条件（这里是 `exit_request`），用环境变量
  控制的插桩去制造它；同一个开关再验证修复（H-289 的做法）。

# x86：INIT 风暴不能偷共享 pCPU 的时间，中断窗口一次只接一个中断

状态：完成。第一次评审未通过（M1：kick 排在设备向量前面），按第 5.2 节的次序修正后，第二次评审与共用门禁通过（第 9 节）。没有新 ABI、没有新 hypercall。
范围：x86（SVM 与 VMX）上由 guest 触发的 kick、posted-interrupt 通知、EL2 定时器向量和中断窗口。
基线：9ab0c9e6。来源：[kick-storm](2026-12-29-kick-storm.md) 第 5 节与 G1。
证据目录：`hv-artifacts/rk3588-gates/x86kick/arch/`。`proto-fix.patch` 是产品原型（5 个文件，+13/−7），`proto-scene.patch` 是测量用的原型树
（裸机场景 `xk/`、开关宏、窗口自检），`x86_vintr_test.c`、`irq_window_test.h` 是原型用例，`sum.py`、`fine.py` 汇总 `out/` 里的日志。

证据等级：**规范**＝手册；**复现**＝host 用例或 QEMU 跑出；**源码**＝只读代码；**推断**＝没有测。

## 1. 结论

| # | 问题 | 等级 | 裁定 |
|---|---|---|---|
| X1 | **INIT IPI 的 kick 不看目标是否在 guest 里**。兄弟 vCPU 循环发 INIT，目标已被换下（RUNNABLE）时，每个 INIT 都打断那个 pCPU 上别的 VM。受害 VM 不受打扰的时间只剩 4–14 %（VMX）、11–24 %（SVM）；修正后是 95 %（VMX）、72 % 以上（SVM，多数 90 % 左右） | 复现，两个后端 | 修，一行 |
| X2 | **中断窗口接完全部待决中断才关**。处理函数 `iretq` 恢复 IF = 1，下一个待决中断在 `cli` 之前就被取走 | 复现（确定性自检） | 修，一行 |
| X3 | **定时器向量 0x20 是所有向量里最低的**，待决的 kick（0xF0）、通知（0xF1）和直通 MSI（0x48–0x87）都排在它前面 | 规范；复现（自检） | 修，与 X2 同时做 |
| X5 | **只做 X2、X3 会让 kick 压住别的 VM 的设备中断**（评审 M1）。窗口一次一个之后，0xF0 的 kick 总排在 0x30–0x87 前面；兄弟 IPI 风暴不停，另一个 VM 的直通中断就一直待决，而它的 vCPU 正 BLOCKED 在等这个中断，时间片到期也换不到它 | 源码；替身测量（第 4 节“只改窗口”：排在 kick 之下的向量最长等 92 ms）；没有用真设备测 | 修：kick 改为最低的 0x20 |
| X4 | X2、X3 合起来让时间片到不了期 | **没有复现**：基线的时间片最长晚 3 ms，在噪声之内 | 见下 |

kick-storm 第 5 节有两处要订正：

- “K2 在 x86 上没有”**不对**。固定向量和 NMI 确实只 kick RUNNING 的目标，INIT 这条路漏了（X1）。这是本片唯一量得到的偷时间。
- “两样缺一不可”是对的，理由更强：**只改窗口会把 X4 变成真的**。SVM 上受害 VM 的份额掉到 45–77 %，最长停顿 92 ms；关掉 posted interrupt 的 VMX 上是 67–98 %、73 ms。
  基线没有事，是因为窗口接完所有中断时，只要有一次间隙定时器就顺带被接走。所以**先改向量（定时器和 kick 都改），后改窗口**，不能反过来单独合入。

X2、X3 单独看是加固：QEMU 上三个发送方没有把定时器压住。真机上处理函数多快、发送方多快都没有量（推断：不保证安全）。
保留它们，因为改动很小，窗口的上限不再取决于速率，也与 arm64 的规则一致。

## 2. 谁能造成

guest 的 IPI 都要先陷入，`deliver_ipi` / `startup_ipi` 再决定发不发物理中断（源码）：

| 来源 | 目标 RUNNING | 目标已换下（RUNNABLE、ON_PENDING、BLOCKED_IO） | 目标 BLOCKED |
|---|---|---|---|
| 固定、最低优先级（xAPIC MMIO、x2APIC ICR） | SVM、不开 PI 的 VMX：每个都 kick，不合并。开 PI：ON 由 0 变 1 才发一个通知 | 0（host 用例） | 能唤醒才唤醒一次，再睡要先轮到它跑 |
| 电平线（vIOAPIC） | kick | 0 | 同上 |
| NMI | 每个都 kick，PI 也一样 | 0（host 用例） | 唤醒一次 |
| **INIT** | kick | **基线：每个都 kick，不限次数（X1）** | 唤醒一次 |
| SIPI | 0 | 目标 OFF 时启动它，kick 一次；要再来一次须先 INIT，且目标跑到 | — |
| `SELF_IPI` | 0，发给自己 | — | — |

- 只要 VM 有两个 vCPU，且其中一个（不是 vCPU 0）与别的 VM 共用 pCPU，X1 就成立；不需要直通设备，也不需要特权接口。
- 攻击者可以一直打下去：目标轮到时取走 INIT 变成 OFF，兄弟再发一个 SIPI 就又排进队列。场景里每 16 个 INIT 配 1 个 SIPI。
- **TPR / CR8 与此无关**：guest 只能改虚拟 TPR（SVM `V_INTR_MASKING`，VMX TPR shadow 或 CR8 退出），物理 TPR 一直是 0（源码）。
- **APICv**：本工程的 ICR 写全部退出，所以有没有 APIC-register virtualization、VID 都不改变上表，只有 PI 改变“RUNNING”一列。
- **AVIC** 没有实现（`lapic.c` 注释）。做 AVIC 时 doorbell 发往 `is_running` 的 pCPU，要重新核对本节。
- **物理 NMI**：hypervisor 收到就报告并停机，本片不碰。guest 的 NMI IPI 变成普通 kick，不产生物理 NMI。
- **guest 的 LAPIC 定时器**：换下的 vCPU 的周期定时器仍在它的 pCPU 上到期，下限 500 µs，即每个 10 ms 时间片最多 20 次，有上限（ADR-0041）。

## 3. 手册的规则

- 待决向量里数值最大的先取；优先级类是 7:4 位，类内由 3:0 位决定，大者优先（SDM 卷 3 10.8.3；IRR 到 ISR 的分派在 10.8.4）。
  类只在“正在服务”时挡中断。这里每个处理函数都先 EOI 再返回，处理期间 IF = 0，没有嵌套，所以**定时器不必独占一个类，0xF2 就够**。
- AMD 的本地 APIC 用同样的规则（APM 卷 2 第 16 章；本次没有逐字核对）。QEMU 的 TCG 与 KVM 上自检都符合。
- `sti` 之后的一条指令内不接中断（SDM `STI`）；紧跟 `cli` 就一个都不接，所以窗口里要有 `nop` 或 `hlt`。`iretq` 没有这个影子，这就是 X2。
- posted interrupt（SDM 卷 3 29.6）：通知向量在 guest 里由 CPU 处理，不退出。它仍先经过 LAPIC 的优先级，所以 0xF1 也会排在 0x20 前面；发送方由 ON 位合并。
  - 通知排在设备前面不会饿死设备（推断）：ON 清掉以后才会有下一个，发送方还要再陷入一次；CPU 处理完通知，下一个指令边界就轮到设备。
- VMX 开 PI 时用 ack interrupt on exit：一次退出只取一个向量，不开窗口，所以 X2 只剩空闲窗口；X3 仍适用。
  - X5 在这里**基线就有**：NMI 开了 PI 也每个都 kick，一次退出取一个，kick 先走（源码，没有测）。kick 最低之后一并消除。
- SVM 的 `SVM_EXIT_INTR`、VMX 不开 PI 时的外部中断退出、空闲窗口都经过 X2 的窗口。

## 4. 测量（QEMU，D）

VM0 有 4 个 vCPU，在 pCPU0–3；VM1 的 2 个 vCPU 在 pCPU0、1。VM1 只读 TSC。每组六段，每段 450 ms（按 3 GHz 折算）：安静；3 个 vCPU 打 pCPU0（固定向量）；2 个打 pCPU0、1；
同样但发 NMI；2 个向 vCPU1 发 INIT（pCPU1）；安静。**无扰时间**＝两次读 TSC 相隔不到 0.5 µs 的时间之和 ÷ 段长。
INIT 段里 VM0 的 vCPU1 几乎不跑，VM1 独占 pCPU1，所以理想值接近 100 %，安静段是约 50 %。

INIT 段，pCPU1，VM1 的无扰时间（每格 SVM 8 组、VMX 6 组，`out/*-3.log`，没有剔除）：

| 构建 | SVM（TCG） | VMX，PI 开 | VMX，PI 关 |
|---|---|---|---|
| 基线 | 11.7–24.4 % | 4.2–13.5 % | 9.0–9.9 % |
| 只改向量（X3） | 14.9–22.5 % | 5.1–7.9 % | — |
| 只改窗口（X2） | 4.3–8.2 % | — | 9.0–11.1 % |
| 改向量和窗口 | 5.4–20.1 % | — | 8.9–10.5 % |
| 只改 INIT（X1） | 79.1–94.6 % | — | — |
| 全改 | 89.7–95.8 % | 95.4–95.8 % | 95.4–95.7 % |

固定向量与 NMI 三段，VM1 的时间份额（相对安静段）和最长停顿（正常约 10 ms，即对方的一个时间片），取两个 pCPU 里最差的：

| 构建 | SVM（TCG） | VMX，PI 开 | VMX，PI 关 |
|---|---|---|---|
| 基线 | ≥ 93 %，12.5 ms | ≥ 97 %，12.0 ms | ≥ 99 %，10.0 ms |
| 只改向量 | ≥ 97 %，15.2 ms | ≥ 98 %，10.0 ms | — |
| **只改窗口** | **45 %，91.8 ms** | — | **67 %，72.9 ms** |
| 改向量和窗口 | ≥ 98 %，11.0 ms | — | ≥ 99 %，10.1 ms |
| 全改 | ≥ 98 %，10.4 ms | ≥ 99 %，10.0 ms | ≥ 99 %，10.0 ms |

- SVM 上几毫秒的迟到是 TCG 与机器负载的噪声（只改向量也有 15.2 ms），不当作 X4 的证据。测量时另一个槽位有别的任务，D 的负载最高 5.4。
- 风暴确实在：每个发送方每段发出 SVM 4100–19600 个、VMX 18000–49000 个。
- 前一轮（`out/*-2.log`）结论相同，INIT 段基线 7.6–19.4 %、全改 72.0–96.1 %。那一轮的第二组少一个发送方，发送计数也没有打印，所以表里只用 `-3`。那一轮里基线 SVM 的最长停顿是 13.2 ms。
- “读 TSC 的次数”在 TCG 上摆动十几倍，不能用；“两次读之间不到 1 ms 就算自己跑到”看不见 INIT 风暴，因为每次只打断几微秒。所以用 0.5 µs 的门限。
- TCG 与嵌套 KVM 的时间不代表真机，这里只看会不会、和各修正的相对效果。

窗口自检（`irq_window_test.h`：关中断时让通知向量和定时器同时待决，再开一次窗口；每个构建、每个后端 3 次，结果都一致）：

| 构建 | 第一次窗口接了 | 判定 |
|---|---|---|
| 基线、只改向量 | 两个 | 失败 |
| 只改窗口 | 通知向量，定时器留着 | 失败 |
| 都改 | 定时器，另一个留给下一次窗口 | 通过 |

## 5. 设计

照 arm64 的形状，三处改动，都在 `arch/x86/common`：

**5.1 X1，`vintr.c` 的 `startup_ipi`**：INIT 的 kick 条件加上 `st == VCPU_RUNNING`，与 `deliver_ipi` 的固定向量和 NMI 一样。

不丢 INIT 的理由（Store-Load 配对，两边都是 locked 指令，在 x86 上是全屏障）：

```mermaid
sequenceDiagram
    participant S as 发送方 pCPU
    participant M as 内存
    participant T as 目标 pCPU（sched_loop）
    S->>M: xchg INIT_PEND
    S->>M: 读 state
    T->>M: cmpxchg state = RUNNING（LOAD）
    T->>M: x86_init_take 读 INIT_PEND
    Note over S,T: 至少一方看见对方：S 发 kick，或 T 进 guest 前自己取走
```

- RUNNABLE、ON_PENDING、BLOCKED_IO 再进 guest 都要先经过 LOAD，再到 `vcpu_arch_run` 开头的 `x86_init_take`。
- 判据用 `state == RUNNING`，不用 arm64 的 `cur_vcpu`：arm64 的 BLOCKED_IO 恢复时可能不经 `vgic_restore`，x86 每次进入都检查，没有这个问题；`deliver_ipi` 已经用它。
- BLOCKED（`sched_wake`）、OFF（`startup_word_take`）两支不变。

**5.2 X3 与 X5，向量次序**：定时器 0xF2 > 通知 0xF1 > MSI 0x48–0x87 > GSI 0x30–0x47 > **kick 0x20**。
改 `x86.h`、`entry.S` 的门与表、`cpu.c` 的静态断言（kick 小于 `X86_VEC_GSI`；MSI 的末尾小于 `X86_VEC_PI`；定时器大于 `X86_VEC_PI`，小于 `X86_VEC_SPURIOUS`）。

kick 可以最低，因为 x86 的 kick 不带数据（源码）：

- 每次退出都回到 `sched_loop`。暂停、重启、`x86_init_take`、`irq_flush` 都在再进 guest 之前重新检查，不看是谁引起的退出。处理函数里的 `sched_preempt_request` 只是提前，`sched_pause_safe_point` 会自己停下 RUNNING 的 vCPU。
- 所以设备或定时器先走，等于替 kick 完成了退出（唯一的例外是通知 0xF1：开 PI 时 CPU 在 guest 里处理它，不退出；ON 会合并，kick 随后就走）；kick 留在 IRR，只多一次退出。设备风暴能一直压住 kick，但压不住 kick 要办的事。
- 空闲时任何待决中断都结束 `hlt`，循环每圈重查队列与暂停。
- `smp.c` 等两个 kick 的握手数的是 `x86_kicks`；那时没有 guest，也没有绑定的设备，只会被定时器推迟。
- 定时器不会饿死 kick 或设备：时间片 10 ms 一次，其他 `hv_timer` 有各自的下限。

0x20 可用（源码）：两片 8259 全部屏蔽，向量仍在 BIOS 的位置，不在 0x20–0x2F；伪中断是 LAPIC 自己的 0xFF；定时器搬走后没有别的使用者。类 2 是外部中断能用的最低一类。

`tests/x86/pt_dma_test.h` 用 `X86_VEC_KICK` 发 MSI，数值自动跟着变；注释里写死的“data 0xF0, index 0xF0”要同改。

**5.3 X2，`cpu.c` 的 `x86_exception`**：向量 ≥ 32 处理完后清掉栈上 RFLAGS 的 IF。等于 arm64 `el2_irq_entry` 返回时保持屏蔽。

| 开中断的地方 | 清 IF 之后 |
|---|---|
| `svm.c`、`vmx.c` 的 `sti; nop; cli` | 接一个；还有待决的，下次进 guest 立刻退出，中间经过 `sched_loop` 的抢占与暂停检查 |
| `cpu_arch_idle` 加 `cpu_arch_irq_enable` | 一圈最多两个；剩下的让下一次 `hlt` 立刻返回 |
| `smp.c` 等两个 kick 的循环 | 每圈重新 `sti`，不变 |
| `lapic_timer_selftest` | 原来只 `sti` 一次。**把 `sti` 移进循环**，否则先来一个别的中断就误报失败 |
| `svm_run.S` 的 `clgi; sti; … cli; stgi` | GIF = 0，不经 IDT，不受影响 |
| `lapic_ipi` 的 `pushfq` / `popfq` | 调用时 IF = 0，不受影响 |

异常（向量 < 32）不改 IF。

**模式**：没有新结构。沿用已有的“发布待决、由拥有者在进入前消费”；不需要 Observer 或命令队列，也不加通用层钩子。

**放弃的做法**

| 做法 | 为什么不用 |
|---|---|
| 只改 X1 | 够消除量到的偷窃，但窗口的长度仍取决于对方的速率。X2、X3 约 10 行就去掉这个前提 |
| 只改窗口 | 造成 X4，见第 4 节 |
| 只改向量 | 窗口仍无上限，空闲时的暂停确认不受保护 |
| INIT 已待决就不再 kick | 目标换下时仍会漏一个；而且会吞掉给刚换入目标的那一个，要另外证明 |
| 定时器独占一个类 | 没有嵌套，类不起作用；0xF2 不用搬动 PI |
| kick 留在 0xF0（本文第一版） | X5 |
| kick 与设备同在一个类里 | 类内仍由低 4 位定先后，没有好处 |
| 用 TPR 在窗口里挡 kick | 多两次 LAPIC 写，还要处理空闲唤醒 |
| 合并 SVM 的固定向量 kick | 目标在 guest 里时花的是攻击者自己的时间片；与 kick-storm 第 4.3 节同理 |
| 给 INIT 限速 | 新策略，会误伤 CPU 热插拔 |

## 6. 验收

### 6.1 RED（一个测试提交）

| # | 用例 | 基线 | 原型 | 怎样会假通过；防法 |
|---|---|---|---|---|
| T1 | 新 `tests/host/x86_vintr_test.c`，链接真实的 `vintr.c`、`vlapic.c`、`vioapic.c`：固定、NMI、INIT × RUNNABLE、ON_PENDING、BLOCKED_IO，各发 20 次，kick 0 次 | **失败**：INIT 三种状态各 20 次 | 过 | 没有命中目标；同一用例断言 RUNNING 时 kick 1 次、BLOCKED 时唤醒 1 次 |
| T2 | 同上：INIT 之后目标可被唤醒，`x86_init_take` 取走它，变 OFF | 过 | 过 | — |
| T3 | `svm_x86_wx` 配置加窗口自检，`wx.txt` 加一行 `irq window: … PASS`，SVM 与 VMX 都跑 | **失败** | 过 | 没有真的同时待决。自检让定时器、通知、一个没有绑定的 MSI 槽位、kick **四个**同时待决，先等 IRR 里四位都置上，再逐次断言次序：定时器、通知、设备、kick |
| T4 | 新裸机场景 `kick`，接进 `test-x86`（SVM 与 VMX），见 6.2 | **失败**（见 6.2） | 过 | 没有风暴；断言每个发送方每段至少 1000 个 |

### 6.2 QEMU 场景

- 配置：`HV_GUEST=svm_kick` 已有（`vm_configs.c`）。SIPI 只能指到 1 MB 以下，而 x86 裸机 VM 的 RAM 从 16 MB 起，所以 x86 的 `board.h` 在 `CONFIG_SVM_KICK` 时把 RAM 改为 GPA 0 起 18 MB，
  VM0 放在 HPA 0x60000000。`vm_configs.c` 里 VM0 的 `ram_pa` 改用 `BOARD_SVM_RAM_PA`，缺省等于 `BOARD_SVM_MEM_BASE`，arm64 的值不变。
- 用例由 `proto-scene.patch` 的 `xk/kick.c`、`xk/ap.S` 整理，沿用 `boot.S`。一组七段：第 4 节的六段，在 INIT 段前加 PARKED（只发 INIT、不发 SIPI：vCPU1 停住，VM1 独占 pCPU1，另两个 pCPU 的退出与 INIT 段相同）。
- 判据：pCPU1 的无扰时间，INIT 段 ≥ PARKED 段的 **60 %**；每个发送方每段至少 1000 个。其余各段只打印。用同一组的 PARKED 作分母，去掉了机器快慢的影响，取代第一版的“绝对 50 %”。
- 不算数的组：安静段里 VM1 在任一 pCPU 的**时间份额**不在 40–60 %；或 PARKED 段份额低于 80 %、无扰时间低于 50 %。第一组好就通过，两组坏才失败，一好一坏看第三组。
- **门限不提到 70 %**（评审 m2）。`red/`、`green/` 里算数的组：基线 69 组最高 29.3 %，修好的 42 组最低 **75.6 %**（`red/kick-fix2-svm.log`；评审写的 79 % 漏了它）。
  60 % 离两边是 31 和 16 个百分点，70 % 离修好的只剩 6 个。机器忙时基线有 64 %，也有 120 %：挡住它们的是“不算数”的规则，提高门限挡不住。
- 不给“只改窗口”设时间判据：它在 VMX 上有时到 98 %，由 T3 确定性地杀。

### 6.3 变异

| 变异 | 由谁杀 | 结果 |
|---|---|---|
| INIT 总是 kick（基线） | T1、T4 | 已杀 |
| INIT 从不 kick | T1 | 已杀 |
| INIT 也 kick BLOCKED_IO | T1 | 已杀 |
| 固定向量不看状态就 kick | T1 | 已杀 |
| 只改向量；只改窗口 | T3 | 已杀，两个后端 |
| 定时器放在通知之下 | 静态断言 | 已杀（编译失败） |
| kick 留在 0xF0，其余全改 | 静态断言；放开断言后由 T3 | 已杀，两个后端 |
| `entry.S` 的字面量没有同改 | T3 | 已杀，两个后端 |

### 6.4 GREEN 与门禁

修正提交 3 个，各自能构建并通过 host-test，**顺序固定**：X1；向量（X3 与 X5 在同一个提交）；X2（含 `lapic_timer_selftest`）。kick 不能晚于窗口提交才移动。

- `make host-test`；`test-x86`、`test-x86-linux`、`test-x86-dm`，SVM 与 VMX 各一次；`test-soak`。
- `vm_configs.c` 是共用文件，加跑一次 `make test`。
- 降级路径跑一次 `X86=vmx test-x86-linux X86_VMX_OFF=posted-intr`：不开 PI 的 VMX 才走 X2 的退出窗口。
- RK3588：不适用，只改 x86。

结果见第 9 节。

## 7. 范围锁与时间盒

做：第 5 节的三处；T1–T4；第 8 节的参考页。
不做：arm64 的 vgic、gic、ptdev；`common/irq/ptdev.c`；下列缺口。过程中新发现的记为已知缺口。
时间盒：RED 与 GREEN 合计 1 天，到期未完成的记为已知缺口。若 T4 超时，先合 T1、T3 与三处修正。

已知缺口：

- G1 **直通 MSI 仍会打断别的 VM**（源码）。MSI 在 IOMMU 的中断重映射后按固定的主机向量送到绑定时目标 vCPU 的 pCPU，不看那里当前是谁；VT-d 没有用 posted 格式的 IRTE。
  MSI 当场 EOI，速率由设备决定，与 arm64 的 kick-storm G2 相同。arm64 已由 [MSI 风暴](2026-12-29-device-interrupt-storm.md) 限制；x86 的 `vm_arch_msi_settle` 是空的，仍是缺口（2026-12-29 已复现：受害 VM 应得约 50 %，SVM 上剩 0.4–0.9 %，VMX 上剩 20–22 %；修复搁置，见 [x86-device-storm](2026-12-29-x86-device-storm.md)）。本片之后它不能再压住定时器，每次窗口也只接一个。
  设备之间也有 X5 的关系：高槽位的 MSI 风暴可以压住别的 VM 低槽位的 MSI 和 GSI（源码，没有测）；次序解决不了，要限制设备的速率。
- G2 （已关闭，2026-12-29：[x86-device-storm](2026-12-29-x86-device-storm.md) 复现并修复，规则 6）**直通 INTx 可能不限次数**（源码，没有复现）。兄弟 vCPU 把 vIOAPIC 的 RTE 改成边沿再改回电平，会清掉 remote IRR 并走 `virq_eoi`，重新打开物理引脚；线一直为高时又来一个中断，送到 vCPU 0 的 pCPU。
  这是 arm64 [irq-steal](2026-12-29-irq-steal.md) S1、S2 的对应物，需要有直通 INTx。与 G1 一起处理。
- G3 **INIT / SIPI 各打印一行，没有限流**。攻击时每个时间片约两行，INIT 那行在共享的 pCPU 上打印。115200 波特的真串口上一行约 5 ms（推断），会偷走可观的时间。
  arm64 的 PSCI CPU_ON / CPU_OFF 也不限流。改法是用现成的 `vm_log_ok`，但门禁按行匹配 INIT / SIPI，两个架构应一起改。
- G4 换下的 vCPU 的周期 LAPIC 定时器每 500 µs 打断一次，有上限，按每次 1–2 µs 算约 0.4 %（推断）。
- G5 没有 x86 真机：X1 在真机上的比例、X4 会不会出现都没有量。X5 没有用真的直通设备测。
- G6 **INIT-SIPI-INIT 可能丢掉第二个 INIT**（复现，host 模型；`green/isi-loss.txt`）。它落在目标执行 `x86_init_take` 的途中时，AP 照样按前一个 SIPI 启动，而不是停下等 SIPI。
  基线与修正后都是 46677 种次序，不是本片引入的。只影响自己这样发的 VM。
- G7 **arm64 有 X5 的对应物**。kick（SGI 7）、SPI、LPI 同为 0xA0，一次异常只应答一个；同级谁先由实现决定，QEMU 取最小的 INTID，kick 总赢。
  本文写成后已在 QEMU 上复现，由单独的切片处理，写本文时还没有合入。RK3588 上没有单独量。
  不能照搬 x86 的改法：arm64 的中断多数直接回 guest，不经过 `sched_loop`；`vgic_flush`、重开 TWI、暂停检查只在 kick 分支里做，kick 降级后设备风暴会拖住它们。

## 8. 同时改的参考页

- `docs/reference/arch-hook-contract.md`：`cpu_arch_irq_enable()` 一行的“x86 会接完全部”改为一次一个；`cpu_arch_idle()` 一行的“随后的 `irq_enable` 只是空操作”改为“最多再接一个”；`cpu_arch_kick()` 一行写明 INIT 也只在目标 RUNNING 时 kick。
- `docs/reference/x86/architecture-x86.md`：posted interrupt 一段旁写明向量的次序（0xF2 定时器、0xF1 通知、0x30–0x87 设备、0x20 kick）和原因；INIT 的 kick 条件。
- `docs/adr/0041`：追加一行修订，“x86 的定时器向量现在是最低的”已不成立。
- `docs/adr/0009`：`test-x86` 多一个场景，`host-test` 多一个用例。
- kick-storm 第 5 节与 G1：订正“K2 在 x86 上没有”，指向本文。

## 9. 结果与关卡②裁定

提交：INIT e87d395c；向量 2c93c626；窗口 af8d0694；测试 0ff64773。

| 项 | 结果 |
|---|---|
| 评审 | 第一次 FAIL（M1，即 X5）；第二次 PASS。m1 记为 G6；m2 撤回，门限留在 60 %；m3 已改 6.2。新的 n1：`x86.h` 的注释与 2c93c626 的说明写“任何中断都让目标离开 guest”，对开 PI 时的 0xF1 不成立；没有害处，文档按 5.2 写，代码注释留到下次改这个文件时 |
| 共用门禁（0ff64773，D 上的 QEMU） | 全部 rc = 0：`test-x86`、`test-x86-linux`、`test-x86-dm`，SVM 与 VMX 各一次；VMX 关掉 posted interrupt 的 `test-x86-linux`；`make test`；`test-linux` 三次；`test-soak`。每个提交各自构建并通过 `host-test` |
| `kick` 场景，pCPU1 的无扰时间（‰） | SVM：INIT 段 857，PARKED 785；VMX：949，994。基线算数的组最高是 PARKED 的 29.3 % |
| 窗口自检 | 两个后端都依次接到定时器、通知、设备、kick |
| 变异（同一提交上重跑） | 6.3 的全杀。另有四个 host 变异活着：只看 `cur_vcpu` 等价；`no-take-when-OFF` 与 `latch-no-take` 互相掩护，一起去掉就失败；“已待决就不再 kick”不丢 INIT，只因要另外证明而不用 |

**没有验证**：x86 真机；X5 在真的直通设备与风暴下的延迟；APM 原文。

**裁定：通过，可以合入。** X1 在两个后端复现并消除；X2、X3、X5 的次序由静态断言和自检守住。剩下的缺口见第 7 节，都不是本片引入的。

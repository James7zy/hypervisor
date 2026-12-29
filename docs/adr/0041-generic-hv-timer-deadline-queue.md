# 通用 hv_timer：每 pCPU 一条截止时间队列，arch 只给 now / program

> **Status:** Accepted（架构师，2026-12-02；独立设计评审 approve with changes：3 major、6 minor，已并入）。**归属:** HV-047（[H-211](https://linear.app/jamestam/issue/H-211)），批次 AMD-Feasibility。
> **前提:** [[0032-multi-arch-targets-and-selection]]（三架构、编译期选择）、[[0033-generic-virq-core]]（通用层管“线”，arch 管控制器）。
> 本 ADR 只定模型与迁移计划，不写代码；AMD 的 vLAPIC timer（AMD-Core）与 ARM 的迁移（另开票）按它实现。

今天 hypervisor 自己的定时需求只有 arm64 在用，而且藏在 `arch/arm64/timer/vtimer.c` 里：每个 pCPU 一个 EL2 物理定时器
（CNTHP），`el2_timer_rearm` 是它的**唯一编程点**，取 `min(本 pCPU 的调度时间片截止, 本 pCPU 上被挡住的 vCPU 的 CNTV 截止)`——
后者每次重新编程都要扫描全部 VM × vCPU。ARM 的 guest 定时器由硬件转发，hypervisor 只在 vCPU 被挡住、换出时替它“看着”。
AMD 没有硬件转发的 guest 定时器（也没有 VMX preemption timer）：guest 的 LAPIC timer 必须由 hypervisor 用软件定时器模拟，
到点注入向量。Intel（移植 ACRN）同样用 ACRN 的 `hv_timer`（TSC-deadline）。没有一个通用的定时器队列，AMD 就只能在
`arch/x86` 里再造一套“唯一编程点 + 扫描”。

**Decision:** 通用层提供 ACRN 式的 `hv_timer`：每个 pCPU 一条按截止时间排序的队列，定时器是“截止时间 + 回调 + 参数”；
到期在该 pCPU 的定时器中断里按序回调，之后把物理定时器编程到队首。arch 只提供三个原语——`cpu_arch_now()`（单调计数）、
`cpu_arch_timer_freq()`（计数频率）、`cpu_arch_timer_program(deadline)`（编程本 pCPU 的物理定时器，`~0` 停止）。
`cpu_arch_timer_program` 仍是物理定时器的唯一写者，只由通用队列调用。

```mermaid
flowchart LR
    subgraph common["通用层（common/timer/hv_timer.c）"]
        Q["每 pCPU 队列<br/>按 deadline 排序"]
        ADD["hv_timer_add / del"]
        EXP["hv_timer_expire()<br/>到期回调 → 重新编程"]
    end
    subgraph users["使用者"]
        SCH["调度器时间片<br/>（每 pCPU 一个）"]
        WAKE["被挡住 vCPU 的唤醒<br/>（ARM：CNTV 截止）"]
        VLAPIC["vLAPIC timer<br/>（AMD / Intel）"]
    end
    subgraph arch["arch 原语"]
        NOW["cpu_arch_now"]
        PROG["cpu_arch_timer_program<br/>ARM：CNTHP；x86：TSC-deadline"]
        IRQ["物理定时器中断"]
    end
    SCH --> ADD
    WAKE --> ADD
    VLAPIC --> ADD
    ADD --> Q
    Q -->|"队首变了"| PROG
    IRQ --> EXP
    EXP --> Q
    EXP --> NOW
```

## 规则

1. **arch 原语**（编译期绑定的 `*_arch_*` 钩子，ADR-0015 / 0032）：

   | 原语 | ARM（arm64） | AMD（纸面） | Intel（移植 ACRN） |
   |---|---|---|---|
   | `u64 cpu_arch_now(void)` | `CNTPCT_EL0` | `rdtsc`（不变 TSC） | `rdtsc` |
   | `u64 cpu_arch_timer_freq(void)` | `CNTFRQ_EL0` | TSC 频率（CPUID / 校准） | 同 AMD |
   | `void cpu_arch_timer_program(u64 dl)` | `CNTHP_CVAL/CTL`（`~0`：`CTL = 0`） | LAPIC TSC-deadline（`IA32_TSC_DEADLINE`）；无则一次性模式换算（规则 6） | `IA32_TSC_DEADLINE` |
   | 物理定时器中断 → `hv_timer_expire()` | CNTHP PPI（INTID 26） | LAPIC timer 向量 | 同 AMD |

   三个原语都只作用于**调用者所在的 pCPU**；`program` 允许编程一个已经过去的截止时间（立即触发），与 ACRN 相同。
2. **定时器对象**：`struct hv_timer { u64 deadline; void (*fn)(struct hv_timer *t); 链表节点; u32 pcpu; }`，由使用者内嵌在自己的
   结构里（`container_of` 取回，不另带 `void *`）；`pcpu` 记它在哪条队列上（不在任何队列时为无效值）。只有一次性定时器；周期性由
   回调自己重新加（vLAPIC 周期模式就这样做），ponytail：周期性需求多了再加 `period`。
3. **队列**：每 pCPU 一条有序单链表，**每条一把自旋锁，关中断时持有**（与调度器的 `q_lock[]` 同一做法）：VM 的 reset / destroy 在
   Service VM 的 pCPU 上运行，必须能摘下另一个 pCPU 队列里的 vCPU 定时器——`cpu_arch_kick` 不带载荷，“让目标 pCPU 自己处理”做不到。
   - `hv_timer_add(t, pcpu, deadline)` 是**重新武装**：已在某条队列里就先摘下，再插入 `pcpu` 的队列；只在本 pCPU 调用（`pcpu` = 本
     pCPU），若成为队首则 `program`。时间片每次换入都重新武装（上一片可能还在队列里：vCPU 在到期前 WFI 让出），vCPU 挡住时也是
     重新武装（自己再次被选中的分支不经过 resume，不能指望别处先摘下）。
   - `hv_timer_del(t)` 可在**任意 pCPU** 调用：按 `t->pcpu` 取那条队列的锁摘下；**不重新编程**物理定时器——多出来的一次到期由
     `hv_timer_expire` 容忍（队首没到期就只重新编程），与 ACRN `del_timer` 相同。
   - ponytail：每 pCPU 的定时器数是“1 个时间片 + 至多 `NR_VMS × VCPUS_PER_VM` 个 vCPU 定时器”，有序链表 O(n) 插入足够；数量上百时
     改小顶堆。前提：pCPU 不下线（静态分区；有热插拔时先排空它的队列），vCPU 亲和是静态的（定时器不在队列之间迁移，除 destroy 后
     以不同亲和重新 create，那时旧定时器已被 destroy 摘下）。
4. **到期与回调的约定**：`hv_timer_expire()` 读一次 `now`，**每次都从队首取**（回调可能增删定时器）`deadline <= now` 的定时器、摘下、
   回调，最后按新队首 `program` 一次。回调在中断上下文、关中断下运行，**必须返回**、不得阻塞；需要切换 vCPU 的（时间片到期）只置
   标志，`hv_restore` 仍留在中断处理函数里、在优先级降低 / 停用之后、并仍以 `idle_window` 为条件（今天 `irq_handler.c` 的顺序）。
   CNTHP 是电平触发：重新编程必须在 EOI 之前。
5. **使用者与迁移（ARM 行为不变）**：
   - **时间片**：`tick_deadline[]` 换成每 pCPU 一个 `hv_timer`；`cpu_arch_timer_tick_arm` 改为通用的 `sched` 调用
     `hv_timer_add(&pcpu->slice, now + 时间片)`；回调置“该抢占”标志，由现有的 `vtimer_tick_expire` 路径消费。
   - **被挡住 vCPU 的唤醒**：vCPU 挡住（`vcpu_arch_block`）时先 `hv_timer_del`，CNTV 已使能、未屏蔽时再 `hv_timer_add`，截止时间就是
     今天 `bg_deadline` 算出的值（`cntvoff` 回绕的 ponytail 原样带过去）。回调 = `sched_wake(v)`（幂等）。被中断唤醒时不必摘下：留着的
     定时器到期时 `sched_wake` 空跑一次，下次挡住时被重新武装覆盖。`vcpu_arch_destroy` / `vcpu_arch_reset` 调 `hv_timer_del`（跨 pCPU，
     规则 3）。`el2_timer_rearm` 与它的全量扫描删掉。与今天的一个差别：仍是当前 vCPU 的被挡住者（今天的扫描排除它）也会武装 CNTHP，
     与它自己的 CNTV（PPI 27）各唤醒一次——`sched_wake` 幂等，无害，在迁移片②的报告里写明。
   - **CNTHP 的唯一编程点**变成 `cpu_arch_timer_program`，只有 `hv_timer.c` 调用。
   - 迁移分两片：① 通用队列 + arm64 原语 + 时间片迁过去。**扫描暂留**：arm64 的 `cpu_arch_timer_program(dl)` 在片①写
     `min(dl, 扫描结果)`，CNTHP 中断处理先 `hv_timer_expire` 再 `vtimer_bg_expire`，最后只编程一次、在 EOI 之前——否则加时间片时
     `program(队首)` 会冲掉后台截止时间（`el2_timer_rearm` 存在的理由）。② 唤醒迁过去，删扫描。每片都过 `make test`（ctxsw、preempt、
     vtimer、pause-timer，片②再加 lifecycle）与 `make test-linux`（双 VM 的 timer 计数、DM-003 的重启与关机），行为不变（片②的差别见上）。
6. **AMD / Intel 的用法**（纸面，AMD-Core / Intel-Core 实现）：vLAPIC 的一次性 / 周期 / TSC-deadline 模式都化成一个 `hv_timer`，
   回调走 **arch 内部的 vLAPIC LVT 投递**（ADR-0033 规则 3：LAPIC LVT 是 vCPU 本地的控制器行为，不走通用“线”，也不经
   `vcpu_arch_virq_raise`——那条路径收的是 virq 线号，不是向量）；vCPU 换出时定时器留在它亲和的 pCPU 队列里（与 ARM 的唤醒同一形态）。
   guest 的 TSC-deadline 要经 `TSC_OFFSET` 换算，与 `cntvoff` 有同样的回绕问题。AMD 没有 TSC-deadline 时的一次性模式回退：LAPIC
   定时器不以 TSC 频率计数，要单独校准；初值是相对量、写 0 会停表，已过期的截止时间要钳到 1。Intel 若用 VMX preemption timer 做
   时间片，那是 Intel arch 的内部选择，不改本 ADR 的接口。

## 设计模式

- **Command**：定时器就是“到期时执行的请求”（截止时间 + 回调），队列只排序、到期执行，不知道请求的含义——与 ACRN `hv_timer` 同形。
- **Bridge**（同 ADR-0033）：通用队列是抽象侧，三个 arch 原语是实现侧，编译期绑定，不用运行期 ops 表。
- 放弃：**Observer / 订阅表**（每个到期事件只有一个接收者，回调足够）；**全局一把锁的单队列**（跨 pCPU 争用，且 ARM 的
  CNTHP、x86 的 LAPIC timer 本来就是每 pCPU 的）。

## Considered Options

- **通用每 pCPU 队列 + 三个原语（选中）**：与 ACRN `hv_timer`（Intel 线要移植的代码）同构，AMD 的 vLAPIC timer 有现成的家；ARM 去掉
  每次重编程的全量扫描。代价：ARM 要迁移两片，期间 gate 证明行为不变。
- **保持现状，各 arch 自己维护唯一编程点**：否决。AMD 要重写一套 `el2_timer_rearm` + 扫描；扫描是 O(VM × vCPU)，VM 多了每次换入都在扫。
- **周期 tick（ACRN 早期的固定周期软件时钟）**：否决。空闲 pCPU 也被唤醒，且精度受 tick 限制；截止时间队列本来就是 one-shot 的。
- **x86 用 VMX preemption timer 代替软件队列**：只对 Intel 有效，AMD 没有，不能作为通用方案；作为 Intel arch 内部选择保留（规则 6）。

## Consequences

- AMD-Core 的 vLAPIC timer 依赖本 ADR（票面“AMD A2 的前置”）。
- ARM 的迁移需要另开两张票（HV-Extended 或随 AMD-Core 之前的批次），本 ADR 不改代码；在迁移完成前，`el2_timer_rearm` 仍是 arm64 的
  唯一编程点，`vtimer.h` 的注释照旧有效。
- `cpu_arch_timer_tick_arm`（x86 桩里已有占位）在迁移片①后由通用的时间片定时器取代。
- HV-048（[报告](../reports/2026-12-02-hv048-svm-spike.md)）：QEMU TCG 不支持 TSC-deadline，开发机上的 AMD 走的一定是 LAPIC 一次性模式回退；
  TSC-deadline 路径要真机验证。模型不变。
- **已知缺口**：只有一次性定时器（规则 2）；只能给本 pCPU 加定时器（摘下可以跨 pCPU，规则 3）；有序链表的 O(n)（规则 3）；
  pCPU 不下线、亲和静态的前提（规则 3）。

> **Amended 2026-12-02（HV-050 片①，[H-256](https://linear.app/jamestam/issue/H-256)）：实现时的四处偏离。**
> 1. `hv_timer_expire(pcpu)` 带参数：通用层不查本 pCPU，host-test 直接测；调用方传自己的。
> 2. `hv_timer_add` 在 t 成为新队首**或原来就是队首**时都编程（规则 3 只写“成为队首”）：队首被改晚也不留一次早到的中断。
>    不变式：编程值从不晚于真实队首；`del` 不编程只会多一次早到的中断。
> 3. CNTHP 处理顺序改为先唤醒背景 vCPU、再 `hv_timer_expire`（编程一次）、再消费时间片标志（规则 5 写的是先 expire）：
>    唯一一次编程发生在两件事都做完之后，扫描看不到刚唤醒的。
> 4. 片①里 `vm.c` 在 load / resume 后仍直接调 `el2_timer_rearm`（规则 1 说 `cpu_arch_timer_program` 是唯一写者、只由队列调用）：
>    它读的是队列记下的队首，到片②删扫描时一并收拢。x86 还没有原语（XL-019 交给本票的 x86 实现顺延到 HV-042/AMD）：
>    `hv_timer.o` 照常进通用对象表，`stub/hooks.c` 给 `cpu_arch_now` / `cpu_arch_timer_program` 空实现；x86 的
>    `cpu_arch_timer_tick_arm` 仍直接编程 LAPIC，时间片挪进 `sched.c`、删掉这个钩子随 HV-042/AMD。
>
> `hv_timer.h` 写明了片② 要依赖的两条：`del` 不等正在跑的回调，与属主 pCPU 上的 `add` 竞争时定时器最后是武装的（远端调用方先让
> 属主停下，reset / destroy 都在 quiesce 之后）；回调重新加自己要用晚于 `now` 的截止时间，否则同一次 expire 里再跑一次。

> **Amended 2026-12-02（HV-042/AMD 片 A，[H-257](https://linear.app/jamestam/issue/H-257)）：x86 原语与通用时间片。**
> x86 的三个原语实现了（`arch/x86/common/lapic.c`）：`rdtsc`；TSC 频率与 LAPIC 计数在同一个 PIT 窗口里校准；`program` 只用
> LAPIC 一次性模式（规则 1 / 6 的回退；有 TSC-deadline 的真机也一样，TSC-deadline 路径等真机验证），每次写 LVT。
> 规则 5 落地：时间片是 `sched.c` 里静态初始化的 `slice[NR_CPUS]`（不是 `pcpu->slice`：`struct percpu` 的大小与汇编偏移不动），
> 回调置标志，两个 arch 的定时器中断在 `hv_timer_expire` 之后用 `sched_slice_take` 消费；`cpu_arch_timer_tick_arm` 删掉。
> 上面 HV-050 修订第 4 条的 x86 部分与 Consequences 里“由通用的时间片定时器取代”就此完成。

> **Amended 2026-12-03（HV-051 片②，[H-259](https://linear.app/jamestam/issue/H-259)）：唤醒迁到队列，扫描删掉。**
> 1. 唤醒定时器放在 `vtimer.c` 的静态数组 `wake[NR_VMS][VCPUS_PER_VM]` 里，不放进 `struct vcpu_arch`：后者的汇编偏移有钉住测试，
>    x86 的 `lapic_timer[][]` 也是这个形状。回调由数组下标找回 vCPU，调 `sched_wake`。
> 2. `vtimer_wake_arm` 在 `vcpu_arch_block` 保存完影子寄存器之后调用：CNTV 使能且未屏蔽时 `hv_timer_add`，否则 `hv_timer_del`
>    （规则 5 写的是先 del 再 add；`add` 本身会先摘下，效果相同）。`cntvoff` 回绕的 ponytail 原样带过来。
> 3. `vcpu_arch_destroy` 与 `vcpu_arch_reset` 都调 `vtimer_wake_del`（vm_destroy、vm_reset 先 destroy 每个 vCPU，create 与
>    reset 再 reset vCPU0）。PSCI CPU_OFF / CPU_ON 和 guest 自己关机不摘：留下的定时器到期时 `sched_wake` 遇到的 vCPU 不是
>    BLOCKED，空跑一次；重新上线的 vCPU 下次挡住时 `add` 先把它摘下。
> 4. ARM 侧不需要 x86 那把锁：回调 `sched_wake` 只用一次从 BLOCKED 出发的比较交换改运行状态并入队，不碰 teardown 会重写的状态
>    （x86 的回调要改 vLAPIC）。与远端 reset / destroy 竞争时，要么 `vcpus_off` 的 OFF 覆盖它，要么它失败；队列里多出的一项由取队
>    时丢掉。中断注入的唤醒路径本来就有同样的竞争。
> 5. 删掉 `el2_timer_rearm`、`vtimer_bg_expire`、`bg_deadline` 与 `head_dl[]`；`vm.c` 的 load / resume 不再碰 CNTHP（切换 vCPU 不改变
>    队列）。`cpu_arch_timer_program` 成为 CNTHP 唯一的写者，片①修订第 4 条的偏离就此收拢。
> 6. 与以前的一个差别（规则 5 已预告）：仍是当前 vCPU 的被挡住者也在队列上，CNTV 的 PPI 27 和 CNTHP 各唤醒一次，`sched_wake` 幂等。
>    2026-12-28 补：它的 VM 暂停并确认之后，它不再是当前 vCPU，只有 CNTHP 唤醒它（ADR-0037 规则 6 的修订）。
>    这里说的是 CNTV 到期；手工置位的 PPI 27 没有截止时间，由阻塞后的重查和 ISENABLER0 负责（[lost-wakes](../superpowers/specs/2026-12-28-lost-wakes.md) F2）。

> 2026-12-23 补：有其他 vCPU 排队时，陷入的 WFI 只要这个 vCPU 有自己的唤醒源（VENG1、CNTV 使能且未屏蔽、PPI 未屏蔽）就 block，不再 yield。所以规则 5 的唤醒定时器（`vtimer_wake_arm`）现在也负责这种 WFI，不只是 CPU_SUSPEND 和独占时的 block（[arm-wfi-block](../superpowers/specs/2026-12-23-arm-wfi-block.md)）。
>
> 2026-12-28 订正：条件只剩 VENG1。CNTV 停着或屏蔽时 `vtimer_wake_arm` 不装定时器，这样的 WFI 由 SPI、SGI 或 LPI 叫醒；PPI 27 在 GICR 被关着时仍装（[wfx-exit-jump](../superpowers/specs/2026-12-28-wfx-exit-jump.md)）。
>
> 2026-12-29 补：规则 5 的唤醒截止时间是 CNTV 和 CNTP 中较早的一个，仍是每个 vCPU 一个定时器。CNTP 只在 PPI 30 于本 vCPU 的 `GICR_ISENABLER0` 里已使能时才算，不加 `cntvoff`；都没有就 `hv_timer_del`（[arm-guest-visible-gaps](../superpowers/specs/2026-12-29-arm-guest-visible-gaps.md)）。
>
> 2026-12-29 再补：arm64 的 CNTHP（PPI 26）物理优先级是 0x90，高于其他物理中断的 0xA0。规则 5 的时间片依赖它：同级时先取哪个由 GIC 决定，接连不断的 kick 会让定时器一直排不上。x86 的定时器向量现在是最低的，另开切片（[kick-storm](../superpowers/specs/2026-12-29-kick-storm.md) 第 5 节）。
>
> 2026-12-29 订正：x86 的定时器向量改为 0xF2，高于 kick、posted interrupt 通知和直通设备的向量，时间片同样依赖它；kick 改为 0x20，低于设备；中断窗口一次只接一个中断（[x86-kick-window](../superpowers/specs/2026-12-29-x86-kick-window.md)）。

## 分片与估计

本票：ADR，约半天（已在时间盒内）。ARM 迁移：片① 约 1 天、片② 约 1 天（另开票）。AMD / Intel 的使用随各自批次。

## HV-042/AMD 片 C 修订（2026-12-02）：AMD 的 vLAPIC 定时器

[片 C spec](../superpowers/specs/2026-12-02-hv042amd-c-lapic-timer-design.md) 落地了规则 6 的 AMD 用法，四处与原文不同或补充：

- **虚拟 LAPIC 定时器的时钟取 TSC 频率**（ACRN 同）：初值 × 分频就是 TSC 周期数，一次性与周期模式不用单独校准，也就没有“LAPIC 定时器
  不以 TSC 频率计数”的问题。物理 LAPIC 仍按片 A 的校准换算。
- **`TSC_OFFSET` 推迟**：guest TSC = host TSC，TSC-deadline 不换算。有了非零偏移（存取、要求 guest TSC 从 0 起）再做换算与回绕。
- **周期下限**：周期模式每次重新加不早于 500 µs（ACRN `MIN_TIMER_PERIOD_US`），否则 guest 能用极短周期淹没与其他 VM 共享的 pCPU。
  一次性与 TSC-deadline 每次武装都要 guest 退出一次，不设下限。
- **新约定（补规则 3 / `hv_timer.h`）**：回调若改其使用者的状态（vLAPIC 的截止时间与 IRR），使用者要有自己的锁挡远端拆除——暂停 /
  quiesce 停的是 vCPU，不停它 pCPU 的定时器中断，`hv_timer_del` 又不等正在跑的回调。回调持锁改状态、放锁后再 `sched_wake`；reset /
  destroy 持同一把锁 `del` 并清状态。ARM 的唤醒回调只调 `sched_wake`，不需要。

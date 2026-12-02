# HV-050：通用 hv_timer 队列与 ARM 迁移片① —— 设计

> 日期：2026-12-02。Linear [H-256](https://linear.app/jamestam/issue/H-256)（批次 AMD-Core）。按 [ADR-0041](../../adr/0041-generic-hv-timer-deadline-queue.md)
> 规则 2–5 的片①实现。时间盒：≤ 1 天（ADR-0041「分片与估计」）。风险等级 **R2**：EL2 中断路径与调度抢占，行为必须不变；
> 不碰二级页表与 guest 可控输入。

## 目标与范围

通用层有一条每 pCPU 的截止时间队列；arm64 的抢占时间片成为它的第一个用户，现有 gate 证明行为不变。AMD 的 vLAPIC timer
（HV-042/AMD）随后使用它。

**做**

1. `include/hv_timer.h` + `common/timer/hv_timer.c`：`struct hv_timer { deadline; fn; next; pcpu; }`（使用者内嵌，回调拿到
   定时器指针自己换算回宿主），`HV_TIMER_INIT(fn)`，`pcpu == HV_TIMER_IDLE` 表示不在任何队列。
   - `hv_timer_add(t, pcpu, deadline)`：重新武装——先摘下（在别的队列上就走 `del`；在本队列上就在同一把锁里摘，**摘之前**记下原队首），
     再按截止时间插入（相等截止时间排在已有的之后，先加先到期）；**t 是新队首，或原来就是队首**，就 `cpu_arch_timer_program(新队首)`
     （ADR 只写“成为队首”；原队首被改晚、让出队首也编程）。不变式：编程值从不晚于真实队首，`del` 不编程只会多一次早到的中断。
     片①里只有时间片一个定时器，所以每次 `tick_arm` 都编程，与今天无条件的 `el2_timer_rearm` 相同。调用方保证 `pcpu` 是自己所在的 pCPU。
   - `hv_timer_del(t)`：任意 pCPU；读 `t->pcpu`、取那条队列的锁、在锁内再确认后摘下；不重新编程（多出的一次到期由 expire 容忍）。
     不等属主 pCPU 上正在跑的回调；与属主上的 `add` 竞争时定时器最后是武装的。片①没有远端 `del`；片②的 reset / destroy 都在 quiesce
     之后，`sched_wake` 对非 BLOCKED 的 vCPU 空跑。两条写进 `hv_timer.h` 与 ADR 修订。
   - `hv_timer_expire(pcpu)`：读一次 `cpu_arch_now()`；每次在锁内从队首取一个 `deadline <= now` 的、摘下、**放锁后**回调（回调可以
     add / del，包括自己；重新加自己须用晚于 `cpu_arch_now()` 的截止时间，否则同一次 expire 里再跑一次，不晚于快照的会死循环——
     写进 `hv_timer.h`；ACRN 用 `MAX_TIMER_ACTIONS` 兜底，周期用户（HV-042/AMD 的 vLAPIC）出现时再定）；最后按队首（空则 `~0`）`program` 一次。**参数带 `pcpu`**（ADR 写的是无参）：通用层不必查本 pCPU，
     host-test 能直接测；调用方传自己的。
   - 锁：每 pCPU 一把 `spinlock`（与 `sched.c` 的 `q_lock[]` 同一做法；调用方都在 hypervisor 关中断上下文）。BSS 零就是
     `SPINLOCK_INIT`，队头 NULL 即空，不需要初始化函数。
2. `cpu.h` 加三个 arch 原语（ADR-0041 规则 1）：`cpu_arch_now`、`cpu_arch_timer_freq`、`cpu_arch_timer_program`，只作用于调用者
   所在 pCPU。arm64 实现在 `arch/arm64/timer/vtimer.c`：`CNTPCT_EL0`、`CNTFRQ_EL0`；`program(dl)` 记下本 pCPU 的队首
   `head_dl[me] = dl`，再调 `el2_timer_rearm()`——它写 `min(head_dl, 后台扫描)`（片①“扫描暂留”）。`el2_timer_rearm` 仍是
   `CNTHP_CVAL/CTL` 唯一的写者；`vm.c` 在 load / resume 后调它的两处不变。
3. **时间片迁过去**：`tick_deadline[]` 换成 `static struct hv_timer slice[NR_CPUS]`（`vtimer_init` 在启动 CPU 上一次初始化全部，
   同今天；`head_dl[]` 全部置 `~0`——BSS 零是立即触发的 CVAL，`vm.c` 的 rearm 在第一次 `program` 之前就会读它；`freq == 0` 的提前返回保留，
   否则 `add(now + 0)` 让每次进入 guest 都被抢占）。`cpu_arch_timer_tick_arm` = `hv_timer_add(&slice[me], me, now + freq × 时间片)`；回调置 `slice_due[me]`；
   `vtimer_tick_expire` 消费这个标志（不再自己比时间）。
4. **CNTHP 处理函数顺序**（`irq_handler.c`）：`vtimer_bg_expire()`（只唤醒到期的后台 vCPU，不再自己编程）→ `hv_timer_expire(me)`
   （到期回调，最后编程一次：`min(新队首, 扫描)`，扫描已看不到刚唤醒的）→ `tick = vtimer_tick_expire()` → EOI（降优先级 + 停用）→
   与今天相同的 `idle_window` 判断与 `hv_restore`。重新编程仍在 EOI 之前（电平触发）。ADR 写的是先 expire 再后台唤醒、最后编程一次；
   换成先唤醒，是为了让唯一一次编程发生在两件事都做完之后。
5. **x86 暂不接**：`hv_timer.o` 进通用对象表（`hypervisor/Makefile`），x86 的 `stub/hooks.c` 给 `cpu_arch_now`（返回 0）与
   `cpu_arch_timer_program`（空）——ADR-0015 的桩做法，`test-x86-stub` 照样用 x86 的编译选项检查通用代码；`cpu_arch_timer_freq`
   还没有通用调用方，不进桩。x86 的 `cpu_arch_timer_tick_arm` 仍直接编程 LAPIC 一次性定时器。三个原语的 x86 实现（`rdtsc`、TSC 频率
   校准、LAPIC 一次性模式换算，ADR-0041 规则 6）是 HV-042/AMD 的第一步。XL-019 spec（范围决定 6）原把它们交给本票，这里顺延，
   作为范围决定记入 H-256 与 HV-042/AMD（H-257）的 Linear 评论。
   因此 ADR 规则 5 里“`cpu_arch_timer_tick_arm` 改为通用 `sched` 的 `hv_timer_add`”推迟到两个 arch 都有原语时（x86 接上后
   时间片定时器从 `vtimer.c` 挪进 `sched.c`，钩子删掉）——片①只换 arm64 钩子的内部。记入 ADR-0041 修订。

**不做**：片②（被挡住 vCPU 的唤醒迁进队列、删扫描、`vcpu_arch_destroy / reset` 调 `hv_timer_del`，HV-051）；x86 原语
（HV-042/AMD）；周期定时器、跨 pCPU 的 add、小顶堆（ADR-0041 已知缺口）。

## 设计

```mermaid
sequenceDiagram
    participant S as sched_loop（pCPU p）
    participant V as arm64 vtimer.c
    participant Q as common/timer/hv_timer.c
    participant H as CNTHP（PPI 26）
    S->>V: cpu_arch_timer_tick_arm()
    V->>Q: hv_timer_add(&slice[p], p, now + 10 ms)
    Q->>V: 队首变了 → cpu_arch_timer_program(dl)
    V->>H: el2_timer_rearm(): CVAL = min(head_dl[p], 后台扫描)
    H-->>V: 中断（irq_handler.c）
    V->>V: vtimer_bg_expire()：唤醒到期的后台 vCPU
    V->>Q: hv_timer_expire(p)
    Q->>V: slice_fire → slice_due[p] = true
    Q->>V: cpu_arch_timer_program(新队首或 ~0)
    V->>V: vtimer_tick_expire() 消费 slice_due → EOI → sched_preempt_request + hv_restore
```

```mermaid
classDiagram
    class hv_timer {
        u64 deadline
        fn(hv_timer*)
        hv_timer* next
        u32 pcpu
    }
    class hv_timer_c["common/timer/hv_timer.c"] {
        hv_timer* head[NR_CPUS]
        spinlock lock[NR_CPUS]
        hv_timer_add(t, pcpu, dl)
        hv_timer_del(t)
        hv_timer_expire(pcpu)
    }
    class vtimer_c["arch/arm64/timer/vtimer.c"] {
        hv_timer slice[NR_CPUS]
        u64 head_dl[NR_CPUS]
        cpu_arch_now / timer_freq / timer_program
        el2_timer_rearm()（唯一写 CNTHP）
    }
    hv_timer_c --> hv_timer : 排序、到期回调
    vtimer_c --> hv_timer_c : add / expire
    hv_timer_c ..> vtimer_c : cpu_arch_now / cpu_arch_timer_program
```

## 设计模式检查（GoF）

- **Command**（ADR-0041）：定时器 = 截止时间 + 回调，队列不知道含义。
- **Bridge**（ADR-0041 / 0033）：通用队列与三个 arch 原语，编译期绑定，不用运行期 ops 表。
- 放弃：给时间片单独留一个“到期即抢占”的特殊通道（时间片就是普通定时器，回调只置标志）。

## 测试

- **host-test `hv_timer_test`**（打桩 `cpu_arch_now` 与 `cpu_arch_timer_program`，记录每次编程）：乱序插入按截止时间到期，相等截止
  时间先加先到期；重新 add 会移动（含改晚后让出队首）且队首变了才编程；两条队列互不影响；`del` 另一个 pCPU 的队列不编程（单线程测，真正并发的竞争靠评审），`del` 不在
  队列里的定时器无事；`expire` 只回调到期的、空了编程 `~0`、没到期只编程队首；回调里重新 add 自己（周期用法）、回调里 del 另一个；回调推进了时钟，第二个定时器等下一次 expire（每次只读一次时钟）。
- **QEMU（不变）**：`make test`（4 项静态检查 + 11 个场景，含 ctxsw、preempt、vtimer、pause-timer）；`make test-linux` 跑三次
  （双 VM 的定时器计数；R2 中断路径，竞争表现为偶发失败）。
- **变异**（每个写明预期由谁抓住）：
  - 插入不排序 → 只有 host-test（片①只有一个定时器）；
  - `add` 不编程 → host-test 与 QEMU preempt；`expire` 不编程 → 只有 host-test（QEMU 存活：时间片到期后 `sched_loop` 马上经
    `tick_arm` 重新编程，电平触发的重复中断在那之前被抢占路径吞掉）；相等截止时间后加先到、不在摘下前记原队首 → host-test；
  - `vtimer_tick_expire` 在 `hv_timer_expire` 之前调用 → QEMU 的 preempt / ctxsw（标志在读之后才置，队列空了、CNTHP 停掉，抢占丢失）；
  - `slice_fire` 不置标志 → 同上；
  - `vtimer_tick_expire` 不清标志 → 预计**存活**：卡住的标志只在背景唤醒的 CNTHP 中断上多抢占一次，时间片到期本来就抢占。
  - **结果**（2026-12-02，`test-qemu-preempt` + `test-qemu-ctxsw`，基线两项都过）：`add` 不编程、先消费再 expire、`slice_fire` 不置标志
    → preempt 失败；`expire` 不编程、不清标志 → 存活（如上预期）；ctxsw 对五个都不敏感（它不依赖时间片）。host-test 抓住
    `expire` 不编程、`add` 不编程、不排序、相等后加先到、不记原队首。

## 已知限制

- x86 的三个原语是桩（范围决定 5）。
- 回调重新加自己的截止时间不晚于 `now` 会在同一次 expire 里循环（范围决定 1）。
- 片②之前，CNTHP 的值仍是 `min(队首, 扫描)`，ADR-0041 的“每次重编程都扫描”还在。

## 验收

host-test 绿（含 `hv_timer_test`）；`make test` rc = 0（只有已知的 pause-fault FAIL 行）；`make test-linux` 三次绿；`check-arch-boundary`、
`test-x86-stub`、`test-x86` 不变绿。

## 文档影响

- ADR-0041：片①修订（四处偏离 + `hv_timer.h` 的两条约定）。
- `docs/reference/arch-hook-contract.md`：三个原语的新行（24 → 27 个钩子），`cpu_arch_timer_tick_arm` 的 ARM 列。
- `docs/reference/arm/current-architecture.md`：片 D 说明后加 HV-050 修订，`cpu.h` 钩子列表，模块图加 `common/timer`。
- 代码注释：`vtimer.h`（`el2_timer_rearm` 读队首、`vtimer_bg_expire` 不再编程、`vtimer_tick_expire` 消费标志）、`irq_handler.c` 的
  CNTHP 分支、`cpu.h` 的 `cpu_arch_timer_tick_arm` 与三个原语。
- Linear：H-256 评论记下处理顺序与 ADR 相反、x86 原语顺延；H-257（HV-042/AMD）评论记下它接手 x86 原语与时间片挪进 `sched.c`。

## 关卡① 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 2 major / 6 minor / 2 nit，全部处理：

1. 没有文档影响清单，ADR 修订只覆盖一处偏离 → 加“文档影响”；ADR-0041 修订写全四处；Linear 评论。
2. 变异清单没测处理顺序，“不清标志”的预测不对 → 加“先消费再 expire”“`slice_fire` 不置标志”，每条写明由谁抓，“不清标志”预计存活。
3. 两处 ARM 不变点没写：`head_dl` 初值 `~0`、`freq == 0` 提前返回 → 范围决定 3。
4. “队首变了”不精确 → 定义为“t 是新队首或原队首”，写出不变式；代码在摘下前记原队首（评审指出的草稿缺陷已改）。
5. 回调重新加自己的截止时间不晚于 `now` 会循环 → 写进 `hv_timer.h`，host-test 的周期用例改用 `now + 100`。
6. `del` 的约定（不等回调、与 add 竞争）→ 写进 `hv_timer.h` 与 ADR 修订。
7. 公共对象放进 arm64 对象表不合 ADR-0015 的桩做法；XL-019 交来的 x86 原语顺延没记 → 改成通用对象表 + x86 桩；记入 Linear。
8. 验收与票面不符 → `make test-linux` 跑三次（票面写的“32 项”是旧数，今天的 `make test` 是 4 + 11）。
9. `unlink` 写 `pcpu` 用普通存储 → 改 `__atomic_store_n`。
10. `cpu_arch_timer_freq` 还没有通用调用方 → `cpu.h` 注释写明，桩不提供。

## 关卡② 评审（2026-12-02，独立评审，approve）

0 blocker / 0 major / 3 minor / 4 nit，全部处理，没有逻辑改动：

1. `vtimer_init` 注释说“幂等”，重跑会弄坏排队中的时间片 → 改成“启动 CPU 上一次、在任何 add 之前”。
2. `hv_timer_add` 说“先从任何队列摘下”，跨队列移动在属主回调同时重新加时不安全 → 头文件写明前提：别的队列的属主已停下（同 `del`）。
3. 测试空洞：每次 expire 只读一次时钟没测 → 加“回调推进时钟”用例；`del` 的锁内复查单线程测不到 → spec 与测试注释写明靠评审。
4. `bg_deadline` 上方注释仍说 slice D 的 tick → 改为队首。
5. `cpu.h` 注释：x86 的 freq 没有桩 → 写明“now、program 是桩，freq 没有”。
6. “27 个钩子”与 x86 链接只有 26 个 → 契约表开头注明 `cpu_arch_timer_freq` 例外。
7. Makefile 依赖漏了 `percpu.h` → 补上；`unlink` 里 `t->next = NULL` 是死存储，保留（无害）。

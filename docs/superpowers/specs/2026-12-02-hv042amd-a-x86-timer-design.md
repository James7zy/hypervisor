# HV-042/AMD 片 A：x86 的 hv_timer 原语与通用时间片 —— 设计

> 日期：2026-12-02。Linear [H-257](https://linear.app/jamestam/issue/H-257)（HV-042/AMD，批次 AMD-Core）。
> 前置：HV-050（`1d69f3a`，ADR-0041 片①，把 x86 原语与“时间片挪进 `sched.c`”交给本票）、XL-019（物理 LAPIC、PIT 校准）。
> 风险等级 **R2**：两个 arch 的抢占时间片路径都动，行为须不变；不碰 guest 可控输入。

## HV-042/AMD 的分片与时间盒

票面内容（vLAPIC、vIOAPIC、flush / sync、vLAPIC timer）加上 HV-050 交来的原语，按依赖切四片，每片独立过两道关卡：

| 片 | 内容 | 估计 |
|---|---|---|
| **A（本文）** | x86 的 `cpu_arch_now / timer_freq / timer_program`；时间片定时器挪进 `sched.c`，删 `cpu_arch_timer_tick_arm` | 0.5 天 |
| B1 | vLAPIC 寄存器模型（IRR / ISR / TPR / PPR、EOI、SVR）、xAPIC MMIO（HV-053 解码）；arch 内部的“收下一个向量”（置 IRR + kick），自 IPI 用它；flush（`V_IRQ` / `V_INTR_VECTOR` / `V_INTR_PRIO`，`EVENTINJ` 前先查 RFLAGS.IF 与中断影子，不可投开 VINTR 窗口）与 sync（`EXITINTINFO` 重投、读回 `V_IRQ` 是否被收下）；`V_INTR_MASKING` 下 guest 的 CR8 落在 `V_TPR`，与 vLAPIC TPR 同步；host-test（优先级、EOI、flush 的 IF / 影子判定）与 guest 载荷（IF = 0 不注入、开中断后注入一次）。**落地**见 [B1 spec](2026-12-02-hv042amd-b1-vlapic-design.md)：只用 EVENTINJ，不读回 `V_IRQ`；远端收下 + 唤醒顺序移给 C / B2 | 1 天 |
| B2 | x2APIC（MSR，`IA32_APIC_BASE` 切换、CPUID.1 ECX[21]）、ICR（vCPU 间 IPI）。落地见 [片 B2 spec](2026-12-02-hv042amd-b2-x2apic-ipi-design.md)：INIT / SIPI（AP 启动）移给 HV-054 | 0.5 天 |
| C | vLAPIC timer（一次性 / 周期 / TSC-deadline）挂 hv_timer，`TSC_OFFSET`；guest 载荷收到定时器中断。**落地**见 [C spec](2026-12-02-hv042amd-c-lapic-timer-design.md)：`TSC_OFFSET` 收窄（guest TSC = host TSC）；周期下限 500 µs；每 vCPU 定时器锁挡远端拆除 | 0.5 天 |
| D | vIOAPIC（RTE、`vm_arch_virq_route`、电平线 EOI → `virq_eoi`）；`vcpu_arch_virq_raise` = 查 RTE 得向量 + B1 的“收下”（ADR-0033 AMD 列：raise 收的是线号，向量要 RTE，所以在 D 不在 B）；16550 的线 4 因此可认领；guest 载荷收到 vIOAPIC 线中断。落地见 [片 D spec](2026-12-02-hv042amd-d-vioapic-design.md)：vIOAPIC 挂 MMIO 总线，route 只判可路由 | 1 天 |

**时间盒**：合计 ≤ 3.5 天（HV-048 至 HV-050 在 12-01 / 12-02 都是几小时一张的节奏）。本票不是里程碑前置（只有片 A 是 HV-050 交来的
前置），而是 H-258（HV-054，Linux 引导）要的核心件：H-258 至少要 B1、B2、C（Linux 的 LAPIC timer 与 IPI）；D 在 Linux 串口走中断
时需要（轮询模式可先不用）。到期未完：在 Linear 上记一次重新规划（剩下的片、对 H-258 的影响），不悄悄丢掉。

**不在本票**：物理 IRQ 4 经物理 IOAPIC 送给 hypervisor 自己的控制台（`lapic.c` 的注释原说随本票）——本票只做虚拟 IOAPIC；物理线的
编程随 AMD-Passthrough（它本来就要编程物理线），控制台输入继续由 pCPU0 的定时器轮询。范围决定，记入 H-257。

## 片 A 的目标与范围

**做**

1. **x86 原语**（`arch/x86/common/lapic.c`，ADR-0041 规则 1 / 6）：
   - `cpu_arch_now()` = `rdtsc`（QEMU 与 AMD Zen 都是不变 TSC）。
   - `cpu_arch_timer_freq()` = TSC 频率：`lapic_timer_calibrate` 在同一次 10 ms PIT 等待里同时量 TSC 与 LAPIC 计数（`tsc_per_ms`）。
   - `cpu_arch_timer_program(dl)`：`~0` → 停表（`TMR_INIT = 0`）；否则把 `dl - now`（已过去取 0）从 TSC 计数换成 LAPIC 计数：
     纯函数 `lapic_tsc_to_count`（`x86.h`，host-test），超出 32 位的直接给 `0xFFFFFFFF`（先比较再乘，不溢出；提前到点由
     `hv_timer_expire` 重新编程），算出 0 给 1（0 会停表）。**每次都写 LVT**（一次性、不屏蔽、向量 0x20）再写 `TMR_INIT`：
     `lapic_enable` 让每个 AP 的 LVT 屏蔽，只有 BSP 的自检解开过——只写 `TMR_INIT` 的话 pCPU1 起没有抢占，而 lifecycle 都在 pCPU0 上，
     `test-x86` 抓不到。
   - 校准失败（LAPIC 计数为 0）：`freq` 返回 0，`sched_loop` 不武装时间片（同 arm64 的 `freq == 0`）；`program` 不做除法。
   - TSC：截止时间只在同一个核上比较（add / expire 只在队列自己的 pCPU，`del` 不看截止时间，亲和静态），所以核之间不必同步；
     速率须不变——CPUID 80000007h EDX[8] 不置位时启动打印一行警告（`ponytail:` 注记：那种主机改用 HPET；vCPU 迁移或远端 add 出现前
     先同步 TSC）。TCG 没有 TSC-deadline（HV-048），所以
     只做一次性模式；有 TSC-deadline 的真机路径等真机验证（ADR-0041 Consequences）。
   - 定时器中断（`x86_irq` 的 `X86_VEC_TIMER`）：`hv_timer_expire(me)`，再按“时间片用完了吗”决定 `sched_preempt_request`
     （今天是**每次**定时器中断都抢占：LAPIC 只由时间片武装、一次性，所以等价——唯一的例外是自检的那次中断留下一个无害的
     `preempt_req[0]`，现在没了；之后有了 vLAPIC timer 就不等价了）。标志先消费、再看 `idle_window`，同 arm64。pCPU0 的串口轮询照旧。
   - `stub/hooks.c` 的两个桩删掉。
2. **时间片挪进 `sched.c`**（ADR-0041 规则 5 的原意，HV-050 推迟到此）：`static struct hv_timer slice[NR_CPUS]` 与 `slice_due[]`
   从 arm64 `vtimer.c` 挪进 `sched.c`，**静态初始化**（`[0 ... NR_CPUS - 1] = { .fn, .pcpu = IDLE }`：`sched_init` 会被 host-test
   重跑，运行时重新初始化一个还在队列里的定时器会把它链成环）；`sched_loop` 原来调 `cpu_arch_timer_tick_arm()`
   的地方改成 `hv_timer_add(&slice[me], me, cpu_arch_now() + freq × SCHED_QUANTUM_MS / 1000)`（`freq == 0` 不武装，同今天 arm64）；
   新增 `bool sched_slice_take(void)`（读并清本 pCPU 的标志）取代 arm64 的 `vtimer_tick_expire`。两个 arch 的定时器中断都是
   “`hv_timer_expire` → `sched_slice_take` → 抢占”。`cpu_arch_timer_tick_arm` 从 `cpu.h`、两个 arch 与契约表删掉（27 → 26 个钩子，
   `cpu_arch_timer_freq` 有了通用调用方）。
3. **host-test 跟着改**：`sched_test` 与 `pause_confirmation_test` 把 `cpu_arch_timer_tick_arm` 桩换成三个原语的桩并链接
   `hv_timer.c`；“每次进入 guest 都重新武装一个时间片”的断言改数 `cpu_arch_timer_program` 的调用（片①证明了只有一个定时器时每次
   add 都编程）。

**不做**：vLAPIC 及以后（片 B–D）；TSC-deadline 模式；`hv_timer` 片②（HV-051）。

## 设计

```mermaid
sequenceDiagram
    participant S as sched_loop（common）
    participant Q as hv_timer.c
    participant A as arch（arm64 vtimer.c / x86 lapic.c）
    participant I as 定时器中断（arm64 irq_handler / x86_irq）
    S->>Q: hv_timer_add(&slice[p], p, now + 10 ms)
    Q->>A: cpu_arch_timer_program(dl)（arm64：min(dl, 扫描)；x86：LAPIC 一次性）
    A-->>I: 中断
    I->>Q: hv_timer_expire(p) → slice_fire → slice_due[p]
    I->>S: sched_slice_take() → sched_preempt_request()（非 idle_window）
```

## 设计模式检查（GoF）

- **Command / Bridge**：沿用 ADR-0041；本片只把 x86 补成 Bridge 的第二个实现侧。
- 时间片定时器放 `sched.c`：它是调度策略，不是 arch 的事——这正是 ADR-0041 规则 5；不引入新结构。

## 测试

- host-test：`sched_test` / `pause_confirmation_test` 改桩后照过，`sched_test` 加一例（时间片过期后 `hv_timer_expire` 置标志，
  `sched_slice_take` 先真后假）；新 `lapic_conv_test`（10 ms ≈ 627000、0 与刚到期给 1、超大与 `~0 − 1` 给 `0xFFFFFFFF`、LAPIC 比 TSC 快）；
  `hv_timer_test` 不变。
- `make test-x86`：五次运行（lifecycle 与 uart 依赖时间片抢占与 pCPU0 的轮询）；`make test`（preempt、ctxsw、pause-timer）；
  `make test-linux` ×3。
- 变异（写明谁抓）：不钳到 ≥ 1、超大不钳 → `lapic_conv_test`（QEMU 里片 A 只有 now + 10 ms 的时间片，这两条走不到）；
  x86 中断里不调 `hv_timer_expire` → `test-x86` lifecycle（VM1 拿不到时间片）；换算方向反了（`× tsc / lapic`，TCG 上约 2300 倍、
  封顶 2³² 个 LAPIC 计数 ≈ 68.7 s）→ lifecycle；`program` 不写 LVT → 预计**存活**（lifecycle 在 pCPU0，自检解开过它的 LVT）；
  `sched_slice_take` 不清标志 → `sched_test`。
  - **结果**（2026-12-02，`make test-x86`，基线六行全过）：中断里不调 `hv_timer_expire`、换算方向反了 → 在 `svm` 场景就失败（比预计的
    lifecycle 更早：svm 场景本身靠时间片推进）；`program` 不写 LVT → 存活（如预计；靠评审与代码注释守住）。

## 已知限制

- 不变 TSC 只警告：QEMU 的默认 CPU 型号不报 CPUID 80000007h EDX[8]，所以 `test-x86` 每次启动都打印这行（TCG 的 TSC 实际是定速的）。
- 没有 TSC-deadline 路径；LAPIC 换算在超长截止时间上提前到点（容忍）。
- 只在 TCG 上验证。

## 验收

host-test 绿；`make test` rc = 0（只有已知的 pause-fault FAIL 行）；`make test-linux` ×3 绿；`make test-x86` 五次全绿；
`check-arch-boundary`、`test-x86-stub` 绿。

## 文档影响

- `docs/reference/arch-hook-contract.md`：删 `cpu_arch_timer_tick_arm` 行，27 → 26 个钩子，删 `cpu_arch_timer_freq` 的例外说明；三个原语的
  AMD 列改为已实现，freq 的调用方是 `sched.c`，program 写明只有一次性模式。
- ADR-0041：片 A 修订（规则 5 落地为 `sched.c` 的静态数组 + `sched_slice_take`；规则 1 / 6 的 AMD 列只有一次性模式；HV-050 修订第 4 条的
  x86 部分与 Consequences 完成）。
- `docs/reference/arm/current-architecture.md`：HV-050 说明后加一行，`cpu.h` 钩子列表删 `cpu_arch_timer_tick_arm`。
- 代码注释：`lapic.c` 文件头与串口轮询注释、`cpu.h`、`sched.h`、`vtimer.c / .h`。`architecture-x86.md` 不用改（只有通用对照）。
- Linear：H-257 评论记下分片、时间盒的性质与物理 IRQ 4 的范围决定。

## 关卡① 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 2 major / 8 minor / 2 nit，全部处理：

1. 片 B 做不了 `vcpu_arch_virq_raise`（它收线号，向量在 D 的 RTE 里）→ 移到 D；B1 提供 arch 内部的“收下向量”，自 IPI、LVT timer、raise 共用。
2. 换算与钳位没有能失败的测试，“不钳到 ≥ 1”的预测不对 → 抽成纯函数 `lapic_tsc_to_count` + `lapic_conv_test`；变异逐条写明谁抓。
3. LVT 没写 → 范围决定 1：每次 program 都写 LVT（AP 上原本屏蔽）。
4. 校准失败没写 → `freq` 为 0、不武装；`program` 不除零。
5. 运行时初始化会把还在队列里的时间片链成环 → 静态初始化。
6. `sched_slice_take` 不清标志没测 → `sched_test` 加一例。
7. 分片漏项（读回 `V_IRQ`、`IA32_APIC_BASE` / CPUID、CR8 与 `V_TPR`、host-test 与 guest 载荷）→ 补进 B1 / B2 / C / D；B 拆成 B1、B2。
8. 物理 IRQ 4 的归属没定 → 不在本票，随 AMD-Passthrough；`lapic.c` 注释改指向它。
9. 时间盒借错了规则 → 写明本票是 H-258 的核心件，H-258 要哪几片；到期在 Linear 上重新规划。
10. 没有文档影响清单 → 加上。
11. 反向换算的倍数写错 → 约 2300 倍、封顶 68.7 s，预计 lifecycle 抓住。
12. TSC 假设 → 写明不必跨核同步的理由；不变 TSC 用 CPUID 检查并打印警告（比 HPET 回退的承诺便宜）。

## 关卡② 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 1 major（只关提交拆分）/ 3 minor / 4 nit，全部处理：

1. 功能提交单独会让 host-test 链接失败（develop 的两个测试还桩着 `cpu_arch_timer_tick_arm`）→ 功能提交带上两个测试的桩替换与 Makefile
   源文件表（`git apply --cached` 按块拆），测试提交只放新用例与 `lapic_conv_test`。
2. “校准失败”两种定义（打印看区间，行为只看 0）→ 区间外也把 `lapic_counts_per_ms` 置 0：不武装时间片、定时器不开，自检也如实报失败。
3. 每 pCPU 的下标没测（`sched_test` 只有一个 pCPU）→ `pause_confirmation_test`（两个 pCPU）加一例：pCPU1 上进入 guest 武装的是 pCPU1 的
   时间片，到期只标 pCPU1；三个“下标写成 0”的变异现在都失败。
4. 契约表 `cpu_arch_now` 的调用方补 `sched.c`。
5. `[0 ... NR_CPUS - 1]` 是 GNU 扩展（树里第一处）——内核不带 `-pedantic`、gcc 与 clang 都接受，保留。
6. `lapic_tsc_to_count` 的前提（两个速率非零、`tsc_per_ms < 2³²`）与向下取整写进注释；向上取整（免一次空中断）不做。
7. Makefile 两个规则补 `hv_timer.h` 依赖；`d = 0` 多余的初值去掉。

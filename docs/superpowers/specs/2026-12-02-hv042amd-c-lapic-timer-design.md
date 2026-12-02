# HV-042/AMD 片 C：vLAPIC 定时器（一次性 / 周期 / TSC-deadline）挂 hv_timer —— 设计

> 日期：2026-12-02。Linear [H-257](https://linear.app/jamestam/issue/H-257)（HV-042/AMD 片 C，批次 AMD-Core）。分片与时间盒见
> [片 A spec](2026-12-02-hv042amd-a-x86-timer-design.md)：C ≤ 0.5 天。前置：片 A（x86 `hv_timer` 原语）、片 B1（`4c4c30d`，vLAPIC 与注入）、
> ADR-0041 规则 6（AMD 用法）。风险等级 **R2**：定时器回调在中断上下文里改 vLAPIC 并唤醒 vCPU；错了 guest 丢定时器中断或挂死在 HLT，
> 不越出自己的 VM。

## 目标与范围

guest 编程自己的 LAPIC 定时器（三种模式），到期时收到 LVT 定时器向量——在 HLT 里阻塞的 vCPU 也被唤醒。

**做**

1. **计时模型**（`vlapic.c`，纯函数，带 `now` 参数，host-test 直接测）：
   - 虚拟 LAPIC 定时器的时钟 = TSC 频率（ACRN 同；分频之前），所以“计数 × 2^shift”就是 TSC 周期数，不用单独校准。分频寄存器
     `DCR` 的位 0、1、3 → 值 v，`shift = (v + 1) & 7`（111 = 除 1）。
   - 结构加三项：`timer_dl`（到期的绝对 TSC，0 = 没武装）、`timer_period`（周期 / 一次性的长度，TSC 周期）、`timer_min`（周期下限，见下）。
   - **一次性 / 周期**：写初值（0x380）武装：`period = 初值 << shift`，`dl = now + period`；写 0 停表。当前值（0x390）读
     `(dl − now) >> shift`（已过期或没武装读 0）。
   - **TSC-deadline**（LVT 模式 10）：`IA32_TSC_DEADLINE`（MSR 0x6E0）写入即 `dl`（0 停表），读回 `dl`；此模式下写初值被忽略，当前值读 0；
     其他模式下 MSR 写被忽略、读 0。CPUID.1 ECX[24] 对 guest 置位（我们模拟它，与 host 是否有无关）。
   - **改 LVT 定时器的模式就停表**：这是 ACRN（`vlapic_lvtt_write`）的取舍，SDM 只要求进出 TSC-deadline 时停（KVM 在一次性 ↔ 周期之间
     不停）。保留的模式 11 当一次性处理。写 DCR 只影响下一次写初值（当前值的换算会立即用新分频，ACRN 同）。
   - TSC-deadline 的 MSR 到期就读 0（ACRN 同；回调还没跑时也一样）。周期模式在“到期 → 回调”之间的瞬间当前值读 0，可忽略。
   - **到期**（`vlapic_timer_expire(l, now)`）：`dl == 0` 或 `now < dl` → 什么都不做。否则 LVT 没屏蔽就 `vlapic_accept(LVT 向量)`；周期模式
     `dl += step`，仍 ≤ now 则 `dl = now + step`（错过的几次在 IRR 里合并成一次；ACRN 是在同一次软中断里多次 `+= period`，对 guest 效果
     相同）；其余 `dl = 0`。
   - **周期下限**（关卡①发现 M2）：`step = max(period, timer_min)`，`timer_min` = 500 µs 的 TSC 周期数（ACRN `MIN_TIMER_PERIOD_US`），
     `vlapic_reset` 时由 `svm.c` 用 `cpu_arch_timer_freq()` 算好传入。否则初值 1、分频 1 的周期定时器每次回调都在 `now + 1` 重新加，
     共享 pCPU 上的另一个 VM 被定时器中断淹没（屏蔽了 LVT 也照样重新加）。一次性与 TSC-deadline 每次武装都要一次 guest 退出，不放大，
     不设下限。当前值读数不超过初值（下限拉长的周期里）。
2. **接 hv_timer**（`svm.c`）：每 vCPU 一个 `struct lapic_timer { hv_timer; spinlock }`（静态数组，与 `vmcb[][]` 同形，静态初始化 `.fn` 与
   `HV_TIMER_IDLE`，与 `sched.c` 的 `slice[]` 一样从不重新初始化或清零——放进 `x86_vlapic` 会被 reset 的 memset 在排队时冲掉）；回调由数组
   下标推出 vCPU（`vm[]` 是静态的），不存回指（关卡①发现 m1：只在 `vcpu_arch_reset` 里设回指的话，vCPU1 永远是 NULL）。任何改了 `timer_dl` 的
   访问（APIC 页写、MSR 0x6E0 写）之后同步：`dl ≠ 0` → `hv_timer_add(t, 亲和 pCPU, dl)`，否则 `hv_timer_del`。都在 vCPU 自己的 pCPU 上。
   回调（该 pCPU 的定时器中断里）：持该 vCPU 的定时器锁，`vlapic_timer_expire(l, cpu_arch_now())`，再同步一次（周期模式重新加），
   判断“有可投向量且 guest IF = 1”（`do_hlt` 的同一条规则，`cli; hlt` 不被唤醒）；放锁之后 `sched_wake(v)`。
3. **唤醒是本地的**：定时器挂在 vCPU 亲和的 pCPU 上，回调只在那里跑；`do_hlt` 的“查可投 → BLOCK”在退出处理里、host 关中断时完成，
   定时器中断不会插进中间。所以 B1 范围决定 8 的远端顺序规则这里用不上，仍留给 B2（vCPU 间 IPI）。被换下（排队中）的 vCPU：回调只置 IRR，
   `sched_wake` 空跑，下次进入时 flush 注入。
4. **拆除**（关卡①发现 M1）：暂停 / quiesce 停的是 vCPU，不停它亲和 pCPU 的定时器中断，所以被暂停 VM 的回调随时可能在属主 pCPU 上改
   vLAPIC（`timer_dl`、IRR），而 reset / destroy 在 Service VM 的 pCPU 上清它——回调在清零之后写回 `timer_dl` 并重新加，新一轮 guest 就带着
   陈旧的截止时间与 IRR。所以每 vCPU 一把锁：回调持锁做 expire + 同步 + 判断唤醒；`vcpu_arch_reset` / `vcpu_arch_destroy` 持锁做
   `hv_timer_del` + 清 vLAPIC。vCPU 自己的退出路径不加锁：同一 pCPU、关中断，且 reset 只在 quiesce 之后。锁序：`lc_lock` → 定时器锁 →
   `hv_timer` 的 `lock[p]`（`sched_wake` 的 `q_lock` 在放锁之后），无环。记入 ADR-0041 修订：回调改其使用者的状态时，使用者自己要有一把锁
   挡远端拆除。
5. **TSC_OFFSET 不做**：guest TSC = host TSC（VMCB `TSC_OFFSET` 为 0），TSC-deadline 不用换算。ADR-0041 规则 6 提到的换算与回绕等有了
   非零偏移（VM 迁移 / 存取、或要求 guest TSC 从 0 起）再做，`ponytail:` 注记。

**不做**：TSC_OFFSET（范围决定 5，分片表 C 行原列入，这里收窄）；CPUID.6 EAX[2] ARAT（HV-054 需要再说）；LVT 的其他源（热传感、性能计数、LINT0/1、错误）；
ESR；vCPU 间 IPI 与远端唤醒（B2）。

## 设计

```mermaid
sequenceDiagram
    participant G as guest vCPU
    participant S as svm.c
    participant L as vlapic.c
    participant T as hv_timer（亲和 pCPU）
    G->>S: 写初值 / MSR 0x6E0（退出）
    S->>L: vlapic_write(..., now)：timer_dl
    S->>T: hv_timer_add(t, pcpu, timer_dl)
    G->>S: sti; hlt → BLOCKED
    T->>S: 到期回调（定时器中断）
    S->>L: vlapic_timer_expire(now)：IRR、下一个 dl
    S->>T: 周期：hv_timer_add
    S->>S: sched_wake(v)
    S->>G: 下一次进入：flush → EVENTINJ
```

## 设计模式检查（GoF）

- **Command**（ADR-0041 原样）：每 vCPU 的 vLAPIC 定时器就是一个“截止时间 + 回调”，队列不知道它的含义。
- 不新增模式：计时模型仍是 vLAPIC 寄存器表的一部分（纯函数 + `now` 参数，与 `lapic_tsc_to_count` 同样的可测形态）。
- 放弃：通用层的“周期定时器”（ADR-0041 ponytail：周期需求多了再加 `period`；今天只有这一个周期用户，回调里重新加即可）。

## 测试

- **host-test `vlapic_test`** 加 `timer_case`：分频 → shift（8 个编码）；一次性武装与当前值（含分频）；写 0 停表；到期投递并停；屏蔽时
  不投但照样停 / 续；周期续期与落后时追到 `now + period`；陈旧 / 提前的到期无动作；改模式停表；TSC-deadline：MSR 写 / 读、初值写被忽略、
  到期后读 0，其他模式下 MSR 写被忽略。
- **场景 `irq` 续写**（VM0 独占 pCPU0，VM1 已停）：
  - 都在 IF = 0 下武装、用 `sti; hlt` 等（关卡①发现 M3：截止时间若在 HLT 之前就到，IF = 1 时处理函数先跑、HLT 随后永久阻塞；这样写
    `do_hlt` 看到已到的向量就不阻塞，即 0x10 的模式）。截止时间 2×10⁷ TSC 周期（TCG 透传 host TSC，约 5–10 ms）——够长，HLT 通常真的阻塞、
    只有定时器回调能唤醒；极端负载下可能在 HLT 之前就到，“回调不唤醒”的变异就测不到这一次（不会误报失败）。
  - 0x20 一次性：先屏蔽的 LVT 武装，空转越过到期，没有中断、当前值读 0（确实走完了）；再以向量 0x50、分频 1 武装，读当前值非 0，
    `sti; hlt` 后收到 0x50，当前值读 0；
  - 0x40 周期：向量 0x51，`sti; hlt` 循环到收满两次 0x51，`cli` 下写初值 0 停表，`sti; nop` 让已在 IRR 里的那次落地，再空转三个周期，
    日志条数不变；
  - 0x80 TSC-deadline：CPUID.1 ECX[24] 为 1；向量 0x52 + 模式 10，`wrmsr 0x6E0 = rdtsc + 2×10⁷`，`sti; hlt` 后恰好多收到一次 0x52，
    `rdmsr 0x6E0` 读 0。
- **变异**：结果见文末“变异结果”。

## 已知限制

- guest TSC 即 host TSC；没有 ARAT。
- 共享 pCPU 上，`sched_wake` 的自 kick 不抢占正在跑的兄弟，被唤醒的 vCPU 最多等一个时间片（10 ms）才跑——ARM 也是如此，HV-054 的
  Linux tick 会看到。
- 只有 vCPU0 经 `vcpu_arch_reset` 得到 `vlapic_reset`（含周期下限）：AP 启动路径（INIT / SIPI；B2 把它移给了 HV-054，见
  [片 B2 spec](2026-12-02-hv042amd-b2-x2apic-ipi-design.md) 范围决定 7）必须同样调 `vlapic_reset(..., 下限)`，
  否则 vCPU1 的周期定时器没有下限，M2 的风暴回来。
- 校准失败（`cpu_arch_timer_freq() == 0`）时下限为 0，`cpu_arch_timer_program` 也不开物理定时器：guest 定时器永不到期，等在 HLT 里的
  guest 挂住——与调度器“没有时间片”同一行为。
- 软件禁用 APIC（SVR）不停定时器（ACRN 会 `del_timer`）：周期定时器照样每 ≥ 500 µs 重新加、什么都不投，有界且无害，更接近真机。
- 暂停不冻结 vLAPIC：被暂停 VM 的定时器照样到期、置 IRR、把 BLOCKED 变 RUNNABLE（`sched_vm_resume` 后才真正跑）。B2、DM 与将来的
  存取要知道这一点。
- 只在 TCG 上验证；虚拟定时器时钟取 TSC 频率，guest 若用 PIT 校准 LAPIC 定时器（Linux 没有 TSC-deadline 时）需要 PIT——HV-054。

## 验收

host-test 绿；`make test-x86` 七次运行全绿（`irq` 含定时器）；`make test` rc = 0（只有已知的 pause-fault FAIL 行）、`make test-linux` ×3、
`check-arch-boundary`、`test-x86-stub` 绿。

## 文档影响

- ADR-0041：修订一节——规则 6 的 AMD 用法落地（虚拟 LAPIC 定时器时钟取 TSC 频率；TSC_OFFSET 推迟；周期下限 500 µs）；新增约定：回调改其
  使用者的状态时，使用者自己要有一把锁挡远端拆除。
- 片 A spec 分片表 C 行：指向本 spec，注明 TSC_OFFSET 收窄。
- B1 spec 范围决定 8：“第一个非自身来源（C 或 B2）带上这条规则” → C 是本地来源用不上，B2 负责。
- `arch-hook-contract.md`：`vcpu_arch_block`（唤醒源：LAPIC 定时器已实现）、`vcpu_arch_reset` / `vcpu_arch_destroy`（定时器锁 + `hv_timer_del`）、
  `cpu_arch_now` 的调用方（加 `svm.c`）、证据段。
- `architecture-x86.md` §5：B1 那段补 C。
- 代码注释：`do_hlt` 的唤醒源说明、`vlapic.h` 的 IRR 注释（C 在本地置）。

## 关卡① 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 3 major / 6 minor / 5 nit，全部处理：

1. M1 reset / destroy 与回调的竞争并不无害（暂停不停定时器中断；回调在清零后写回 `timer_dl`、置 IRR）→ 每 vCPU 一把定时器锁（范围决定 4）。
2. M2 guest 选周期 1 个 TSC 周期就能淹没共享 pCPU（跨 VM 的 DoS，与 R2 的“不越出自己的 VM”矛盾）→ 周期下限 500 µs，host-test 覆盖。
3. M3 场景不确定（10⁶ 周期约 0.3 ms；HLT 之前到期则 HLT 永久阻塞）→ IF = 0 下武装、`sti; hlt`、2×10⁷；写明极端负载下的变异盲区。
4. m1 回指只在 vCPU0 的 reset 里设 → 由数组下标推出 vCPU；定时器对象静态初始化、从不清零写进 spec。
5. m2 缺文档影响 → 补上节。
6. m3 共享 pCPU 上唤醒最多等一个时间片、m4 暂停不冻结 vLAPIC → 已知限制。
7. m5 “ACRN 同”不准确 → 改写为“IRR 合并，效果相同”，ACRN 值得照搬的是下限（M2）。
8. m6 0x20 只证明没投递、0x40 没测“写 0 停表” → 0x20 加当前值读 0，0x40 停表后空转两个周期查日志不变。
- nit：唤醒看 guest IF（`cli; hlt` 不被唤醒）；TSC-deadline MSR 到期即读 0；DCR 与模式切换的取舍写明（ACRN、模式 11）；回调对本 pCPU 的
  自 kick 无害，不改。

## 变异结果（2026-12-02，独立副本，host-test `vlapic_test` + `irq` 场景）

| 变异 | host-test | `irq` 场景 |
|---|---|---|
| 回调不唤醒 | — | 抓到（HLT 永久阻塞，done 不出现） |
| 周期到期即停 | 抓到 | 抓到 |
| 到期不看屏蔽 | 抓到 | 抓到（0x20） |
| 分频 shift 差一 | 抓到 | 抓到 |
| 当前值不按分频换算 | 抓到 | 存活（场景用分频 1） |
| 落后不追到 `now + step` | 抓到 | 存活（预期） |
| 没有周期下限 | 抓到 | 存活（预期：场景周期远大于下限） |
| TSC-deadline 到期不清 | 抓到 | 抓到（0x80） |
| TSC-deadline 到期后仍读旧值 | 抓到 | 未编译（变异留下未用参数，`-Werror`） |
| 改模式不停表 | 抓到 | 存活（预期） |
| 陈旧 / 提前到期照样投递 | 抓到 | 存活（预期） |
| CPUID.1 ECX[24] 不置 | — | 抓到（0x80） |
| APIC 页写后不同步 hv_timer | — | 抓到（定时器不武装，挂住） |
| 写初值 0 不停表 | 抓到 | 抓到（0x40） |

每个变异至少有一处抓到；基线两边都绿。

## 关卡② 评审（2026-12-02，独立评审，approve with minor changes）

0 blocker / 0 major / 4 minor / 8 nit，处理如下：

1. vCPU1 起的 vLAPIC 不经 `vlapic_reset`，周期下限只保护 vCPU0 → 已知限制写明 AP 启动路径必须调 `vlapic_reset(..., 下限)`（后随 INIT / SIPI 移给 HV-054）。
2. TSC-deadline 模式下“写初值被忽略”的断言写的是原值，存下来也通过（评审的变异存活）→ 改写 77、断言仍读 50。
3. 契约表 `cpu_arch_timer_freq()` 的调用方补 `svm.c`。
4. ADR 说“补 `hv_timer.h`”而头文件没改 → `hv_timer_del` 注释补一句：quiesce 不停 pCPU 的定时器中断，回调改自身状态的使用者自持锁。
- nit：`vlapic_read` 默认分支注释、`do_msr` 的 ponytail 注释改正；ADR“三处”→“四处”、spec“两项”→“三项”、“两个周期”→“三个周期”；契约表
  `vcpu_arch_put` 的 AMD 列（定时器不随 put 保存）与证据段（模拟的 vs 物理的 TSC-deadline）；校准失败与 SVR 禁用不停表写入已知限制；
  MSR 0x6E0 写只在 `timer_dl` 变了才同步。跨行的数组下标相减（GCC 下无问题）与 guest 里 `vlog(, %r13, 4)` 不掩码（只在已有失败位时越界）不改。

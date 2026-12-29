# vPSCI、VM 生命周期与调度循环的随机模型测试

- 状态：已实现；host、共用门禁和 RK3588 都已通过，`hrtimer` 的对比没有显示差别（见“结果”，2026-12-28）
- 提交：D2 + D3 4285596e、D1 6a57e6f0、D4 ceefb662、D5 ef3191bf、测试 74b5b34c
- 基线：普查和发现在 005b78e3，实现在 da86c677
- 证据：`hv-artifacts/rk3588-gates/lifemodel/arch/`（原型 `lm.c`、`lm_hook.h`、`mut.py`、`mut.final`；试改 `fix.diff`）；RED：同级目录 `red/`（`base.log`、`fixed2.log`、`mut.final`、`mut.long`、`maint.diff`）；GREEN：`green/`（`builds.sum`、`gates.sum`、`long*.log`、`mut.*`、`off-maint-*.diff`、`scratch_*.c`）；审查：`review.md`；共用门禁和开发板：`rk3588-gates/stack11/{gate,board}`

证据等级：**实测**＝产品代码在 host 模型里跑出来；**源码**＝读代码得出；**推断**＝没有观察到。
没有任何一条在 QEMU 或开发板上复现过。x86 的证据是在 host 上跑 SVM 后端的真实保存和恢复。

## 为什么选这一处

| 区域 | 现有测试 | 缺口 |
|---|---|---|
| vPSCI + 生命周期 | `vpsci_test`（调度器是桩）、`vm_lifecycle_test`（定向，假 arch）、`hcall_race_test`（没有运行循环，由线程冒充暂停确认）、`vm_vgic_race_test`（线程代替 `sched_loop`，暂停总是“已静止”） | **没有一个测试让真实的 `sched_loop` 与暂停、重置、销毁、CPU_ON 随机交错** |
| 调度器 | `sched_test`、`pause_confirmation_test`：定向，一次一个循环 | 多 pCPU 交错；随上一行一起覆盖 |
| Stage-2 | `s2_test`、`stage2_build_test`、`stage2_race_test`（TLB 模型、耗尽、回滚） | 小 |

选第一行，并用真实的 `sched_loop` 驱动，第二行的大部分随之覆盖。
留作后续：**Stage-2 对照参考页表的随机映射**；**调度公平性、长睡眠、实时 VM**。

## 模型

- **真实代码**：`sched.c`、`sched_q.c`、`vm.c`、`vm_lifecycle.c`、`vcpu_state.c`、`hv_timer.c`、`vtimer.c`、`irq_handler.c`、`vpsci.c`、`virq.c`、`io_req.c`、`vwdt.c`；arm64 的 `guest/vm.c`、整个 vGIC、`handle_wfx`。
- **交错**：每个 pCPU 是一个协程。强制包含的头文件在每个 `__atomic_*` 和锁操作处按种子决定是否切换。单线程，结果只由种子决定。
- **拓扑**：5 个 pCPU、4 个 VM。pCPU0、1 是 Service VM 的两个操作者；pCPU2–4 跑 `sched_loop`；VM1 静态、可从启动镜像重启；VM2、VM3 由 DM 拉起，亲和性随机。
- **操作**：
  - guest：计算、CPU_ON / OFF / SUSPEND、AFFINITY_INFO、SYSTEM_RESET / OFF、WFI、SGI、vtimer、看门狗、I/O 阻塞。
  - Service VM：pause、resume、reset、destroy、create、set_affinity、start、SPI、I/O 完成。
- **桩**：物理 GIC、Stage-2、FP 汇编、设备；虚拟时钟。（原型还用桩代替 vGIC 和 arch 保存恢复，RED 换成了真实代码。）

| # | 不变量 |
|---|---|
| I1 | vCPU 只在它绑定的 pCPU 上装载和运行，同一时刻只在一个 pCPU 上 |
| I2 | VM 静止（暂停已确认）后，没有 pCPU 再运行、保存或刷新它的 vCPU |
| I3 | 保存的寄存器属于当前这一代 vCPU；重置后不出现上一代的内容 |
| I4 | 每次 CPU_ON 成功恰好对应一次装载，入口和 context id 正确；返回码符合 PSCI（SUCCESS、ALREADY_ON、ON_PENDING） |
| I5 | OFF 的 vCPU 不再执行；停机中的 VM 不再有 vCPU 被打开 |
| I6 | 重启后 RAM 等于启动镜像 |
| I7 | 安静下来以后：没有 RUNNABLE 却无人运行、没有丢失的中断、没有睡过头的定时器、锁都已释放、暂停都已确认 |
| I8 | 中断处理之间 guest 或循环总有进展（没有中断风暴） |

## 发现

都是产品缺陷，基线上就有。D1–D4 由原型发现；D5 由提交后的长跑发现（种子 3，第 16219412 步）。

| # | 位置 | 现象与代价 | 谁能触发 | 等级 | 裁定 |
|---|---|---|---|---|---|
| D1 队列里的旧条目 | `sched.c` `sched_loop` 取出之后只查暂停和状态，不查绑定；条目由 `sched_pause_exclude` 入队 | 旧 pCPU 还没取到条目，VM 已销毁、改亲和性并启动。vCPU 在错误的 pCPU 上装载，可与正确的 pCPU 同时运行。错误的 pCPU 不在 `vm_has_pcpu` 里，以后的暂停不等它，拆除时 guest 可能还在跑（后一句是推断） | 仅 Service VM；现在的 DM 中间要装载镜像，很难碰到（推断） | 实测 | 修 |
| D2 确认暂停后仍保存旧 vCPU | `sched.c` `sched_pause_safe_point` 对 OFF、BLOCKED 的 `prev` 不放手；之后切换时 `vcpu_arch_put(prev)` | 把旧寄存器写进已重置的 vCPU，它可能已归别的 pCPU。arm64 首次装载会重写，无害。**x86 的 `vcpu_arch_load` 直接装载 `arch.fx` 和 `arch.dr`，上一代 guest 的 FP / SSE / 调试寄存器会进入下一代** | 仅 Service VM 的重置或重建；内容来自 guest | 实测。x86：重置后的 VM 一启动，XMM15 和 DR0 就是上一代留下的值（`lifecycle_x86_test`，SVM）。VMX 的 put / block 是同样两行，只有源码证据 | 修 |
| D3 `cur_vcpu` 过期 | `irq_handler.c` 的 kick 和 vtimer 分支在 idle 窗口里对 `current_vcpu()` 动手；它可能已绑定到别处 | `vgic_flush` 取走那个 vCPU 的待处理中断，并改写它的 LR 影子：**中断丢失**；也与拆除竞争 | 仅 Service VM 的重建 | 实测（真实 vGIC 代码） | 修 |
| D4 看门狗中断风暴 | `vwdt.c` `vwdt_arm` 没有下限 | guest 写 `WDOGLoad`=0 并只开 INTEN：每次到期立刻再到期，pCPU 一直在处理 EL2 定时器，**同一 pCPU 上的其他 VM 得不到时间，暂停这个 VM 也不停**。i6300ESB 预装值 0 且关掉重启时同理 | **任何 guest** | 实测，两种前端 | 修 |
| D5 停掉的 vCPU 留下维护中断 | `irq_handler.c` 的维护中断分支调 `vgic_flush`；它对 OFF / ON_PENDING 提前返回，只清 UIE，不管标了 EOI 的已结束 LR | 兄弟 vCPU 关机或重启 VM 时，这个 vCPU 刚结束一个标了 EOI 的中断：电平线 PPI 25 一直为高，pCPU 在 idle 窗口里反复进中断，回不到循环；确认不了暂停，也跑不了排队的其他 vCPU | **多 vCPU 的 guest** 关机或重启即可能碰到（推断） | 实测（host，基线上的定向用例也失败）；板上和 QEMU 没有见过 | 修 |

查过、不是缺陷的：

- `leaving` 可能停在 1：停机落在循环的 OFF 检查与取出之间。`ptdev.c` 的 `drained` 放行非当前的 vCPU，重置时清零。
- “首次装载丢中断”：原型漏了 `vgic_flush` 对 OFF / ON_PENDING 的检查，补上后消失。撤回。
- 目标在调用期间自己关机，CPU_ON 返回 SUCCESS：合法，是模型的记账错误。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant P2 as pCPU2（旧）
    participant P3 as pCPU3（新）
    S->>P2: pause（kick）
    P2->>P2: exclude：保存 v，v 入 pCPU2 队列
    P2-->>S: 确认
    Note over P2: 继续运行别的 VM，队列里还有 v
    S->>S: destroy，set_affinity（v 到 pCPU3），start
    S->>P3: v 入队，kick
    P3->>P3: 装载并运行 v
    P2->>P2: 取出旧条目 v：RUNNABLE，未暂停
    P2->>P2: D1：也装载 v
```

## 修复

原则：**一个 pCPU 确认暂停之后，不再持有这个 VM 的任何东西。** ADR-0028 只承诺“确认后不再执行 guest 指令”，不承诺资源静止；
ADR-0037 第 6 条加强为“确认前已保存”，但让 BLOCKED 的 vCPU 留在硬件上，理由是活的物理定时器是唤醒源、kick 还会写它的 vGIC 影子。
D2、D3 正是这个例外造成的。本片取消例外：确认后 kick 不再写它，唤醒改由 EL2 定时器负责。
ABI 不变，IRQ 发布者、DMA、TLB 仍不在承诺之内。**docs 提交要同步修订 ADR-0037 第 6 条。**

1. **D2、D3**，`sched.c`：
   - `sched_pause_safe_point`：`prev` 属于被暂停的 VM 时，不论状态，确认之前先放手。RUNNING 走 `sched_pause_exclude`；RUNNABLE、BLOCKED_IO 先 `put`；BLOCKED 已保存；OFF 没有要保存的。不必清 `leaving`（见裁定 2）。然后 `cur_vcpu = NULL`（RELEASE，在 `put` 之后，`drained` 会读它），循环忘掉 `prev`。
   - `sched_pause_exclude`：`put` 之后同样清 `cur_vcpu`。
   - `sched_loop` 入口清 `cur_vcpu`：装载之前什么都不持有。`secondary.c` 和 `x86/common/smp.c` 的预置值随之作废，连注释一起删；`vm.c` 里 pCPU0 的预置值启动时要用，保留。
2. **D3**，`irq_handler.c`，`current_vcpu()` 为 NULL 时的两个电平中断，与第 1 条同一个提交：
   - vtimer PPI：只降优先级，保持 Active，电平线不会反复触发；下一次 `vgic_restore` 写入正确的 Active 状态。没有这一支就是空指针访问。
   - 维护中断（PPI 25）：`ICH_HCR_EL2` 写 0，再照旧降优先级并 deactivate（`red/maint.diff`）。`vgic.c` 里 `vgic_deliver` 上方的注释“Every writer of ICH_HCR_EL2 copies the shadow”随之改正：这里是唯一的例外。
   - 维护中断的这一支还包括当前 vCPU 是 OFF 或 ON_PENDING（**D5**，单独一个提交，`green/off-maint-candidate.diff`）：同样没有人再填。
   - PMU：放手之后，被暂停的 PMU VM 自己的溢出落进“没有主人”的一支，PPI 23 被屏蔽，原来只有首次装载会再使能。现在 `vcpu_arch_resume` 对有 PMU 的 VM 也使能它；电平线随后为它触发。
3. **D1**，`sched.c`：取出之后，绑定不是本 pCPU 就丢弃。新的启动已把它放进正确的队列。**绑定在读到 RUNNABLE / ON_PENDING（ACQUIRE）之后读**：启动先写绑定、后发布状态，读到新状态就一定看到新绑定。
   先读绑定再读状态不行：改绑定加启动落在两次读之间，读到的就是旧绑定和新状态，仍会在错误的 pCPU 上装载（定向用例 `restart during the pick`）。
4. **D4**，`vwdt.c` `vwdt_arm`：下限 500 µs，两种前端共用。与 vLAPIC 的 `LAPIC_MIN_PERIOD_US`（ACRN 的 `MIN_TIMER_PERIOD_US`）相同。Linux 的 `sp805_wdt` 以秒计，不受影响。

BLOCKED 的 vCPU 放手后，由 `vtimer_wake_arm` 的 EL2 定时器唤醒，不依赖留在硬件上的 CNTV（实测）。

不用设计模式：都是现有状态机里的条件，没有新结构。

### RED 之后的裁定

1. **维护中断风暴是 `fix.diff` 引入的，采用 `maint.diff`。** 放手之后没有人再填 LR，而硬件上的 `ICH_HCR_EL2` 和 LR 仍在拉高 PPI 25；只 deactivate 会立刻再来。基线没有这个问题：`cur_vcpu` 还在，`vgic_flush` 会处理。
   - 写 0 同时清掉 En 和所有维护使能，**一次关掉全部维护中断来源**，不只是 UIE。
   - 安全：`vgic_save` 已在放手之前完成，影子不受影响；`prev` 已忘掉，再进任何 guest 都要经过 `vgic_restore`，它整个重写这个寄存器。
   - 不加 `isb`：写入生效前最多多进一次中断（推断），与 `vgic_flush` 清 UIE 的现有写法相同。
   - 不选“放手时清 En 或维护使能”：效果相同，但放手在公共的 `sched.c` 里，要新增 arch 接口，连带 x86 和各测试的桩；放进 `vcpu_arch_put` 又漏掉 BLOCKED 和 OFF。省下的只是每次暂停至多一次中断。
   - 其余来源已核对（源码）：PMU 的 PPI 在没有 vCPU 时本来就被屏蔽；kick 在 idle 窗口里直接返回；EL2 定时器不看 `cur_vcpu`。
2. **放手时不清 `leaving`，从 `fix.diff` 删掉那三行。** 唯一的读者 `drained` 对非当前的 vCPU 直接放行，重置时会清零。RED 的变异“leaving kept at ack”抓不到，正因为它是多余的。删掉后 `lifecycle_model_test` 默认参数、`sched_test`、`pause_confirmation_test`、`ptdev_test`、`vm_lifecycle_test` 和三个竞争测试通过（实测）。
3. **vtimer PPI 按效果验收**：没有风暴，下一个 vCPU 的定时器照常工作。接受；“同时 deactivate”的变异能抓到。
4. **随机抓取率以 RED 的为准。** 四分之一的种子从不暂停或重置，好让 D4 露出来，所以达不到 16/16。变异表已换掉。
5. D1 在默认种子里抓不到（2000 个种子里 2 个，如 `LIFE_SEED=1108`），由定向用例负责。

### GREEN 之后的裁定

1. **D5 收进本片**（主会话裁定的范围变更）：同一个分支、同一种风暴，不修则 A5 过不了。修在维护中断的处理里，同意 GREEN 的方案。
   - 不改 `vgic_flush` 的提前返回：它也服务 kick，而且为 `lr_off` 的 vCPU（正在下线、列表已清空）返回；风暴的来源只有维护中断这一处。
   - 竞争收敛：处理函数读到 RUNNING，`vgic_flush` 里却已是 OFF，这一次什么也不做；中断再来一次，读到 OFF，写 0。
   - 安全：影子不动；这个 vCPU 再运行必须先 CPU_ON 或重置，经 `vgic_init` 和 `vgic_restore` 整个重写。
     它若还在 guest 里没退出，写 0 也清掉了 TC，但 `HCR_EL2.IMO` / `FMO` 仍为 1，SGI 寄存器照样陷入（源码与 Arm 架构，没有实测）；踢它出来的 kick 已在路上。
2. **D1 的次序**、**PMU 的再使能**：接受，见修复第 2、3 条。审查时并入了定向用例：`restart during the pick`、`PMU overflow while idle`。

### 放弃的方案


- 只在 `irq_handler.c` 比较绑定：D2 还在，每个使用者都要记得查。
- 销毁时清理所有队列：要拿别的 pCPU 的队列锁；取出处一个条件就够。
- OFF、BLOCKED 也 `put`：再次保存已经作废的内容。
- 用 `launched` 或代数识别旧的 `prev`：多一份状态，确认时放手不需要它。
- 看门狗到期后不再重装：与 SP805 自由运行的行为不符。
- 删掉 `sched_loop` 开头的绑定检查和 `restart_poll` 的“忘记”：模型里已多余（150 个种子通过），但 `sched_test` 的 `moved_case`、`leaving_case` 直接测它们。保留作后备。

## 范围

范围内：上面五处修复、PMU 的再使能、两个 host 测试、受影响的注释、ADR-0037 第 6 条。
范围外：弱内存序；物理 GIC；ptdev、IOMMU、Stage-2；`common/pci` 和直通释放路径（切片 firstreset）。新发现记为已知缺口，不追加。

## 验收标准

新测试 `tests/host/lifecycle_model_test.c`，在 `make host-test` 里。环境变量：`LIFE_SEED`（起始种子）、`LIFE_SEEDS`（个数）、`LIFE_STEPS`（每个种子的步数）。失败时打印种子、步数和不变量。

| # | 标准 | 怎样会假通过，怎样排除 |
|---|---|---|
| A1 | 默认参数通过，host-test 增加不超过 2 s（单线程） | 步数太少：A3 用同样的默认参数 |
| A2 | 同一种子跑两次，输出逐字节相同 | 只打印 ok：输出要含步数和各操作的计数 |
| A3 | 测试放到 005b78e3 的产品代码上，默认参数下失败：随机部分报 D2、D3、D4，D1 由定向用例报；只套 `fix.diff` 时 `maintenance while idle` 失败 | 编译失败也算“失败”：必须看到不变量的报错行 |
| A4 | 下面 D1–D5 的定向用例在修复前各自失败，修复后通过 | 用例没走到目标状态：每个都断言前置条件（队列里确有旧条目、`prev` 确为 BLOCKED 或 OFF 等） |
| A5 | 种子 1–102 × 2000 万步通过（手动运行） | 操作大多被拒绝：计数里重启、改绑定、CPU_ON 成功、ON_PENDING、定时器唤醒都不为 0，否则测试自己失败 |
| A6 | 变异表里“必须抓到”的全部抓到 | 变异没生效：先确认替换恰好一处且能构建；崩溃也算抓到 |
| A7 | 原有 host 测试不改期望值全部通过 | — |

定向用例：

- D1：旧条目留在 pCPU2，`v` 改绑 pCPU3 并启动；pCPU2 的循环丢弃它，不装载。次序：改绑和启动落在取出的过程中，也不装载。
- D2：`prev` 分别为 OFF、BLOCKED 时确认暂停，再重置；之后切换到别的 vCPU，重置过的寄存器仍为 0。x86 同样两种情形，查 XMM15 和 DR0（`lifecycle_x86_test`）。
- D3：确认后 `cur_vcpu` 为 NULL；idle 窗口里的 kick 和 vtimer PPI 不碰任何 vCPU，之后别的 vCPU 的定时器照常；放手时维护中断仍为高，pCPU 能回到 idle 睡眠。
- D4：SP805 的 `WDOGLoad`=0 和 i6300ESB 预装值 0，下一次到期都不早于 500 µs；大于下限的周期不变。放在 `vwdt_test`、`vwdt_esb_test`。
- D5：vCPU 的 LR 都已结束并标了 EOI，另一个 pCPU 停掉它的 VM；它的 pCPU 能回到 idle 睡眠。OFF 和 ON_PENDING 各一个用例；ON_PENDING 的状态由用例直接设置。
- PMU：放手之后、idle 窗口里溢出，PPI 23 被屏蔽；恢复后重新使能，中断送到。

变异（RED 实测，叠在 `fix.diff` + `maint.diff` 上；GREEN 在提交上重跑，必须抓到的仍全部抓到，个别数字不同，见 `green/mut.*`；74b5b34c 上又跑一次，40 × 100 万步加 16 × 2000 万步，见 `stack11/gate/mutants-life.log`；默认＝40 个种子 × 100 万步，长跑＝100 个种子 × 2000 万步）：

| 类别 | 变异（括号里是抓到的种子数） |
|---|---|
| 必须抓到，默认参数 | 确认时不放手（34/40）；确认时留着 `cur_vcpu`（32）；exclude 时留着（20）；去掉 vtimer 的 NULL 分支（17，崩溃）；vtimer PPI 同时 deactivate（17）；去掉看门狗下限（5）；CPU_ON 不入队（36）、不 kick（21）、不清 `launched`（18）、不设 x0（39）、ON_PENDING 当成功（35）、不查 `stopping`（1，长跑 55/100）；resume 漏掉 ON_PENDING（1，长跑 15/100）；CPU_SUSPEND 不复查（5）；不装唤醒定时器（33）；定时器不编程（34）；到期不重编程（40）；reset 不查暂停（24）；重启不理会 resume（5）；停机不设 `leaving`（12）；OFF 后 kick 直接返回（7）；`vcpus_off` 留着 `launched`（39）；切换时不 `put`（34）；清理 RAM 漏尾部（27）；查询不看确认（30）；确认时不忘 `prev`（74b5b34c 上 30/40，另有定向用例） |
| 必须抓到，只有长跑能抓 | 停机不 kick（49/100）；停机不在 `on_claim` 下（17）；不要 `on_claim`（8）；唤醒不 kick（4） |
| 必须抓到，由定向用例抓 | 取出时不查绑定；`sched_loop` 入口不清 `cur_vcpu`；维护中断在没有当前 vCPU 或它已停掉时不写 `ICH_HCR_EL2`；resume 不使能 PMU 的 PPI；看门狗下限改成 50 µs 或 1 ms |
| 抓不到，不要求 | idle 前不查重启或暂停（未处理的 kick 会唤醒 WFI）；不删唤醒定时器（只多一次空唤醒）；exclude 不入队（`pause_confirmation_test` 能抓到，实测）；`sched_loop` 开头的绑定检查和 `restart_poll` 的“忘记”（后备）；WFI 的几处复查和 vtimer 的 `sched_wake`（按源码有第二条路径，没有证明等价）。2026-12-28 补：陷入的 WFI 在 BLOCKED 之后的重查现在有定向用例守着，去掉或挪到 BLOCKED 之前都会失败；它不是多余的（[wfx-exit-jump](2026-12-28-wfx-exit-jump.md)） |

## 门禁

- `make host-test`、`make test`、`make test-linux`；`sched.c`、`vwdt.c` 是公共代码，x86 的 svm、vmx、DM 场景都要跑。
- QEMU 只在 D 上跑，跟随叠放门禁。

### RK3588 验收

常规 Linux 回归之外只加**一步**，同一次上电，叫 `PAUSE`。工具 `pausecyc <vmid> <次数>`（源码和静态二进制在 `lifemodel/arch/`，放进 initramfs；先用 3 次试一下）：
在 VM0 里暂停目标、等确认、保持 0–7 ms、恢复，再让它跑 3 ms；打印完成的次数和最长的确认时间。

| 段 | 做什么 | 通过 |
|---|---|---|
| P1 中断负载 | VM2 两个 vCPU，带 `--vblk`、`--vrnd`，后台循环读 `/dev/vda` 和 `/dev/hwrng`（同回归的 `HP2` 负载）。VM0：`pausecyc 2 500` | `rounds 500/500 … failed none`；之后 3 s 内 VM2 两个 CPU 的 arch_timer 计数和 virtio 中断计数都在增加；VM2 的 `dmesg` 没有 `rcu`、`hung`、`I/O error` |
| P2 负载下重置 | 负载还在，VM2 里 `reboot -f`，三次；每次到 shell 后重新加负载，再 `pausecyc 2 50` | DM 日志有三行 `dm: vm2 reset by the guest`，没有 `dm: vm2 pause:` 或 `reset:` 的错误；三次都到 shell，`50/50` |
| P3 负载下关机（D5） | 负载还在，VM2 里 `poweroff -f`，再由 DM 拉起；三次 | 每次 DM 都正常退出（rc=0），没有 `dm: vm2 pause:` 超时；再拉起都到 shell |
| P4 PMU guest | `--cpu_affinity 7,6 --rtvm --pmu`，两个 CPU 上各循环 `/pmu_count sample`。VM0：`pausecyc 2 500`；然后 VM2 里 `reboot -f` 一次 | `500/500`；停掉循环后 `/pmu_count sample` 的 rc=0，`arm-pmu` 计数继续增加；重启后同样 |
| 全程 | — | 控制台没有 `parking`、`panic`、`parked`；VM1 的网卡仍通 |

怎样会假通过：

- 负载没有跑起来：每段开始前先读两次中断计数，必须在增加。
- `pausecyc` 对着空闲的 VM：P1、P4 都要在负载循环还活着时跑，结束后查循环的进程还在。
- P4 不证明修复本身：溢出要恰好落在放手之后的 idle 窗口才会屏蔽 PPI 23，500 次也可能一次都没碰到。它证明的是没有回归；修复的证据是 host 用例。P3 对 D5 同理。

## 结果

| 检查 | 对象 | 结果 |
|---|---|---|
| 基线 | 005b78e3 的产品代码 + 测试 | 随机部分报 D2、D3、D4；定向用例报 D1–D4；审查用最终的测试在 da86c677 的产品代码上报 D1–D5 |
| 构建 | D1–D5 四个修复，逐个提交 | 六种配置 0 警告，`check-arch-boundary` 通过，`host-test` rc=0（`green/builds.sum`） |
| 长跑 | D1–D4 | 种子 1–102 只有种子 3 失败（D5）；103–300 通过 |
| 长跑 | 再加 D5 | 种子 1–300 × 2000 万步通过 |
| 耗时 | 默认参数 | host-test 增加 1.06 s，编译不计 |
| D 上的 QEMU | D1–D4，**没有 D5** | `make test` rc=0；x86 svm、vmx、DM svm 都是 rc=0；没有 `(round` 行 |
| `test-linux` | D1–D4 | 第一次 rc=2，第二次 rc=0。第一次是内核的 `hrtimer: interrupt took` 一行插进了命令的回显，测试框架的已知缺口（[停机竞态](2026-12-25-linux-gate-abort-race.md)）；日志 `green/linux-run1-tmp/` |
| 共用门禁 | 74b5b34c（与 firstreset 叠放，含 D5） | 全部 rc=0：`make test`、x86 svm / vmx、x86 Linux svm / vmx、x86 DM svm / vmx、`test-linux` × 3、soak、hsm-fuzz、OP-TEE。host-test 在每个提交上 rc=0、0 警告；种子 301–400 × 2000 万步通过；变异脚本 rc=0（`gate/sum`、`sumH`） |
| `hrtimer: interrupt took` | `test-linux`：D1–D4 两次，74b5b34c 三次 | 5 次里 2 次出现（6.69 ms、0.66 ms），旧日志 128 次里 4 次。读代码没有找到让 VM0 或 VM1 多等的路径（见下）。da86c677 与 74b5b34c 各跑 8 次：0/8 对 1/8（0.46 ms），没有显示差别，但排除不了升到 10–30%。另外各 30 次短启动：首次启动差 +0.005 s（95% −0.09..+0.10）（`gate/hrtimer/`） |
| 上述对比里失败的两次 | 74b5b34c，都是 rc=2 | 判断都不是本片引起的，见下 |
| RK3588 | 74b5b34c，回归 + `PAUSE` 一步 | 通过。P1：virtio 负载下 500/500，最长确认 140 µs；P2：三次重置后各 50/50（16、36、37 µs）；P3：四次关机，三次再拉起；P4：500/500（31 µs），重启后 50/50（11 µs），采样继续。VM1 网卡仍通（`board/board-stack11-1-linux.log`） |

**本片会不会让 VM0 或 VM1 多等**（源码；上表 5 次出现 2 次的问题）。没有找到这样的路径：

- `test-linux` 里 VM0 和 VM1 同在 pCPU0、1。每次取出多一次读和比较；时间片、入队、`sched_wake` 和 kick 的条件都没有改。
- 放手只发生在被暂停的 VM 上，多一两次写。VM0 从不暂停；VM1 只在自己重启时暂停，它的 vCPU 之后本来就要重新装载。
- 没有当前 vCPU 时，vtimer PPI 和维护中断各处理一次就停，不会比原来多。
- PMU 的再使能只对有 PMU 的 VM（实时、独占 pCPU）。看门狗的下限只会拉长小于 500 µs 的周期，这里的看门狗以秒计。
- x86 的 kick 也没有新来源：`xlin-vmx` 的 11.6 万 / 13.4 万次在旧日志的范围内。

**对比里失败的两次**（都在 74b5b34c 上，日志在 `stack11/gate/hrtimer/`）：

- **A8-h**：空闲时 VM0 和 VM1 的 vCPU1 各有 6147 次 WFI 退出每秒（上限 500）。这是空闲乒乓：WFI 让出还是阻塞的判断在 da86c677 上就是这样，本片没有改（源码；8 次基线没有碰上），由切片 wfxjump 修复。
- **B3-h**：实时 VM2 启动到一半没有输出。原因是 QEMU 11.1.4 的 TCG：ERET 清掉独占监视器，却不置事件寄存器，qspinlock 里 `LDXR` / `WFE` 的等待者就一直睡着。
  没有改动的基线停在同一处：反复拉起 VM2，基线 1/302，本片 1/314。单独的小程序在 11.1.4 上 3 次都卡住，在 9.2.4 上 3 次都通过。加延时放大后，基线 3/41，本片 3/112，本片在 9.2.4 上 0/156（`lifemodel/diag/`）。

## RED 与 GREEN

- **RED**：完成。真实的 vGIC、`guest/vm.c` 的保存恢复和 `handle_wfx` 都已链接，不再是抄写。host-test 增加 1.06 s。
- **GREEN**：`fix.diff` 加 `maint.diff`，减去裁定 2 的三行，再加上 PMU 的再使能、注释和预置值清理。四个修复提交：D2 + D3（两个 NULL 分支必须同时到）、D1、D4、D5。测试提交在最后，因为它在基线上是红的。每个提交都能单独构建并通过 host-test。
  删掉 `secondary.c` 等处的预置值后，`loop entry` 用例仍自己预置 `cur_vcpu`，继续有效。

## 已知缺口

- 模型是顺序一致的，弱内存序的错误看不到。
- VMX 的泄漏和修复只有源码证据：put / block 与 SVM 相同，load 是 VMWRITE，host 上没有跑。
- 维护中断风暴在真实硬件上的后果没有观察过。
- **放手之后，BLOCKED 的 vCPU 直到下一次被唤醒都不是当前 vCPU**（源码）：不只是等待确认的那一刻，恢复之后也一样，因为恢复不唤醒 BLOCKED 的 vCPU。这段时间里的 PMU 溢出或手工 pend 的 PPI 27 唤醒不了它。
  ~~中断不丢：电平或物理 pending 还在，下次切入时送到。~~ 普通的定时器不受影响，EL2 定时器会唤醒它。这个状态不是新的：以前兄弟 vCPU 或别的 VM 一切入，它也不再是当前 vCPU。没有已知的 guest 依赖它。
  触发条件：有 guest 靠这两种中断作唯一的唤醒源时，在恢复时检查它们。
  **已修**，见[lost-wakes](2026-12-28-lost-wakes.md)：实时 vCPU 独占 pCPU，没有别的唤醒源就没有“下次切入”，PMU 溢出会一直等下去。现在 PPI 23 的处理函数唤醒绑定在本 pCPU 的 PMU vCPU（cf9a938c）；
  手工 pend 而又投得出去的 PPI 27 让 vCPU 不睡下（62cc2d12）。
- 没有 ITS、直通和 Stage-2 缺页。
- **后续：扩展模型**。加上实时 VM、反向亲和性、销毁再创建；原型 `lifemodel/diag/model_rt.c`，60 个种子 × 1000 万步通过（诊断者报告，没有留下日志）。不在本片的测试提交里。
  2026-12-28 补：实时 VM（含 PMU 溢出）和正反两种次序的一对实时 vCPU 已加进模型；另加两条运行中就查丢唤醒的检查，不再只看收尾后的状态（[lost-wakes](2026-12-28-lost-wakes.md)）。

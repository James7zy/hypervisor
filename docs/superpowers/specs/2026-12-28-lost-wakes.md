# vCPU 丢唤醒：一条不变式，三处修正

状态：完成，关卡②通过（见第 12 节的裁定）。范围：vCPU 丢失或迟到的唤醒。
提交：F1 efc1611a、F2 62cc2d12、F3 cf9a938c、测试 1b614769，基线 1dc6b81d。审查时是 32f9d64e、da7c6219、f420cbc3、8b5ae001（基线 c57a8604）；
之后变基，并改了两处写法：F3 无锁读绑定和 `pmu` 改用原子读写（通用层 `launch_affinity` 的写也一并改），F2 去掉多余的括号。更早的 53fb9d30 是 8b5ae001 少三个定向用例。
证据目录：`hv-artifacts/rk3588-gates/lostwake/`，下分 `arch/`（查因和原型）、`red/`、`green/`；共用门禁和开发板在 `rk3588-gates/stack13/{gate,board}`。第 2–4 节的行号以 b60edfb2 为准。

证据等级：**复现**＝host 生命周期模型链接产品源码跑出来；**源码**＝只读代码得出；**推断**＝没有测。
没有任何一条在 QEMU 或板上复现过。

## 1. 结论

有一条不变式能盖住这一族，拆成两半，各有一个落点：

- **I1（进 guest）**：vCPU 进 guest 时，若它的待决集合里有能放进列表寄存器（LR）的中断，则本 pCPU 的 kick 还挂着，
  或者 LR 已满并开了维护中断。等价说法：**谁消费 kick，谁在离开处理函数之前 flush 当前 vCPU。**
- **I2（BLOCKED）**：vCPU 停在 BLOCKED 时，它没有任何待投的中断；之后新来的每一个都有人调 `sched_wake`。
  Active 或未使能的手工置位 PPI 27 投不出去，不算；使能它的那次写负责唤醒。

arm64 上 kick 只有一个消费点（`el2_irq_handler` 的 kick 分支），所以 I1 只需守这一处，不必每条返回路径各补一次。
I2 的重查原来写了两份，还漏一项，现在是一个判断。PMU 溢出原来是 I2 后半句的缺口：没有当前 vCPU 时无人被唤醒。

## 2. 回到 guest 的路径

| # | 路径（arm64） | 会不会 restore/flush | I1 |
|---|---|---|---|
| 1 | 换入：load / resume（`vgic_restore`） | 会 | 成立 |
| 2 | 同步退出后直接 eret；普通中断后 eret | 不会，也没消费 kick，kick 仍挂着 | 成立 |
| 3 | kick 分支走到末尾（`irq_handler.c:104`） | flush | 成立 |
| 4 | **kick 分支遇到待确认的暂停（`:93-97`），循环又选中自己** | **都不会，kick 已消费** | **不成立（P1）** |
| 5 | kick 分支，当前为 OFF 或 NULL（`:57-73`） | 下一个 vCPU 走 1 | 成立 |
| 6 | 空闲窗口里的 kick | 不提前离开，走到 flush | 成立 |
| 7 | 时间片到（`:180-192`），循环选中自己 | 不会，也没消费 kick | 成立 |
| 8 | WFI 陷入：已有 LR 待决 / 让出 / 阻塞后重查自唤醒 | 阻塞时 `vgic_block` 先 flush | 成立 |
| 9 | CPU_SUSPEND 自唤醒、BLOCKED_IO 完成 | 同 8；IO 期间 kick 走 6 | 成立 |

ack 在 flush 之前，所以 flush 之后才发布的中断会再挂一次 kick，不会漏。

x86：`x86_irq` 收到 kick 不碰待决集合，只在有未确认的暂停时才置抢占标志；每次进 guest 都经 `vcpu_arch_run`，关中断后调
`x86_init_take` 和 `irq_flush`（`vmx.c:945-957`、`svm.c:592-598`）。I1 本来就在唯一入口处成立。
HLT 阻塞后重查 `x86_irq_wakeable`（`x86/common/vmexit.c:216-243`），I2 成立。结论是源码级，x86 不改。

## 3. 待决集合怎样变大

| 来源 | 目标在 guest | 目标 BLOCKED | 判定 |
|---|---|---|---|
| SPI 注入、改路由、`off_move` | 置位后 kick | `sched_wake` | 成立（I1 修后） |
| SGI（`vgic_sgi.c`） | kick | `sched_wake` | 同上 |
| GICR ISPENDR0 / IGROUPR0 / ISENABLER0 | 本核 flush 或 kick | `drain` + `sched_wake` | 成立 |
| GICD 使能、组、CTLR | 只 kick | 不唤醒；但 BLOCKED 前重查把“未使能”也算上，集合必空 | 成立 |
| LPI（`vgic_its.c`） | kick | `lpi_woken` | 源码；模型没有 LPI |
| flush 放回、挤出 | 维护中断再补 | 阻塞前重查 | 成立 |
| 电平线重采样 | flush | `vgic_block` 里先 flush | 成立 |
| GICR ISENABLER0 使能 PPI 27，它有手工置位 | 物理 PPI 随即触发 | 原来不唤醒；**现在也 `drain` + `sched_wake`** | 随 F2 补上 |
| 虚拟定时器到期 | PPI 27 | `hv_timer` 唤醒 | 成立 |
| **手工置位的 PPI 27（`timer_ppi_pend`）** | 物理 pending | **重查不看它** | **不成立（M3）** |
| **PMU 溢出，PPI 23** | `vgic_pmu_pend` | 有当前 vCPU 才唤醒；**暂停后没有** | **不成立（PMU）** |

## 4. 发现与裁定

| 编号 | 位置 | 场景 | 最坏后果 | 证据 | 裁定 |
|---|---|---|---|---|---|
| F1（P1，major） | `irq_handler.c:93-97` | 邻居 VM 的暂停与给 V2 的 SPI/SGI 合成一次 kick | V2 独占后在硬件 WFI 里睡到下一次 kick；时间片不救 | 复现 | 修 |
| F2（M3，minor） | `vmexit.c:200`、`vpsci.c:177` | PPI 27 Active 时写 ISPENDR0，关 CNTV，EOI 后马上 WFI 或 CPU_SUSPEND，有邻居排队 | V2 停在 BLOCKED，邻居换入时物理 pending 被清 | 复现 | 修 |
| F3（PMU，major） | `irq_handler.c:166-172` | 直通 PMU 的 VM 阻塞、被暂停，计数器溢出（恢复前或恢复后都行） | PPI 23 被屏蔽，只有换入才重开，而没人换入它。实时 vCPU 没有时间片，永久睡 | 复现 | 修 |
| F4（minor） | `svm.c:610-615` | guest 用 CR8 降 TPR 不退出，被挡的中断等下一次退出 | 注释写“最多一个时间片”，对实时 vCPU 不成立，无上限 | 源码 | 已知缺口 |

F1 的自然触发：同一 pCPU 上任一 VM 被暂停、DM 复位，或静态 VM1 重启（`vm_guest_stop` 暂停并 kick）。
实时 vCPU 独占 pCPU，自己的暂停走换出再换入，所以 **F1 到不了实时 vCPU**（源码）。

F3 不容易碰到（源码）：实时 vCPU 独占 pCPU，WFI 一般不陷入，被暂停时走换出；要 BLOCKED 通常得调 CPU_SUSPEND，
溢出还要落在放手之后。RK3588 上有 `HPMD`，EL2 里只剩周期计数器还在走。碰到了就不会自己好，所以仍按 major 修。

实时 VM2 静默 90 s（B3-h）：**本表没有吻合的路径**，也确实不是丢唤醒。原因是 QEMU 11.1.4 的 TCG 在 ERET 时不置事件寄存器，
guest 停在 `LDXR` / `WFE`，见 [lifecycle-model](2026-12-28-lifecycle-model.md) 的“对比里失败的两次”。

## 5. 设计

1. **F1**：`vgic_flush(cv)` 从 kick 分支末尾上移，紧跟 `vgic_lr_clear_asked(cv)`，在任何离开之前。只移动，不新增调用。
2. **F2**：`vgic.h` 加一个内联判断 `vgic_must_wake(v)`，两处重查都改用它：LR 待决、SPI/LPI 集合、`sgi_pending`，
   以及 `timer_ppi_pend && !timer_ppi_active && !timer_ppi_masked`。
   - Active 或未使能的 PPI 27 投不出去。算进来，有邻居时 vCPU 就从睡着变成和邻居来回让。
     `timer_ppi_active` 由 `vgic_block` 里的 `vgic_save` 刚写好。
   - 未使能的不算，就要有人在使能时唤醒它：写 `GICR_ISENABLER0` 使能 PPI 27 时，`timer_ppi_pend` 也算待决，
     走已有的 `post->drain` 和 `sched_wake`，与 SGI 相同。
   - SPI 和 SGI 不同：未使能的仍算唤醒理由，因为之后使能 SPI，或打开分发器放行 SGI，最多 kick 这个 pCPU，叫不醒不是当前的 vCPU。
   - **订正**：原设计没有 `!timer_ppi_masked`，会让本来睡得着的 WFI 空转。GREEN 发现，改动已获批准。
3. **F3**：PPI 23 的 else 分支，屏蔽并 deactivate 之后，对绑定在本 pCPU 的 PMU VM 的 vCPU 调 `sched_wake`。
   非 BLOCKED 时是空操作。换入时 `vcpu_arch_resume` 重开 PPI 23，电平线还高，中断随即投递。
   VM 仍在暂停时，它变 RUNNABLE，被循环丢掉，恢复时重新入队。

热路径成本：F1 为零（同一次 flush 换个位置，只有遇到待确认的暂停时才多一次）；F2 在陷入的 WFI 和 CPU_SUSPEND 上最多多读三个字段，写 ISENABLER0 时多读一个；
F3 只在“没有当前 PMU vCPU 时溢出”这条冷路径上。

**模式检查**：不引入 GoF 模式。F2 是把重复判断收成一个函数；为三处修正建“唤醒源”观察者表会增加间接层，放弃。

### 放弃的方案

- **像 x86 那样在 `vcpu_arch_run` 里 flush**：换入时会 flush 两次，每次进 guest 都要扫集合；
  而且空闲窗口里的 kick 已被消费、vCPU 不进 guest，仍然要在处理函数里 flush。只在入口 flush 的原型让 7 个定向用例失败。
- **暂停分支里单独补一次 flush**：能修 F1，但以后再加一条离开路径还会漏。
- **恢复 VM 时唤醒全部 BLOCKED vCPU**：改通用代码，x86 HLT 会假醒，也盖不住恢复之后才来的溢出。
- **恢复时查一次有没有待投**：同样盖不住恢复之后的溢出。
- **暂停后保留 PPI 23 使能**：电平线会形成中断风暴。

## 6. 随机模型为什么漏了 F1

1. 收尾时每个 guest 都做 CPU_SUSPEND，阻塞里的 flush 和重查把丢的中断捡了回来。
2. 检查 36 只看收尾后的静止状态，中途睡多久都不算错。
3. F2、F3 的条件从未出现：不对 PPI 27 写 ISPENDR0，没有实时加 PMU 的 VM，也不开关使能。

现在的做法：

- **检查 48，I1 的直接断言**：kick 发出时，记下目标 pCPU 上哪些 vCPU 有东西在等；flush 当前 vCPU 或换入时清掉。
  进 guest 时记录还在、集合里仍有可投的、没有新 kick，也没有人会来补，就失败。
  “会来补”指某个 LR 带 EOI 标记、开了 UIE，或维护中断线为高：LR 满时剩下的中断本来就该等。
- **检查 47，带宽限期的丢唤醒断言**：vCPU 停在 BLOCKED，或在 guest 里往下走，有东西可投而没有人会来，就开始计。
  谁置待决，谁在离开 hypervisor 之前唤醒或 kick，所以宽限期不是步数：开始时在 hypervisor 里的每个 pCPU 都出来过一次，仍然如此，才失败。
  定时器和时间片不算“有人会来”，因为实时 vCPU 没有时间片。
- **检查 46**：取下一个中断或进 guest 之前，上一个中断的优先级必须已经降下。
- **随机事件**：PPI 27 手工置位（含 EOI 后立刻睡下）、SPI 和 SGI 的使能开关、更多实时 VM 及 PMU 溢出，
  以及占 pCPU2、3 的一对实时 vCPU，正反两种次序。
- **检查 36** 只对已使能的中断要求送达。

两条检查的边界：

- 47 和 48 分工：F1 由 48 抓，F2、F3 由 47 抓。48 在进 guest 时就停，看不到后果；要看中断真的丢了，用 `LIFE_MASK` 关掉它。
- 47 每 16 步看一次，只在随机部分看。改成每 1 步、每 7 步，在修好的产品上也不误报（`red/grace-sampling.txt`）。
- 47 不看 `timer_ppi_masked`：手工置位后又关掉的 PPI 27 会被它误判成丢失。随机部分从不关 PPI 27，所以碰不到；
  这种情形由定向用例守。以后要随机开关 PPI 27，先给 47 加上这个条件。
- 47 抓不到空转：去掉 `!timer_ppi_active` 或 `!timer_ppi_masked`，随机部分全过，只有定向用例失败。

收尾仍用 CPU_SUSPEND：改成 WFI 时模型多半无法静止（3000 个种子里 2965 个失败于检查 37），而检查 47、48 已不依赖收尾。

检出率（最终的产品和检查；每种子 100 万步；“缺 X”指另两处已修；`green/mutants.txt`）：

| 产品 | 种子 1–42 | 种子 1–1200 | 报错的检查 |
|---|---|---|---|
| 缺 F1 | 4 | 154 | 48 |
| 缺 F2 | 5 | 244 | 47 |
| 缺 F3 | 1 | 28 | 47 |
| 三处全修 | 0 | 0（1–3000 也是 0） | — |

未修的产品上，默认 40 个种子有 10 个失败（检查 48 六个，47 四个），另有 8 个定向用例失败（`arch/mut-8b5ae001.txt`）。
旧模型在同样的产品上 6000 个种子全过。原型时 F2、F3 每 1200 个种子只有 6、11 个失败；RED 调了随机事件的比例后才到现在的数。
F3 在默认参数下仍可能漏，靠定向用例。

## 7. 范围

**做**：上面三处产品修正；生命周期模型的两条检查、随机事件和 10 个定向用例。
**不做**：B3-h 与 WFE；F4；恢复语义；x86 代码；调度策略；LPI 或直通中断进模型。

## 8. 验收标准

测试者只需本节。RED 在基线上跑，GREEN 在三处修正都合入后跑。

| # | 标准 | RED | GREEN |
|---|---|---|---|
| A1 | 定向：V2 在 guest 里独占，暂停 V3 的 VM 与给 V2 的 SPI 共用一次 kick，V2 收到。SGI 同样一例 | 失败 | 通过 |
| A2 | 定向：PPI 27 Active 时手工置位、关 CNTV、EOI、立刻 WFI，邻居在排队，V2 再次收到 27。CPU_SUSPEND 同样一例 | 失败 | 通过 |
| A3 | 定向：同 A2 但不 EOI 就 WFI，V2 停在 BLOCKED，不空转 | 通过 | 通过 |
| A3b | 定向：同 A2，但置位后用 ICENABLER0 关掉 PPI 27 再睡，V2 停在 BLOCKED；之后别的 vCPU 用 ISENABLER0 打开它，V2 收到 27 | 前半通过，后半失败 | 通过 |
| A4 | 定向：实时加 PMU 的 VM 阻塞后暂停，溢出在恢复前到，恢复后 V2 收到 23。溢出在恢复后到，同样一例；VM 的第二个 vCPU 在另一个 pCPU 上，同样一例 | 失败 | 通过 |
| A5 | 随机：`LIFE_CASES=0`，种子 1–3000，默认步数，零失败 | 检查 48 报 F1 | 零失败 |
| A6 | 默认 `lifecycle_model_test` 不超过原来的 2 倍用时（1.10 s → 1.40 s，`stack13/gate/sumH`） | — | 通过 |
| A7 | `make host-test` 全过；每个提交单独构建并通过 | — | 通过 |
| A8 | RK3588：第 9 节的 PMU 步骤 | — | 按那里的判据 |

### 怎样会假通过

- A1：两次 kick 没有真正合并。用例须断言 V2 在 guest 里、V3 已 BLOCKED、队列为空、暂停未确认、只有一个 kick 挂着。
- A1：单看检查 48 会在进入时就停。须再用 `LIFE_MASK` 关掉 48 跑一次，看到中断真的丢了（检查 36）。
- A2：PPI 在 WFI 陷入前先进了 EL2，走的是普通路径。EOI 与 WFI 之间不能有可中断的步骤。
- A2：没有邻居排队，WFI 不陷入。须断言 WFI 确实陷入。
- A4：溢出时还有当前 vCPU。须断言 `cur_vcpu == NULL` 且 pCPU 已睡。
- A5：新事件没有发生。汇总行的 “hand-pended timers slept on” 和 “PMU overflows” 都要大于零。
- 检查 47、48 恒不触发：由下面的变异证明。

### 变异

| 变异 | 须失败于 | 结果 |
|---|---|---|
| flush 放回暂停分支之后 | A1、A5 | 抓到 |
| flush 只对实时 VM 做 | A1 | 抓到 |
| 判断里去掉 `timer_ppi_pend`；只在 WFI 或只在 CPU_SUSPEND 里用新判断 | A2 | 抓到 |
| 只在 Active 时才算 `timer_ppi_pend` | A2 | 抓到 |
| 去掉 `!timer_ppi_active` | A3 | 抓到 |
| 去掉 `!timer_ppi_masked`；ISENABLER0 不看手工置位 | A3b | 抓到 |
| 去掉 LR 项 | A5 | 抓到（21 / 42） |
| 去掉 SPI 项；去掉 SGI 项 | 已有用例 “what ends a WFI” | 抓到 |
| 去掉 PMU 唤醒；唤醒别的 pCPU 的 vCPU；只唤醒 vCPU0 | A4 | 抓到 |
| resume 不使能 PPI 23 | A4 | 抓到 |
| 只在入口 flush | 已有 7 个定向用例 | 抓到 |
| LR 用尽时不开 UIE | — | **抓不到**，见已知缺口 |
| 暂停分支自己再 flush 一次 | — | 等价，不要求 |

合入的代码上重跑（`stack13/gate/mutants-lw.txt`）：24 个变异抓到 22 个。没抓到的两个是 UIE（已知缺口）和表中等价的那一个。
“只唤醒 vCPU0”和 A3b 的两个，默认参数下只能指望定向用例。那次运行把种子 1–42 分成两组，组太小时测试会报 “no refused: the mix proves nothing”；
这是覆盖自检，不算抓到（`gate/mut-untagged.txt`）。

## 9. 必需的门禁

- `make host-test`；arm64 `make test`；`make test-linux` 至少 3 次（B3-h 若出现，按已知问题单列，不算本片失败，也不算通过）。
- 长跑 soak 一轮，含 VM1 反复重启且有邻居共用 pCPU；OP-TEE 门禁。
- x86 产品代码不变：构建加 x86 host 测试即可。
- RK3588：双 Linux 到 shell，再加 A8，见下。

### A8：RK3588 上的 PMU 步骤

**要回答的问题**：F3 靠 PPI 23 是电平触发。处理函数屏蔽并 deactivate 之后，要靠还高着的线在重新使能时再触发一次。
hypervisor 从不写 `GICR_ICFGR1`，用的是固件或复位留下的值。若是边沿，F3 唤醒了 vCPU，中断还是没有。

**已确认是电平**：另做一个只读诊断版，启动时打印 `GICR_ICFGR1`，8 个 pCPU 都是 0（PPI 23 的 bits 15:14 = `0b00`；`board-stack13-2-diag.log`）。
诊断代码不在产品里。只对这块板和它现在的固件成立。

**做法**：VM2 用 `--cpu_affinity 7,6 --rtvm --pmu`。

1. 两个 CPU 上各循环 `/pmu_count sample`（用 `taskset` 固定），**每一次**都记下它打印的 cycles N，以及 `/proc/interrupts` 里 `arm-pmu` 这一列在前后的差 D。先不暂停，各跑 50 次，作为对照。
2. 循环还在跑时，VM0 执行 `pausecyc 2 500`，继续逐次记录。
3. 停掉暂停，再各跑 50 次。

**通过**：`500/500`；每一次 rc=0；每一次 |D − N ÷ 100000| ≤ 1。
**失败**：某一次 D 少了 1 次以上。溢出中断停了而计数器还在走，N 照涨、D 不涨，正是边沿触发（或丢失）的样子。

**判据改过**：原来写的是“第 2、3 步每一次的 D ÷ (N ÷ 100000) 都在第 1 步的范围内”，**这一条没有达到**：684 次里 181 次低于第 1 步的下限。
看过数据之后，由总架构师改成上面这条。理由：

- 从第 2 步中途（两个 CPU 都在第 15.5 秒）到结束，每次运行的 N 从 6010 万降到最低约 2300 万，D 同步从 601 降到最低 229。
  Linux 在 VM2 里调低了 perf 的采样率上限（`perf: interrupt took too long … lowering kernel.perf_event_max_sample_rate to 4750`），之后限流，事件停着时 N 和 D 都不走。
  没有本片的 stack11 上也有同样的内核消息。
- D 是 N ÷ 100000 取整，差别总在 0 到 1 之间。N 小了，同样的零头让比值变低，与丢中断无关。旧判据量的是零头。
- 新判据仍能抓到要找的失败：限流让 N 和 D 一起停，丢中断只让 D 停。

**怎样会假通过**：

- 只看总数在涨。`pmu_count` 每次开始和结束都会清溢出位，丢一次只影响那一次运行，下一次又正常，所以必须逐次比较。
- 把 guest 里的 “Level” 或 guest 读到的 `GICR_ICFGR1` 当证据：那是 vGIC 模拟的值。原生 Linux 的也不算，它自己会写这个寄存器。
- 没有一次溢出落进 F3 的分支。`pmu_count` 只数 EL0，溢出要恰好发生在退出 guest 的那一刻，500 次很可能一次也没有（推断），而且现有日志和计数都看不出有没有。

所以 A8 通过说明没有回归，**不证明 F3 在板上走过**。F3 的证据是 host 用例，加上“PPI 23 是电平”这一项读数。

- 独立审查按 REVIEW.md，中断与调度路径按高风险。

## 10. 实施

三个独立的修复提交，测试是第四个，所以每个提交都能过 host-test。`handle_wfx` 由 Makefile 从 `vmexit.c` 截取，
并要求恰好两个函数，所以 `vgic_must_wake` 放在 `vgic.h`。

## 11. 已知缺口

- **别的 vCPU 关掉 PPI 27 时，手工置位可能丢**（GREEN 和审查第 2 条；源码，没有复现）：对别人的帧写 `ICENABLER0` 只记 `timer_ppi_masked`，
  物理 PPI 27 到目标下次换入或下次触发才关。这期间手工置位的 PPI 若进了 EL2，处理函数先清 `timer_ppi_pend`，再因为已屏蔽而不投递。
  之后 ISENABLER0 看不到它，这次置位就没了；定时器自己的电平线不受影响。基线就有。Linux 只关自己帧上的 PPI 27，也不手工置位。
  触发条件：有 guest 依赖它时，在屏蔽分支里保留 `timer_ppi_pend`。
- **手工置位的 PPI 23 在没有当前 vCPU 时被取走就丢了**（审查第 3 条；源码，基线就有）：guest 在 HW 副本 Active 时写 `GICR_ISPENDR0`，
  置位落在物理 PPI 23 上。F3 的分支屏蔽并 deactivate 之后，线是低的，重新使能也不会再触发。F3 只对真正的溢出（电平）成立。
  模型的 `gic_ppi_set_pending` 忽略 PPI 23，看不到这一条。Linux 从不手工置位 PPI 23。触发条件：有 guest 依赖它时，像 `timer_ppi_pend` 那样按 vCPU 记下。
- PPI 23 是电平，只在这块 RK3588 上读过（第 9 节 A8）。hypervisor 不设置也不检查它。换板子或固件时要重新确认；若是边沿，启动时要把它配成电平，否则 F3 不成立。
- 去掉 UIE 的变异抓不到：没有查明是等价，还是模型缺少那种情形。
- F4：SVM 上 CR8 降 TPR、NMI 屏蔽窗口的迟到投递，对实时 vCPU 无上限。改法已写在 `svm.c` 注释里，另立一片。
- SPI、SGI “待决但未使能”也算唤醒理由：guest 带着它反复 WFI 会空转，不丢中断。这是现有取舍，不改。
- VM1 有待处理的重启、而另一个 guest 独占在硬件 WFI 里时，循环最多晚一个时间片接手。
- 模型是顺序一致的，看不到弱内存序问题；没有 LPI、直通中断。
- F3 每次溢出扫一遍 VM 表，VM 数量很小；若变大，改成每 pCPU 记录 PMU vCPU。

## 12. 结果

| 检查 | 对象 | 结果 |
|---|---|---|
| RED | 基线产品 + 8b5ae001 的测试 | 8 个定向用例失败（A1、A2 各两例，A3b 后半，A4 三例），A3 和 A3b 前半通过；40 个种子里 10 个失败。关掉检查 48 后，A1 两例报检查 36，中断确实丢了（`arch/mut-8b5ae001.txt`、`red/base-mask48.txt`） |
| 构建、host-test | 三个修复提交和 53fb9d30，逐个 | arm64 QEMU、RK3588 各配置和 x86 svm / vmx 的 stub 都是 0 警告；`check-arch-boundary`、`host-test` rc=0（`green/builds.sum`） |
| 随机，修好后 | 53fb9d30 | 种子 1–3000 × 100 万步、1–102 × 2000 万步通过（`green/model-*.txt`）；RED 另跑过 1–15000 × 100 万步（`red/green-15000x1M.txt`） |
| D：`make test` | 53fb9d30 | rc=0，64 个 ALL PASS |
| D：`test-linux` | 53fb9d30，2 次 | rc=0 |
| 审查 | c57a8604..8b5ae001 | PASS，没有 blocking 或 major，4 条 minor（`review.md`）：1（无锁读绑定改用原子读）和 4（多余的括号）改进代码，2、3 记为已知缺口。另跑种子 100001–103000 × 100 万步，零失败；去掉“PMU 唤醒”那个变异没有编译成，未复核 |
| 共用门禁 | d2462cff（本片加 iommu 只读 RAM 那一片） | 全部 rc=0：`make test`（64 个 ALL PASS）、x86 svm / vmx 的 `test-x86`、Linux、DM、`test-linux` × 3、soak、OP-TEE（tee、dm_tee）。三次 `test-linux` 的空闲 WFX 都是 0/0/0/0，看门狗都在第一轮过，没有静默的 VM2（`gate/sum`） |
| 共用门禁，host | 栈上每个提交 | host-test rc=0，构建 0 警告（`gate/sumH`、`builds.sum`）；在 1dc6b81d 的产品上 RED 重现，8 个定向用例和 10 个种子失败；种子 1–3000 × 100 万步通过 |
| RK3588 | d2462cff，一次回归加 PAUSE 和 A8 | 通过。`pausecyc` 各轮 500/500，A8 那轮最长确认 16 µs。A8：684 次 rc 都是 0，D 比 N ÷ 100000 少 0.002–0.999，没有一次超过 1；原判据没有达到，见第 9 节（`board/a8-pmu.out`、`a8-pmu.txt`） |
| RK3588，诊断版 | 产品代码加一行只读打印 | 8 个 pCPU 的 `GICR_ICFGR1` 都是 0：PPI 23 是电平。之后开发板已恢复原镜像（`board/restore.sum`） |

### 裁定（关卡②，Quality 环架构师，2026-12-28）

**通过**，可以合入。

- 三处修正的证据都是 host 模型：基线上必然失败，修好后必然通过，去掉任一处又失败。QEMU 和开发板只说明没有回归。
- A1–A7 达到。A8 按改后的判据达到。判据是看过数据后改的，我核对了原始记录：接受，因为新判据仍能区分“限流”和“丢中断”，也没有一次接近两次的差额。
- 审查的 1、4 已改进代码，改动小，由最终提交上的完整门禁覆盖，没有另做一次审查；2、3 和 UIE 变异记为已知缺口，都不挡合入。

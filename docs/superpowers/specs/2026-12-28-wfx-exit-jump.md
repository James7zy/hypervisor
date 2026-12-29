# 两个空闲 vCPU 又开始来回让 pCPU：WFX 退出跳两个数量级

状态：完成，关卡②通过（见“裁定”）。基线 `74b5b34c`。提交：fix `d2019899`、test `07f78f44`（变基到 `0e15351a` 之后；之前是 `ff828785`、`b60edfb2`，内容相同）。审查后改过一次：fix 原为 `79430ec6`，只改了提交说明，文件相同；test 原为 `f48acb74`，多了 A3b。证据在 `hv-artifacts/rk3588-gates/wfxjump/`：`arch/`（查因，下文不写目录的文件都在这里）、`red/`、`green/`。前一片：[arm-wfi-block](2026-12-23-arm-wfi-block.md)，本片处理它用 `ponytail:` 注释留下的那一种情况。

## 观察

VM2RS 这一步（VM2 带 blk、rng 反复重启）里 pCPU1 上两个 vCPU 的增量。脚本 `tools/st.py`，全部数据 `stats-deltas.txt`。

| 板上运行 | VM0.1 WFX | VM1.1 WFX | 两者之差 | VM1.1 的 KICK | 两者的 IRQH |
|---|---|---|---|---|---|
| stack7 | 432449 | 433254 | 0.19% | 211548 | 5535 / 47 |
| stack8 | 613482 | 614288 | 0.13% | 205786 | 5553 / 40 |
| stack11 | 183501 | 184054 | 0.30% | 139878 | 6514 / 172 |
| stack6 | 5 | 4 | – | 101 | 7327 / 128 |
| stack9 | 48 | 48 | – | 170 | 7513 / 207 |
| stack10 | 24 | 30 | – | 121 | 5529 / 168 |

- **不只 VM2RS**：stack11 的 PAUSE 一步是 239660 / 239660，SEA 是 28068 / 28072；HP 一步六次运行都有 1.1 万到 2.6 万，差不超过 0.05%。stack6、9、10 只是在 VM2RS 里没碰上。
- **成对**：同一窗口里 VM0 和 VM1 的次数几乎相等，差最多 0.3%（上万次的窗口；几百次的窗口最多差 2.6%）。
- **中断没有跟着涨**：VM1.1 的 vtimer 中断只有几十次。
- **KICK 换了记账的人**：这一步里 VM0.0 给 VM0.1 发约 20 万次 SGI，KICK 记在当时占着 pCPU1 的 vCPU 上。不跳的三次几乎全在 VM0.1（18 万到 22 万，VM1.1 只有 101 到 170），跳的三次 57% 到 87% 在 VM1.1。也就是说，跳的时候空闲占着 pCPU1 的是 VM1.1。
- **持续多久**：`stats` 只在一步的首尾各取一次，日志看不出起止时刻。按 2026-12-23 板上实测的每 vCPU 4.7 万次/s 折算，三次分别约 9 s、13 s、4 s（推断，不是测量）。

## 原因

`handle_wfx` 在有别人排队时，只让“自己的 CNTV 开着”的 vCPU 睡下（`wfi_own_wake`），其余 yield。Linux 的空闲 CPU 如果一个定时器都没有，会把时钟事件设备停掉（oneshot stopped，`CNTV_CTL.ENABLE=0`），于是它 yield。两个这样的 vCPU 共用一个 pCPU 时就互相让：

1. 两个里先睡的一个 BLOCKED，另一个独占 pCPU1（留守者）：WFI 不陷入，睡在硬件上，状态仍是 RUNNING。
2. BLOCKED 的那个被叫醒、入队，留守者的 TWI 打开。
3. 两个都再次 WFI 时队列都不空，定时器又都停着：都 yield。
4. 队列从此不空，谁也不睡。直到其中一个带着定时器进入空闲，它 block，另一个独占。

**各次运行为什么不同**（推断，与 KICK 的分布一致）：看这一步开始时谁是留守者。留守的是 VM0.1，叫醒它不经过队列，SGI 再多也不会触发；留守的是 VM1.1，VM0.1 每次被叫醒都要排队，20 万次里总有定时器都停着的时候。QEMU 上只在 VM0 里反复叫醒 vCPU1，36 个窗口一次也没触发，也符合这一点。

### 假设与判别

| 假设 | 它会留下什么 | 结果 |
|---|---|---|
| H1 两个停了定时器的 vCPU 互相 yield | 两个 VM 次数相等；VENG1=1、ENABLE=0；一方有定时器就停 | 是（QEMU 直接计数，板上由成对和 KICK 间接支持） |
| H2 有挂起但被屏蔽的中断，WFI 立即返回 | 只有一个 vCPU 涨，另一个要等 10 ms 时间片 | 否：成对；QEMU 上计数为 0 |
| H3 BLOCK 后因未使能的挂起中断自己唤醒 | 一个涨，或两个 VM 同时有这种中断 | 否：QEMU 上计数为 0 |
| H4 已过期的定时器让 block 反复被叫醒 | IRQH 或 CNTHP 跟着涨 | 否：IRQH 只有几十 |
| H5 陷入的 WFE、WFIT、WFET | – | 否：TWE 是清的；板上的 CPU 没有 FEAT_WFxT |
| H6 VM0、VM1 之间的 SGI | – | 否：SGI 只发给本 VM 的 vCPU |

### 证据

- **QEMU，直接计数**（`exp1.log`；产品代码加计数，`tools/instr.py`）：产品的判断下，gate 自己的 `idle_wfx` 两次里有一次量到 VM0.1、VM1.1 各 6284 次/s，紧接着的窗口各 8443 次/s，**全部**记在“VENG1=1、ENABLE=0 而 yield”上；挂起、IMASK、PPI 屏蔽、自己唤醒四项都是 0（复现）。
- **同一次启动里换成本片的判断**：两次 `idle_wfx` 都 ≤ 0.33 次/s，44 个窗口没有一次 yield。次数少，不能单独当作修好的证明。
- **第二次探测**（`exp2.log`）：36 个产品窗口、36 个改后窗口都没有触发，见上。
- **完整的 `test-linux` 自己碰上了**（`stack11/gate/hrtimer/A8-h.log`，基线 `74b5b34c`，没有改过的门禁）：空闲检查报 VM0.1、VM1.1 各 6147 次/s，两个 vCPU0 都是 0，rc=2。那次对比共 16 次运行（`da86c677`、`74b5b34c` 各 8 次，判断相同），另外 15 次都是 0。所以这项检查在旧规则上会偶发失败。
- **专门去碰**（`red/a6-base.log`）：两个 VM 的两个 CPU 之间各跑一条管道，停下后再量，10 轮里 1 轮，各 8061 次/s。
- **host**：`lifecycle_model_test` 里链接的是产品的调度循环、vGIC 和 `handle_wfx`。两个停了定时器的空闲 vCPU 放在 pCPU2 上，2 万步内陷入 91 次 WFI，pCPU 一直不睡；改后每轮不超过 4 次，两个都 BLOCKED，pCPU 睡下，SPI 各自叫醒（复现）。

### 代价

- 对邻居：两个都空闲才会这样，邻居一有活干就轮到它，抢不走多少时间。只有一方空闲时，每个 10 ms 时间片多一次来回切换（QEMU 实测约 98 次/s）。
- 对功耗：pCPU1 整段时间 100% 忙，不进 WFI，而且可以一直持续下去。没有量过功率。
- 功能不受影响。会失败的只有 `test-linux` 的空闲检查，见上面的 A8-h。

## 结论

不是 guest 的问题：Linux 停掉不用的时钟事件设备、然后 WFI，是正常做法，真机上会一直睡到下一个中断。是 hypervisor 的 yield/block 判断漏了这种 vCPU，要修。

## 设计

`wfi_own_wake` 的条件改成只看 `ICH_VMCR_EL2.VENG1`：

- VENG1=1：block。中断接口开着，叫醒它的是中断。**这和独占 pCPU 时不完全一样**：独占的 vCPU 睡在硬件上，10 ms 时间片中断会结束它的 WFI，guest 往下走（实时 vCPU 没有时间片，除外）；共用时它一直 BLOCKED，直到有中断给它。代价见已知缺口 5。
- VENG1=0 且有人排队：仍 yield。没有 GIC 的桩 guest（debug、ctxsw 的 GPR 轮转、bench_ctxsw）靠它。
- 前面的“有挂起中断就返回”和 BLOCK 后的重查都不动。

**为什么睡下是安全的**：`CPU_SUSPEND` 早就不看定时器、一律 block，靠同一套唤醒。vCPU 睡着时待决集合是空的（重查保证），之后往里加东西的一方都会 `sched_wake`。所以**那个重查从此不能少**：现在去掉它，有邻居、没定时器的 vCPU 只是 yield；改后会一直睡过去。两种情形，host 用例都证实了：

- SPI 先挂起，别的 CPU 后使能它、把它改成 Group 1，或打开分发器；
- SGI 先挂起，别的 CPU 后打开分发器（RED 发现）。

这些写操作最多 kick 这个 pCPU，只对当前 vCPU 有用。各唤醒源逐条核对的结果在 `red/wake-sources.txt`。

落点：

| 文件 | 改动 |
|---|---|
| `vmexit.c` | `wfi_own_wake` 只剩 VENG1，去掉用不到的参数；它和 `handle_wfx` 的注释改写，去掉 `ponytail:` 那段，重查处写明为什么不能少。函数名保留，Makefile 按名字剪它 |
| `tests/svm/svm_lib.c/.h` | 加 `svm_yield()`：关 `ICC_IGRPEN1_EL1`，WFI，恢复 |
| `ctxsw.c`、`xvm.c` | 只用来交出 pCPU 的 WFI（ctxsw 4 处、xvm 3 处）改用它。这些 WFI 没有任何唤醒源，按新规则会一直 BLOCKED |
| `trap_fuzz_test.c` | `test_wfi_wake` 真值表改为 VENG1 决定，计数 48 睡 / 16 让；`t_wfx` 的 `own` 同改 |
| `lifecycle_model_test.c` | 加四个定向用例，见 A1–A3b；另改一处注释 |

**更正任务里的一条**：yield/block 的选择已经有直接的 host 测试，`trap_fuzz_test` 的 `test_wfi_wake`（`9b8d62c9`），64 种组合。它守的是旧规则，所以没有报错。缺的是“两个空闲 vCPU 放在一起会怎样”。

设计模式：不涉及，只减少条件。

### 不采用

- **不改**：代码里写明“有证据就改成 block”，现在有了；空转没有上限。
- **一律 block**：没有 GIC 的桩 guest 睡死（M2 证实）。
- **VENG1 加“有使能的 SGI 或 SPI”**：桩 guest 的 `svm_gic_el1_init` 也使能全部 SGI，救不了它们，只多一个条件。
- **都在 yield 时让 pCPU 在 EL2 睡到下一个时间片**：不用动桩，但要在调度器里认出“没有进展”，还留下每秒 100 次唤醒。
- **限制 yield 频率**：同上，而且要选一个数。

## 范围

只有上面这些。记为已知缺口，不在本片做：

1. 一个 vCPU 有**未使能**的挂起中断时，BLOCK 后自己唤醒、重新入队；两个这样的 vCPU 仍会来回。改前改后相同（QEMU 上没有出现过）。
2. 定时器已到期但 PPI 27 被 guest 关着：block 后马上被 `hv_timer` 叫醒，和原来的 yield 一样费 CPU。
3. 两个 VENG1=0 的 vCPU 仍会来回让。
4. x86 对 IF=0 的 HLT 有同类限制，已有 `ponytail:` 注释。
5. VENG1=1、在 WFI 前后轮询 CNTP 或内存的 guest：以前独占、共用都能走（时间片中断或 yield），现在独占仍能走，**共用时会挂住**，邻居也空闲时同样（审查用 host 模型两种都跑了，`review-host/runs.txt`）。架构允许：没有唤醒事件的 WFI 可以永不结束。等 CNTP 中断的 guest，根源是 EL2 不投递 PPI 30。Linux 和仓库里的 guest 不受影响。触发条件：要支持这样的 guest 时，先投递 PPI 30。 **2026-12-29 部分关闭**：PPI 30 已使能时 CNTP 到期会结束 WFI；PPI 30 仍不投递，只轮询内存的 guest 不变。“邻居也空闲时同样”只在本 vCPU 先睡下时成立（[arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md) 第 1 节）。
6. **已修**（cf9a938c，[lost-wakes](2026-12-28-lost-wakes.md) F3）。有 PMU 的 VM，vCPU 正 BLOCKED 时被暂停，期间计数器溢出，恢复后它不会被叫醒，要等下一个唤醒源；中断不丢，下次切入时送到。这是更早就有的另一个缺陷，与本片的判断无关，见 [lifecycle-model](2026-12-28-lifecycle-model.md) 的已知缺口。
7. **已修**（62cc2d12，[lost-wakes](2026-12-28-lost-wakes.md) F2；host 模型已复现）。手工挂起的 vtimer 不在重查里（推断，没有复现；审查 M3）：guest 在 PPI 27 Active 时写 `ISPENDR0`、关掉 CNTV、deactivate 后立刻 WFI，而物理 PPI 还没进 EL2。换入邻居时 `vgic_restore` 清掉物理 pending，没有人再看 `timer_ppi_pend`，这个 vCPU 睡过去；以前 CNTV 关着会 yield，所以能好。`CPU_SUSPEND` 的重查同样。Linux 不这样做。
8. **已修**（efc1611a，[lost-wakes](2026-12-28-lost-wakes.md) F1）。**丢唤醒，基线就有，下一片修**（审查 P1，major）：`irq_handler.c` 的 kick 分支看到有未确认的暂停就离开，走不到末尾的 `vgic_flush`。V2 与 V3 共用 pCPU，V3 的 VM 被暂停的同时有人给 V2 发 SPI 或 SGI，两次 kick 合成一次：V2 重新被选中，但没人 flush，它在硬件 WFI 里睡到下一次 kick 或维护中断，时间片也救不了它。host 模型里直接摆出这一次 kick 可复现，SPI、SGI 都丢；离开前先 flush 就收到。QEMU 和板上没有复现。本片没有引入，也没有加重。

## 验收

| 号 | 做什么 | 通过 | 怎样会假通过，怎样排除 |
|---|---|---|---|
| A1 | host `two idle vCPUs`：VM2、VM3 各一个 vCPU 在 pCPU2，CNTV 关、VENG1 开，循环 WFI；21 轮，SPI 轮流发给其中一个或两个 | 每轮陷入 WFI ≤ 4，pCPU2 睡着，SPI 都到 | 定时器其实开着，或两个不在同一个 pCPU：`share_pcpu2` 断言两者；计数用 `cov[C_WFI]` 的差 |
| A2 | host `WFI, interrupts off`：V3 的 VENG1=0 | V3 是 RUNNABLE、在队列里，V2 上来，V3 之后又能运行 | V3 没有执行到陷入的 WFI：断言 `C_WFI` 恰好加 1 |
| A3 | host `what ends a WFI`：V2 在 WFI，V3 占着 pCPU，12 种来源（下表） | 每种都叫醒 V2 | vGIC 按**写者的 VM** 取寄存器：`vm2_wr` 写时把 `cur_vcpu` 换成 VM2 的另一个 vCPU；“后放行”的几种先断言没有送达 |
| A3b | host `disabled interrupt in a WFI`（审查 M2）：SPI 在未使能时挂起，时刻扫过 V2 陷入的 WFI 的 100 步，V3 运行后才使能 | 每次都叫醒 V2 | 扫描没有跨过 BLOCKED：断言之前、之后都碰到过；使能前断言没有送达 |
| A4 | host `test_wfi_wake`，64 种组合 | 48 睡、16 让 | 期望值抄产品表达式：期望只看有没有人排队和 VENG1 |
| A5 | D：arm64 `make test` | 全过 | 桩改用 `svm_yield` 后不再真的切换：ctxsw、xvm 的 expect 里两边的标记都要在 |
| ~~A6~~ | ~~`test-linux` 里加 10 轮管道~~ | – | 不做，见下 |
| A7 | RK3588：stack11 的脚本原样跑一次 | VM2RS、PAUSE 两步里 VM0.1、VM1.1 的 WFX 增量各 < 5000；其余标记照旧；HP 一步只记录，与基线的 1.1 万到 2.6 万对照 | VM2RS 六次里三次本来就不跳，PAUSE 的基线只有一次，所以一次板上运行只能说“没再出现”，不能单独证明修好；HP 里有多少是正常的 block 没有量过，不设阈值 |

A3 的来源：SPI、SGI；SPI、SGI 由写寄存器置为挂起；SPI 后使能、后改成 Group 1、分发器后打开；SGI 同样三种；定时器的 PPI 在到期前、到期后才使能。

**A6 不做**（协调者裁定）：每次 `test-linux` 多 2 分钟；基线上 10 轮只碰上 1 轮，按这个概率仍有约三分之一的回归漏过。`test-linux` 原有的那一轮空闲检查保留；守住规则的是 A1 和 A4，板上由 A7 看。

## 结果

| 检查 | 对象 | 结果 |
|---|---|---|
| RED，新用例 | 基线产品 | A1 失败：第 0 轮陷入 91 次 WFI。A2、A3 通过，由变异 M2、M5 证明有效（`red/base-run.log`） |
| RED，改过的桩 | 基线产品 | ctxsw、xvm、preempt 都是 ALL PASS（`red/stubs-base.log`） |
| RED，10 轮管道 | 基线 / 改后，各一次 | 10 轮碰上 1 轮（8061 次/s）/ 10 轮都是 0（`red/a6-base.log`、`red/linux-final.log`） |
| host-test | `b60edfb2` 的测试 | rc=0，含 A3b（`red/host-test-m2.log`） |
| 构建 | `79430ec6`、`f48acb74` 各一次 | arm64 QEMU 和 RK3588、x86 svm / vmx 都是 0 警告；`check-arch-boundary`、host-test rc=0（`green/builds.sum`） |
| host 长跑 | 改后 | 种子 1–100 × 2000 万步通过；50 组种子 × 100 万步通过，都没有 A3b（`green/long.log`、`red/fix-50runs.log`） |
| D：`make test` | `f48acb74`（产品代码与 `b60edfb2` 相同） | rc=0，64 个 ALL PASS |
| D：`test-linux` | 同上，2 次 | rc=0，空闲 WFX 都是 0/0/0/0，各有 1 行 `(round 1)`（看门狗复位，第一轮就过） |
| 审查 | `74b5b34c..f48acb74` | PASS，本片没有 blocking 或 major（`review.md`）。M1 改文字，M2 加 A3b，M3 和基线的 P1 记为已知缺口 7、8 |
| 共用门禁 | `c57a8604`（本片加 Stage-2 模型那一片） | 全部 rc=0：`make test`（64 个 ALL PASS）、x86 svm / vmx 的 stub、Linux、DM、`test-linux` × 3、soak、OP-TEE 四项（tee、tee_clients、xtest2、dm_tee）。三次 `test-linux` 的空闲 WFX 都是 0/0/0/0。本片两个提交各自 host-test rc=0、构建 0 警告。`lifecycle_model` 种子 401–500 × 2000 万步、`trap_fuzz` 3 个种子各 1 亿步通过（`stack12/gate/sum`、`sumH`、`builds.sum`）。断网和用户暂停切断过几个任务，从头重跑后都通过；没有测试失败 |
| RK3588（A7） | `c57a8604`，一次运行 | 达到阈值，但**不能证明修好**：VM2RS 里 VM0.1、VM1.1 各 2 次，PAUSE 各 126 次，SEA 各 7 次；HP 10862 / 10870，vCPU0 是 13344 / 13348。VM2RS 时空闲占着 pCPU1 的是 VM0.1（VM1.1 的 KICK 只有 8），PAUSE 时 VM1.1 的 KICK 也只有 912（stack11 是 43018），旧规则下多半也不会跳（推断）。其余标记都是 ok，没有 vCPU 停下或 panic（`stack12/board/board-stack12-1-linux.log`） |

### 裁定（关卡②）

**通过**，可以合入。

- 修好的证据是 host 的 A1、A4：旧规则下必然失败，改后必然通过；加上 QEMU 同一次启动里换判断的对照。
- `test-linux` 改后共 6 次（RED 1、GREEN 2、共用门禁 3），空闲检查都是 0。旧规则 16 次只败 1 次，所以这些也只算“没再出现”。
- 板上只说明没有回归。以后的板上运行照常看 VM2RS、PAUSE 两步；VM2RS 里 VM1.1 的 KICK 过半而 WFX 不涨的那一次，才算碰到过旧的条件。
- 与 A7 的写法有一处不同：PAUSE 的 P1、P4 从 500 轮改为 100 轮。总的 SGI 量相近（VM0.1 的 KICK 151 万，stack11 是 147 万）。
- 已知缺口 8（丢唤醒）基线就有，不挡本片，下一片修。

### 变异

在 `f48acb74` 上跑，合入前在 `07f78f44` 上又跑一次，仍全部抓到（`stack12/gate/mutants-wfx.txt`；A3b 另外也抓到 M1、M3、M4、M5、M8、N2、N4）。G1 单独跑。只用 `lifecycle_model_test` 和 `trap_fuzz_test`（`green/mutants.txt`；RED 的结果相同，`red/mutants.txt`）：

| 变异 | 抓到它的 |
|---|---|
| M1 VENG1 写反 | A1、A2、A4 |
| M2 一律 block | A2、A4 |
| M3 一律 yield | A1、A4 |
| M4 再加上 ENABLE（旧规则的主要部分） | A1、A4 |
| M5 去掉 BLOCK 后的重查 | A3（SPI 后使能）、`trap_fuzz` 随机部分 |
| N1 / N2 重查里不看 SGI / 不看 SPI | A3（SGI 分发器后开 / SPI 后使能）、`trap_fuzz` 随机部分 |
| M6 去掉“有挂起就返回” | 两个测试的随机部分 |
| M7 重查里加回“队列非空” | A1、A4 |
| M8 去掉“队列非空才 yield” | A4 |
| N3 读保存的 VMCR，不读硬件 | A4 |
| N4 看 VENG0 | A1、A4 |
| N5 PPI 27 被关时不装唤醒定时器 | A3 |
| N6 / N9 SPI 只 kick 不唤醒 / 只在已使能时唤醒 | A1、A3、随机部分 |
| N7 SGI 只 kick 不唤醒 | A3、随机部分 |
| N8 / N10 写 GICR / GICD 的挂起位不唤醒 / 不注入 | A3 |
| G1 重查挪到写下 BLOCKED 之前 | A3b（第 5 步，`arch/g1-m2.log`）、`trap_fuzz` 随机部分；A3b 之前 `lifecycle_model` 抓不到 |

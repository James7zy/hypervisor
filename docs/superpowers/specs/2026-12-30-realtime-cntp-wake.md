# ARM：实时 vCPU 收得到 EL1 物理定时器（CNTP，PPI 30）

- 状态：关卡①通过，已实现（修正 `0598902f`，测试 `7f942819`），真机测过三次（第 6.1 节），**一条门限没有达到**，关卡②通过，合入 develop。guest 可见行为的决定见第 1.1 节。 日期 2026-12-30。基线 develop `428bb034`；`A/` = `hypervisor/arch/arm64/`
- 来源：[arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md) 已知缺口 3，连带缺口 1 中实时 VM 的部分
- 风险：R2（GIC、中断分发）。时间盒：RED 与 GREEN 合计半天，到期未完成的记为已知缺口
- 证据：`hv-artifacts/rk3588-gates/rtcntp/arch/`（下文只写文件名）。`proto-fix.patch` 产品原型，`proto-tests.patch` 宿主用例，`rtcntp.c` 加 `scene-makefile.diff` 是 QEMU 场景，`reject-trap-wfi.patch` 是放弃的办法

证据等级：**O** = 在 D 的 QEMU 上观察到；**H** = 产品源码在 host 模型里跑过；**R** = 读源码或架构规则；**I** = 推断，**B** = 在 RK3588 上测到（第 6.1 节）。第 1–5 节写于实现之前，其中的 O 都来自 QEMU。

## 1. 结论

1. 缺口属实（O）。实时 vCPU 使能 PPI 30、设 CNTP、执行 WFI，10 次有 10 次睡过截止时间，要靠兄弟的 SGI 才醒。CNTV 对照 10 次都准时。
2. 背后是更大的缺口：**PPI 30 从不投递给任何 guest**（O、R）。guest 只能轮询 `CNTP_CTL_EL0.ISTATUS`；非实时 VM 也一次都收不到。
3. 用 CNTP 的真实系统都**等中断**，不轮询（第 2.3 节）。只修唤醒救不了它们：WFI 反复立即返回，时钟仍然不走。
4. **裁定：给实时 VM 投递 PPI 30**，走 PMU 的 PPI 23 已有的路（HW 链接，列在 LR1–LR3）。原型约 60 行代码，没有新状态；非实时 VM 切换时只多一次判断。
5. 非实时 VM 的投递不在本片，留为已知缺口 G1。

### 1.1 决定：实时 VM 使能 PPI 30 后收到 CNTP 中断

**由主会话决定，不是用户的决定**（2026-12-30，关卡①）。依据是用户“采用推荐方案”的长期指示。**合入前告知用户，用户可以反对。** 合入前告知过两次（连同没有达到的那条门限），用户没有反对，也没有表示同意；以后反对时撤回这次修正，改为写明的限制。

- 两份 guest 设备树早已声明 CNTP 和它的 PPI；guest 自己使能 PPI 30 之后才会收到。这是让已声明的功能生效，不增加接口：设备树、ID 寄存器、hypercall 都不变。
- guest 看见的行为确实变了：以前收不到，以后收得到。所以要告知用户。
- 用户反对时不合入，改为写明的限制（“实时 VM 请用 CNTV”，写进 `current-architecture.md`），不改用“只修唤醒”（理由见第 4 节 B）。

## 2. 事实

### 2.1 今天的 CNTP

| 问题 | 答案 | 等级 |
|---|---|---|
| 陷入还是直达 | 直达。每个 pCPU 的 `CNTHCTL_EL2` = 0x3（`A/timer/vtimer.c`、`A/cpu/secondary.c`） | R |
| 谁保存恢复 | `cntp_save` 在 put 和 block，`cntp_restore` 在 load 和 resume；全新装载清零（`A/guest/vm.c`） | R |
| 物理 PPI 30 | EL2 从不使能，也没有配置组和优先级 | R |
| guest 被告知什么 | 设备树声明 PPI 13、14、11、10；ID 寄存器没有表示“没有 CNTP”的字段 | R |
| 睡着的 vCPU | WFI 陷入或 CPU_SUSPEND 时由 `vtimer_wake_arm` 装 `hv_timer`（770149b6） | R |
| 实时 vCPU 的 WFI | 队列空就不陷入（`vcpu_arch_run` 清 TWI），EL2 不知道它睡了，也没有时间片中断 | R |

架构规则（R，没有逐字重查手册）：WFI 由将送到 PE 的物理中断唤醒，不看 `PSTATE.I`。GIC 里没有使能的 PPI 不转发，所以不唤醒。因此 PPI 30 未使能时一直睡是**正确**的；已使能时一直睡是我们的缺陷。

### 2.2 复现（O）

`rtcntp.c`，`svm_pmu` 配置，cortex-a76，VM1 实时。每行等 10 次，每次 3 ms；超过截止时间 300 ms 由兄弟发 SGI 叫醒，记一次“睡过”。

| VM1 等什么 | 基线，实时 | 基线，非实时 | 原型，实时 | 放弃的办法 B |
|---|---|---|---|---|
| CNTV，屏蔽 IRQ | 准时 | 准时 | 准时 | 准时 |
| CNTV，打开 IRQ | 10 个中断 | 10 个中断 | 10 个中断 | 10 个中断 |
| CNTP，PPI 30 关，屏蔽 IRQ | 睡过 10 | 最晚 7.1 ms（时间片叫醒） | 睡过 10（正确） | 睡过 10（正确） |
| CNTP，PPI 30 开，屏蔽 IRQ | **睡过 10** | 最晚 7.1 ms | 睡过 0，最晚 0.46 ms | 睡过 0，最晚 0.13 ms |
| CNTP，PPI 30 开，打开 IRQ | **睡过 10，0 个中断** | **0 个中断** | **10 个中断**，最晚 0.18 ms | **0 个中断，WFI 执行 99709 次** |

基线实时、基线非实时、B 各跑一次；原型的最终代码跑三次（`out/fin1-3.log`），表中取最坏值，之前的几版也相同。TCG 的时间只看会不会，不代表真机。

### 2.3 谁会用 CNTP（R，2026-12-29 取的上游主分支，存在 `src/`）

| 系统，在 EL1 非安全态 | 定时器 | 会碰到吗 |
|---|---|---|
| Linux | 设备树有虚拟定时器就用 CNTV；没有才用 CNTP | 不会 |
| Zephyr arm64 | CNTV | 不会 |
| NuttX arm64 | 默认 CNTV；`CONFIG_ARCH_TRUSTZONE_NONSECURE` 时 CNTP | 看配置 |
| **RT-Thread aarch64**（`gtimer.c`） | **CNTP，中断 30** | **会** |
| **LK** | **默认 CNTP**，平台可改 | **会** |
| EDK2 的 `ArmGenericTimerPhyCounterLib` | CNTP；虚拟机平台一般选虚拟版（I） | 看平台 |
| U-Boot | 只读计数器 | 不会 |
| OP-TEE | 在安全态，不是我们的 EL1 guest | 不会 |

没有找到“屏蔽中断、WFI、轮询 ISTATUS”的真实系统（I）。没有把 RT-Thread 或 LK 真的跑起来。

### 2.4 别人怎么做（R）

| | 做法 |
|---|---|
| KVM，VHE | CNTP 直达，物理 PPI 以 HW 链接转给 guest，装入时恢复 Active |
| KVM，nVHE | 清 EL1PCEN，陷入模拟，宿主 hrtimer |
| Xvisor | 直达；host 接 PPI，置 IMASK，软件注入；换下时改用软件定时器 |
| Xen | 陷入模拟，软件定时器 |
| bao | 源码里没有碰 CNTHCTL、CNTP；转发 VM 配置里列出的中断 |

前四个都投递。没有一个“可以设但收不到”。

## 3. 设计

实时 vCPU 独占 pCPU，与 PMU 的 PPI 23 前提相同，所以走同一条路：

```mermaid
sequenceDiagram
    participant G as 实时 guest
    participant V as vGICR 写（陷入）
    participant P as 物理 PPI 30
    participant E as EL2 irq_take
    G->>V: ISENABLER0 第 30 位
    V->>P: 使能（持 vgic_lock）
    G->>G: 设 CNTP，WFI（不陷入）
    P->>E: 到期，WFI 结束
    E->>E: 降优先级，保持 Active；挂到 spi_pend[0]，flush 列成 HW=1
    E->>G: vIRQ 30
    G->>P: EOI：硬件经 LR 停用物理 PPI
```

| 处 | 改动 |
|---|---|
| `irq/gic_v3.h` | `CNTP_PPI` 从 `vtimer.c` 移来，代替散落的 30 |
| `irq/gic_v3.c`、`cpu/secondary.c` | PPI 30 设 Group 1、优先级 0xA0，**不使能** |
| `irq/irq_handler.c` | PMU 分支也接 PPI 30。归属改问 `vgic_ppi_phys(cv, intid)`；没有主人时照旧关掉、重置 pending、停用 |
| `vgic/vgic.c` | `pend_ppi_phys` 改名 `vgic_ppi_phys`，加“PPI 30 且 VM 实时”；`vgic_pmu_pend` 改名 `vgic_ppi_pend`，带 INTID；`vgic_pmu_reset` 的前半提成 `ppi_blank`；新增 `vgic_cntp_enable`、`_resume`、`_reset` |
| `vgic/vgic_v3_mmio.c` | `ISENABLER0`、`ICENABLER0` 写到第 30 位，而且 VM 实时：让物理使能跟随它 |
| `guest/vm.c` | 实时 vCPU：load 时 `vgic_cntp_reset`，resume 时 `vgic_cntp_resume`。订正 `cntp_save` 上“EL2 从不使能 PPI 30”的注释 |

三条规则：

- **物理使能跟随 guest 的使能位**，不像 PMU 那样一直开着。关着时到期的 CNTP 只是 GIC 上的电平，guest 关掉定时器它就消失；一直开着会把它记成待决，之后多送一个。
- **每次物理使能都在 `vgic_lock` 里读使能位再写。** 兄弟可以在本 vCPU resume 时写它的帧；不拿锁，旧的“关”会盖掉新的“开”，从此收不到（H，变异 `no-lock`）。
- **全新装载清掉 pending 和 Active**：上一个 VM 可能死在处理函数里。

**模式**：沿用 PMU 直通的 HW 链接和待决集合，只是归属判断多一项。没有新的间接层。

### 3.1 与现有规则的关系

| 项 | 结果 | 等级 |
|---|---|---|
| 非实时 VM 每次切换 | 多一次 `config->rt` 判断，没有 MMIO，没有锁 | R |
| 实时 vCPU 的抖动 | EL2 不给它加定时器中断。每次到期一次 EL2 中断，与 CNTV 相同，但走 `vgic_flush`，比 PPI 27 直写 LR0 长：A55 多约 1.9 µs，A76 多约 0.7 µs（第 6.1 节） | R；大小 B |
| EL2 自己的定时器 | 用 CNTHP（PPI 26），不碰 | R |
| irq-steal：使能只为当前 vCPU 打开 | 实时 VM 的 pCPU 没有别人，兄弟的写打不到别的 VM；静态配置冲突启动即停，运行时的在 `affinity_check` 被拒 | R |
| irq-steal：PPI 30 唤醒 | 保留。阻塞的 vCPU 仍装 `hv_timer`，两个都到也只醒一次 | R |
| kick-priority | 同为 0xA0，可以是 kick 之后第二次应答到的那个，路径不变 | R |
| 设备中断风暴 | 只能打断自己：独占 pCPU，而且每次要自己先 EOI | R |
| 暂停（含嵌套） | `cur_vcpu` 为空时到期：关掉、记 pending；resume 打开，guest 恰好收到一次 | H |
| 重启、销毁、换 pCPU | 使能位随 vGIC 复位清零；下一个实时 VM 的 load 清 Active 和 pending。留下的使能让非实时 VM 至多挨一次，不投递。vCPU 只在重建 VM 时换 pCPU | H |
| QEMU 与 RK3588 | INTID 相同。非安全态能否用 PPI 30 取决于固件。RK3588 上 8 个 pCPU 都能使能它 | B |

## 4. 比较过的办法

| | 办法 | 裁定 |
|---|---|---|
| **A** | **实时 VM 完整投递** | **选用**。RT-Thread、LK 这类系统能用；代价只在用它的 VM 上 |
| A+ | 所有 VM 完整投递 | 本片不做（G1）。共用 pCPU 时要像 PPI 27 那样逐 vCPU 换入换出 Active、使能和 IMASK，并守 irq-steal 的规则，测试面大得多 |
| B | 只修唤醒：PPI 30 使能的实时 vCPU，WFI 改为陷入 | 放弃。改动最小，也修好屏蔽 IRQ 的那一行，但等中断的 guest 从睡死变成空转：3 s 里 WFI 99709 次，仍是 0 个中断（O）。它的其他唤醒也都要多走一次 EL2 |
| B2 | EL2 用自己的定时器替它计时，WFI 不陷入 | 放弃。CNTP 直达，EL2 看不见 guest 何时设它；要看见就得走 C |
| C | 清 EL1PCEN，陷入模拟 | 放弃。每次读写都陷入，到期多一次 EL2 定时器中断，违背实时 VM 的承诺；还要新写模拟 |
| D | 从设备树去掉 PPI 14 | 放弃。寄存器仍可访问，写死 INTID 30 的系统照样睡死；而且改了 guest 可见的描述 |
| E | 只写成限制 | 用户反对第 1.1 节时采用；固件不放 PPI 30 的板子也用它（第 6 节） |

## 5. RED

一个测试提交，放在修正之后。前六例在 `proto-tests.patch` 里，**基线上全部失败**，原型上全部通过（H）。

| 号 | 用例（`lifecycle_model_test`） | 基线 |
|---|---|---|
| L1 | 睡下，到期收到恰好一个；EOI 后再来一次 | 0 个 |
| L2 | 关着时到期、随后关掉定时器，再使能：不收；之后仍正常 | 失败在“之后仍正常” |
| L3 | 暂停期间到期，恢复后恰好一个，再来一次也正常 | 0 个 |
| L4 | 销毁时 PPI 30 还 Active：之后的非实时 VM 收不到自己的，再之后的实时 VM 正常 | EL2 没有接 |
| L5 | 同上，销毁时只留下使能 | 最后一步失败 |
| L6 | 兄弟在 resume 的每一步写使能：最后必须是开着的 | 第 1 步就失败 |
| Q1 | QEMU，加在 `pmu.c`（VM1 已是实时，不另设配置）：打开 IRQ 时 CNTP 中断连收两次；屏蔽 IRQ 时 WFI 到期返回 | 没有新标记，10 s 超时（按第 2.2 节的场景推出，I） |

假通过的排除：L1 要求到期前确实睡着；第二次证明物理 PPI 被停用；L2 防“一直开着”。模型要加 PPI 30 的使能、Active、pending，电平由 CNTP 寄存器算；物理使能前让出一步，否则 L6 看不到竞争。

随修正提交的测试改动：`vgic_fuzz_test.c` 的改名，`vgic_mmio_test.c` 加 `vgic_cntp_enable` 的桩，`Makefile` 给 `vtimer_wake_test` 加一个头文件路径。

### 变异（H，`out/mut.log`，全部抓到）

| 变异 | 抓到它的 |
|---|---|
| `no-lock`：resume 不拿锁 | 只有 L6 |
| `always-on`：物理使能一直开 | L2、L6 |
| `no-disable`：`ICENABLER0` 不跟随 | L2、L6 |
| `no-resume`：恢复时不打开 | 只有 L3 |
| `no-reset`：装载时不清、不设 | L4、L5 |
| `no-active-clear`：不清 Active | L4，以及随机模型的 PMU 检查 |
| `all-vms`：归属不看实时 | 只有 L5 |
| `sw-lr`：不带 HW 链接 | L1–L5 |

GREEN 还要补跑一个：启动时不设 Group 1。host 看不到，应由 Q1 抓。

## 6. 门禁

1. 每个提交：`make host-test`、`check-arch-boundary`、qemu_virt 与 rk3588 与 x86 stub 构建，0 警告。
2. D：`test-qemu-pmu` 10 次，`make test`，`make test-linux`。
3. RK3588，与同批切片共用一次上电，由主会话跑。`rtcntp.c` 的板上副本，base 与 final 两个镜像。VM0 用 pCPU1、2；VM1 实时，vCPU 在 pCPU3（A55）和 pCPU4（A76）。

| 量 | base | final 必须 |
|---|---|---|
| 每个 pCPU 上 PPI 30 归不归非安全态（判法见下） | 记录 | 每个 pCPU 都归；有一个不归就按下面的停止条件办 |
| WFI 里等 CNTP，每种核 10000 次，每次 1 ms | 只跑 10 次，预期全部睡过 | 不丢、不多；处理函数最晚 ≤ 50 µs |
| CNTP 比 CNTV 晚多少（处理函数里的 `CNTPCT` 减 `CVAL`；中位、p99、最大） | 只有 CNTV | 中位多出 ≤ 2 µs |
| CNTV 自己的同一组数 | 记录 | 中位变化 ≤ 5 % |
| VM1 的 pCPU 上 PPI 26 的次数 | 记录 | 与 base 相同（没有新增 EL2 滴答） |
| 另一次启动：两台 Linux VM 到 shell | 到 | 到 |

**判法（订正）。** 原文只看 `GICR_IGROUPR0` 第 30 位，这是错的：`GICD_CTLR.DS` = 0 时，非安全态读这个寄存器恒为 0，能正常工作的 PPI 27 也读到 0。所以 DS = 1 时看组位；DS = 0 时写 `GICR_ISENABLER0` 第 30 位再读回，留得住就归非安全态，读回 0 就是固件留给了安全态。

**停止条件：固件把 PPI 30 留给安全态。** 任何一个 pCPU 按上面的判法不归非安全态，就收不到这个中断。这块板上没有触发。

1. 先判这一项，再跑别的。不归就不跑 CNTP 的各行，报告主会话；CNTV 对照和两台 Linux VM 照跑，它们仍要通过。
2. 不改固件，不在本片里绕过，也不改用办法 B。
3. 退路：这块板写成已知限制（“RK3588 上 CNTP 中断不可用，实时 VM 请用 CNTV”），写进 `current-architecture.md` 和第 8 节。QEMU 上的投递不受影响，代码可以照常合入；在这块板上 guest 的行为与今天相同（I）。
4. 重新看的条件：换了会把 PPI 30 放给非安全态的固件。

50 µs、2 µs、5 % 是事先定的门限，没有真机数据支持；超过时先解释再裁定。

### 6.1 真机结果（B，RK3588，2026-12-29，三次）

**测的是 `cfce9f05`（修正 `fa28e0ec`），评审之前的版本。** 合入的是 `0598902f` 和 `7f942819`，产品代码只多了 `IGROUPR0` 写里对 `spi_pend[0]` 的检查。它只在 guest 写 `GICR_IGROUPR0` 时执行，而测量时每行开始前就写好了，不在计时的路径上，所以这些数仍成立（I，没有重测）。

日志 `green/board/run1.out`、`run2.out`、`run3.out`。A55 是 pCPU3，A76 是 pCPU4。每行 10000 次，base 的 CNTP 行 10 次。

| 量 | 结果 | 判定 |
|---|---|---|
| PPI 30 归非安全态 | DS = 0，组位全读 0（PPI 27 也是），8 个 pCPU 都能使能 | 达到 |
| base 的 CNTP | 两种核都睡过 10/10 | 缺陷在真机上属实 |
| final 的 CNTP | 两种核三次都是 10000/10000，不丢、不多，最晚约 3 µs | 达到 |
| PPI 30 关着 | 3 次等待都睡过，0 个中断 | 正确 |
| CNTV 中位，base 对 final | 按计数器相同；按周期 A55 529 对 532，A76 2083 对 2086 | 达到 |
| PPI 26 | 都是 0 次 | 达到 |
| 两台 Linux VM 到 shell | 到（只在第 1 次跑） | 达到 |
| **CNTP 比 CNTV 的中位多出 ≤ 2 µs** | A76：583、875、875 ns。**A55：1750、2042、2042 ns** | A76 达到；**A55 没有达到** |

**裁定：A55 这一条记为没有达到，门限不改，`read.py` 照旧报 FAIL。**

- 这一条写明用 `CNTPCT` 减 `CVAL` 量。按它自己的量法，三次里两次超过。
- 这个量法太粗：`CNTPCT` 每次走 7 格（292 ns），两个中位之差只准到约 ±292 ns，1750 与 2042 只差一步。所以它既不能证明超过，也不能证明没超过。选它是本文的失误。
- 周期计数（`PMCCNTR`，从 EL2 处理函数开头到 guest 处理函数）细得多：A55 上 CNTV 532、CNTP 2917 个周期，1.284 GHz 下差 1857 ns；A76 差 716 ns。真实差值很可能就是这么多，下一片用它量。但它是看过结果之后才加的，也不含 EL2 处理函数之前的一段（两者相同是从代码推出的，R），所以**不能拿来把这一条改判为通过**。
- 纳秒数只对这个主频成立；主频低时按比例变长。

**为什么仍可以合入**：2 µs 是猜的，不是哪个 guest 的要求。功能要求（不丢、不多、最晚 ≤ 50 µs）全部达到，余量十倍以上；基线上是一个都收不到。合入前告知用户时，把这一条没有达到也说清楚。

**实时 guest 真正需要什么**

- 必须：每次到期恰好一个中断；最晚有上界。1 ms 的滴答里，50 µs 占 5 %，实测约 3 µs 占 0.3 %。
- 中位也有后果，原文没有写到：RT-Thread 的 `rt_hw_timer_isr` 用 `TVAL` 从“现在”重装（`src/rtt_gtimer.c`），每次的迟到都**累积**成时钟变慢。按 A55 的 2458 ns 算，1000 Hz 滴答慢约 0.25 %，一天约 3.5 分钟；若它用 CNTV（416 ns）约 36 秒（I，没有跑 RT-Thread，也没有算它自己的路径）。裸机上也会漂，只是少得多。用 `CVAL` 累加绝对时刻的 guest 不受影响。
- 因此越短越好，但没有找到任何 guest 给出的具体上限，本文不编一个。

**时间花在哪**（`split` 镜像，A55，平均周期，打点本身也占时间）：应答 283，挂起 133，读 LR 99，**算使能 1165**，扫待决集合 615，放置 386，其余 123。A76 上算使能 438。

**裁定：`vgic_flush` 的提速另开一片，本片保持测过的样子**（缺口 G6）。它改的是每个 VM 每次 flush 都走的路，超出第 7 节的范围锁；放进来会让已有的门禁和三次真机结果作废，而本片的功能不靠它。

第 3 次运行里 final 的 A76 CNTV 有一个样本是 7233 个周期（5.8 µs），其余最大约 2400；10000 次里一次，原因没有查，远低于 50 µs。

原型在实现之前跑过：`host-test` rc=0，119 个 PASS；qemu_virt、rk3588 构建成功；D 上 `test-qemu-pmu`、`wfi`、`preempt`、`xvm`、`lifecycle`、`kick` 各一次，rc=0。实现之后 `make test`、`make test-linux` 在 `cfce9f05` 上各一次，rc=0（`green/gate.sum`）。

那两次是在评审之前的版本上。`0598902f` + `7f942819` 自己只在 D 上跑了 `test-qemu-pmu` 两次，rc=0；`make test`、`make test-linux` 由同批的共同门禁重跑（`fb433cb5`）：`make test` 1 次、`make test-linux` 3 次、PMU 场景 5 次、kick 10 次、msi-storm 5 次、30 分钟长跑（1801 s）、OP-TEE 检查，全部 rc=0。共同门禁的 head 上还叠着另一片的两个 x86 提交，那一片因自己的测试不稳被取出；取出前后 arm64 镜像的哈希相同，x86 镜像则与合入前的 develop 相同，所以结果对本片单独成立。同批的真机回归（RK3588，最终版本）通过：VM0、VM1、VM2 都到 shell，中断检查的错误计数全为 0。

### 6.2 评审（关卡②）

第一次：**FAIL**，1 个 major，3 个 minor（`hv-artifacts/rk3588-gates/rtcntp/review.md`）。

| 意见 | 处理 |
|---|---|
| major：在 Group 0 到期的 PPI 30，改成 Group 1 之后送不到，物理 PPI 一直 Active | 修好并折进修正提交。先写用例，在 `fa28e0ec` 上失败：本 vCPU 改、兄弟改，另加 PPI 23 由兄弟改。同类的写都看过：`GICD_CTLR`、`IPRIORITYR` 让目标整个重新 flush，`ISPENDR0` 自己放进集合再 flush，都没有这个洞 |
| m1：随机种子还没跑完 | 在 `7f942819` 上重跑：种子 1–20000，另有 100 个种子各跑 2000 万步，全部通过，0 个 FAIL |
| m2：irqsteal 的 `no30`、`any30` 没有套上 | `no30`：去掉这一支（效果相同，原来的写法被 `-Werror` 拒绝编译）后被杀死。`any30` 改的是从未合入的原型代码，永远套不上，作废 |
| m3：G8 说得不全 | 已订正 |
| 两个存活的变异 `no-wake-at-pause`、`no-pend-back` | 加“暂停中手工 pend，CPU_SUSPEND”用例，两个都被杀死 |

第二次：**PASS**，没有意见，评的是 `0598902f` 和 `7f942819`。真机数据没有重测，评审同意应当仍成立。

## 7. 范围锁

改：第 3 节的文件，第 5 节的测试。产品代码不超过 70 行（不计注释、空行；原型 58），超过就停下报告。
不改：x86、DM、设备树、`vgic_its.c`、`sched.c`、`hv_timer`、PPI 27 的路径。过程中新发现的问题只记缺口。

## 8. 已知缺口

- **G1 非实时 VM 仍收不到 PPI 30。** WFI 会到期返回（770149b6），中断不来。触发条件：第一个要在非实时 VM 里跑 RT-Thread、LK 一类系统的需求；那时做 A+。
- G2 guest 屏蔽 IRQ 轮询、从不 EOI 时，已列入的 vIRQ 30 在线放低后仍待决，之后的 WFI 立即返回，打开 IRQ 时多收一个。PPI 27 今天也这样（O）。
- G3 PPI 30 使能但留在 Group 0：到期一次后停在待决集合，物理 PPI 保持 Active，那之前的 WFI 不会被它唤醒（R）。改成 Group 1 时送到一次。原文写“改成 Group 1 才送到”，对当时的代码是错的：`IGROUPR0` 的写只看 `sgi_pending`，这个中断会一直停在那里，定时器再也不响（评审发现，H）。已在本片修好，它也看 `spi_pend[0]`；PPI 23 有同样的洞，一起修好。
- G4 PMU 的限制同样适用：在待决集合里等的 PPI 30 不被 `ICPENDR0` 清掉；交给物理 PPI 的手工 pend 读不到。
- G5 `CNTPS`、EL2 虚拟定时器不涉及。
- **G6 A55 上 CNTP 比 CNTV 多出的中位没有达到 2 µs 门限**（第 6.1 节）。下一片：`vgic_flush` 里 32 次 `spi_enabled` 换成一次 `isenabler0 & igroupr0`，并保留 `GICD_CTLR` 组使能为 0 时全部算关的判断。估计 A55 省不到 0.9 µs（I）。门限在那一片开工前定，用周期量，base 与 final 同一次上电；所有 VM 的 flush 都要回归。 2026-12-30 补：已做，见 [vgic-flush-enable-mask](2026-12-30-vgic-flush-enable-mask.md)。**后来在另一个版本（`44379912`）上的测量**，一次上电：按本片的量法（`CNTPCT`，精度约 ±292 ns），A55 上 CNTP 的中位比 CNTV 晚 1167 ns，低于 2 µs；同一次上电里本片的代码仍是 2042 ns。按周期从 EL2 开始算，差 1211 周期，约 0.94 µs。这说明缺口已由那一片补上；第 6.1 节对本片“没有达到”的判定不变。
- G7 PPI 30 关着时到期的 CNTP，`GICR_ISPENDR0` 第 30 位读 0；真 GIC 上电平还在，应读 1（RED 发现，R）。轮询 `CNTP_CTL_EL0.ISTATUS` 不受影响。
- G8 PPI 30 已在待决集合里等、随后被 guest 关掉：`vgic_spi_any` 不看使能位，所以 CPU_SUSPEND 立即返回，只有重新使能并送出才结束（RED 发现，R）。关掉定时器不行，写 `ICPENDR0` 也不行（G4）。所以永久关掉 PPI 30、又用 CPU_SUSPEND 空闲的 guest 会在自己的 pCPU 上一直空转；不会丢唤醒，也不影响别的 VM。
- G9 已列进 list register 的 PPI 30，guest 写 `ICENABLER0` 之后仍会送到一次（RED 发现，R）。

## 9. 合入时要改的参考页

- `docs/reference/arm/current-architecture.md`：2026-12-29 订正里的“PPI 30 仍不投递”加“实时 VM 除外”；中断表加 30 一行。
- `docs/reference/arm/vgic-injection.md`：PPI 23 一段补 PPI 30 的使能规则和锁。
- `docs/adr/0019-two-layer-state-division.md`：CNTP 一条补触发条件已满足一半。
- [arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md)：缺口 3 标为已修，缺口 1 缩小为非实时 VM。

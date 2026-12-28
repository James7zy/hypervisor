# group 1 关着时到来的时钟：照常走硬件链接

- 状态：完成，关卡② MERGE（质量架构师，2026-12-27）
- 提交：8e34dd19（修复）、4bf8299a（测试）
- 基线：develop 5c5f6155，行号都是基线的；`A/` = `hypervisor/arch/arm64/`
- 来源：[中断生命周期遗留](2026-12-28-irq-lifecycle-leftovers.md) 的后续 2 和已知缺口 5
- 修订：[ADR-0013](../../adr/0013-smp-per-cpu-tpidr-guest-driven-bringup.md) 的一条后果，文字见下
- 日志：`rk3588-gates/vtgroup/red/`、`green/`，审查 `review.md`、`review-exp/`
- 实验（一次性，不提交）：`hv-artifacts/rk3588-gates/vtgroup/arch/exp/`：guest 是 `vtgrp.c`、`vtgrp_smp.c`，日志是 `vtg-base.log`、`vtg-fix.log`、`vtg-m2.log`、`fix-cases.log`
- 风险：R3（每次时钟中断都走的路径）。时间盒：1 天

## 结论

guest 先使能 PPI 27、后开 group 1（`ICC_IGRPEN1_EL1`），时钟若在两者之间到期，之后就再也不来。**QEMU 上已复现。**
修法是删掉 group 1 关着时的专用分支，一律挂硬件链接的 LR0。实现后测试全部通过，没有中断风暴。

证据等级：**复现** = QEMU 上观察到；**读** = 读代码；**推断** = 没有观察到。

## 事实

| # | 事实 | 位置 | 等级 |
|---|---|---|---|
| 1 | 时钟到来而 VENG1 = 0：软件注入 LR0，停用物理 PPI，把 `timer_ppi_masked` 置真 | `A/irq/irq_handler.c:135-153` | 读 |
| 2 | 只有写 `ISENABLER0` 和重新上线能解除屏蔽。`ICC_IGRPEN1_EL1` 不陷入，EL2 不知道它何时打开 | `A/vgic/vgic_v3_mmio.c:781`、`A/vgic/vgic.c:86` | 读 |
| 3 | 开 group 后 100 ms 内的时钟（周期 1 ms）：develop 0 次，再写一次 `ISENABLER0` 后 98 次 | `vtg-base.log` VTG1 | 复现 |
| 4 | 不只是启动时：运行中在处理函数里关 group，也一样 | 同上 VTG2 | 复现 |
| 5 | 线仍高时写 `ICPENDR0`：待决被清掉，也不再触发。真的 GIC 上电平线会再次待决 | 同上 VTG7 | 复现 |
| 6 | `:152` 直接写屏蔽标志，会盖掉别的 vCPU 同时写的使能 | `A/irq/irq_handler.c:152` | 读 |
| 7 | 别的中断不看 VENG1：SGI、SPI、LPI、PMU 的 PPI 照常进 LR，由硬件等 group 打开。只有 vtimer 特殊 | `A/vgic/vgic.c`（`vgic_flush`、`vgic_pmu_pend`） | 读 |
| 8 | Linux 走不到：每个 CPU 先初始化 GIC（开 group 1），再初始化时钟 | Linux 6.12.103 `cpuhotplug.h:140`、`:164` | 读 |

### 这个分支为什么存在

bcbf4df7（2026-06，SMP 启动）加的，理由是“HW=1 会卡在 Active：guest 还收不了，也停用不了”。当时有三个前提，现在都不成立：

| 当时 | 现在 |
|---|---|
| 物理 PPI 27 由 EL2 打开，不等 guest 使能 | 未使能的不送达（`irq_handler.c:117`） |
| Active 属于 pCPU，会让同一 pCPU 上别的 vCPU 没有时钟 | 按 vCPU 保存、恢复（`timer_ppi_active`，`vgic.c:1236`、`:1274`）；重新上线时清掉（`:75`） |
| `ICACTIVER0` 停不掉 vtimer | 24cfb9b2 已修 |

“收不了”只是暂时的：LR0 停在 Pending，guest 开 group 后照常应答、停用，硬件链接随之释放物理 PPI。
当年实际观察到的卡死是哪一种，没有记录。同一提交还修了被丢弃的 PMR 写，那也会让 guest 收不到中断（推断）。

分支防的风暴（线一直高，停用后马上再来）由物理 Active 挡住，这正是 ADR-0001 的办法。

[按 vCPU 屏蔽](2026-12-13-arm-vtimer-mask-per-vcpu.md) 一片曾以“要在 guest 开接口时补 deactivate”放弃这个方案。这个前提不对：guest 自己的停用就够了，EL2 不用补。

### 别人怎么做（读）

| | 做法 |
|---|---|
| KVM 6.12 | 注入时不看 `ICH_VMCR.VENG1`；物理中断按 vCPU 留在 Active（`arch_timer.c:652-671`）。只有分发器的总开关挡住进 LR（`vgic.c:214-216`） |
| xvisor | 在 `CNTV_CTL` 里置 IMASK，再软件注入（`generic_timer.c:258-300`）；不看 group。guest 会看到被改过的 IMASK |
| bao | 硬件中断一律 `GICH_LR_HW_BIT`，不看 group（`vgic.c:246`、`:1058`） |

## 设计

```mermaid
sequenceDiagram
    participant G as guest vCPU
    participant H as el2_irq_handler
    participant L as LR0
    participant R as 物理 PPI 27
    G->>H: ISENABLER0 使能 PPI 27（陷入）
    H->>R: 打开
    R->>H: 时钟到期，VENG1 = 0
    alt develop
        H->>L: 软件 Pending
        H->>R: 停用并屏蔽
        G->>G: 开 group 1（不陷入）
        L->>G: 只有这一次
        Note over G,R: 物理 PPI 仍被屏蔽，时钟不再来
    else 修复后
        H->>L: 硬件链接，Pending
        Note over R: 只降优先级，停在 Active，不会再来
        G->>G: 开 group 1（不陷入）
        L->>G: 时钟中断
        G->>L: 停用
        L->>R: 硬件链接释放
        R->>H: 下一次到期，照常
    end
```

1. `A/irq/irq_handler.c`：`else if (guest_veng1())` 改成 `else`，删掉最后一个分支。未使能（`timer_ppi_masked`）的分支不动。
2. `guest_veng1()` 只剩 `wfi_own_wake` 一个调用方：删掉函数和声明，那里改读 `ICH_VMCR_EL2` 的 VENG1 位，在 `vgic.h` 的 `ICH_VMCR_VEOIM` 旁加 `ICH_VMCR_VENG1`。`wfi_own_wake` 的行为不变。
3. 改掉过时的注释：`A/vgic/vgic.c:1153`、`A/vgic/vgic_v3_mmio.c:776`、`A/include/arch/vm.h`（`timer_ppi_masked`）、`A/irq/gic_v3.h:52`。

之后屏蔽标志只表示 guest 自己的使能位，写它的只有 `ISENABLER0`、`ICENABLER0` 和 `vgic_init`，都在 `vgic_lock` 内。事实 6 的竞态随那一行一起消失，不用另加同步。

设计模式：复用 ADR-0001 的硬件转发，不加新结构。

### 逐项检查

LR0 在两种做法里都一直被占着（都是 Pending），差别只在 HW 位、物理 Active 和屏蔽标志。所以下面多数项目不变。

| 项目 | 结论 | 等级 |
|---|---|---|
| 风暴 | 没有：线高、group 关着时，guest 50 ms 内的循环数 804515，空闲时 806401 | 复现 |
| WFI 陷入 | `vgic_has_pending` 不看 group，立即返回，guest 若循环就空转。develop 相同（500 ms 内 15.4 万次对 15.7 万次），KVM 也不看 group | 复现 |
| WFI 不陷入 | 第一次到期的物理中断结束它；之后没有信号，一直睡到别的中断。develop 相同 | 推断 |
| CPU_SUSPEND | 立即返回，与 develop 相同（100 次约 2 ms） | 复现 |
| 同一 pCPU 的邻居 | 空转的 vCPU 仍按时间片轮转，邻居的时钟 250 次 / 500 ms，与它遇到普通的忙 vCPU 时相同，develop 也是 250 | 复现 |
| pCPU 不能空闲 | 只在 guest 自己循环 WFI 时，同上，不是新问题 | 复现 |
| 换下、换回 | LR0 和 Active 都按 vCPU 保存；多次切换后再开 group，时钟正常（develop 为 0 次） | 复现 |
| 空闲窗口里到期 | 睡着的 vCPU 的 Active 在它阻塞时已存过，可能偏旧。换回后至多多来一次 PPI，LR0 写成同样的值。group 开着时现在就是这样 | 读 |
| CPU_OFF、重新上线 | 邻居的时钟不受影响，重新上线后正常 | 复现 |
| guest 复位、销毁、SYSTEM_RESET | 与重新上线走同一个 `vgic_init`；邻居 VM 的时钟不停，新一次启动没有残留（审查的实验，见下） | 复现 |
| 时钟 Active 时关 group | guest 停用后线仍高，再来一次并等在 LR0；开 group 后正常 | 复现 |
| 开 group 前先关掉定时器 | 多一次时钟，除非 guest 也写了 `ICPENDR0`。develop 相同 | 复现 |
| `GICD_CTLR` 的 group 使能 | vtimer 一直不看它（100 ms 内仍来 97 次），修复前后一样，见已知缺口 1 | 复现 |
| 维护中断、别的中断的 LR | LR0 的占用不变，下溢条件（至多一个有效 LR）也就不变；LR1–LR3 不受影响 | 读 |
| 优先级 | `vgic_flush` 对 LR0 的 Pending 重写优先级，不分 HW | 读 |

### 放弃的方案

| 方案 | 为什么不 |
|---|---|
| 陷入 `ICC_IGRPEN1_EL1`，打开时解除屏蔽 | 要用 `ICH_HCR_EL2.TALL1`，每次 IAR / EOIR 都陷入；细粒度的 FGT 本板没有 |
| 下次陷入时发现 VENG1 已开再解除 | 独占 pCPU 的 guest 可以很久不陷入 |
| 改 guest 的 `CNTV_CTL.IMASK`（xvisor） | guest 读得到，也写得掉 |
| 屏蔽时改用 `vgic_vtimer_apply` | 只解决竞态，不解决丢时钟 |
| 不注入，只留 Active | 没有 LR 会释放它，真的卡死 |

## 范围

- 产品：`irq_handler.c`、`vmexit.c`、`vgic.h`，以及上面四处注释。共 +17 −48。
- 测试：`tests/svm/cases/vtimer.c`、`preempt.c` 和各自的期望；`tests/host/vgic_fuzz_test.c` 的 `vtimer_fire` 是这个分支的手写副本，要同步。
- 文档：ADR-0013；`docs/reference/arm/` 的 `vgic-injection.md:136-153`、`:213-216`，`vgic-debug-logging.md:61-73`，`current-architecture.md:734`；`docs/debug/2026-12-28-ppi27-mask-and-active.md:38`；上一片 spec 的后续 2。
- **不做**：`gic_v3.c` 和次核启动代码（别的切片在改；`gic_v3.h` 只改一处注释）；已知缺口里的各项；`common/`、x86、hypercall ABI。

## ADR-0013 修订

写在该 ADR 的 `Status` 之后：vtimer 不再看 VENG1，“VENG1-gated” 一条作废，其余决定不变。

## 验收结果

周期 1 ms，处理函数里重新装定；期间不写 `ISENABLER0`。门槛比最初设计的（100 ms 内 50 次）宽，为的是 host 忙时不误报：
**每次时钟慢到几十 ms 的恢复也会通过，时钟丢失和风暴不会。**

| # | 用例 | 条件（实际门槛） | 修复前 | 修复后 |
|---|---|---|---|---|
| B1a | `vtimer` | group 关着时到期：`ISPENDR0` 为 1，5 ms 内没有收到 | PASS | PASS |
| B1b | `vtimer` | 之后开 group：1 s 内 ≥ 20 次 | **FAIL** | PASS |
| B2 | `vtimer` | 处理函数里关 group：待决、不送达；开 group 后 1 s 内 ≥ 20 次 | **FAIL** | PASS |
| B3a | `vtimer` | group 关、线高，写 `ICPENDR0` 后再次待决 | **FAIL** | PASS |
| B3b | `vtimer` | 之后开 group：1 s 内 ≥ 20 次 | **FAIL** | PASS |
| B4 | `vtimer` | 25 个 2 ms 窗口里最好的循环数，不少于空闲时的 1/4 | PASS | PASS |
| B5a | `vtimer` | 已待决：100 次 CPU_SUSPEND 都返回，仍待决 | PASS | PASS |
| B5b | `vtimer` | 先睡、20 ms 后到期：不到 100 次 CPU_SUSPEND 就等到 | PASS | PASS |
| B6a | `preempt` | vCPU 1 持有它并循环 WFI：vCPU 0 的时钟 2 s 内 ≥ 30 次 | PASS | PASS |
| B6b | `preempt` | vCPU 1 开 group：它的时钟 2 s 内 ≥ 30 次 | **FAIL** | PASS |
| B7 | `preempt` | vCPU 1 持有时 CPU_OFF：vCPU 0 的时钟 ≥ 30 次；再上线后 vCPU 1 也 ≥ 30 次（各 2 s 内） | PASS | PASS |
| B9 | host | `vgic_fuzz_test` 的手写副本同步 | — | PASS |

- 修复前两个用例共 57 PASS、5 FAIL（`red/final-red.log`）；修复后 62 PASS，连跑 5 次相同（`green/pair-*.log`）。
- host 负载：QEMU 限在一个核上，旁边再跑 3 个占满 CPU 的进程，最终版 5 / 5 通过。更早的两次同样负载失败过，用例随后改过。
- **审查的实验**（一次性，`review-exp/`）：VM1 在 group 关着时持有时钟，然后分别被暂停加复位、销毁、自己 SYSTEM_RESET；VM0 跑 1 ms 时钟。分别用独占和共享 pCPU 的配置各跑一次：92 PASS，0 FAIL。VM0 的时钟全程不停，VM1 重新启动后没有残留。对照：去掉 `vgic_init` 里的 `timer_ppi_active = false`，VM1 后几次启动没有时钟（10 FAIL），说明实验看得见卡死。

**会假通过的写法**：开 group 之后又调 `svm_gic_el1_init`（会写 `ISENABLER0`）；只要求“收到过”（修复前也会收到一次）；没等到期就开 group；处理函数没有重新装定；写 `ICPENDR0` 时线已经低了；用循环次数计时；PPI 27 在 group 关掉之前就到期了。

## 变异

除注明的以外，都是在 group 关着时才生效，跑 `vtimer` 和 `preempt`（`green/mut-*.log`、`red/mut-*.log`）。

| 变异 | 结果 |
|---|---|
| 恢复旧分支；硬件链接但屏蔽标志 | 杀死，各 5 行失败，与修复前相同 |
| 停用物理 PPI（风暴）；不降优先级；不注入；软件 LR，不停用 | 杀死，12–16 行失败 |
| 只关物理使能；软件 LR 加关物理使能；软件 LR 加停用 | 杀死，10–16 行失败 |
| 旧分支，下次 EL2 中断看到 group 已开时才解除屏蔽 | 杀死，只有 B3a 一行 |
| `ICPENDR0` 不停用物理 PPI（任何时候） | 杀死 |
| 换回时一律置 Active（任何时候） | 杀死 |
| `vgic_init` 不清 Active（任何时候） | 杀死，只有 B7 的再上线一行 |
| **不 `sched_wake`** | **存活**，应是等价：`vtimer_wake_arm` 的 `hv_timer` 也在到期时唤醒（推断） |
| **换回时一律清 Active** | **存活**，应是等价：线仍高，PPI 再来一次，LR0 写成同样的值（推断） |
| **`wfi_own_wake` 去掉 VENG1 条件；把它写反** | **存活**，见已知缺口 5 |

存活的四个另外跑过 `psci`、`wfi`、`ctxsw`，也都通过。

## 验证

- 构建（两个提交）：qemu_virt、RK3588、x86 SVM / VMX 0 警告，`check-arch-boundary` PASS，`make host-test` 各自通过。审查之后又改了 `gic_v3.h` 的注释和 `preempt.c` 的一个变量名，没有改产品逻辑；最终的 8e34dd19、4bf8299a 又各自构建一遍，0 警告，host-test 通过，两个提交的 hypervisor 二进制相同（`stack6/gate/builds.sum`）。
- D：`make test` 1 次，rc=0（964 s）。日志里唯一的 FAIL 行是暂停确认的反例，本来就要它失败。
- **共用门禁（D）**：在堆叠头 e65831d4 上跑，它含本片、GIC 有界等待一片和一个 Linux 门禁脚本的提交（`rk3588-gates/stack6/gate/`）。`make test` 1035 s，ALL PASS，含上表各行；`make test-linux` 2 次 PASS，424 s 和 420 s；长跑 1801 s，30 次采样，SOAK PASS；host-test 140 s。
  另有一份不含修复的导出（`wt-s6-vtred`，已删，日志没有记下它的确切内容）：`vtimer` 4 行、`preempt` 1 行失败，正是 B1b、B2、B3a、B3b、B6b（`vtred-*.log`）。
- **RK3588**（`stack6/board/`，Linux 驱动 rc=0）：PASS。VM1 和 VM2 各 20 轮 CPU1 下线、上线，0 失败；每轮上线后查 CPU1 的时钟计数和绑在 CPU1 上的睡眠循环，40 轮都在前进。之后 2 s 内 CPU1 的时钟 VM1 7975 → 8514、VM2 10027 → 10572，内核日志无报错。VM1 直通网卡在各轮期间发包 2329 → 4401，中断 2327 → 4399。
  **只说明没有回归**：板上没有 group 关着的用例。
- 独立审查：PASS，4 个 minor。其中 `gic_v3.h` 的注释、调试记录和测试变量名已改，`wfi_own_wake` 记为已知缺口。

## 已知缺口

1—4、6 在修复前就有。

1. vtimer 不看 `GICD_CTLR` 的 group 使能，也不看 `IGROUPR0` 第 27 位：分发器关着，时钟照送。别的中断和 KVM 都看。
2. 已在 LR0 的时钟，guest 之后写 `ICENABLER0` 不会撤回，开 group 后仍会送达。
3. 只用 group 0（FIQ）的 guest 收不到时钟：LR 都写成 group 1。
4. 真机上没有观察过 group 关着的情形；事实 6 的竞态只是读出来的。
5. `wfi_own_wake` 的 VENG1 条件没有测试守住：本片只改了写法，去掉或写反都能通过。写反时，有邻居排队的 vCPU 在 WFI 时让出而不是睡下，费 CPU，不影响正确性（推断）。原来的写法同样没有测试。
   > 已由 [调试、采样与 trace 的小缺口](2026-12-28-arm-debug-trace-gaps.md) 补上：`trap_fuzz_test` 的定向用例，去掉或写反都会失败。
6. host 测试不编译 `irq_handler.c`，`vtimer_fire` 仍是手写副本。这个文件已没有内联汇编，以后可以直接编译它。
7. 持有时钟时遇到 set/way 清理或 guest 调试，只读过代码。

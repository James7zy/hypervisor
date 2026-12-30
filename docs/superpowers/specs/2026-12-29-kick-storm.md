# kick 风暴：兄弟 vCPU 不能拖住共享 pCPU

状态：已批准（Quality 环架构师，关卡①；没有新 ABI、没有新 hypercall，未超出范围锁），已实现，**关卡②通过**（2026-12-29），见第 10 节。
范围：arm64 上由 guest 触发的物理 kick（SGI 7）怎样占用别的 VM 的 pCPU 时间。
基线：902a5f6d 加 `rk3588-gates/lpimodel/arch/r3.patch`；lpimodel 变基后行号会变，以符号名为准。
来源：[lpimodel](2026-12-28-lpi-passthrough-model.md) 的 G11、G12。
证据目录：`hv-artifacts/rk3588-gates/kickstorm/arch/`。`proto-fix.patch` 是产品原型，`proto-tests.diff` 是 host 原型用例，
`kick-proto.c` / `kick-proto.diff` 是裸机原型，`mut.sh`、`out/` 是变异。

证据等级：**规范**＝架构文档原文；**复现**＝host 模型或 QEMU 跑出；**源码**＝只读代码；**推断**＝没有测。

## 1. 结论

G11 里其实有两个问题，只修一个不够：

| # | 问题 | 位置 | 等级 | 裁定 |
|---|---|---|---|---|
| K1 | **时间片到不了期**。kick 与 EL2 定时器（PPI 26）同为 0xA0；每次回 guest 时都有新的 kick 待决，定时器就可能一直排不上。共用该 pCPU 的别的 VM 上不来，这个 pCPU 上所有 `hv_timer`（别的 VM 的唤醒定时器、看门狗）也停 | `irq/gic_v3.c` `gic_init`、`cpu/secondary.c` | 复现（host 模型、QEMU）；**RK3588 上没有出现**：只改 kick 的镜像最长停顿也是 10 ms | 修：定时器 0x90。平局由实现决定，换一款 GIC 就可能出现 |
| K2 | **时间片到了期，时间仍被偷走**。kick 发往目标 vCPU 的 pCPU，不看那里当前是谁。VM3 换上来以后，每次进 guest 立刻被 VM2 的 kick 打断 | `vgic_sgi_trap`、`vgic_spi_notify`、`vgic_post_flush` | 复现（host 单元用例、QEMU、**RK3588**） | 修：不是当前 vCPU 就不 kick |

QEMU 上三个兄弟 vCPU 就让另一个 VM 只剩不到 2% 的时间；只修 K1 仍不到 2%，只修 K2 是 1–27%，两样都修回到 96% 以上（2.1 节）。
RK3588 上只有 K2：基线里 VM1 在 A55 上一点没跑到，在 A76 上剩 84–87%；只改 kick 就恢复到 99.8% 以上（第 10 节）。

两处不成立或已解决的说法：

- **暂停确认**在 guest 里不会被 kick 拖住：kick 分支自己查 `sched_pause_pending` 并离开（源码）。空闲窗口里的那一半由 `r3.patch`（一次窗口只接一个中断）解决。
- **软件合并标志**没有用：一个 INTID 本来只待决一次，物理 GIC 已经合并。受害者付的是“每轮处理一个 kick”，与发了多少个无关（见 4.3）。

## 2. 真机上会不会发生

“两个中断之间 CPU 至少执行几条指令”**没有架构保证**。规范只说最高优先级的中断在有限时间内送达；`eret` 时已有中断待决，可以在 guest 的第一条指令之前就取走。

同优先级谁先，规范明确不管：

> If, on a particular CPU interface, multiple pending interrupts have the same priority […] it is IMPLEMENTATION DEFINED how the interface selects which interrupt to signal.
> （IHI 0069G，4.8 节）

- QEMU 取 INTID 小的（`arm_gicv3.c` 的 `irqbetter` 与从小到大的扫描，源码），所以 kick（7）总赢定时器（26）。
- GIC-600 TRM（r1p3）没有写 SGI 与 PPI 的平局规则。应答 kick 到停用它之间，SGI 7 处于 Active，不能再次转发，
  这时能转发的只有定时器；重分发器此后会不会用同级的 kick 换掉它，不知道。所以 K1 在 RK3588 上可能不发生（推断）；板上测量时确实没有出现（第 10 节）。
- 不能依赖它：换一款 GIC 就可能变。修正只要一个常数。

K1 要持续，条件是**每一轮**（从应答 kick 到下次进 guest）都至少到来一个新 kick。有一轮没有，定时器就被取走。

- 发送方每次陷入的工作：取一把锁、置位、发 SGI；接收方每轮：保存现场、`vgic_lr_clear_asked`、`vgic_flush`（读写 3–4 个 LR、两把锁、扫描各待决集合）、恢复现场。
- 一个 VM 最多 4 个 vCPU，即 3 个发送方。目标是 A55、发送方是 A76 时，速率比对攻击者有利（推断；第 7 节在板上量）。

### 2.1 裸机原型（QEMU，D）

VM0 有 4 个 vCPU，在 pCPU0–3；VM1 的 2 个 vCPU 在 pCPU0、1。VM1 只数自己跑了多久、两次读时钟之间最长隔多久。每段 500 ms：
3 个 vCPU 打 pCPU0；2 个 vCPU 同时打 pCPU0 和 1；3 个打一个 WFI 中的 vCPU。四个构建：基线、只改优先级、只改 kick、两样都改。

每个构建 5 轮，表中是各轮的范围。“份额”＝VM1 在该段跑到的时间 ÷ 它在安静段跑到的时间（245–250 ms，即一半）：

| 构建 | 3 打 1 | 2 打 2，pCPU0 | 3 打 WFI 中的 vCPU | VM1 最长停顿 | pCPU0 上定时器中断的最长间隔 |
|---|---|---|---|---|---|
| 基线 | 0.2–0.3% | 0–1.4% | 0% | 191–510 ms（窗口共 500 ms） | 222–403 ms |
| 只改优先级（K1） | 0.2–0.3% | 0–1.1% | 0–0.4% | 81–500 ms | 11–21 ms |
| 只改 kick（K2） | 0.6–12.6% | 4–20% | 5–27% | 151–499 ms | 268–499 ms |
| 两样都改 | 95.9–98.6% | 97.4–99.5% | 96.8–98.9% | 10.7–11.3 ms | 11–15 ms |

- pCPU1 上的 VM1 vCPU 同样：基线 5 轮里 4 轮在窗口内一次都没跑到；两样都改，最长停顿 10.9 ms 以内。
- VM1 是当前 vCPU 时 pCPU0 接到的 kick：基线 1.1–2.2 万次；两样都改 73–74 次，约 1.5 s 的风暴，合每个 10 ms 不到一次。
- 日志 `proto-2.log`，汇总时没有剔除任何一轮。跑的是 `kick-proto.diff` 里的构建，只改了 SGI 一处的 kick；`proto-fix.patch`（四处都改）只过了 host 测试和编译，没有在 QEMU 上跑。之前还跑过 3 轮（`proto-1.log`）：第 1、2 轮的结论相同；第 3 轮（四个构建）的安静段只有 51–67 ms，
  跑完后立刻看到 D 上有人在编译 QEMU、负载 12，对照无效，不采用。那次“两样都改”的第 2 轮份额也只有约 51%。这决定了 6.2 节的断言方式。

TCG 的时间不代表真机，这里只看“会不会”和各修正的相对效果。

## 3. 恶意 guest 还能做什么

发一个 SGI 是便宜的陷入，目标 pCPU 付一次完整的中断退出。各条路在修正后的上限：

| 路径 | 目标不是当前 vCPU 时 | 目标是当前 vCPU 时 |
|---|---|---|
| `ICC_SGI1R/SGI0R/ASGI1R`，vITS 命令，软件 SPI，写 GICD/GICR（下两行除外） | 0 个 kick | 占的是攻击者自己的时间片，10 ms 到期 |
| 直通 SPI 的 `GICD_ICPENDR` / `ISPENDR` | **不限次数**，不经 `vgic_kick`（G6，2026-12-29 审查后订正；同日已修，见 [irq-steal](2026-12-29-irq-steal.md)） | 同上 |
| 兄弟帧的 `GICR_ISENABLER0` 第 27 位 | 受害者关着 PPI 27 且定时器线为高时**不限次数**（G7，同上；已修） | 同上 |
| 唤醒 BLOCKED 的 vCPU（`sched_wake`） | 每次 BLOCKED→RUNNABLE 一个；再睡要先轮到它跑，所以受害者每个时间片约 1 个 | — |
| PSCI CPU_ON | 要先 CPU_OFF，同上 | — |
| 设备中断（直通 SPI、LPI） | 仍会打断（G2） | — |

- **修正前**受害 pCPU 损失的比例是 `每轮处理时间 / kick 到达间隔`，封顶 100%。QEMU 上封顶（VM1 剩 0–1.4%）；发送方是 3 个 A76 时很可能也封顶（推断）。
- **修正后**，不走 G2、G6、G7 时，每 10 ms 不到一次 kick（QEMU 复现）；按每轮不超过 10 µs 算，低于 0.1%（推断）。
- 独占 pCPU 的实时 VM 前后都不受别的 VM 影响：kick 只发往发送方自己 VM 的 vCPU 所在的 pCPU。

## 4. 设计

产品原型 +30/−20 行，`tests/host` 之外 7 个文件（`proto-fix.patch`）。`vgic_its.c`、`sched.c`、`irq_handler.c` 不改。

### 4.1 K1：定时器 0x90

`gic_v3.h` 加 `GIC_PRIO_HYP_TIMER 0x90U`，`gic_init` 和 `secondary_main` 写 PPI 26 时用它。其余仍是 0xA0（原型里的 `GIC_PRIO` 没有用处，不要带上）。

逐项核对后果：

| 项 | 结论 | 依据 |
|---|---|---|
| 抢占 | 不会有。EL2 全程关 IRQ，只有两个窗口，每次接一个 | 源码、`r3.patch` |
| 运行优先级、EOImode=1 | 每条路都在下一次应答前写 `ICC_EOIR1_EL1`，应答时运行优先级总是空闲值；`ICC_DIR` 只管 Active，不涉及优先级 | 源码；模型检查 46 守着 |
| 定时器分支先 `hv_timer_expire` 再降优先级 | 不变，期间关 IRQ | 源码 |
| `ICC_PMR_EL1` = 0xFF | 0x90、0xA0 都放行 | 源码 |
| `ICC_BPR1_EL1` | 只决定抢占分组；没有抢占，取哪个待决的看完整优先级 | 规范 4.8 |
| RK3588（DS=0）的非安全视图 | 写入 P 存成 `0x80 \| P >> 1`：0x90→0xC8，0xA0→0xD0。非安全侧至少实现高 4 位，两者分得开，也仍低于所有安全中断 | 规范 4.8.6 |
| QEMU（DS=1） | 不移位；至少 5 位，分得开 | 规范 |
| guest 的 pseudo-NMI | 只用虚拟优先级（LR、VPMR），与物理优先级无关 | 源码 |
| SMMU、直通 SPI、物理 LPI、维护中断、PPI 27 | 都是 0xA0，现在都排在定时器后面，最多多等一次定时器处理 | 源码 |
| 定时器反过来饿死 kick | 不会。时间片 10 ms 一次；唤醒定时器每次触发都要那个 vCPU 先执行一条 WFI，而待决的 kick 在它进 guest 时先被取走 | 源码 |
| 次级 CPU | `secondary.c` 自己写一遍优先级，**必须同改**；host 测试看不到它，由 QEMU 场景的 pCPU1 守 | 源码 |

### 4.2 K2：只 kick 当前 vCPU

`vgic.h` 加一个内联函数，四处共用；`vgic_pt_settle` 本来就是这个判断，并进来：

```c
static inline void vgic_kick(const struct vcpu *t)
{
    dmb_ish();      /* pairs with vgic_restore's fence: it sees the store, or this sees t */
    u32 pcpu = t->owner->config->vcpu_pcpu[t->vcpu_idx];

    if (__atomic_load_n(&percpu[pcpu].cur_vcpu, __ATOMIC_ACQUIRE) == t)
        gic_kick_pcpu(pcpu);
}
```

```mermaid
sequenceDiagram
    participant S as 发送方 pCPU
    participant M as 内存
    participant T as 目标 pCPU（sched_loop）
    S->>M: 置待决位
    S->>S: dmb ish
    S->>M: 读 cur_vcpu
    T->>M: cur_vcpu = t
    T->>T: vgic_restore 开头的全屏障
    T->>M: vgic_flush 读待决位
    Note over S,T: 至少一方看见对方：要么 S 发 kick，要么 T 自己列入 LR
```

**不丢唤醒的理由**（[lost-wakes](2026-12-28-lost-wakes.md) 的 I1、I2 都还成立）：

1. `t` 不是当前：它再进 guest 之前必有 `vcpu_arch_load/resume`，两者都走 `vgic_restore`，里面处理 `lr_clr` 并 flush。
   `sched_loop` 里不经 restore 的重进（`v == prev`，以及 RUNNING 直接重进）都要求 `cur_vcpu` 一直是 `t`；
   `cur_vcpu` 置 NULL 的地方（暂停安全点）同时丢掉 `prev`。
2. `t` 是当前、正在换入：照发 kick。它待决到进 guest 那一刻被取走。
3. `t` 是当前、BLOCKED_IO 停在空闲窗口：照发。它恢复时可能不经 restore，**所以判据是 `cur_vcpu`，不是 `state == RUNNING`，也不看 `idle_window`**。
4. `t` 是 BLOCKED：`sched_wake` 照旧入队并自己 kick；重新打开 WFI 陷入（TWI）靠的是这个 kick，不受影响。

`sched.c`、PSCI、暂停和 `vm_guest_stop` 走 `cpu_arch_kick`，仍无条件：它们叫的是 pCPU，不是某个 vCPU。
`vgic_spi_notify` 对 OFF 目标的例外保留。`vgic_sgi_trap` 上方“无条件 kick”的注释要改。

GoF：没有新结构。现成的“发布待决、由拥有者消费”已经是这里的模式，只把四份判断并成一份。不用 Observer 或命令队列。

### 4.3 放弃的做法

| 做法 | 为什么不用 |
|---|---|
| 只做 K1 | 时间片能结束，但受害者进 guest 就被打断：VM1 仍只有 0–1.1%（QEMU） |
| 只做 K2 | 攻击者自己是当前 vCPU 时 kick 仍无间断，定时器最长被压 499 ms（QEMU） |
| kick 降到 0xB0 | 设备中断风暴会反过来拖住暂停（G11 已指出） |
| kick 分支里顺便查 CNTHP 到期 | 软件重做 GIC 的排序，多一条路径，处理顺序要另外证明 |
| 每 pCPU 一个“已发 kick”标志 | 物理待决位已经合并。处理函数得在 flush 之前清标志，之后马上又能来一个：受害者每轮仍是一个。只省发送方，还多一个会丢唤醒的状态 |
| 只在待决位由 0 变 1 时 kick | 目标关中断时，flush 把 SGI 并进 LR，待决位又清零，每次都算新的；挡不住 |
| KVM 式 `IN_GUEST_MODE` 状态 | 同样的效果要多一个状态和两处屏障；`cur_vcpu` 已经有了 |
| 给 SGI 陷入限速 | 新策略，会误伤正常的 IPI；修正后攻击者只花自己的时间 |
| 把 10 ms 时间片改用别的中断源 | 改动大，解决的是同一个平局 |

## 5. G12：x86

裁定：**成立，另开切片** `x86-kick-window`，本片不改 x86。

- 优先级（源码）：定时器向量 0x20，是所有向量里最低的；kick 0xF0、posted interrupt 通知 0xF1。LAPIC 取待决向量中最大的，kick 总赢。
- 窗口（源码）：SVM 的 `SVM_EXIT_INTR` 与 VMX 无 PI 时用 `sti; nop; cli`，空闲用 `sti; hlt; cli`。`iretq` 恢复 IF=1 后没有影子，下一个待决中断在 `cli` 之前就被取走，
  所以 kick 不断时窗口不结束，暂停不确认。
- ~~K2 在 x86 上**没有**：`deliver_ipi` 只 kick 状态为 RUNNING 的目标，换下的 vCPU 是 RUNNABLE。~~
  2026-12-29 订正：**不对**。固定向量和 NMI 是这样，INIT 不看状态就 kick，换下的目标也打断；已复现并修正，见 [x86-kick-window](2026-12-29-x86-kick-window.md)。
- VMX 开着 PI 时固定向量的 IPI 由 `ON` 位合并，风暴只剩 NMI IPI 和电平线；SVM 的每个固定 IPI 都 kick，不合并。
- 严重程度低于 arm64（推断）：处理函数很短，只要有一次间隙定时器就被取走。

建议的改法，两样缺一不可：

1. `X86_VEC_TIMER` 改为 0xF2（`x86.h`，`entry.S` 的两处字面量，`cpu.c` 的断言）。2026-12-29 补：kick 也要降到设备之下（0x20），否则改完第 2 条它会拖住别的 VM 的设备中断。
2. `entry.S`：外部中断返回前清掉栈上 RFLAGS 的 IF（与 `r3.patch` 对应）。`lapic_timer_selftest` 和 AP 的 kick 握手也用这种窗口，要核对。

不放进本片的原因：代码只有几行，但要有自己的 RED（x86 裸机场景、共享 pCPU 的配置）和 SVM、VMX 两套门禁，比改动本身大得多，也与 arm64 的结论互不依赖。

## 6. 验收

### 6.1 定向用例

| # | 用例 | 基线 | 修正后 | 怎样会假通过；防法 |
|---|---|---|---|---|
| T1 | `gic_v3_test`：`gic_init` 之后，PPI 26 的优先级高 4 位非 0，且小于 SGI/PPI 帧里其他每个写过的优先级 | **失败**（4 处） | 过 | 读到没初始化的帧；断言 SGI 7 为 0xA0 |
| T2 | `lifecycle_model_test`：VM2、VM3 共用 pCPU2，V2 在 guest 里，kick 应答一个又来一个（`flood`），50 个时间片内 VM3 要进 guest | **失败** [60] | 过 | 没有真的在风暴里；断言 V2 在 guest、VM3 在队列 |
| T3 | `vgic_sgi_test`：目标 pCPU 上当前是别的 VM，发 SGI | **失败**（kick 1 次） | 待决位置上、`sched_wake` 调过、kick 0 次 | SGI 被拒；断言待决位 |
| T4 | 同上，写 `GICD_CTLR`/`IPRIORITYR` 触发的 `vgic_post_flush` 和 `vgic_inject_spi`，在链接真实 `vgic.c` 的 `vgic_race_test` 里 | 应失败（未做原型） | kick 0 次，换入后收到 | 该写没有触发重列；先断言目标是当前 vCPU 时有 kick |
| T5 | 目标是当前、状态 RUNNABLE（换入中，已 flush） | 过 | kick 1 次 | — |
| T6 | 目标是当前、BLOCKED_IO、`idle_window = 1` | 过 | kick 1 次 | — |
| T7 | `host_on_barrier`：目标恰在“置位”与“看 `cur_vcpu`”之间换入 | **失败**（没有屏障，钩子没跑） | 钩子跑过、换入时看得见待决位、kick 1 次 | 钩子没跑；断言它已被取走 |
| T8 | QEMU 新场景 `test-qemu-kick`，见 6.2 | **失败**（份额 ≤ 1.4%） | 过（≥ 95.9%） | 没有风暴；断言发送方的计数 |

T1–T3、T5–T7 在 `proto-tests.diff` 里已跑通：基线失败、原型修正通过（复现）。

模型的 `ack()` 目前写死“小 INTID 优先”，要改成按产品常数排序，否则 T2 修完也过不了；头文件没有该常数时按 0xA0 处理，RED 才能在基线上编译。
`vgic_sgi_test` 现有用例没有设目标 pCPU 的 `cur_vcpu`，修正后 5 处断言会失败：RED 里让夹具设好“目标是当前 vCPU”，在基线上仍应通过；随机部分把“目标是否当前”也随机化，期望的 kick 数随之计算。

### 6.2 QEMU 场景

- 新配置 `svm_kick`（`vm_configs.c`、Makefile 各几行）：VM0 `{0,1,2,3}`，VM1 `{0,1}`。用例由 `kick-proto.c` 整理而来，进 `make test`。
- 两段：3 打 1（pCPU0，走 `gic_init` 的优先级）；2 打 2（pCPU0 与 1，pCPU1 走 `secondary.c` 的优先级）。
- 断言：每个发送方在每段至少写了 1000 次；VM1 的**每个** vCPU 在每段的份额 ≥ 40%（对照是它自己的安静段）。
  依据：修正后安静机器上 ≥ 95.9%，有负载时见过 51%；只缺一样修正时最高 28%。
- 不用“最长停顿低于 X ms”：D 有负载时，两样都改的构建也出现过 494 ms。
- 风暴段的前后各量一个安静段；任一安静段低于 200 ms 说明机器忙，整组重来，最多 3 组，仍不行就报“环境”失败，不算通过。
- 停顿和份额都从**窗口的计划起点**算。原型第一版从 VM1 第一次跑到时算起，一次都没跑到反而记成 0。

### 6.3 变异

| 变异 | 由谁杀 | 原型结果 |
|---|---|---|
| 定时器仍 0xA0（`gic_v3.c`） | T1、T2、T8 | 已杀 |
| 只有 `secondary.c` 仍 0xA0 | T8 的 pCPU1 | 未跑 |
| 永不 kick | T5–T7、现有 `lifecycle_model_test` 与 `vgic_race_test` | 已杀 |
| 总是 kick（旧行为） | T3 | 已杀；**现有随机测试全部放过** |
| 判据改成 `state == RUNNING` | T5、T6 | 已杀；现有随机测试全部放过 |
| 看 `idle_window` | T6 | 已杀；现有随机测试全部放过 |
| 先看 `cur_vcpu` 再置待决位 | T7 | 已杀；现有随机测试全部放过 |
| 去掉 `dmb_ish` | T7（钩子不跑） | 已杀；现有随机测试全部放过 |

“现有随机测试”指 `lifecycle_model`、`vgic_fuzz`、`vgic_race`、`vm_vgic_race`。它们看不见这一类丢 kick，所以 T5–T7 不能省。T7 只证明屏障在、位置对，不证明强度够。

### 6.4 门禁

- `make host-test`；`make test`（含新场景）；`make test-linux`；`make test-soak`。x86 只要求 host-test 与编译检查：不改 x86，也不改通用层。
- ~~性能对照：`make bench` 前后各一次，`ioreq`、`ctxsw` 的最小值不差于基线 15%。~~ 2026-12-29 取消，理由见第 10 节。
- RK3588，见第 7 节。

## 7. RK3588 测量

目的：量出真机上 K1、K2 各有多严重，并验收修正。不需要给 hypervisor 加计数。

- 镜像：T8 的裸机场景，板级配置改为 VM0 `{0,4,5,6}`、VM1 `{0,4}`：pCPU0 是 A55，pCPU4–6 是 A76。UART 地址换成 0xFEB50000。配置差异留在证据目录，不提交。
- 场景里加一段：发送方用 CNTVCT 记自己每 16 次写的耗时，得到单个 A76 的 kick 间隔。
- 每段之后在 `hv>` 里读 `stats`：VM0.0 与 VM1.0 的 `kick` 计数差除以时长，就是 A55 每秒处理的轮数；其倒数是 A55 每轮耗时的上限。
- 三个镜像各一次：基线、只改 kick、修正。GIC-600 的平局规则只能由“只改 kick”看出：基线里 VM1 的长停顿单靠 K2 就能造成（QEMU 上只改优先级时也停到 500 ms）。

| 量 | 基线 | 只改 kick | 修正后必须 |
|---|---|---|---|
| VM1 在 pCPU0 上的最长停顿 | 只记录 | 远大于 10 ms 说明 K1 在 GIC-600 上成立；约 10 ms 说明这个速率下没有出现 | ≤ 12 ms |
| VM1 在风暴里跑到的时间 ÷ 安静时跑到的时间 | 只记录：K1、K2 合计 | 只记录 | ≥ 0.95 |
| VM1.0 的 `kick` 增量 | 只记录 | 只记录 | 每个时间片不超过 2 个 |
| kick 间隔 ÷ A55 每轮耗时 | 只记录；小于 1 说明能无间断 | 只记录 | — |

VM0.0 与 VM1.0 都不停地跑，安静时各占约一半，所以比的是同样分半的两段。

上限：3 次启动、1 小时。“只改 kick”不出现 K1 也照样合入修正（规范不保证平局），只把第 1 节的等级改掉。
修正后不达标则打回。板子不可用时，K1、K2 在真机上的等级保持“推断”，由总架构师决定是否合入。

## 8. 范围锁与时间盒

做：K1、K2；T1–T8；模型 `ack()` 的排序；参考页。
不做：x86（第 5 节）；`vgic_its.c`；下列已知缺口；统一 `gic_init` 与 `secondary_main` 里重复的重分发器配置。过程中新发现的问题记为已知缺口。
时间盒：RED 与 GREEN 合计 1 天，板上测量另 1 小时；到期未完成的部分记为已知缺口。

提交：测试 1 个；修正 2 个（先优先级，后 kick，各自通过 host-test）；文档 1 个。

已知缺口：

- G1 x86 的窗口与优先级，见第 5 节。2026-12-29 已修，连同 INIT 的 kick：[x86-kick-window](2026-12-29-x86-kick-window.md)。
- G2 设备中断仍会打断别的 VM：直通 SPI 与 LPI 送到路由所指的 pCPU，不管当前是谁。SPI 被接下后保持 Active，guest 停用之前不会再来，
  **但 guest 不必停用就能解除它**（G6；2026-12-29 审查后订正，原文写“每次至多一个”）。LPI 没有 Active 状态，直通功能的 MSI 风暴不受限制。比本片早，应单独评估。
  2026-12-29 补：MSI 已限制，每次换下，每个 VM 在一个 pCPU 上至多两个，见 [MSI 风暴](2026-12-29-device-interrupt-storm.md)。
- G3 攻击者自己的时间片内，别的 VM 路由到同一 pCPU 的设备中断和 kick 同级，最多晚一个时间片（10 ms）。共享 pCPU 本来就有这个量级的延迟。2026-12-29 补：在 QEMU 上，受害者的 vCPU 睡着时原来没有上限，`cur_vcpu` 一直不变，kick 就一直压着叫醒它的中断；已修。RK3588 上没有出现。见 [kick-priority](2026-12-29-kick-priority.md)。
- G4 `sgi_lock` 是全局的，SGI 风暴会让别的 VM 的 SGI 和 flush 排队。票号锁，最多等其他 pCPU 各一次很短的持有，~~未测~~。2026-12-29 已测并修：真机上别的 VM 给自己发 SGI 平均慢 45%（A55）、36%（A76），p99.9 约 2.8 µs；CNTP 慢 20%、15%；改用目标 vCPU 自己的锁，见 [SGI 的锁](2026-12-30-sgi-lock-per-vcpu.md)。
- G5 guest 触发的广播 TLBI、缓存维护对别的 pCPU 的影响，不在本片。
- G6 直通 SPI 路由到共享 pCPU 上已换下的 vCPU 时，兄弟 vCPU 写 `GICD_ICPENDR` 会当场 `gic_spi_clear_active`。之后再写 `ISPENDR`，或电平线本来就为高，
  受害者的 pCPU 就再收一个物理中断；可以循环，不限次数。前提是攻击者有一条直通 SPI。比本片早（host 模型已**复现**）。2026-12-29 已修：[irq-steal](2026-12-29-irq-steal.md)。
- G7 写兄弟帧的 `GICR_ISENABLER0` 第 27 位，会直接打开那个 pCPU 的物理 PPI 27，不看当前是谁。当前的受害者自己关着 PPI 27、定时器线又为高时，每次写多一个 PPI。
  不需要直通。比本片早（host 模型已**复现**）。2026-12-29 已修：[irq-steal](2026-12-29-irq-steal.md)。
- G8 `test-qemu-kick` 的门限离坏的一侧太近，机器忙的那条路没有证据，见第 10 节 m1、m2。2026-12-29 已改：[irq-steal](2026-12-29-irq-steal.md) 第 3.4 节（60%，两组坏才失败）。

## 9. 要改的参考页

- `docs/reference/arm/current-architecture.md`：物理 IRQ 表的 kick 与定时器两行（优先级、只 kick 当前 vCPU）；构建配置若列出则加 `svm_kick`。
- `docs/reference/arm/vgic-injection.md`：`vgic_inject_spi` 的“远程目标 kick”改为“远程目标是当前 vCPU 才 kick”；写明 `vgic_kick` 的屏障配对。
- `docs/reference/arch-hook-contract.md`：`vcpu_arch_virq_raise`、`vm_arch_ptdev_settle` 两行的 kick 条件。
- `docs/adr/0013`：追加一行修订（目标不是当前 vCPU 时不发 kick）。
- `docs/adr/0041`：追加一行修订（arm64 的定时器中断优先于其他物理中断，规则 5 的时间片依赖它）。
- `docs/adr/0009`：`make test` 的场景数加一；`CLAUDE.md` 里的数字由总架构师改。
- lpimodel spec 的 G11、G12：指向本文（由它的作者改，本片不动）。

## 10. 实现与结果

提交：K1 7e07760a，K2 6c254212，测试 8000b585；基线 16731c9d（develop c449c7a7 加 lpimodel）。产品代码（`arch/arm64`）+46/−33 行，含注释。

与第 4 节不同的地方：

- `vgic_kick` 在屏障**之后**才读目标的 pCPU。VM 销毁后换亲和性重建时，读到旧值就说明新 pCPU 的换入晚于置位，它自己会看见；放在屏障之前没有这个保证。
  **裁定：接受。没有测试**：换成屏障之前，6 个 host 测试全过（`review/mut2.log`，pcpu-early），审查也没有找到能走到这里的路径。按推理保留，不多花代价。
- `vits_test` 的编译要多一个头文件目录，`vgic_sgi_test` 的夹具要说明谁是当前 vCPU：这两处随 K2 提交，否则它单独过不了 host-test。
- 没有 `GIC_PRIO` 常数；`gic_kick_pcpu` 的注释改为说明 DSB 在它里面。

谁会叫醒目标（逐条核对，源码）：

| 目标此刻 | 谁带来中断 |
|---|---|
| 当前，在 guest 或未陷入的 WFI | kick；处理函数 flush，并在有人排队时重开 TWI |
| 当前，正在换入，已 flush 过 | kick 待决，进 guest 时取走 |
| 当前，BLOCKED 或 BLOCKED_IO，pCPU 空闲 | kick，在空闲窗口里 flush；BLOCKED 的另有 `sched_wake` |
| 正在写 BLOCKED | `vgic_block` 的全屏障之后重查；写在它之后的由 `sched_wake` 看见 BLOCKED |
| BLOCKED，不是当前 | `sched_wake`，它自己 kick |
| RUNNABLE 在队列里；暂停后放下 | 下一次 `vgic_restore` |
| OFF / ON_PENDING | 待决位留着，load 时 flush |

不经 `vgic_kick`、仍无条件的：`sched_vm_pause/start/resume`、`sched_wake(_io)`、`vm_guest_stop`、CPU_ON、看门狗自 kick（`cpu_arch_kick`）。`hv_timer` 不发 kick，arm64 没有别的 EL2 SGI。

结果：

| 项 | 结果 |
|---|---|
| host 测试 | RED 点名的 4 个各 10 次全过；`LIFE_CROSS=1` 走遍所有交错：过（7 s）；随机种子 20000 个：过 |
| 变异 | 23 个全杀：22 个由 host 测试，“只有副核的定时器仍是 0xA0”只有 `test-qemu-kick` 能杀（2 次都失败，份额 10%、24%） |
| `test-qemu-kick` | 5 次全过，每段份额 96.9% 以上（`green/gate-kick-*.log`） |
| `make test`、`make test-linux` | 工程师各一次：rc=0，提交 8000b585；批次门禁（stack16，8000b585）全部 rc=0：`test-qemu-kick` 10 次、`make test`、`test-linux` 3 次、`test-soak`、x86 SVM 与 VMX 的 `test-x86` / `test-x86-linux` / `test-x86-dm`、OP-TEE 的 tee 与 dm_tee；7 个提交各自的 host-test 也都过 |
| 审查 | PASS：没有 blocking、major，4 条 minor（`review.md`），裁定见下 |
| RK3588 | 过，见下表 |

`lifecycle_model_test` 默认运行 1.7–1.9 s：交错的取样由 61 取 1 改为 97 取 1。取样能不能碰到窄窗口与步长有关（113 就漏掉两个变异），这几个变异另有 `vgic_sgi_test`、`vgic_race_test` 的定向用例杀。
**裁定：接受 97。** 靠得住的是定向用例，取样只是补充；全部交错只要 7 s，改动 `vgic_kick`、`vgic_restore` 或 `sched_loop` 时手动跑 `LIFE_CROSS=1`（ADR-0009）。

审查 minor 的裁定（都不挡合入，门禁和板上跑的就是 8000b585，不再改代码）：

| # | 裁定 |
|---|---|
| m1 场景门限 40% 太薄 | 接受，下一片改为 60%。只缺副核那处优先级时最高到 38.4%，修好的最低 96.4%；这个变异只有本场景能杀 |
| m2 机器忙的路径没有证据 | 接受，记为 G8。“换下一组”和“environment”从没有走到过；负载只落在风暴窗口时会误报失败，不会误报通过。下一片改为两组坏才失败，并补一次有负载的运行 |
| m3 第 3 节与 G2 写错 | 接受，已订正；两条旧路径记为 G6、G7，另立一片（第 11 节） |
| m4 “屏障之后才读 pCPU”没有测试 | 接受，已在上面写明 |

RK3588（`stack16/board/kick-table.txt`，每个镜像 3 组，表中是范围）：

| 镜像 | VM1 所在 pCPU | 份额 | 最长停顿 | VM1 每跑 10 ms 接到的 kick |
|---|---|---|---|---|
| 基线 | pCPU0（A55） | 0.000 | 112–400 ms（3 打 1 时是整个窗口） | 4455–4921 |
| 基线 | pCPU4（A76） | 0.838–0.873 | 11.6–12.3 ms | 8105–8124 |
| 只改 kick | 两个 | 0.998–1.000 | 10.01–10.02 ms | 1.0 |
| 修正后 | 两个 | 0.997–1.001 | 10.01–10.02 ms | 1.0 |

- **K1 在这块板上没有出现**：只改 kick 的镜像里，定时器与 kick 同级，A55 每轮 5.6 µs 之间到来约 14 个 kick，时间片仍按时到期。
  所以 GIC-600 在这个速率下没有让 kick 一直排在定时器前面。优先级的修正照样保留：平局由实现决定，QEMU 上能看到。
- K2 在板上比预想的重：A55 上的 VM 完全停住，因为 kick 间隔（0.39 µs）只有它每轮耗时（2.3 µs）的 17%。
- **第一次上电没有通过，原因在场景，不在 hypervisor**：时间表从 CNTVCT 500 ms 起算，板上 CNTVCT 从上电就开始走，两个 VM 约 1.9 s 才跑起来，所以第 0 组落在开跑之前，`read.py` 判失败
  （final：份额 0.000、停顿 400–446 ms；第 1、2 组全部达标）。把板上副本的 `FIRST_MS` 改为 4000，三个 hypervisor 镜像不变，加跑一次，9 行全过。共 3 次启动（Linux 1 次，本场景 2 次），没有超过第 7 节的上限。
  仓库里的场景只在 QEMU 上跑，不改；以后拿它上板，时间表要从 VM 起跑时算。

**`make bench` 不跑**（裁定）：它在 QEMU 上量，TCG 不反映屏障和跨核读的开销，而本片在正常路径上只多一个 `dmb ish` 和一次读，换来的是少发 kick。
板上的数据更直接：发送方每次写 SGI，基线 0.39 / 0.66–0.67 µs，修正后 0.38 / 0.59 µs（3 打 1 / 2 打 2），没有变慢。没有单独量 `ioreq` 和 `ctxsw`。

**关卡②裁定：通过，可以合入 8000b585。** 没有 blocking、major；4 条 minor 已裁定；门禁与板上都达标。

第 7 节的板上做法另有两处改动：每段的 `kick` 计数由场景经一个只在诊断补丁里的 HVC 读出，不用在 `hv>` 里敲 `stats`；三个镜像跑完各自请固件 `SYSTEM_RESET`，回到 U-Boot 装下一个，所以一次上电就够，被测代码里没有开关。同一补丁的 QEMU 版跑过：最长停顿 base 397–900 ms、kick 152–415 ms、final 10.6–11.0 ms；VM1 每 10 ms 被打断 base 115–273 次、final 约 1 次。镜像、补丁、驱动和读法在 `kickstorm/green/board/`。

## 11. 下一片：不经 `vgic_kick` 的物理中断

G6、G7 与 PPI 30 的迟到使能另立一片，设计、原型和验收见 [irq-steal](2026-12-29-irq-steal.md)（arm64，没有新 ABI）。2026-12-29：已修。
原型推翻了本节原来“欠一次解除、SPI 保持 Active”的方案：guest 在处理函数里改路由再 EOI，硬件自己就解除了，所以改为扣住物理使能。

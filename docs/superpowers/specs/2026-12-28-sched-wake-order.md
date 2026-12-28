# 唤醒与使能的次序：逐对核对，补上漏掉的投递

- 状态：完成（F1、F2 是评审后扩入的，见“范围扩大”）
- 基线：develop a0a6c22b；除非注明，行号都是基线的
- 前一片：[清除之后仍投递](2026-12-27-vgic-late-clear.md)“已知缺口”2、5
- 调试记录：[阻塞与使能的内存序](../../debug/2026-12-28-wake-order.md)
- 实验（一次性，不提交）：`rk3588-gates/wakerace/arch/`：`litmus/`（`mk.py`、`result.txt`）、`exp/`（`sb.c`、`hook.c`、`sb.txt`、`sb2.txt`、`hook.txt`、`left.txt`）、`f1f2/`（F1、F2 的用例和原型）
- 日志：`rk3588-gates/wakerace/red/`、`green/`；F1、F2 及最终提交在 `green/log2/`、`red/log/red2-head.log`

## 结论

1. **缺口 5 不成立**：LPI、SGI 不会因为 `dsb ishst` 漏唤醒，`sched_wake` 不用改。前一片的理由“`dsb ishst` 不约束随后的读”是错的：DMB ST 不约束，DSB ST 约束。即使没有这道屏障也不会漏，三个理由各自足够：
   - 待决集合由双方在同一把锁里写和取（`spi_lock` / `sgi_lock`）。阻塞方先写 BLOCKED 再进锁；谁先进锁，另一方就看见谁。这一条不依赖具体屏障指令。
   - 发送方的解锁是 STLR，`sched_wake` 读状态是 LDAR，架构保证两者有序。
   - kick 里的 `dsb ishst`。
2. **真正缺屏障的是“使能”一侧**（G1）：写使能位之后马上读待决位，中间什么都没有。`vgic_v3_mmio.c:747-749` 的注释说“store first, so a sender racing us is seen by one side or the other”，只在有全屏障时成立。后果是中断留在集合里，等目标下一次 flush 才送达。
3. **接 kick 的一侧缺屏障**（G2）：`gic_ack_irq` 读 IAR 之后没有 DSB / ISB。
4. 查的过程中发现一处与内存序无关、**确定发生**的漏唤醒（S1）：CPU_SUSPEND 时中断已经在 LR 里，或者在集合里但放不进 LR，vCPU 照样阻塞。总架构师批准纳入本片：它正是“阻塞的 vCPU 不漏唤醒”，改动只有一处检查。
5. 评审又找到两处与屏障强弱无关、本表原先判为“够”的漏投递，都已用真实代码复现：
   - **F1**：flush 把已禁用的副本撤回待决集合时，副本有一段时间既不在集合里，也不算可投递。别的 vCPU 恰好在这时使能它：看集合是空的，不 kick；flush 随后放回，也不再看使能位。
   - **F2**：MOVI 把待决 LPI 移给目标 vCPU，只 kick 不唤醒。目标 BLOCKED 且 pCPU 上是别的 vCPU 时，一直睡下去。同类另有两处：ICACTIVER、PMU 溢出。

## 范围扩大（2026-12-27）

总架构师决定把 F1、F2 纳入本片。理由：它们就是本片的目标“不漏唤醒、不漏投递”，改动小；本表曾把它们判为“够”，不能带着错误的结论合入。
范围到此为止：F1，F2，以及 F2 的两处同类。再发现的记入“已知缺口”。

证据等级：herd7 证明 G1 被架构允许；G2 是按手册和 Linux 代码的推断；S1 在 host 上用产品 vGIC 代码、在 QEMU 的 guest 里都复现了；F1、F2（含 ICACTIVER 和 PMU）只在 host 上用产品 vGIC 代码复现。**没有在真机上观察到 G1、G2、F1、F2。**

## 逐对核对

“发”是置条件的一方，“睡”是阻塞、空闲或已在跑的一方。路径省略 `hypervisor/`，arm64 的省略 `arch/arm64/`。

### 唤醒 BLOCKED 的 vCPU

**不变式**：WFI 和 CPU_SUSPEND 写下 BLOCKED 之后都重查，所以睡着的 vCPU 待决集合为空，LR 里也没有待决副本。由此：

- **往集合里加东西的一方必须 `sched_wake`**，不论它是否使能（与 WFI 的重查条件一致）；
- 只改条件的一方（使能、分组、优先级、GICD_CTLR、INV）不必唤醒：睡着的 vCPU 没有东西可以变成可投递。

阻塞方都是 `vcpu_state_step`（LDAXR/STLXR）→ `vcpu_arch_block` 的全屏障（`guest/vm.c:555` 附近，DMB ISH）→ `vgic_flush`。调用方是 `vmexit/vmexit.c:195`（WFI）和 `vmexit/vpsci.c:172`（CPU_SUSPEND）。

| 发 | 发送方的次序 | 够吗 |
|---|---|---|
| SPI：`vgic_inject_spi` → `spi_notify` | `spi_lock` 内置位；STLR → LDAR；另有 `dsb ish`（`vgic.c:1108`） | 够：同一把锁 |
| 清除记录 `lr_clr`（flush 会跳过有记录的 SPI） | 不在 `spi_lock` 内；`dsb ish` 对阻塞方的全屏障 | 够，**两边的屏障都不能删** |
| LPI：`lpi_pend` → `lpi_woken`（`vgic_its.c:204-222`） | `spi_lock` 内置位；STLR → LDAR；`dsb ishst` | 够：同一把锁 |
| SGI：`vgic_sgi_trap`（`vgic_sgi.c:86-100`） | `sgi_lock` 内置位；STLR → LDAR；`dsb ishst` | 够：同一把锁。发送方和目标同一个 pCPU 时不 kick，也不需要 |
| GICR_ISPENDR0（`vgic_v3_mmio.c:803-808`） | `sgi_lock` 内置位，解锁后唤醒 | 够：同一把锁 |
| vtimer PPI、`hv_timer` 唤醒、PMU | 都在本 pCPU，EL2 关中断；定时器队列有锁 | 够：同一个 pCPU |
| vUART RX、看门狗、DM 的线、直通线 | 最后都走 SPI；vUART 的条件在 `u->lock` 内 | 够：同 SPI |
| 改路由、CPU_OFF 转交 | 走 `vgic_inject_spi` 或 `off_move` → `spi_notify` | 够：同 SPI。2026-12-28 补：两者现在都是 `vgic_spi_follow` → `vgic_spi_notify`（原 `spi_notify`），结论不变，见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) |
| **MOVI**：`lpi_move` 放进目标的集合 | 只置 `*refill`，`vgic_vm_reprio` 只 kick | 修复前**不够，F2** |
| **GICD / GICR_ICACTIVER**，目标不是当前 vCPU | 记入 `lr_clr`，只 kick。清除 Active 会引出新中断：软件电平线要重采样，直通线的物理 SPI 要停用。两者都等目标换入才做，而它在睡 | 修复前**不够，F2 同类** |
| **PMU 溢出**：`vgic_pmu_pend`（目标是当前 vCPU，在空闲窗口里 BLOCKED） | 只有 flush 放进了 LR 才唤醒；三个 LR 都 Active 时放不进 | 修复前**不够，F2 同类** |

### 唤醒 BLOCKED_IO 的 vCPU

| 对 | 次序 | 够吗 |
|---|---|---|
| 发布请求、阻塞 对 `hc_io_req_done` | 先发布，再 CAS 成 BLOCKED_IO，然后才通知 Service VM；完成方看到 RUNNING 就回 EBUSY，由调用方重试 | 够：没有“检查后就放弃”的一步 |
| 完成 → `sched_wake_io` | 状态已读到 BLOCKED_IO 才写结果；CAS + `q_lock` | 够 |

### pCPU 的空闲、kick 与调度

| 对 | 次序 | 够吗 |
|---|---|---|
| `sched_enqueue` → kick 对 空闲检查 → WFI | kick **无条件**发，不看对方是否睡；空闲方从检查到 WFI 都关中断，SGI 会留到 WFI | 够：不是“先查再决定” |
| `sched_vm_pause`、`vm_guest_stop` 的重启请求 对 空闲检查 | 同上，`cpu_arch_kick` 先 `dsb ish` | 够 |
| `sched_vm_resume`：清 pause，再读各 vCPU 状态，对 被唤醒的 vCPU 因 pause 被丢弃 | CAS 的 STLXR → LDAR（`common/sched/sched.c:151`） | 够，**但只靠 RCsc**：换成 LDAPR 就漏（herd `resume-ldapr`）。x86 是锁前缀 |
| pause 期间换出的 vCPU | `sched_pause_exclude` 无条件入队 | 够 |
| CPU_ON | `dmb ish` → CAS → `q_lock` 入队 → `dsb ish` → 无条件 kick | 够 |
| 复位、销毁 | 要求 VM 已暂停并确认；直接改状态，不唤醒 | 不适用 |
| `vm_all_off`、ptdev 的 `drained` 对 `vgic_restore` | 两边都有 SEQ_CST 屏障 | 够 |
| **接 kick**：读 IAR → 读 pause、`lr_clr`、待决集合 | 没有 DSB / ISB（`irq/gic_v3.c:142`） | 修复前**不够，G2** |
| 接 kick，空闲窗口内 | 处理函数 ERET 之后才重查队列 | 够：ERET 是上下文同步事件 |

### 改条件，再看对方有没有东西等着

| 发 | 次序 | 够吗 |
|---|---|---|
| **GICR_ISENABLER0**：写 `isenabler0`，读 `sgi_pending`、`spi_pend[0]`（`vgic_v3_mmio.c:759-774`） | 普通写 → 普通读 | 修复前**不够，G1** |
| **GICR_IGROUPR0**：写 `igroupr0`，读 `sgi_pending`（`:752-755`） | 普通写 → 普通读 | 修复前**不够，G1** |
| **GICD_ISENABLER / IGROUPR** → `vgic_vm_refill` → `vgic_spi_any` | STLR 解锁 → 普通读 | 修复前**不够，G1** |
| GICD_CTLR、优先级、关使能、`vgic_vm_reprio` | 无条件 kick 每个目标 | 够 |
| LPI 配置（INV、EnableLPIs） | 写配置和置待决都在 vITS 锁内；INV 之后无条件 kick | 够：同一把锁 |
| `vgic_vm_refill` / `reprio` 读 `state != OFF` 对 CPU_ON 的 load | `vgic_init` 先拿 `vgic_lock` 再 flush | 够：同一把锁 |

**F1：检查时副本正在“手里”。** 上面的次序都假定待决的中断在集合里能看到。`vgic_flush` 有几段时间把它拿在手里：

| 手里的副本 | 谁负责再投递 | 够吗 |
|---|---|---|
| **撤回**：LR 里待决、读到已禁用（或 Group 0、GICD_CTLR 关），稍后放回集合。SPI 用 `pend_set`，SGI 用 `vgic_sgi_return`，在 flush 末尾，窗口更长 | 没有人：使能方看集合是空的；flush 不再看使能位 | 修复前**不够，F1** |
| 从集合取出、没放下的，或被更高优先级挤出的 | 取出时可投递；没放下说明 LR 满，EOI / UIE 维护中断已布置，会再 flush | 够 |
| 取出后被禁用 | 禁用方无条件 kick | 够 |
| LPI | 从不撤回（`id >= 1020` 跳过）；INV 无条件 kick | 够 |
| 优先级、GICD_CTLR 的改变 | 无条件 kick；EL2 关中断，kick 在本次 flush 之后才接 | 够 |
| 改路由、MOVI、CPU_OFF 转交途中 | 放进新目标后总会通知 | 够 |

F1 在 Linux 上走得到：`gic_set_affinity`（6.12.103，`irq-gic-v3.c:1497-1513`）对已使能的 SPI 就是禁用（kick 旧目标）、改路由、马上再使能，正好落在旧目标为那次 kick 做的 flush 里。

G1 的对方：发送方置待决，kick，目标 flush 读使能位。kick 有 DSB；自发 SGI 靠 STLR → LDAR（`vgic_flush` 开头读状态）。所以只缺使能一侧。
G1 不会让 WFI 一直睡：WFI 只要集合非空就不阻塞，发送方也总会唤醒。受影响的是**正在跑**的 vCPU（包括停在不陷入的 WFI 里的）。

### x86（只记录，不改）

| 对 | 次序 | 够吗 |
|---|---|---|
| IPI、MSI、定时器 对 HLT | PIR 的 `lock or` → SEQ_CST 读状态；HLT 侧状态 CAS 后重查（`arch/x86/common/vmexit.c:233-241`） | 够 |
| NMI、INIT、SIPI | SEQ_CST 写（XCHG）→ 读 | 够 |
| resume、io_req、入队 | 锁前缀或同一把锁 | 够 |
| kick | xAPIC 的 ICR 是 UC 写，TSO 下在普通写之后 | 够；换成 x2APIC（WRMSR）时要加 `mfence; lfence` |

## 一次丢失（G1，修复前）

```mermaid
sequenceDiagram
    participant E as vCPU 0：写 GICR_ISENABLER0（vCPU 1 的帧）
    participant S as 发送方：SGI 3 到 vCPU 1
    participant T as vCPU 1 的 pCPU（guest 在跑）
    E->>E: 写 isenabler0 bit 3（还没对别人可见）
    E->>E: 读 sgi_pending：0，不 kick
    S->>S: sgi_lock 内置 sgi_pending bit 3
    S->>T: dsb ishst，kick
    T->>T: flush：读 isenabler0 仍是 0，SGI 3 留在集合
    Note over E,T: 写 isenabler0 这时才可见
    Note over T: SGI 3 已使能、已待决，没有人再 kick：等下一次 flush
```

## F1、F2 的设计

### F1：先撤回，再取

把 `vgic_flush` 里的撤回循环移到最前面，不加第二轮 flush：

1. `pt_check` 之后读 LR1–LR3；
2. 对每个只有待决、软件的、`spi_enabled` 为假的副本：清空 `lr[i]`，**当场**放回。SPI 在 `spi_lock` 内先 `lr_clr_drop` 再 `pend_set`；SGI / PPI 当场 `vgic_sgi_return`；
3. 撤回过任何一个，就 `dmb_ish()` 一次；
4. 之后才读 SGI 的使能位、`vgic_sgi_take`、`take()`，其余照旧。`taken` 检查删掉：取在撤回之后，它没有作用了。

为什么够：放回 → 全屏障 → 读使能（`take()`），对使能 → 全屏障 → 看集合（G1）。两边至少有一边看见：要么 `take()` 把它重新放进 LR，要么使能方看见它并 kick。

```mermaid
sequenceDiagram
    participant E as vCPU 0：使能 SPI 36
    participant F as vCPU 1 的 pCPU：vgic_flush
    participant P as vCPU 1 的待决集合
    F->>F: LR 里的 36：读到已禁用
    E->>E: 写使能，dmb ish
    E->>P: 看集合：空，不 kick
    F->>P: 放回 36
    alt 修复前
        Note over F,P: 取已经做完，36 留在集合：已使能，没有人 kick
    else 修复后
        F->>F: dmb ish
        F->>P: take()：36 已使能，取出，放进 LR
    end
```

- **终止**：没有循环，每次 flush 只多看一次。
- **代价**：没有撤回时不多一把锁、一道屏障；撤回时多一次 `dmb ish`。
- **锁**：仍一次只拿一把，`sgi_lock` 与 `spi_lock` 不嵌套；放回之后、`take()` 之前不拿锁。
- **条件**：`take()` 用的是 `spi_enabled`，使能、分组、GICD_CTLR 一起重看；优先级也重读，重新放进 LR 时按新优先级竞争。
- **`lr_clr`**：
  - 有清除记录的副本，撤回时丢弃，与现在相同。清除方在放回之后才记录的，`take()` 跳过它，清除方随后抹掉集合，或由它的 kick 处理。
  - **撤回丢弃的必须记在单独的数组**（`cr[3]`、`ncr`），末尾各调一次 `lr_clr_done`。共用 `cl[]` 会丢新中断：丢弃旧副本之后来了新的一次（撤销记录），被 `take()` 取出而没放下时，`lr_clr_drop` 见 `cl[]` 里有同一个号，把新的也丢掉。原来取在撤回之前，不会这样；原型里复现了。
- HW 链接的副本仍不撤回，LPI 仍不撤回。

**放弃**：放回后再看一次使能，可投递就整个再 flush。要定重复上限，第二轮要处理第一轮的完成线和 `cl[]`；只重排就能让原有的 `take()` 成为“第二次看”。

原型（一次性，`arch/f1f2/prototype.patch`）：修复前每种情形在 n = 1 处卡住，修复后都不卡。产品提交按此设计实现。

### F2：加东西的一方唤醒

| 处 | 改动 |
|---|---|
| MOVI（`its_cmd`） | `if (lpi_move(...)) *woken \|= 1U << to;`，去掉 `*refill = true`。`lpi_woken` 会 kick 并唤醒；没有移动任何待决时，谁都不用 flush（原来每条 MOVI kick 全部 vCPU） |
| ICACTIVER（`lr_clear`） | `asked && active` 时记入 `vgic_post` 的新字段 `wake`，`vgic_post_run` 放锁后逐个 `sched_wake`。**不能借用 `asked`**：读 ISACTIVER 也用它，Linux 的 `synchronize_irq` 轮询会把睡着的 vCPU 反复叫醒 |
| PMU（`vgic_pmu_pend`） | flush 之后 `sched_wake(v)`，与 `spi_notify` 一致 |

ICACTIVER 的唤醒可能是多余的（目标没有那个 Active 副本）：写 GICD_ICACTIVER 会叫醒本 VM 所有睡着的兄弟 vCPU，写 GICR_ICACTIVER0 只叫醒那一个。guest 只看到一次提前返回的 WFI，架构允许。Linux 平时不写别的 CPU 的 ICACTIVER。

其余只 kick 不唤醒的路径，逐条核对：

| 路径 | BLOCKED 的目标会漏吗 |
|---|---|
| MAPD、MAPC、MAPTI、MAPI | 不会：不移动待决，只重定向物理 MSI。待决 LPI 留在原来的 vCPU |
| MOVALL | 未实现：跳过并计入 `cmd_err`；Linux 6.12 的 ITS 驱动不发。实现时要按 MOVI 唤醒 |
| INV、INVALL | 不会：只改配置，集合为空 |
| SYNC、CLEAR、DISCARD | 不会：不加东西 |
| INT、MSI | 已经唤醒（`lpi_woken`） |
| GICR_CTLR.EnableLPIs | 不会：未使能时 MSI 被丢弃，不进集合 |
| GICD_CTLR、GICD_IGROUPR、GICD_ISENABLER、优先级 | 不会：只改条件，集合为空 |
| GICR_IGROUPR0、GICR_ISENABLER0、GICR_ISPENDR0 | 已经唤醒（`post->drain`） |
| GICD_IROUTER、GICD_ISPENDR | 已经唤醒（`vgic_inject_spi`） |
| ICPENDR | 不会：睡着的 vCPU 没有待决副本 |
| 读 ISPENDR / ISACTIVER、`vgic_pt_settle` | 不会：只要求保存 LR 或解除链接 |

## 做了什么

**`sched_wake` 不加屏障**：每一对唤醒都已有序，加了不解决 G1、G2，却让共享代码的每次中断注入多一道全屏障。
ACRN 的 `wake_thread` 和睡眠用同一把调度锁，与本工程“同一把锁”相同；Linux 的 `try_to_wake_up` 需要 `smp_mb__after_spinlock`，因为它的条件在锁外。

| 提交 | 改动 | 代价 |
|---|---|---|
| dfb56216 | `vcpu_arch_block` 的“全屏障、`vgic_lr_clear_asked`、`vgic_flush`、`vgic_save`”移到 `vgic.c` 的 `vgic_block`；host 测试能编译它，`vgic_race_test`、`vgic_fuzz_test` 的手抄副本删掉 | 纯移动 |
| 1a6ec93d（G1） | `vgic_v3_mmio.c`：`igroupr0`、`isenabler0` 写完后各一次 `dmb_ish()`，`vgic_vm_refill` 开头一次。用 `<arch/barrier.h>` 的函数，host 测试才能挂钩 | 只在 guest 改使能、分组或打开 LPI 时 |
| b6a96347（G2） | `gic_ack_irq`：读 IAR 后 `dsb sy; isb`，紧跟在 IAR 之后。比 Linux 略强：Linux 是 IAR、`dsb sy`、写 EOIR、`isb` | 每次物理中断一次。**估计**远小于这次中断本身的 VM exit，没有测量 |
| 2dd459d8（S1） | `psci_cpu_suspend`：阻塞之后重查 `vgic_has_pending \|\| vgic_spi_any \|\| sgi_pending`，为真就 WAKE 并 `sched_yield_cur()` | 每次 CPU_SUSPEND 一次 |
| 5268a12f（F1） | `vgic_flush` 先撤回、`dmb ish`，再取；撤回时丢弃的记在 `cr[3]` | 只在撤回了副本时多一次 `dmb ish` |
| e08a8da5（F2） | MOVI、ICACTIVER、PMU 溢出唤醒目标 | MOVI 少 kick（原来每条 kick 全部 vCPU）；ICACTIVER 可能多唤醒 |
| 5aa38827 | 测试 | |

**G2 的情形**：第一个 kick 触发异常之后、读 IAR 之前，第二个 kick 到达，两个合并成一次应答。随后的读如果早于 IAR 执行，就看不到第二个发送方写的东西，也不会再有 kick。Linux 的注释（6.12.103，`irq-gic-v3.c:827-845`）说明 IAR 可以报告异常之后才到的中断。

**S1 的三种情形**，发送方的唤醒都发生在阻塞之前，`vgic_flush` 又只在**新放进** LR 时唤醒：

| 情形 | 中断在哪 | 只查 LR 够吗 |
|---|---|---|
| `listed`：guest 关中断，中断已被 kick 放进 LR，再调 CPU_SUSPEND | LR | 够 |
| `full`：三个 LR 都是 Active，新中断放不进去 | 集合 | 不够 |
| `shared`：SPI 待决但未使能，vCPU 阻塞后 pCPU 换上别的 VM 的 vCPU，兄弟 vCPU 再使能它。kick 由别人接，不唤醒 | 集合 | 不够 |

所以用 WFI 阻塞后的重查条件，再加 LR（WFI 在阻塞之前查 LR）。代价：集合里有未使能的待决中断时，CPU_SUSPEND 立即返回；WFI 早就这样，PSCI 允许。
本工程的 Linux guest 没有 idle-states 节点，走 WFI，不受影响（推断）。

**不做**：`common/`、`arch/x86/`、`guest/`、`devicemodel/` 不改；不删与锁重复的现有屏障；不引入 herd7 作为构建依赖。

## 用什么能抓到缺屏障

- **herd7**：系统里没有，apt 也没有；用 opam 装进临时目录（7.59）。“允许”即会丢：

| 用例 | 结果 |
|---|---|
| `enable0-now`、`enable0-self`、`refill-now`（修复前） | **允许** |
| 三者加 `dmb ish` | 禁止 |
| `wake-ldar-fence`、`wake-none-ldar`、`wake-ldar-nofence`（SGI / LPI 唤醒，以及分别去掉一边的屏障） | 禁止 |
| `lock-sender-first` / `-second`（只靠锁，读用最弱的 LDAPR） | 禁止 |
| 对照 `ctl-dmbst-ldr`、`ctl-none-ldapr` | 允许，说明模型能区分 |
| `resume-ldar` / `resume-ldapr` | 禁止 / 允许 |

  它验证的是手写的指令片段，不是产品；IAR 和 SGI 不在模型里，G2 没有验证。
- **host 双线程压力测试不可用**：未修复的真实代码每个用例 1500 万次，0 次丢失。原因见[调试记录](../../debug/2026-12-28-wake-order.md)。
- **屏障钩子（采用）**：`tests/host/arch/barrier.h` 的 `host_on_barrier` 让另一个 pCPU 的步骤正好在下一道屏障处执行一次。它能查出屏障缺失、放早、放晚，**不能证明屏障够强**；强度由反汇编和 herd7 说明。

## 验收结果

| # | 测试 | 修复前 | 修复后 |
|---|---|---|---|
| A1、A2 | `vgic_race_test` 的 `case_enable_racing_send`：GICR_ISENABLER0、GICR_IGROUPR0，两个 vCPU 轮流当目标 | FAIL：没有屏障 | PASS |
| A3 | 同一用例：GICD_ISENABLER、GICD_IGROUPR | FAIL：没有屏障 | PASS |
| A4 | 反汇编 qemu_virt 和 RK3588（`green/log2/a4.log`） | IAR 后无屏障，三处 `dmb ish` 都没有 | `dsb sy; isb` 在；`dmb ish` 为 2 + 1，`vgic_flush` 放回之后另有 1；`ldapr` 为 0 |
| A5 | `case_send_after_clear_blocks` 直接调 `vgic_block`，并断言屏障在读清除记录和集合之前 | 纯移动，不适用 | PASS |
| A6 | svm `psci`：关中断，给自己发 SGI，确认已在 LR 而未应答，调 CPU_SUSPEND。定时器 2 s，1 s 内必须返回（留足余量，免得主机卡顿误报） | FAIL：睡到定时器 | PASS |
| A7 | `vpsci_test` 的 `suspend_recheck`：三个条件逐个单独为真，再全为假 | 3 处 FAIL | PASS |
| 新增 | `case_suspend_pending`：`listed`、`full`、`shared`，在真实 vGIC 上运行 `vpsci.c` | 3 处 FAIL | PASS |

只去掉 S1、保留其余修复，A6 仍然失败（`green/log/a6-nos1.log`）。
`psci.c` 里 vCPU 1 的第三次挂起现在会反复立即返回，不再覆盖“阻塞中被使能”；这一情形由 `shared` 覆盖。

### A8、A9

“修复前”是只有 G1、G2、S1 时（`red/log/red2-head.log`）。A8b 不同：修复前没有这个风险，用变异证明用例有效。

| # | 测试 | 修复前 | 修复后 |
|---|---|---|---|
| A8 | `vgic_race_test`：副本已在 vCPU 1 的 LR，vCPU 0 禁用；vCPU 1 接 kick 做 flush，在它**第 n 次**拿锁处（任何一把锁；n 从 0 起，直到不再触发）vCPU 0 再使能。SPI 36、SGI 3，各做使能和分组两种。接完欠下的 kick 之后必须在 LR 里（`case_enable_racing_retract`） | 四种都 FAIL，在 n = 2 | PASS |
| A8b | 同一文件：撤回时有清除记录，副本被丢；在每次拿锁处使能并来一次新中断，LR 放不下。新的必须还在集合或 LR 里（`case_raise_after_dropped_copy`）。电平线的副本被丢而线仍高，必须重新待决（`case_level_after_dropped_copy`） | 不适用；共用 `cl[]`、不调 `lr_clr_done` 的变异 FAIL | PASS |
| A8c | 屏障：`host_on_barrier` 在撤回之后触发，此刻副本必须已在集合里；反汇编 qemu_virt 和 RK3588 的 `vgic_flush` 有 `dmb ish` | 四种都 FAIL：没有屏障 | PASS |
| A9 | `vgic_race_test`：vCPU 1 BLOCKED，pCPU 1 上是别的 VM 的 vCPU。(a) MOVI 一个待决 LPI 给它；(b) 它的 LR 里有 Active 的电平线，vCPU 0 写 ICACTIVER。之后它必须 RUNNABLE；(b) 再换入，线仍为高则重新待决（`case_wake_movi`、`case_wake_icactiver`） | (a)(b) 都 FAIL：停在 BLOCKED | PASS |
| A9b | `vits_test`：MOVI 移动了待决时，恰好 1 次 kick、1 次唤醒，只对目标，且不持 vITS 锁；没有待决时都是 0 次 | 3 处 FAIL | PASS |
| A9c | `vgic_fuzz_test`：PMU 的 vCPU BLOCKED 且为当前，三个 LR 都 Active，`vgic_pmu_pend` 之后必须 RUNNABLE（`case_pmu_wakes`） | FAIL | PASS |
| A9d | 读 GICD_ISACTIVER、GICR_ISACTIVER0，写 GICD_ICPENDR，都不唤醒 BLOCKED 的 vCPU | PASS（防止借用 `asked`） | PASS |

**会假通过的写法**：

- A8 只挂固定的第 n 次拿锁：修复改变了拿锁次数，那一步就落在窗口之外，坏代码也能过。必须扫完全部 n，并断言每次真的触发，且禁用前副本确实在 LR 里。
- A8 不查剩余的 kick：禁用自己的 kick 若没有先接掉，它会掩盖丢失。先清 `kick`，再接 kick，然后才看结果。
- A8 只看“还在集合里”：那正是故障的样子。
- A8b 的 LR 有空位：新的直接放进 LR，查不出共用 `cl[]` 的错误。
- A9 让目标仍是 pCPU 的当前 vCPU：kick 的 flush 把 LPI 放进 LR 时会顺带唤醒，坏代码也能过。
- A9 的目标没有真的睡着：先断言 BLOCKED，再动作。
- A9c 留一个空 LR：放得下就会唤醒。

**变异**：47 个，46 个被杀死，1 个等价（`green/log2/mutants-table.txt`）。等价的是把 `vgic_vm_refill` 的屏障移进循环、放在 `vgic_spi_any` 之前：每次读集合之前仍有屏障。
被杀死的：F1 10 个，F2 10 个，使能与重填 12 个，CPU_SUSPEND 8 个，`vgic_block` 6 个。

**重复运行**（修复后，0 失败）：`vgic_race_test` 随机轮 200 次（100000 步 × 1 轮，每 10 次锁延时），`vm_vgic_race_test` 50 次，`vgic_fuzz_test` 100 个种子（`green/log2/loops.log`）。它们说明没有回归，不是 G1、G2、F1、F2 修好的证据。

## 验证

- 构建：qemu_virt、RK3588（每个产品提交和最终提交）、x86 SVM / VMX 都是 0 警告，arch 边界检查 PASS。host-test：七个提交各自通过。
- 合并门禁在堆叠头 3f257b64 上跑（本片七个提交在下，另一片只改 DM 和测试；`hypervisor/` 与 5aa38827 相同）。日志：`rk3588-gates/stack3/gate/`。
- D 上门禁，都是 rc=0：`make test` 1027 s，ALL PASS，含 A6 的三行；`make test-linux` 2 次，410 s 和 404 s；长跑 1801 s，30 次采样，SOAK PASS；host-test 136 s，含 `vgic_race_test`、`vm_vgic_race_test`。
- 产物反汇编（`a4-own.log`，qemu_virt 和 RK3588）：IAR 后是 `dsb sy; isb`；`dmb ish` 在 GICR 写处理里 2、`vgic_vm_refill` 1、`vgic_flush` 1、`vgic_block` 1；`ldapr` 0。
- RK3588（`stack3/board/`，上电 1 次，驱动 rc=0）：两个 Linux VM 和 VM2 都起来，PASS。VM1 直通网卡：20 轮 CPU1 下线、上线并改中断亲和性，0 失败，其间发包 2327 → 4401，中断 2323 → 4390；另一项 12 轮 0 失败，之后 3 s 发包 598、中断 597。VM2 的 virtio 盘同样 20 轮，0 失败。网线对端不回应，ping 全丢，和以前的板测一样；看的是发送中断。
- **G1、G2、F1、F2 在 QEMU 和真机上都没有动态证明**：上面的门禁和板测只说明没有回归。依据是 host 用例、herd7（只有 G1）和反汇编。
- x86：本片没有改共享代码，不要求；同一门禁里 SVM、VMX 的 `test-x86-linux` 和 `test-x86-dm` 都 PASS。

## 已知缺口

1. **PPI 27 的跨帧使能**：别的 pCPU 写 `timer_ppi_masked = false` 后开物理 PPI，中间没有屏障（`vgic_vtimer_mask`）；目标可能读到旧值，把 PPI 重新关掉。同一函数已有 `shortcut:` 注释承认跨帧使能会输给换入，Linux 只写自己的帧。
   2026-12-28 补：**已修**（9a6b506a）。加了屏障，换入和中断处理关掉物理 PPI 后重读标志。host 上复现：除了输给换入，中断处理还会把标志写回屏蔽，不会自愈。VENG1 未开的分支仍可能盖掉使能，留给后续。见[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md) P1。
2. `sched_vm_resume` 依赖 LDAR。以后若用 `+rcpc` 编译，编译器会改用 LDAPR，这里要补全屏障。
   2026-12-28 补：**接受**，现在不是缺陷：构建没有 `-march` / `-mcpu`，`ldapr` 为 0（[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md)第 5 项）。
3. 屏障的强度没有动态测试，包括 `vgic_block` 里与 `spi_notify` 的 `dsb` 配对的那道。G2 只有反汇编检查。
4. CPU_SUSPEND 在集合里有未使能的待决中断时睡不下去，和 WFI 相同。F2 的唤醒同样不看是否使能。
5. MOVALL 未实现，见 F2 的路径表。
6. 写 GICD_ICACTIVER 会叫醒本 VM 所有睡着的兄弟 vCPU，不看它们有没有那个 Active 副本。
7. F1、F2 只有 host 测试，QEMU 和真机上没有专门的用例。
   2026-12-28 补：ICACTIVER 对睡着的 vCPU 又补了两个 host 用例：Active 的直通电平线和 SGI。都会唤醒，换入后生效，没有缺陷（[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md) A5）。

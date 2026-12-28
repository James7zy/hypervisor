# SPI 转交的缺口：整跳都在锁内，停机的 OFF 要等 pCPU 确认

- 状态：完成。独立评审 PASS，共享门禁通过，关卡②裁定合入；真机验收只部分达到，见“RK3588”
- 提交：5dbcab2e（R2）、6ce225dd（R1）、b6156e02（测试）；门禁在 b6156e02（tree 4bc4733c）上跑
- 日志：`rk3588-gates/spihand/red/`、`green/`、`review.md`；门禁和板测 `rk3588-gates/stack7/gate/`、`board/`
- 基线：e65831d4，行号都是它的；路径省略 `hypervisor/`
- 来源：[中断投递与生命周期的遗留缺口](2026-12-28-irq-lifecycle-leftovers.md) 1a、1b、1c、4，后续清单 3、4
- 实验（一次性，不提交）：`rk3588-gates/spihand/arch/exp/`：用例 `x.inc`、结果 `x.txt`，草图 `sketch.diff`，协议枚举 `model.py` / `model.txt`，线程化的竞态测试 `race_thr.c`，变异 `mut.txt`，耗时 `cost.txt`

## 结论

四项都修，用两条规则：

- **R1**：SPI 在待决集合之间的搬动，整跳（读路由、取、放）在该 VM 的 `vgic_lock` 内。关掉 1a、1b、1c，vGIC 代码净减。
- **R2**：停机把正在跑的 vCPU 置 OFF 后，由它自己的 pCPU 回到运行循环时确认“已离开 guest”；确认之前 `drained()` 不算数。关掉 4。

没有观察到真机或 Linux 触发过其中任何一项。证据等级：**复现** = host 上用产品 vGIC / ptdev 代码按固定交错得到；**读**；**推断**。

设计有一处错误，由 RED 找到并在实现里改正（R2 第 3 步），见“结果”。

## 分诊

| # | 缺口 | 位置 | 谁能触发 | 后果 | 证据 | 裁定 |
|---|---|---|---|---|---|---|
| 1a | 两个 vCPU 同时 CPU_OFF，中间有清除：丢新 SPI | `arch/arm64/vgic/vgic.c:762`（`off_hand` 看下线 vCPU 的记录，但手里这份比清除新） | ≥ 3 个 vCPU 的 guest；只伤自己 | 丢一次中断 | 复现，3 / 3；去掉清除的对照不丢 | 修，R1 |
| 1b | 改路由与清除重叠：多一次边沿 | `arch/arm64/vgic/vgic_v3_mmio.c:262-263`（在 `vgic_lock` 外取、放） | 2 个 vCPU 的 guest；只伤自己 | 多一次中断 | 复现，3 / 3（原先只是读） | 修，R1 |
| 1c | 转交最多 4 跳 | `vgic.c:785`（`off_move`） | 同 1a | SPI 滞留到那个 vCPU 再上线 | 读 | 随 R1 消失 |
| 4 | SYSTEM_OFF 窗口 | `common/irq/ptdev.c:66`；OFF 在 `common/vm/vm_lifecycle.c:522` 发布 | 见下 | **跨 VM**：旧 guest 的 EOI 停用新主人的线 | 复现：assign 返回 0，旧 LR 仍是 HW 链接，新主人的物理 Active 1 → 0（EOI 由测试模拟） | 修，R2 |

### 缺口 4：谁、什么次序、多久

- **两方都要参与**：旧 VM 的一个 vCPU 执行 SYSTEM_OFF / RESET（看门狗复位也走 `vm_guest_stop`），兄弟 vCPU 的 LR 里正有这条线的 HW 副本；同时 Service VM 执行 `HC_PTDEV_RELEASE`，再把线 `HC_PTDEV_ASSIGN` 给别的 VM。guest 单独做不到。
- **hypercall 次序允许**：release 只要求 VM 存在，不要求暂停。release 之后的 `ptdev_settle` 不等确认；assign 看到 OFF 就放行。
- **仓库里的 DM 不会这样做**：它只在启动时 SET，退出走 `VM_DESTROY`。destroy 要求已暂停且每个 pCPU 应答，不受影响。能走到的是自己发 `RESET_PTDEV_INTR` ioctl 的程序~~，和 `HC_DEV_DEASSIGN` 一条仍在运行的 VM 的 INTx~~。**更正**：`HC_DEV_DEASSIGN` 只接受 CREATED 的 VM，vCPU 全是 OFF，走不到，见[首次交出也复位](2026-12-28-first-handover-reset.md)第 2 节。
- **窗口**：从 `vm_guest_stop` 写 OFF 到兄弟 pCPU 接到 kick，约一次 IPI（推断，没有测量）；guest 屏蔽不了 EL2 的中断，不能拉长它。assign、新中断到来、旧 guest 的 EOI 要都落在里面。Service VM 用另一个 vCPU 循环重试 assign 时，不需要额外的 ioctl 往返。
- **为什么仍然修**：这是唯一跨 VM 的一项，修法不在任何热路径上。

## 设计

```mermaid
sequenceDiagram
    participant A as 旧 VM vCPU 0：SYSTEM_OFF
    participant B as 旧 VM vCPU 1 的 pCPU
    participant S as Service VM：release、assign
    S->>S: release：解绑，pt_gen + 1
    A->>A: leaving[1] = 1，然后 state[1] 换成 OFF（原来是 RUNNING）
    A-->>B: kick
    S->>S: assign：OFF 但 leaving = 1，返回 EBUSY（修复前返回 0）
    Note over B: guest 可能还在跑，EOI 只碰到没有主人的线
    B->>B: 接 kick，回到 sched_loop：见 OFF，leaving = 0
    S->>S: 重试 assign：成功
```

**R2**（共用代码，约 +15 行）

1. `struct vcpu` 加 `u32 leaving`，放在 `on_claim` 后面。
2. `vm_guest_stop`，在每个 vCPU 的 claim 内：状态已是 OFF 就什么也不做；否则先写 `leaving = 1`，再 `vcpu_state_stop`。原状态不是 RUNNING 就写回 0；是 RUNNING 就留着，并照旧 kick。
3. `sched_loop` 每轮开头：`prev` 的 `leaving` 为 1 且状态为 OFF，就 release 写 0。~~必须在 `prev` 被置 NULL 之前。~~
   **更正**：必须在亲和性检查**之后**（`prev` 已绑到别的 pCPU 时，检查把它置 NULL，不清），在暂停安全点和 `restart_poll` 把 `prev` 置 NULL **之前**。实现不先读 `leaving`，见到 OFF 就写 0。
4. `drained()`：OFF 只有在 `leaving` 为 0 时才算确认；先读状态，再 acquire 读 `leaving`。删掉 `shortcut:` 注释；`vgic_spi_state` 上方提到它的那句同步改。
5. `vcpus_off` 清 `leaving`，**用原子写**：`drained` 不持旧 VM 的锁（草图用普通写，`hcall_race_test` 的 TSan 立即报错）。
6. arm64：每次同步陷入，保存现场之后、`handle_exit` 之前一条 `dsb nsh`；`lower_el_park_entry` 开头同样（评审后补，见“评审”第 1 条）。
   - IHI 0069 12.1.6：guest 用 `ICV_EOIR1` / `ICV_DIR` 做的停用，要在上下文同步事件之后再有一条 DSB，才保证 GIC 已看到；异常进入就是这个同步事件。没有它，EL2 说“已离开”时，停用可能还在路上，之后落到新主人的中断上。
   - 放在入口，不放在 `hv_restore`：BLOCKED、RUNNABLE、OFF 在 `hv_restore` 之前就已发布，停机方读到它们会立刻把 `leaving` 写回 0。
   - IRQ 退出不加：`gic_ack_irq` 里已有 `dsb sy`。

为什么够：OFF 之后 `sched_loop` 的 LOAD 是 CAS，会失败；快速路径要求 RUNNING。所以 pCPU 见到 OFF 之后不会再进这个 guest。BLOCKED、RUNNABLE 的 vCPU 不在 guest 里，也没有 kick，因此由停机方当场写回 0，否则 assign 会一直 EBUSY。CPU_OFF 不经过这里：它在 EL2 里先清空了 LR。
`model.py` 枚举两次并发停机、pCPU 循环和 `drained` 的全部交错（顺序一致）：532 个状态，0 个违例，0 个永久 EBUSY。它没有 VM 重建、改亲和性这一步，所以没有发现上面更正的错误。它不证明弱内存序，那部分靠 exchange 的 release 配 acquire。

**R1**（arm64）

1. 新函数 `vgic_spi_follow(m, id)`，调用者持 `vgic_lock`：把 `id` 从所有非目标 vCPU 的集合取走，有就放进路由目标的集合；`spi_lock` 一次一把。返回是否搬了。
2. `irouter_write` 写完路由就在同一段锁内调它；`vgic_post_run` 只剩物理路由和通知。
3. `off_move` 对 SPI 变成：拿 `vgic_lock`，调它，放锁，通知。删掉 `off_target`、`off_hand`、跳数循环和它的 `ponytail:` 注释。LPI 分支不变（vITS 锁）。
4. 通知在锁外，沿用 `spi_notify`（改名 `vgic_spi_notify` 并导出）：kick 加 `sched_wake`，守住“谁往集合里加，谁唤醒”。

为什么够：ICPENDR 的“记录 + 清集合”也整段在 `vgic_lock` 内，所以锁内在集合里看到的副本一定比已完成的清除新，不必再看记录。也不需要第二跳：写路由的人在锁内把所有副本带走，目标正在下线时，副本留在它的集合里，等于路由仍指向它。LR 里的副本仍由 `lr_clr_drop` 按记录处理，不变。目标自己未执行的记录保留，`take()` 照旧跳过。

**锁**：新增的只有 `vgic_lock` → `spi_lock`（一次一把），ICPENDR 已是这个次序。`vgic_inject_spi` 的迟到转交现在也拿 `vgic_lock`：它的调用方可以持 `irq_lock`（`vm.h` 已规定排在前面），**不得持 `vgic_lock`、`pt_lock` 或 `spi_lock`**，现有调用方都满足（读）。

**代价**：改路由时锁内最多多 4 次 `spi_lock`，这些操作原先就在锁外做。host 上（无竞争，只看相对值）改路由 83 → 77 ns，带一份副本 238 → 229 ns；对照：32 位的 ICPENDR 在同一把锁里已经要约 1 µs。CPU_OFF 每个待决 SPI 一段锁。等 RWP 的物理改路由**不**进锁。

**模式**：R2 与 `pause_ack` 同类的“发布 + 由所属 pCPU 确认”；R1 是把两处重复的搬动合成一个函数。没有新抽象。

## 对照

- **KVM**：每个中断一个对象，待决是它的一位；`vgic_prune_ap_list` 同时持两个 `ap_list_lock`（小号在先）和 `irq_lock` 搬，搬前复核目标。没有“手里的副本”。本工程不允许同时持两把 `spi_lock`，外层的 `vgic_lock` 起同样作用。
- **Xvisor**：`arch/arm/cpu/common/vgic.c` 的所有状态在一把 `dist_lock` 内，没有这类窗口，代价是每次注入都抢它。这里只有搬动进锁。
- **ACRN**：`ptirq_deactivate_entry` 删映射、放中断。物理 EOI 由 hypervisor 代做，guest 碰不到物理线，所以没有缺口 4；本工程的 HW 链接换来了不陷入的 EOI，代价就是要确认。

## 放弃的方案

| 方案 | 理由 |
|---|---|
| OFF 只由离开 guest 的 pCPU 发布（新增 STOPPING 状态） | 要改状态机、`vm_all_off`、AFFINITY_INFO、x86 的 INIT / SIPI；收益与一个标志相同 |
| 用 `percpu.idle_window` 判断已离开，不加字段 | 它会来回变，assign 可能随机多一次 EBUSY；INTx 路径把 EBUSY 变成 EINVAL，没有重试 |
| 借用 `launched` | BLOCKED 的 vCPU 被停时没有 kick，标志没人清，assign 可能一直 EBUSY |
| `vm_guest_stop` 等兄弟离开 | 看门狗路径持 `irq_lock`，两个 VM 互等会死锁 |
| 1a：`lr_clr` 改成代数 | 要改记录结构，1b、1c 仍在 |
| 整个 CPU_OFF 持 `vgic_lock` | `virq_eoi`、kick 不能在这把锁内 |

## 范围

- 产品：`arch/arm64/vgic/{vgic.c,vgic.h,vgic_v3_mmio.c}`；`common/irq/ptdev.c`、`common/sched/sched.c`、`common/vm/vm_lifecycle.c`、`include/vm.h`。草图共 +63 −79；最终 10 个文件 +108 −121。
- x86：`vm_arch_ptdev_unbind` 返回 false，`drained()` 总是直接放行，行为不变；只多了标志的写和清。
- **不做**：`iommu/`；hypercall ABI；`vgic_cpu_off` 开头的 `vgic_lr_clear_asked`（R1 之后可能多余，去掉它没有用例失败，但不在本片删）；一次注入读到旧路由、停在仍在线的旧 vCPU 上（架构允许）。
- ~~**不做，记为已知缺口**（读）：`HC_DEV_DEASSIGN` 放掉 INTx 后不调 `ptdev_settle`，INTx 的 assign 又把 EBUSY 报成 EINVAL。安全，只是可能要等旧 vCPU 退出一次。DM 开始在线搬设备时再做。~~
  **更正**：不用等，也没有 vCPU 可踢，见[首次交出也复位](2026-12-28-first-handover-reset.md)第 2 节。EBUSY 报成 EINVAL 属实，只剩微秒级的窗口，接受。

## 验收条件

“修复前”指基线。竞态用例放 `vgic_race_test.c`，每个都断言钩子落上。

| # | 布置与断言 | 修复前 | 怎样会假通过 |
|---|---|---|---|
| A1（1a） | 3 个 vCPU。vCPU 1 在 CPU_OFF 里、已执行完记录时：vCPU 0 清 36；36 再次到来，进 vCPU 2 的 LR；改路由到 1，vCPU 2 下线；再改路由到 0。断言：36 在 vCPU 0。另跑不清除的对照 | FAIL，对照 PASS | 没断言转交时 36 在 vCPU 1 的集合且它身上有记录；新 SPI 没进 LR |
| A2（1b） | 36 在 vCPU 1 的集合；vCPU 1 改路由到 0，停在 vCPU 0 的 `spi_lock`；另一线程由 vCPU 0 写 ICPENDR，等它完成或排在 `vgic_lock` 上再放行。断言：36 哪里都不在 | FAIL | 没确认清除真的开始了（记下“已完成”或“在排队”，两者都没有就算失败） |
| A3（1c） | 现有 `case_off_hands_past_off` 两种，线程化之后：36 到 vCPU 2 | PASS | — |
| A4（通知） | 改路由搬走一份：目标在别的 pCPU 上，收到 kick；目标 BLOCKED，被唤醒 | PASS | 目标本来就有待接的 kick：先清掉 |
| B1（4） | `ptdev_test`：OFF 且 `leaving` = 1 → EBUSY，什么也没占；清 0 → 成功；ON_PENDING、回到原 VM 不受影响 | FAIL | 旧 vCPU 不是 `cur_vcpu`，或 `pt_seen` 已够新：先断言 RUNNING 时是 EBUSY |
| B2 | `vm_lifecycle_test`：停机时原状态 RUNNING → 1；RUNNABLE、BLOCKED、BLOCKED_IO、ON_PENDING → 0；第二次停机不改；reset 之后为 0 | 无此字段 | 只测 RUNNING |
| B3 | `sched_test`：回到循环时 OFF → 清 0；仍是 RUNNING → 保持 1；与暂停同时发生也清；`prev` 已改绑到别的 pCPU → 保持 1（RED 补） | 无此字段 | 只看最终值，没看“RUNNING 时不清” |
| B4 | 端到端：真的 `vm_guest_stop` + 真的 vGIC，旧副本在 LR 里 Active 且是 HW 链接；assign 被拒；pCPU 离开后成功；新主人的物理 Active 不被旧 EOI 清掉 | FAIL | 手工写状态而不调 `vm_guest_stop`；旧 LR 已解除链接 |
| C1 | 随机轮去掉“改路由与清除重叠则放过”（`CLR_OVER`、`rb`、`re`、`rr`），连跑 100 次 0 失败 | 偶尔 FAIL | **0 失败不是证据**：基线 150 次只失败 1 次，草图 150 次 0 失败 |
| C2 | `hcall_race_test`、`vm_vgic_race_test`、`irq_shut_race_test` 无数据竞争 | PASS | — |

**现有用例要改**（草图上逐个跑过）：

- 11 处在 `vgic_lock` 内就地插入别的 vCPU 的 CPU_OFF 或清除，修复后会自己等自己。改成钩子在另一个线程里跑，做完或排在 `vgic_lock` 上就放行，最后汇合；`race_thr.c` 是能用的样子，它在基线上 39 个用例里 38 个通过，剩下的 `case_clear_two_copies` 断言也通过，只是样例没有汇合线程，TSan 报 thread leak，正式版要汇合。
- `case_model_reroute_twice` 断言的正是 1b 的多余边沿：换成 A2。
- `case_clear_later_hop` 的“后续一跳”不再存在：删除，或改成断言 36 不在。
- `case_clear_handed_before_record`：CPU_OFF 不再能落在两条记录之间，去掉“已转交”那条中间断言。
- `case_off_strands_lpi`：vCPU 1 的 `spi_lock` 会先被 SPI 的转交碰到，钩子要等到 LPI 那一次。
- `vgic_mmio_test` 不链接 `vgic.c`，要补 `vgic_spi_follow`、`vgic_spi_notify` 两个桩。
- 测试自身的缺陷：`setup3` 用 vCPU 2 去下标只有 2 个元素的 `g`、`seen`、`sga`、`off_at`（UBSan 报出）。一并改成 3 个。

**必须杀死的变异**

- R1：`off_move` 不拿锁；`irouter_write` 不搬、留到锁外；搬了不通知（两处各一）；迟到的 raise 不转交；目标在下线时丢掉副本。草图上除第二个（它就是 1b）都已试过，被杀死（`mut.txt`）；“改路由后不通知”那次的失败与 `race_thr.c` 自身的失败重叠，要由 A4 重新确认。
- R2：`drained` 不看 `leaving`；先换 OFF 再写 `leaving`；循环里不看 OFF 就清；已是 OFF 时不提前返回（第二次停机会抹掉第一次的标志）；非 RUNNING 时不写回 0；循环里从不清。`model.py` 里前四个出现违例，后两个出现永久 EBUSY；host 用例要各自杀死。

## 门禁

`make host-test`；`make test`；`make test-linux` 2 次；长跑 30 分钟；共用代码有改动，所以 `test-x86`、`test-x86-dm`、`test-x86-linux` 的 SVM 和 VMX；RK3588：两个 VM 各 20 轮 CPU1 下线、上线，期间把直通网卡的 SPI 亲和性在 vCPU 0、1 之间来回改，中断计数要一直前进，内核日志无报错。
QEMU 和真机都不能固定这些竞态的时机，只说明没有回归。
真机这一条写错了一处：直通网卡用 MSI-X，经 vITS 是 LPI，不是 SPI。实际做到什么见“RK3588”。

## 结果

### 与设计的差异

1. **清 `leaving` 的位置（设计错误，RED 找到）**。草图放在亲和性检查之前。下面的交错会放走还在用的线：
   1. VM 销毁后重建，vCPU 1 从 pCPU 1 改绑到 pCPU 2；pCPU 1 的 `prev` 仍是同一个 `struct vcpu`。
   2. 新的 vCPU 1 在 pCPU 2 上跑，被停机：`leaving = 1`，状态 OFF，kick 还没落地。
   3. pCPU 1 回到循环开头，看到 `prev` 是 OFF，清掉 `leaving`。
   4. assign 看到 OFF 且 `leaving` 为 0，放行；pCPU 2 上的旧 guest 还在跑。

   放到检查之后，标志只由 vCPU 现在所属的 pCPU 清。`sched_test` 有用例，草图的写法是必杀变异之一。
2. **见到 OFF 就清**，不先看 `leaving`。同意：RUNNING 时仍不清；只有所属 pCPU 清，CPU_OFF 的 vCPU 上本来就是 0。代价是停在 OFF 的 `prev` 上时每轮多一次写。
3. **`vcpus_off` 用 release**，草图是 relaxed。同意：只在复位路径上，与 `drained` 的 acquire 配对，读者不用另外推理。
4. **`vgic_spi_notify` 自己判断是否本地**，草图由调用者传。同意：调用者不会传错；转交的目标是当前 vCPU 时就地 flush，不再 kick 自己。

### 验证

| 项 | 结果 |
|---|---|
| RED，基线各 10 次 | A1、A2、B4 每次都失败；B1、B2、B3 在只加了字段的基线上每次都失败 |
| GREEN，各 50 次（评审前的提交） | `vgic_race`、`vm_vgic_race`、`vgic_mmio`、`hcall_race`、`irq_shut_race`、`ptdev`、`vm_lifecycle`、`sched` 全部通过；前两个和 `irq_shut_race` 的 ASan 版也是 |
| C1，种子 1–100 | 0 失败。基线也很少失败，所以这不是证据，证据是 A2 |
| 变异 | 最终提交上：R1 14 个，杀死 13 个；R2 12 个全部杀死；评审补的 3 个全部杀死。其中“复位用普通写清 `leaving`”只有 TSan 能看见，单跑一次可能漏过：20 次里报 19 次，真代码 20 次 0 报。存活的是去掉 `vgic_cpu_off` 开头的 `vgic_lr_clear_asked`，“范围”里已预计 |
| 逐提交 `make host-test` | 三个提交都通过 |
| 构建 | 三个提交 × qemu_virt、RK3588、x86 SVM、x86 VMX，含 SMMU 配置：0 警告；arch 边界检查通过 |
| `make test` | 通过，1069 s |
| `test-x86` | SVM、VMX 都返回 0。GREEN 阶段 VMX 记过一次返回 2，日志没有留下；评审推断是缺 `.config` |
| 独立评审 | PASS，5 条 minor；改动部分复查 PASS，见下 |
| `make test-linux` | 2 次通过。两次都含：VM2 的直通 INTx（HW 链接的 SPI）在 CPU1 下线、上线前后依次落在 CPU1、CPU0、CPU1 |
| 长跑 | 1801 s 通过 |
| `test-x86-linux`、`test-x86-dm` | SVM、VMX 都通过 |
| OP-TEE（QEMU secure） | 通过 |
| RK3588 | 2 次上电；没有回归，验收条件部分达到，见下 |

B4 用真的停机、运行循环、vGIC 和 ptdev，只有旧 guest 的 EOI 由测试模拟。QEMU 和真机上没有复现过修复前的任何一项。

测试自身另有一处修正：percpu 垫片拿 weak 线程局部变量的地址和 NULL 比较，链接器放松指令后分支读到旧标志，已去掉这个比较。

### 评审

| # | 发现 | 处理 |
|---|---|---|
| 1 | guest EOI 之后由陷入离开（WFI、CPU_SUSPEND），在没有 bhb 向量的核上（A55、QEMU），清 `leaving` 之前没有 DSB。读代码和手册，没有复现 | 已修，R2 第 6 步。评审原先建议放 `hv_restore`，复查时同意入口才对 |
| 2 | 停机时先看状态、只给 RUNNING 打标志的错误写法，全部测试都抓不住；CPU_OFF 抢先时标志留在 1 也一样 | `vm_lifecycle_test` 补两个用例，两个变异都被杀死 |
| 3 | `off_move` 在锁外读目标，全部测试都抓不住 | `vgic_race_test` 补用例，变异被杀死 |
| 4 | 释放直通线时清待决集合不持 `vgic_lock`，副本可能随改路由躲过；最多是旧 VM 自己的一次多余中断。原有 | 不在本片。后来裁定接受，不加锁：锁只堵住几个窗口中的一个，见[直通交接的三个小缺口](2026-12-28-passthrough-release-gaps.md) |
| 5 | `vgic_cpu_off` 开头的注释过时 | 已改 |

### RK3588

| 项 | 结果 |
|---|---|
| 裸机 storm：物理 SPI 476，直通，HW 链接 | 发 4000 收 4000，vCPU 0 收 1752、vCPU 1 收 2248，其间写 IROUTER 1,333,248 次 |
| VM1、VM2 各 20 轮 CPU1 下线、上线 | 0 次失败，CPU1 的时钟每轮都在走，内核日志无报错 |
| VM1 网卡中断（LPI）先迁到 CPU1 再下线，12 轮 | 每轮 CPU1 下线期间计数都在涨 |
| VM1 再跑 20 轮迁移加下线 | 0 次失败，11 轮有中断；其余 9 轮没有发包：`ping` 一批 2000 个发完在等应答，不下线的对照也有 3 轮这样 |
| VM0 控制台 SPI 先迁到 CPU1 再下线，20 轮 | 0 次失败，内核日志无报错；**期间中断计数为 0**，因为没有人打字。脚本因此判 FAILED。20 轮之后打字有应答 |
| 每次陷入的代价 | 空 hypercall 约 +5.5 ns，一次 MMIO 读约 +4.7 ns；去掉 DSB 的同一构建与基线相差不到 1 ns |

**没有在真机上看到的**：硬件 SPI 正在来时它的 vCPU 下线；VM0 下线、上线期间 SPI 计数前进；缺口 1a、1b、4 的窗口本身。

**裁定：够了，不为此再上电。** 1a、1b、4 的证据是 host 上的固定交错，真机本来就固定不了时机；R1 的搬动全是软件状态。硬件一侧，改路由有 storm，下线转交有 `test-linux` 的 INTx（QEMU）。
剩下的只是脚本没有制造中断：下一次上电时，在 VM0 的 20 轮里持续打字，要求每轮 `uart-pl011` 计数都涨。

**改路由写的耗时**：平均 23.50 tick（0.98 µs），上一次板测 22.53，多 0.97 tick，约 40 ns、4%。DSB 占约 5 ns。其余没有拆开：各只跑一次，负载也不同，上次 4000 次全落在 vCPU 0，这次两核各半，要搬的副本可能更多（推断）。最大值 196 tick，上次 210；没有一次超过 10 µs。接受：改路由是低频操作。

## 已知缺口

1. 屏障的强度没有动态测试：TSan 只看 happens-before，`model.py` 只看顺序一致。入口的 DSB 去掉也没有测试会失败，只有注释守着。
2. ~~`HC_DEV_DEASSIGN` 之后不调 `ptdev_settle`~~（**更正**：不是缺口，这个调用碰不到在跑的 vCPU）；INTx 的 assign 把 EBUSY 报成 EINVAL，接受，重做条件见[首次交出也复位](2026-12-28-first-handover-reset.md)第 2 节。
3. `vgic_cpu_off` 开头的 `vgic_lr_clear_asked` 可能多余，没有删。
4. guest 的 DIR 陷入时，EL2 代做的停用在入口的 DSB 之后，同一次陷入里的 flush 可能接着写 `pt_seen`，release 若落在两者之间就确认早了（评审，读）。原有，不影响 `leaving`。**已修**，见[直通交接的三个小缺口](2026-12-28-passthrough-release-gaps.md)第 2 节。
5. 释放直通线时的清扫不持 `vgic_lock`，见“评审”第 4 条。**接受**，只改了注释，见[直通交接的三个小缺口](2026-12-28-passthrough-release-gaps.md)第 1 节。
6. 亲和性检查与清 `leaving` 之间，若这个 pCPU 停住，而那个 VM 走完销毁、重建、启动、停机，标志会被清错。只有被外层抢占的嵌套 pCPU 才可能（推断）。接受。
7. 真机上没有看到的几项，见“RK3588”。

## 计划（已执行）

1. **RED**：在基线上写 A1、A2、B1、B4，确认按表失败；线程化的钩子先在基线上让现有用例全部通过。
2. **GREEN**，三个提交，每个都要单独通过 host-test：
   - `[kernel][fix]`：R2。
   - `[arch_virt][fix]`：R1，连同它会弄坏的现有用例和桩。
   - `[tests][test]`：新用例，收紧随机模型。
3. 变异，门禁，板测；然后在来源 spec 的 1a、1b、1c、4 和后续 3、4 处各补一行指向本文。

草图的构建：qemu_virt、qemu_virt_release、RK3588、x86 都是 0 警告，偏移检查和 arch 边界检查通过。

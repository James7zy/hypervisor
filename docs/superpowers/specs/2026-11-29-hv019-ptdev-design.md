# HV-019：物理中断直通（PTDEV）——设计与前置阶段

> **Status:** 设计（关卡①）。日期：2026-11-29。归属
> [H-142](https://linear.app/jamestam/issue/H-142/hv-019-物理中断直通框架ptdev)。
> 前置：HV-015/016/017/018（GIC 所有权、vGIC 模拟、注入、maintenance）、
> XL-004（INTID 所有权表）、HSM-005（注入接口）。

## 硬约束：只有 4 个 LR

QEMU 的 vGIC 实现 4 个 LR（`ICH_VTR_ListRegs=3`，启动时已探测）。当前固定角色：

| LR | 用途 |
|---|---|
| LR0 | vtimer（HW=1，硬件转发） |
| LR1 | console SPI（软件注入，单槽 `spi_shadow_pending`） |
| LR2/LR3 | SGI 双槽（Linux SMP 的 IPI 需要两槽） |

**直通 SPI 与 console 同为 SPI，必须共用 LR1**。一个 LR 同一时刻只能承载一个
中断，所以直通 SPI 到来时若 LR1 被 console 占用，就必须排队、等 guest EOI 后
补投递——这正是 ACRN/Xen 的 LR 多路复用。没有这一步，PTDEV 无法与 console 共存。

按 CLAUDE.md 的里程碑前置规则，这是一次**范围锁定、限时**的前置阶段。

## 前置阶段 HV-019-pre：SPI 槽多路复用（范围锁定）

**范围（只做这些）**：

1. `vcpu->arch.spi_pending` 由「单 INTID 槽」改为 per-vCPU 的小队列
   （最多 4 个 INTID，FIFO）；console 与直通共用。
2. `vgic_spi_drain(v)`：LR1 空闲/已消费时放入队首（software HW=0 或
   passthrough HW=1，由队项标记）；仍有剩余时给 LR 置 EOI 位。
3. maintenance PPI 25 的 handler 在现有 SGI 补槽之外，补 LR1 的队项。
4. `vgic_save/restore` 与 `vcpu_arch_*` 不需要改动（队列与 LR 都在 vCPU 影子内，
   随既有 save/restore 走）；`vgic_init` 清空队列。
5. host 测试：队列的出入队/满队列/同 INTID 合并（纯逻辑，放 `tests/host/`）。

**限时**：一个工作单元（本轮）。到期即止，未完成的（如队列深度 >4）记为已知
缺口，进入阶段二，不顺延。

**出口（可验证）**：`irqinj` 场景中 VM0 连续注入 SPI 40 与 41（VM1 均使能），
VM1 两个都收到并计数——证明单槽能多路复用；console 在 Linux gate 下仍 10/10。

## 阶段二：PTDEV 本体

### ABI

```c
#define HC_MOD_IRQ        4
#define HC_VM_INJECT_IRQ  HC_ID(HC_MOD_IRQ, 0)
#define HC_INTID_QUERY    HC_ID(HC_MOD_IRQ, 1)
#define HC_PTDEV_ASSIGN   HC_ID(HC_MOD_IRQ, 2)
/* a1=vmid a2=op a3=phys_intid a4=virt_intid a5=flags
 * op: 0=assign, 1=release；flags bit0: 1=level, 0=edge（本片 level-only） */
```

- Service-only；`phys` 必须 SPI（32..1019）且所有权表为 UNASSIGNED（assign）
  或属于该 VM 的直通映射（release）；`virt` 为 SPI 且不与同 VM 其它直通冲突。
- assign：`intid_owner_claim(phys, USER_VM, vmid)`；配置物理 GICD（group1、
  enable、优先级 0xA0、ICFGR=level、IROUTER 指到目标 vCPU0 的 pCPU）；
  记录 `ptdev[phys] = {virt, vmid}`。
- release：撤配置、禁用物理 INTID、`intid_owner_claim` 的释放（表需增加 release）。
- 物理 IRQ 到达（EL2 已接管）：查 `ptdev[]`，命中则把 {virt, HW=1, phys} 入
  目标 vCPU0 的 SPI 队列，**EL2 只 priority-drop、保持物理 Active**；guest 对
  虚拟中断的 deactivate 经 HW 链接释放物理（与 vtimer 同机制）。
- edge 触发：本片拒绝（`HC_EINVAL`）；触发条件 = 第一个 edge 设备（需要
  「队列满时屏蔽物理线」的额外状态机）。

### 测试（QEMU 无空闲直通设备）

QEMU virt 的 SPI 都接了具体设备或未布线；用**配置门控的测试触发器**（沿用
`CONFIG_SVM_S2PERM` 的先例）：`CONFIG_SVM_PTDEV` 下提供
`HC_TEST_PEND_PHYS(a1=phys)`，EL2 直接写物理 GICD_ISPENDR 触发一次真实
物理中断→EL2→VM 的完整链路。

- 新 SVM 场景 `ptdev`：VM0 assign(phys=100 → virt=40, level) → trigger →
  VM1 计数 40 → release → trigger → 不再投递（VM1 计数不变）。
- host：`ptdev` 表的 claim/release/冲突查询；队列逻辑在 pre 阶段已覆盖。
- Linux gate：回归 3 次。

### 非目标

- edge 触发、PPI 直通、多物理源到同一 virt、运行时改路由；
- DM 侧的 assign 编排（DM-005 之后）；
- 真机 RK3588 的 IROUTER/affinity 细节（届时按 GICR 拓扑细化）。

## 风险

- maintenance handler 同时补 SGI 与 SPI 队列，锁序：现有 `sgi_lock` 与新的
  `spi_lock` 不得嵌套；补槽在 handler 内已无 MMIO 锁。
- 物理 INTID 的 IROUTER 固定到目标 vCPU0 的 pCPU；vCPU0 换核（当前静态绑定）
  时不迁移——记录为已知限制。
- 4 个 LR 的复用意味着高并发下 SPIs 会延迟到下一次 EOI；这是架构的固有代价。

## 关卡①复核修订（2026-11-29）

复核指出前置阶段的范围与合并语义不成立，改为下面的模型。

### 核心简化：等待集取代 shadow-publish

原设计保留 `spi_shadow_pending` 的 publisher-wins 合并（ADR-0019 决定 3），
再叠加队列，等于两个事实来源、合并顺序未定义（正是 H-179 那类竞态）。

新模型：**远端与本地都只把 INTID 放入目标 vCPU 的等待集（内存，`spi_lock`
保护），永不写 LR1、也不写它的影子**。LR1 只由目标 vCPU 所在 pCPU 的
`vgic_spi_drain()` 写。因此：

- `spi_shadow_pending` **删除**；`vgic_save()` 一律读活 LR1（它是 guest 最后
  看到的状态），等待集是另一份、且不会被 save 覆盖；`vgic_restore()` 恢复
  LR1 后再 drain。
- `vgic_reload_spi_lr()`（kick 分支）改为只 drain，不再写 LR。
- ADR-0019 决定 3 需要修订：远端发布不再碰 live LR/影子，publisher-wins 的
  "保影子弃活读" 规则随之作废。

### 等待集

- 每 vCPU 2 项：`{ intid, phys }`（phys=0 表示软件；非 0 表示 HW=1 直通）。
  深度 2 覆盖 console + 一个直通源；满时丢弃并计数（`stats.spi_drop`）。
- 同 INTID 入队去重。
- `vgic_spi_drain(v)`（持 `spi_lock`，**不做 MMIO、不调 vgic_inject_spi**）：
  - LR1 状态非 0（pending/active）→ 若未置 EOI 位则置上，返回；
  - 否则取第一个「guest 已使能」的项；若无则返回；
  - 编码 LR1（软件 HW=0 / 直通 HW=1 + pINTID），剩余项时置 EOI 位；
  - 写 LR1 与影子 `ich_lr[1]`。
- 调用点：本地注入后、kick 分支、resume/load 后、maintenance handler（SGI
  补槽之后）、`GICD_ISENABLER` 写后（解锁后）。

### 前置阶段范围（锁定，修订）

1. `arch/arm64/include/arch/vm.h`：`spi_pending` → 2 项等待集 + `spi_drop`。
2. `vgic.c`：删除 `spi_shadow_pending` 与 `vgic_set_spi_shadow_locked` 的
   shadow 写；`vgic_inject_spi` 改为入队（本地再 drain，远端只 kick）；
   `vgic_reload_spi_lr` → drain；`vgic_save/restore` 按新模型；`vgic_init` 清空。
3. `vgic_v3_mmio.c`：HV-018a 的 `GICD_ISENABLER` 补投递改为对 vcpu0 drain；
   `GICD_ICPENDR` 清等待集中匹配项。
4. `vgic_sgi.c`：无改动（SGI 队列独立）。
5. `irq_handler.c` maintenance 分支：SGI 补槽后调 `vgic_spi_drain(cv)`。
6. host：等待集的出入队/去重/满丢弃（纯逻辑）。
7. ADR-0019 决定 3 加修订；ADR-0010 正文加「已被修订」指引。

### 阶段二补记（复核遗漏项，已纳入范围）

- 物理 SPI 的 `else` 兜底分支（deactivate）必须识别直通 INTID，改为
  priority-drop、保持 Active。
- 直通入队跨核时按「只写等待集 + kick + sched_wake」，不写 LR。
- ICPENDR 对直通项：除出队外，PTDEV 阶段还要释放物理（先记为本阶段缺口，
  由 release 路径覆盖）。
- `intid_owner` 增加 `release()`（PTDEV 阶段的前置，归入阶段二）。
- 物理 GICD 配置复用 `gic_v3.c` 的既有辅助，不直接写寄存器。
- LR 优先级仍固定 0xA0（H-179 记录的已知限制，触发条件不变）。
- maintenance 上下文：`vgic_spi_drain` 不取任何 MMIO 锁、不进 `vgic_inject_spi`，
  避免自死锁。

### 测试（修订）

- `irqinj`：VM1 使能 40 与 41，VM0 先后注入；VM1 两个都计数（等待集深度 2）。
- Linux gate：console 路径回归 10 次（等待集改变了 console 的投递协议）。

## 前置阶段实现记录（2026-11-29）

实现中发现并修掉的两个框架级问题（都已进 `dev` 前的验证）：

1. **`ICH_HCR_EL2.EOICount=0` 时根本不产生 EOI maintenance 中断**。此前 SGI 的
   补槽只是靠 resume/kick 顺带发生；SPI 队列的补投递必须依赖该事件。已把
   `EOICount=1` 写进 `vgic_init`。
2. **已 deactivate 的 LR 仍保留 EOI 位，而 maintenance 条件是电平**：不把该 LR
   写零就会持续触发 maintenance → 中断风暴（现象：guest 启动从 ~1 s 变成 15 s
   超时）。drain 在 `state == 0 && lr != 0` 时把 LR1 写零。
3. 另外一个**测试侧**的坑：HVC 返回把 payload 写进 `x1`，fixture 的 asm 必须把
   `x1` 声明为 in-out（`"+r"`），否则 GCC 会复用被清零的值——第二次注入曾因此
   打到 VM0。

已实现：等待集 `spi_q`（深度 2）、`vgic_spi_drain`（放置一律带 EOI、忙时不碰
LR）、`vgic_save` 一律读活 LR1、`vgic_reload_spi_lr` 只 drain、GICD 使能后补
投递、ICPENDR 出队、maintenance 补槽、SVM fixture 的 GIC 使能。ADR-0019 决定 3
（publisher-wins）随「远端只入队」作废。

阶段二（PTDEV 本体：物理配置、assign/release、IROUTER、level-only、测试触发器）
尚未开始。

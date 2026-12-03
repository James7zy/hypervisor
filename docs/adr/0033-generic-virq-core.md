# 通用 virq 核心：通用层管“线”，arch 管“控制器”

> **Status:** Accepted。**日期:** 2026-12-01。**归属:** HV-042/通用（[H-218](https://linear.app/jamestam/issue/H-218)，
> 父票 HV-042 / H-203）。**Supersedes:** [[0010-vgic-scope-cpu0-lr0-group1]]。
> **前提:** [[0032-multi-arch-targets-and-selection]]（三架构、编译期选择、通用层禁用 GIC 语义）。
> 本 ADR 只定模型与钩子契约；通用实现与 ARM 后端随 HV-019 阶段二（HV-042/ARM），AMD 列只是纸面设计。

## 背景

ADR-0010 定的是“一个 LR、一个重分发器”，早已和代码不符：现在 LR0 给 vtimer、LR1 给所有 SPI
（console 与直通共用，后面挂一个深度 2 的 `spi_q`）、LR2/LR3 给 SGI。问题有三类：

- **容量**：SPI 只有一个 LR 槽，等待集合深度 2，再多就丢（`spi_q.drops`）；目标写死 vCPU0。
- **重复钩子**：`vcpu_arch_inject_irq`（vuart 用）和 `vm_arch_inject_irq`（`HC_VM_INJECT_IRQ` 用）
  语义都是“投一个 GIC SPI”。
- **通用层里的 GIC 形状**：`spi_q`（“单个 SPI LR 后的等待集合”）放在 common；ADR-0032 已把
  它列为要清理的残留。

AMD（vLAPIC + V_IRQ/EVENTINJ）和 Intel（vLAPIC + posted interrupt）接进来之前，需要先定下哪些
状态归通用层、哪些归 arch。

## 决策

1. **通用层管“线”（virq line）**：每个 VM 一个 virq 号空间，只覆盖**共享的外部中断线**
   （ARM 的 SPI、x86 的 GSI）。通用层负责：
   - 源所有权：一条线只能有一个注入者（vuart、DM、直通设备，以及 2026-12-01 起 hypervisor 自己的
     io_req upcall `VIRQ_SRC_HV`，HSM-007），注入前核对；物理侧仍由
     XL-004 的所有权表把关。
   - 线状态：电平线记“是否拉高”；边沿线不在通用层留状态，每次脉冲直接交给控制器，
     待送达的边沿由控制器的 pending 位记住。
   - 路由：问 arch 这条线现在指向哪个 vCPU（`vm_arch_virq_route`），不再写死 vCPU0。
   - **电平重采样**：arch 报告某条电平线被 guest EOI 后（`virq_eoi`），若线仍拉高，通用层
     立即再投一次。这是电平语义的唯一实现处，三家共用。
     **修订（2026-12-01，HV-019/通用）**：直通（PTDEV）的电平线例外。设备是否仍拉高只有物理线
     知道，所以 `virq_eoi` 对它不重采样，而是拉低线并转给 `ptdev_eoi` 放开物理源（ACRN
     `ptirq_intx_ack` 同一做法）；物理线再次到达时重新拉高。见
     [HV-019/通用 spec](../superpowers/specs/2026-12-01-hv019-ptdev-common-design.md)。
2. **arch 管“控制器”**：pending/active 位、优先级、使能、LR 或 IRR/ISR 的分配，都留在 arch 的
   中断控制器模型里（ARM 的 vGIC 分发器影子，x86 的 vLAPIC）。guest 通过 MMIO/MSR 读到的就是
   这份状态，不在通用层再存一份。
3. **本地中断不走通用核心**：PPI/SGI（ARM）、LAPIC LVT 与 IPI（x86）是 vCPU 本地的控制器行为，
   仍在 arch 内部处理（vtimer 的硬件转发见 ADR-0001）。
4. **两个注入钩子合并**：通用入口 `virq_set_level(vm, virq, level)` 与 `virq_pulse(vm, virq)`；
   arch 只剩一个 `vcpu_arch_virq_raise`。`vcpu_arch_inject_irq`、`vm_arch_inject_irq` 删除，
   vuart 和 `HC_VM_INJECT_IRQ` 改走通用入口。
5. **进出 guest 的两个同步点**：`vcpu_arch_virq_flush`（每次进入 guest 前，中断已屏蔽）把控制器
   里最高优先级的待送达中断装进硬件；`vcpu_arch_virq_sync`（每次退出后）把硬件里的消费结果
   折回控制器，并对 EOI 的电平线回调 `virq_eoi`。
6. **`spi_q` 退役**：ARM 后端改为按优先级动态分配 LR，装不下的留在分发器影子里保持 pending，
   置 `ICH_HCR_EL2.UIE` 在 LR 用尽时要 underflow 维护中断再补（KVM `vgic_flush_lr_state`、
   Xen `gic_restore_pending_irqs` 同一做法）。不再有“丢弃”。
   **实现说明（2026-12-01，HV-042/ARM 第一片）**：所有虚拟中断目前同为 0xA0，所以“按优先级”
   退化为“按 INTID 从小到大”（同优先级下 GIC 自己的裁决顺序）；补槽沿用已调通的“已占用 LR
   置 EOI 位 + EOI 维护中断”，而不是 UIE。EOI 位只对 HW=0 有效，直通线（HW=1）接入时改用 UIE，
   见 [HV-042/ARM spec](../superpowers/specs/2026-12-01-hv042-arm-lr-alloc-design.md)。
   **实现说明（2026-12-01，HV-019/ARM）**：HW=1 直通项已接入：HW 项不置 EOI；放不下时另置
   `ICH_HCR_EL2.UIE`（此时三个 LR 全满，UIE 不会空转），无剩余时清掉。

### 钩子契约

| 钩子 | 调用方 / 时机 | ARM（HV-042/ARM） | AMD（纸面，AMD-Core） | Intel（移植 ACRN，Intel-Core） |
|---|---|---|---|---|
| `vm_arch_virq_route(vm, virq)` → vCPU | 通用层每次投递前 | SPI：分发器影子的 `GICD_IROUTER` | vIOAPIC RTE 的目的 APIC ID → vCPU | 同 AMD（ACRN `vioapic`） |
| `vcpu_arch_virq_raise(v, virq, flags)` | 通用层，可在任意 pCPU；远端要 kick | 置 vCPU 的 SPI pending 集合；直通线由 flush 按 bind 时记下的 `virt→phys` 放 HW=1（`flags` 为 0，见下方实现说明） | 按 RTE 取向量，置 vLAPIC IRR | 置 vLAPIC IRR；APICv 时写 posted-interrupt 描述符 |
| `vcpu_arch_virq_flush(v)` | 进入 guest 前，本 pCPU，中断屏蔽 | 按优先级装 LR；溢出则置 UIE | 有可投时设 VMCB `V_IRQ`/`V_INTR_VECTOR`/`V_INTR_PRIO`，需精确注入时用 `EVENTINJ` | VM-entry interruption-info，或开 interrupt-window exiting |
| `vcpu_arch_virq_sync(v)` | 退出后，本 pCPU | 读回 LR：已 EOI 的电平线回调 `virq_eoi`，未消费的保留 | `EXITINTINFO` 有未完成注入则重投；读 V_IRQ 是否被接收 | IDT-vectoring info 重投；EOI-exit bitmap 报告电平 EOI |
| `virq_eoi(vm, virq)`（通用，arch 调） | sync 中 | LR 的 EOI（HW=0 电平线） | vLAPIC EOI 广播到 vIOAPIC | 同 AMD |

```mermaid
sequenceDiagram
    participant S as 来源（vuart / DM / 直通）
    participant C as 通用 virq 核心
    participant A as arch 控制器（vGIC / vLAPIC）
    participant G as guest vCPU
    S->>C: virq_set_level(vm, virq, 1)
    C->>C: 核对所有权，记线状态
    C->>A: vm_arch_virq_route → vCPU
    C->>A: vcpu_arch_virq_raise（远端则 kick）
    Note over A,G: 进入 guest 前
    A->>G: vcpu_arch_virq_flush：按优先级装入硬件
    G->>A: guest 处理并 EOI；退出
    A->>A: vcpu_arch_virq_sync：折回状态
    A->>C: virq_eoi(vm, virq)
    C->>A: 线仍拉高 → 再 raise（电平重采样）
```

### 设计模式

- **Bridge**（编译期绑定的 `*_arch_*` 钩子，ADR-0015/0032）：通用核心是抽象侧，三家控制器
  模型是实现侧。不用运行期 ops 表。
- **Observer 的最小形态**：`virq_eoi` 是 arch → 通用的单一回调，不建订阅表。
- 放弃 **Mediator**（让通用核心同时持有控制器状态、居中调度一切）：会在通用层复制一份 GIC/LAPIC
  pending 语义，正是本 ADR 要避免的。

## Considered Options

- **线 + 控制器分层（选中）**：与 KVM（irqchip 路由 + 各架构 vgic/lapic）、ACRN（vIOAPIC/vPIC
  线模型 + vLAPIC）、Xen 的划分一致；通用层不需要懂优先级编码。
- **pending 集合与优先级排序放通用层**（票面原写法的字面理解）：否决。GIC 的 8 位优先级（越小越高）
  与 LAPIC 的向量分级不同，通用层要么引入两套比较规则，要么在 arch 外再存一份 pending；guest 通过
  `GICD_ISPENDR` 或 IRR 读到的必须是同一份状态，两份必然漂移。票面“通用层管 pending”在本 ADR 中
  精确为“线级 pending”。
- **保留 `spi_q` 并加深**：否决。只是推迟丢弃，且仍是 GIC 形状、仍在 common。
- **每个来源固定一个 LR（扩成 4 个固定角色）**：否决。QEMU 上 ICH_VTR 只有 4 个 LR，固定角色
  上限就是 4 个源；RK3588 也只有 4 个。

## Consequences

- 验收调整（写回 H-218/H-226）：通用层 host-test 覆盖**线状态、电平重采样、所有权拒绝、路由**；
  **优先级与溢出**属于 ARM 后端的 LR 分配器，放 arch 的 asm-free 文件，由 host 直接编译测试
  （同 `s2_table.c` 的做法）。
- HV-019 阶段二的 PTDEV 用 `virq_set_level`，不再自建 SPI 队列。**实现说明（2026-12-01，HV-019/ARM）**：
  物理号没有走 `flags`——arch 在 `vm_arch_ptdev_bind` 时记下 `virt→phys`（IROUTER 改路由也要这张表），
  `vcpu_arch_virq_raise` 的 `flags` 仍为 0。
  **实现说明（2026-12-03，HV-042/ARM-b）**：`flags` 有了第一个用途 `VIRQ_RAISE_RESAMPLE`：通用层对软件电平线带上它，
  表示这次投递的 guest EOI 要报回 `virq_eoi`。arm64 据此按 VM 记位图、给这些 LR 置 EOI 位，并在 `vgic_flush`
  里读回已 deactivate 的槽（arm64 没有单独的 sync 钩子，读回放在 flush 里）；x86 忽略它。见
  [spec](../superpowers/specs/2026-12-03-hv042-arm-b-level-resample-design.md)。
- **实现说明（2026-12-03，HV-036）**：注入限流放在通用核心，不加 arch 钩子。`virq_table` 加一个每 VM 的窗口（`thr_period`、
  `thr_pend` 位图、一个 `hv_timer`）：DM 与直通来源的投递在 `virq.lock` 下过闸，窗口内只置位，窗口结束时由定时器回调在锁内取走、
  放锁后投出（边沿合并成一次，电平线仍拉高才投）。锁序变成 virq → hv_timer 队列锁，回调不持队列锁，仍然不回 virq。
  见 [HV-036 spec](../superpowers/specs/2026-12-03-hv036-irq-storm-throttle-design.md)。
- `intid_owner` 管的是物理中断所有权，概念通用，但号段（1024 个 INTID）是 GIC 的；随 XL-010
  改成中性的物理中断号再定上限。
- `HC_VM_INJECT_IRQ` 的参数从“SPI INTID”改为“virq 号”属于 ABI 变化，归 XL-010 冻结 v1 时处理。
  **已完成（2026-12-01，ADR-0034）**：退役 `HC_VM_INJECT_IRQ`，新增 `HC_VM_IRQLINE(vmid, virq, op)`；
  所有权表改名 `irq_owner`。
- ADR-0010 的剩余约束（只用 Group 1）由 HV-042/ARM 的 spec 继承；本 ADR 不改变它。

## HV-048 证据（2026-12-02）

AMD SVM spike（[报告](../reports/2026-12-02-hv048-svm-spike.md)）在 QEMU TCG 上跑通了上表 `vcpu_arch_virq_flush` AMD 列的
`EVENTINJ` 路径：向量经 guest 的 IDT 投递，`IRETQ` 返回，`EVENTINJ.V` 投递后被清。spike 注入时 guest 的 RFLAGS.IF = 0 也照样投递——
**EVENTINJ 不看 IF 与中断影子**，所以 flush 用它之前必须自己检查 IF 与 `INT_SHADOW`（VMCB 0x68），不能投时改用 `V_IRQ` 等中断窗口。
`V_IRQ`、`EXITINTINFO` 重投（sync 列）与 AVIC 没测。**模型不变**。

## HV-042/AMD 片 B1 修订（2026-12-02）：AMD 的 flush 只用 EVENTINJ

[片 B1 spec](../superpowers/specs/2026-12-02-hv042amd-b1-vlapic-design.md) 落地了钩子表 AMD 列的 flush / sync，与原写法不同：

- **flush**：能投（guest IF = 1、无中断影子、`EVENTINJ` 空）时 IRR → ISR 并写 `EVENTINJ`；不能投时只把 `V_IRQ` + `V_IGN_TPR` + VINTR 拦截当作
  “中断窗口”请求，虚拟中断本身从不投递，guest 能接收时 VINTR 退出、下一次 flush 再注入（KVM 无 AVIC 时的做法）。原写法“可投时设
  `V_IRQ / V_INTR_VECTOR / V_INTR_PRIO`”要在 sync 里读回 `V_IRQ` 是否被收下，且 `V_INTR_PRIO` 与 `V_TPR` 的比较是第二套优先级规则；现在优先级
  只在 vLAPIC 里算一次，IRR → ISR 只在注入时发生一次。
- **sync**：不读回 `V_IRQ`；`EXITINTINFO` 重投沿用 HV-052；`V_INTR_MASKING` 下 guest 写 CR8 落在 `V_TPR`，退出后折回 vLAPIC TPR。
- **证据**：`V_IRQ` / VINTR 窗口、IF 判定、模拟指令后清影子在 QEMU TCG 上由 `make test-x86` 的 `irq` 场景跑过；带影子进入与 `EVENTINJ`
  占用时的判定只有 host-test（guest 造不出这两种进入）；`EXITINTINFO` 重投与 AVIC 仍未测。

模型（线 + 控制器分层、钩子集合）不变。

**片 B2 补充（2026-12-02）**：vCPU 间 IPI（[片 B2 spec](../superpowers/specs/2026-12-02-hv042amd-b2-x2apic-ipi-design.md)）留在 arch 内部，
不经通用 virq 核心（规则 3：LAPIC 的 IPI 是 vCPU 本地控制器的行为）：发送方在目标 vLAPIC 上收下（IRR 原子置位），之后读目标状态——
BLOCKED 且 guest 能接收才 `sched_wake`，RUNNING 才 `cpu_arch_kick`，其余状态下一次进入前必经 flush。目标在 `do_hlt` 里 BLOCK 之后再查一次
IRR，兜住发送方读到 RUNNING 的竞争（x86 locked 指令是全屏障）。AMD 列的 `vcpu_arch_virq_raise`（设备线经 vIOAPIC）沿用这个顺序，片 D 落地。

**片 D 补充（2026-12-02）**：AMD 的共享线是每 VM 一个 vIOAPIC 的 24 个引脚（[片 D spec](../superpowers/specs/2026-12-02-hv042amd-d-vioapic-design.md)）。
`vm_arch_virq_route` 只判“可路由”（引脚 < 24，返回 vCPU0 作 VM 的句柄），目标由 `vcpu_arch_virq_raise` 按 RTE 定——逻辑目标可以
多个，与 ARM 一条 SPI 一个目标不同，钩子集合不变。电平线在 vIOAPIC 置 remote IRR，guest 的 EOI 经 vLAPIC 的 TMR 与 EOI 广播清它并
调 `virq_eoi`（线仍拉高就再投）；RTE 写成可接收时也经 `virq_eoi` 重采样（只对非直通线成立，AMD-Passthrough 时给核心加重采样入口）。
vIOAPIC 锁不跨通用核心调用，锁序仍是 virq → arch、不回 virq。

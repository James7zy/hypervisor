# HV-019/ARM：物理 SPI 直通（GICD 配置、HW=1 放置、IROUTER）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-236](https://linear.app/jamestam/issue/H-236)（父票 HV-019 / H-142）。依赖已合入的
> HV-042/ARM（LR 共享、IROUTER 路由）与 HV-019/通用（`ptdev.c`）。总体设计见
> [2026-11-29-hv019-ptdev-design.md](2026-11-29-hv019-ptdev-design.md)，通用层见
> [2026-12-01-hv019-ptdev-common-design.md](2026-12-01-hv019-ptdev-common-design.md)。
> 批次 HV-Interrupt-IO（时间盒至 2026-12-21）。

## 问题

通用表已能把物理号绑定到 virq 线，但 ARM 侧什么都没接：物理 GICD 不知道这条 SPI，物理中断到了
EL2 会被当成“意外中断”直接 deactivate；LR 只会放软件（HW=0）项；guest 改 IROUTER 不影响物理路由。

## 设计（本片）

- **两个新钩子**（通用 `ptdev.c` 调用，都在 `ptdev_lock` 内）：
  - `int vm_arch_ptdev_bind(m, phys, virt, level)`：arm64 只接受 SPI（32..1019，关掉通用层评审 M4），
    记下 `virt → phys`（vGIC 分发器影子 `pt_phys[]`），配置物理 GICD：Group 1、优先级 0xA0、
    `ICFGR` 电平/边沿、`IROUTER` 指向 `virt` 当前目标 vCPU 的 pCPU、使能。失败则 `ptdev_assign` 回滚。
  - `void vm_arch_ptdev_unbind(m, phys, virt)`：禁用物理 SPI（`ICENABLER`，等 `GICD_CTLR.RWP`
    清零），清 `pt_phys`，再在分发器上 deactivate（`ICACTIVER`，与 PE 无关）。这就是通用层评审 I3
    要求的“释放时静默物理源”；deactivate 防止“已确认、还在 `spi_pend` 里”的那次被放成软件 LR 后
    物理 SPI 永远停在 Active（关卡②评审 I1）。
- **物理到达**（`el2_irq_handler` 的兜底分支）：`ptdev_irq(intid)` 接管则只 priority-drop、保持
  物理 Active（同 vtimer，ADR-0001）；否则照旧 drop + deactivate。
- **HW=1 放置**：`vgic_flush` 取 SPI 时查 `pt_phys`，把 `vINTID | pINTID << 16` 交给
  `vgic_lr_place`；放置函数对 pINTID 非 0 的项编码 `HW=1 | pINTID`。guest 的 deactivate 经 LR 链接
  释放物理 SPI，所以 HW 项**不能也不需要**置 EOI 位（EOI 位与 pINTID 共用位）。
- **补槽加 UIE**：放不下且有 HW 项占槽时，除了给 SW 项置 EOI，还置 `ICH_HCR_EL2.UIE`（≤1 个 LR
  有效时要维护中断），否则三个 LR 全是 HW 项时剩余项永远等不到补槽；其余情况清 UIE（全 SW 时 EOI
  已够，Linux 下不多出维护中断）。剩余存在时三个 LR 全满（≥3 个有效），所以 UIE 不会空转。实现
  ADR-0033 决策 6 的“HW=1 改用 UIE”。
- **guest 改 IROUTER**：`vgic_post` 的 reroute 对直通线同时改物理 `IROUTER`，物理中断直接到新目标
  vCPU 的 pCPU（不改也能投到，只是多一次跨核 kick）。
- **`flags` 不带物理号**：ADR-0033 原写 “`flags` 带物理 INTID”。arch 在 bind 时已记下 `virt→phys`，
  reroute 也要这张表，所以 `vcpu_arch_virq_raise` 的 `flags` 继续为 0；ADR 加实现说明。
- **测试触发器**（只在 `svm_ptdev` 测试配置里编译，沿用 `svm_serror` 的先例）：Service VM 的测试
  HVC `0x8700FFFD`：op 0 = `ptdev_assign`，1 = `ptdev_release`，2 = 写物理 `GICD_ISPENDR`，
  3 = 读回物理状态（使能、Active、IROUTER 的 Aff0）。（HSM-006 起 op 0/1 由正式 hypercall
  `HC_PTDEV_ASSIGN`/`HC_PTDEV_RELEASE` 取代，钩子只留 op 2/3。）QEMU 的
  GIC 在 acknowledge 时清掉软件置的 pending 锁存，所以对空闲（未接线）的 SPI 100 每写一次就是一次
  真实的物理中断。

选用模式：沿用 Bridge（编译期钩子）与“纯放置函数 + 薄寄存器层”，不新增抽象。放弃在 common 里
存 `virt→phys`（会把 GIC 的 HW 链接概念带进通用层）。

```mermaid
sequenceDiagram
    participant S as Service VM（测试 HVC）
    participant P as ptdev（通用）
    participant A as arm64（bind / irq_handler / vgic_flush）
    participant G as GICD（物理）
    participant V as VM1 vCPU1
    S->>P: assign(VM1, 100 → 45, 电平)
    P->>A: vm_arch_ptdev_bind：pt_phys[45]=100
    A->>G: 组/优先级/ICFGR/IROUTER→vCPU1 的 pCPU/使能
    S->>G: ISPENDR(100)
    G->>A: 物理 IRQ 100 到 vCPU1 的 pCPU
    A->>P: ptdev_irq(100) → virq 45 拉高
    A->>A: priority-drop，物理保持 Active
    A->>V: vgic_flush：LR = HW | p100 | v45
    V->>G: guest EOI/deactivate 45 → 经 HW 链接 deactivate 100
```

## 不做（记为已知缺口）

以下各项在代码处都有 `ponytail:` 注释：

- guest 用 `ICPENDR` 清掉一条直通线的 pending：物理 SPI 保持 Active 直到 unbind（unbind 的
  `ICACTIVER` 会放开它）。
- 持有 HW LR 的 vCPU 被关掉（CPU_OFF / SYSTEM_OFF）：物理 SPI 停在 Active 直到 unbind。
- 物理 Active 的 SPI 由“确认它的 PE”之外的 PE 经 HW 链接 deactivate（改路由窗口）：QEMU 接受；
  RK3588 bring-up 时核对 GIC-600 行为。
- `GICD_IROUTER` 用平坦的 Aff0 = pCPU 号；RK3588 的簇拓扑要用真实 MPIDR。
- assign/release 的正式 hypercall（HSM-006）；RK3588 的 MPIDR 拓扑（现在 pCPU 号即 Aff0）。
- vtimer（HW=1）进分配器：它是 PPI，按 ADR-0033 决策 3 仍是 vCPU 本地行为，LR0 保持；HW 放置已经
  就绪，迁移的触发条件是 LR 压力（第 4 个 LR 被证明不够用）。

## 验收

- host：`vgic_lr_place_test` 覆盖 HW 编码、HW 项不置 EOI、剩余时 SW 项仍置 EOI；`ptdev_test` 覆盖
  bind 被拒时回滚、release 调 unbind。
- QEMU `irqinj`（`svm_ptdev` 配置）：VM1 把 45 路由到 vCPU1 并使能；Service VM assign(100→45, 电平)
  后触发两次，VM1 vCPU1 各收到一次（第二次证明 guest 的 deactivate 经 HW 链接释放了物理 SPI，否则
  它停在 Active、第二次永远不来）；第二次在 vCPU1 的处理函数里把 45 改路由到 vCPU0，第三次触发
  必须在 vCPU0 收到，且物理 IROUTER 已跟到 vCPU0 的 pCPU；每次 Service VM 读回的物理状态必须是
  “使能、非 Active”；release 后物理源被禁用、第四次触发不再投递。旧实现下第一次就收不到（物理中断
  被 EL2 吞掉）。
- `make host-test`、`make test`、`make test-linux`（连跑 3 次）全绿。

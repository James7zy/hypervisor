# HV-042/ARM 第一片：SGI 与 SPI 共用 LR1–LR3

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-226](https://linear.app/jamestam/issue/H-226)（父票 HV-042 / H-203）。模型见
> [ADR-0033](../../adr/0033-generic-virq-core.md)。批次 HV-Interrupt-IO（时间盒至 2026-12-21）。

## 问题

四个 LR 按固定角色划分：LR0 = vtimer（HW=1）、LR1 = 所有 SPI、LR2/LR3 = SGI。SPI 排在一个深度 2
的 `spi_q` 后面，第三条同时 pending 的 SPI 被丢弃（`drops` 计数）；而 SGI 空闲时 LR2/LR3 也借不给 SPI。

## 设计（本片）

- **SPI pending 改为位图**：`vcpu_arch.spi_pend[16]`（1024 位，按 INTID），`spi_lock` 保护。
  同号边沿天然合并，永不丢弃。`spi_q`（common 里的 GIC 形状结构）删除，`gic-terms` 豁免随之删除。
- **统一放置**：纯函数 `vgic_lr_place(lr, nlr, want, nwant, more)`（`vgic_lr_place.c`，由原 SGI
  放置函数推广，host 可测）。规则：已在某 LR 的同号 vINTID 只 OR Pending；否则放进空 LR；有剩余
  （或调用方还有更多）时给已占用的 LR 置 EOI，guest deactivate 时触发维护中断补槽；空 LR 写 0
  以清掉残留 EOI（防维护中断风暴，HV-019 前置阶段的教训）。
- **`vgic_flush(v)`**：只在 `v` 是本 pCPU 当前 vCPU 时工作（只有本 pCPU 写自己的活 LR）。
  在 `sgi_lock` 下取走 SGI 位、在 `spi_lock` 下取走已使能的 SPI 位（两把锁不嵌套），按 INTID
  从小到大（同优先级下 GIC 自己的裁决顺序：SGI 先于 SPI）放进 LR1–LR3，放不下的放回各自集合。
  取走与放回之间发布者新置的位留在集合里，下一次 flush 处理。
- 调用点：注入（本地）、kick、维护中断、GICD/GICR 使能、`vgic_restore`（resume/load）、自发 SGI。
  `vgic_spi_drain`、`vgic_reload_spi_lr`、`vgic_sgi_drain_vcpu`、`vgic_place_sgis` 四个入口合并为它。
- **LR0 不动**：vtimer 仍硬件转发到 LR0（ADR-0001）。
- 选用模式：沿用既有的“纯放置函数 + 薄的寄存器读写层”（同 `s2_table.c`、原 SGI 放置），不新增抽象。

```mermaid
flowchart LR
    P["发布者：vgic_inject_spi / vgic_sgi_trap"] -->|置位| S["spi_pend（spi_lock）/ sgi_pending（sgi_lock）"]
    P -->|远端则 kick| K["目标 pCPU：kick / 维护中断 / 使能 / resume"]
    K --> F["vgic_flush：分别取走 → vgic_lr_place(LR1..3) → 放回剩余"]
    S --> F
    F --> L["活 LR1–LR3 + 影子"]
```

## 不做（后续片）

- vtimer 进分配器（LR0 也参与分配）、按 `GICD_IROUTER` 路由到目标 vCPU、EOI 时回调 `virq_eoi`
  （电平重采样）、按 virq 去重并发的重复电平投递：HV-042/ARM 第二片。
- HW=1 的直通 SPI 放置：EOI 位与 pINTID 共用位，直通线需要改用 `ICH_HCR_EL2.UIE`；随 HV-019/ARM。
- 不同优先级：所有虚拟中断仍是 0xA0（H-179 记录的已知限制）。
- 关卡②评审记下的既有缺口（本片之前就有）：pending 但未使能的 SPI/SGI 会让 WFI 无法阻塞
  （vCPU 空转让出）；`GICD_CTLR`、`IGROUPR` 写不触发 flush；跨核的“使能”与“注入”之间没有屏障，
  理论上可能双方都没 flush（下一次 kick/resume 才补上）。
- `ICPENDR` 清除与 flush 的“取走—放回”交错时，被取走未放置的已使能项会被放回（清除失效一次）。
- `vgic_flush` 的 8 项上限路径没有自动化测试（需要 8 个以上同时 pending 且已使能的中断）。

## 验收

- host：`vgic_lr_place_test` 覆盖混合放置、补槽清 EOI、合并（含 active→active+pending）、
  全占用、`more` 保持 EOI、残留 EOI 清零。
- QEMU：`irqinj` 中 VM0 注入 40/41/42（VM1 未使能），VM1 屏蔽 IRQ 后使能三条 SPI 并给自己发
  SGI 1，再解除屏蔽：必须收到 3 条 SPI + 1 个 SGI（`IRQINJ VM1 irq 40/41/42 count=3 sgi1=1`）。
  旧实现下只收到 2 条 SPI。
- `make test`、`make test-linux`（连跑 3 次：IPI 与 console 都改走新路径）全绿。
- **可能的假阳性**：SGI 若在 SPI 使能之前就被送达，“四个都收到”也成立但没有同时 pending。场景在
  屏蔽 IRQ 的状态下完成使能与发 SGI，保证四个同时在 LR/集合里。

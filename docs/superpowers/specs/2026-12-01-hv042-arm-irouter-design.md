# HV-042/ARM 第二片：按 GICD_IROUTER 把 SPI 送到目标 vCPU

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-226](https://linear.app/jamestam/issue/H-226)（父票 HV-042 / H-203）。模型见
> [ADR-0033](../../adr/0033-generic-virq-core.md)。批次 HV-Interrupt-IO（时间盒至 2026-12-21）。
> 第一片：[2026-12-01-hv042-arm-lr-alloc-design.md](2026-12-01-hv042-arm-lr-alloc-design.md)。

## 问题

`vm_arch_virq_route` 对所有 SPI 都返回 vCPU0；guest 写的 `GICD_IROUTER` 只存进影子，没人读。
GICD 的使能（`ISENABLER`）和清除挂起（`ICPENDR`）也只看 vCPU0 的 pending 集合。guest 把中断
亲和到 vCPU1，中断仍然打到 vCPU0。

## 设计（本片）

- **路由读影子**：`vgicd_spi_target(m, intid)`（`vgic_v3_mmio.c`，影子的唯一主人）把
  `irouter[intid-32]` 解成 vCPU 下标。vCPU 的 `VMPIDR_EL2` 就是 `vcpu_idx`，所以
  `Aff3.Aff2.Aff1 == 0 且 Aff0 < VCPUS_PER_VM` → `vcpu[Aff0]`。`vm_arch_virq_route` 调它。
- **IRM=1（1-of-N）与不存在的亲和值都落到 vCPU0。** GIC 允许 1-of-N 由实现挑选；不存在的 PE
  按规范应留在分发器里不投递，但本工程的 pending 集合是按 vCPU 的，没有“分发器级”位置，落到
  vCPU0 至少不丢。读取不加锁：64 位对齐读，单拷贝原子。
- **改路由时搬走 pending**：guest 写 IROUTER 后，其他 vCPU 集合里还没进 LR 的该 SPI 被取走并
  投到新目标（GIC 语义：pending 的中断跟随新路由；已 active 的留在原 PE 完成）。搬移在
  `vgic_mmio_lock` 之外做（沿用 `vgic_post` 延后执行的做法），因为投递会 kick。
- **使能/清除覆盖所有 vCPU**：`ISENABLER` 后对每个有 pending SPI 且不是 OFF 的 vCPU flush 或
  kick；`ICPENDR` 从每个 vCPU 的集合里清除。
- `stats.line` 的计数从 `vgic_inject_spi` 移到 `vcpu_arch_virq_raise`，搬移不重复计数。
- 选用模式：沿用既有的“MMIO 影子 + 延后动作（`vgic_post`）”，不新增抽象；放弃在 common 里缓存
  路由（ADR-0033：路由归 arch）。

```mermaid
sequenceDiagram
    participant G as VM1 vCPU0
    participant D as vGICD 影子
    participant S as Service VM
    participant C as virq 核心
    participant T as VM1 vCPU1
    G->>D: IROUTER[43] = Aff0 1
    S->>C: HC_VM_INJECT_IRQ(1, 43)
    C->>D: vm_arch_virq_route → vgicd_spi_target
    C->>T: vcpu_arch_virq_raise（置 spi_pend，kick）
    G->>D: IROUTER[44] = Aff0 1（44 已挂在 vCPU0）
    D-->>T: post：从 vCPU0 取走 44 → 投到 vCPU1
    G->>D: ISENABLER（43、44）
    D-->>T: post：flush / kick 每个有 pending 的 vCPU
```

## 不做

- 路由到 OFF 的 vCPU：pending 会在它 CPU_ON 时被 `vgic_init` 清掉（Linux 只路由到在线 CPU）。已由 [OFF pending 一片](2026-12-11-arm-vgic-off-pending.md) 补上：pending 保留到 CPU_ON。
- 改路由时已在旧 vCPU LR 里的 SPI（pending 或 active）留在原处完成；若旧 vCPU 随后 CPU_OFF，
  下一次 CPU_ON 的 `vgic_init` 会清掉它（电平线会停在 asserted、再也收不到 EOI）。没有 guest CPU
  热插拔时不会发生；代码处有 `ponytail:` 注释，触发条件是热插拔或 RK3588 bring-up。（关卡②评审 I1）
- `ISENABLER` 刷新所有 vCPU 的路径没有专门测试：pending 未使能时 WFI 不阻塞，vCPU1 每次 resume
  都会 flush，旧的“只刷 vCPU0”也能通过本场景。（关卡②评审 M1）已由 [ISENABLER 唤醒用例一片](2026-12-13-arm-vgic-isenabler-wake-test.md) 补上。
- 两个 vCPU 并发写同一条 IROUTER 时，pending 位可能留在已不被指向的 vCPU 上（仍会在那里送达，
  不丢）。（关卡②评审 M4）
- IRM=1 的负载均衡；不存在的亲和值按规范“不投递”。
- EOI → `virq_eoi` 电平重采样：随 H-228；vtimer 进分配器：随 H-236（见 H-226 评论的范围决策）。

## 验收

- QEMU `irqinj`：VM1 先启动 vCPU1，把 43 路由到 vCPU1；Service VM 注入 40/41/42/43/44
  （44 此时仍路由到 vCPU0）；VM1 在使能前把 44 改路由到 vCPU1。vCPU0 必须收到 40/41/42 + SGI 1，
  vCPU1 必须收到 43、44，任何一方收到别人的中断即失败。旧实现下 43 打到 vCPU0
  （`FAIL unexpected intid`）。
- `make host-test`、`make test`、`make test-linux`（连跑 3 次）全绿。

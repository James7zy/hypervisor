# HV-018a：注入路径遵守 guest 的 GIC enable/group 状态

> **Status:** 设计（关卡①）。日期：2026-11-29。归属
> [H-136](https://linear.app/jamestam/issue/H-136/hv-018-maintenance-中断处理)（HV-018
> 的剩余缺口之一）。前置：HV-017 注入路径、HV-025b io_req 转发、H-179 的
> BLOCKED_IO 修复。

## 问题

我们的 vGIC 把 guest 的 GICD/GICR 当成影子：注入时直接把 INTID 写进 LR，**从不
检查 guest 的 enable/group 位**。因此：

- guest 写 `GICR_ICENABLER0` 屏蔽某个 SGI 后，已 pending 的 SGI 仍会被注入并在
  EL1 取走——违反架构的「禁止的中断不投递，保持 pending，重新 enable 后投递」。
- SPIs 同理（`GICD_ICENABLER`）；Linux 在驱动 disable 路径会看到不该来的中断。

这是 HV-018（maintenance/回收）在固定 LR 模型下的真实缺口：没有「回收未投递的
LR」，也没有「enable 后补投递」。

## 目标

注入前按目标 vCPU 的影子状态过滤；被屏蔽的中断**保留 pending 状态**，guest
重新 enable 时补投递。

| 来源 | 过滤依据 | pending 保存处 | 补投递时机 |
|---|---|---|---|
| SGI（0–15） | 目标 vCPU 的 `GICR_IGROUPR0` bit + `GICR_ISENABLER0` bit | 既有 `vcpu->arch.sgi_pending` 位图 | `GICR_ISENABLER0` 写（当前 vCPU） |
| SPI（32+） | 目标 VM 的 `GICD_IGROUPR` + `GICD_ISENABLER` | 新增 `vcpu->arch.spi_pending`（单个 INTID + 标志） | `GICD_ISENABLER` 写（VM 的 vCPU0） |
| PPI 27（vtimer） | 不变：HW=1 链接随物理线；guest 关 PPI 时物理线也已关 | — | — |

## 设计

- `vgic_v3_mmio.c` 增加查询 `bool vgicv3_deliverable(u32 vmid, u32 vcpu, u32 intid)`：
  - `intid < 32`：查该 vCPU 的 GICR 影子（group1 位 + enable 位）；
  - `intid >= 32`：查该 VM 的 GICD 影子（group1 + enable）。
- SGI 放置（`vgic_place_sgis` 前）：drain 时跳过不可投递的位，**保留在
  `sgi_pending`**（不丢）。
- SPI 注入（`vgic_inject_spi`）：不可投递时置 `spi_pending`（记录 INTID），不写 LR。
- 补投递：
  - `GICR_ISENABLER0` 写且命中某个 pending SGI → 对当前 vCPU 调
    `vgic_sgi_drain_vcpu`；
  - `GICD_ISENABLER` 写且命中 `spi_pending` → 对目标 vCPU0 重新
    `vgic_inject_spi`。
- 单一 SPI pending 槽：console 字节由 vuart FIFO 保证不丢；同 INTID 合并符合
  设备语义。多于一个 SPI 来源时再扩成位图（触发条件写进注释）。

## 非目标

- 不实现完整的 GICR/GICD 掩码硬件语义（priority/active 组合）；只做
  enable + group 这两条决定「是否允许投递」的位。
- 不改 vtimer 的 HW=1 链接路径。
- 不做 LR 回收/重平衡（固定 LR 模型下不需要）。

## 测试

- host：`vgic` 的纯逻辑部分（若过滤函数做成 arch-neutral 的位查询，可 host 测；
  否则由 QEMU 场景覆盖）。
- `make test`：扩展 `irqinj` 场景：
  1. VM0 注入 SPI 40，VM1 **先不 enable** → 等 200 ms，断言 `got == 0`；
  2. VM1 写 `GICD_ISENABLER` enable 40 → 断言收到且计数为 1（补投递证明）。
  3. SGI：vspi 场景已覆盖 IPI；在其 guest 里加「disable SGI → 发送 → 断言未取 →
     re-enable → 取到」子步骤，或放进 irqinj 的 VM1（自查 IPI）。
- Linux gate：回归 3 次（console SPI 的 enable 窗口现在会保留 pending）。

## 风险

- `spi_pending` 是 per-vCPU 单槽：两个不同 SPI 同时被屏蔽时后者覆盖前者。当前
  只有 console 一个 SPI 来源；触发条件 = 第二个 SPI 设备（PTDEV/HSM-006）。
- 补投递在 MMIO trap 的 EL2 上下文里执行；目标可能是当前 vCPU（本核）或远程
  （vCPU0 固定，可能不在本核）——走既有 `vgic_inject_spi` 的远程路径。

## 关卡①复核修订（2026-11-29）

复核结论：方向成立，但原设计有锁序死锁与测试假通过，按下面修正后实施。

1. **过滤查询必须无锁**。影子是 `vgic_v3_mmio.c` 里 `g_vgicd/g_vgicr` 的普通
   u32，只在 `vgic_mmio_lock` 下写。查询用 relaxed 原子读（对齐 u32 不会撕裂），
   并声明为**建议性过滤**：读到旧值最多多投递一次，不会丢（pending 位保留）。
   否则 `vgic_inject_spi` 里再取 `vgic_mmio_lock` 会自死锁；drain（持 `sgi_lock`）
   取 `vgic_mmio_lock` 会与 enable 路径（持 `vgic_mmio_lock`）ABBA。
2. **补投递移到解锁之后**。`spinlock.h` 禁止持 MMIO 锁做跨核 kick：GICD/GICR 的
   写处理只记录“需要补投递的 INTID”，`spin_unlock` 之后在 trap 上下文执行
   `vgic_inject_spi`/drain。SGI 若属于非当前 vCPU 的 GICR frame，改为 kick 其
   所属 pCPU 由该核 drain（沿用既有 kick 分支），不在本核越权写。
3. **group 检查纳入**：`GICD_CTLR` bit0（本模型无 DS，按 EnableGrp1 解释）与
   `ICH_VMCR_EL2.VENG1`；`irqinj` 的 `w32(GICD,1)` 与之匹配。
4. **ICPENDR 纳入**：`GICR_ICPENDR0`/`GICD_ICPENDR` 命中时清除对应的
   `sgi_pending`/`spi_pending`（在 MMIO 锁内改位图；drain 不取 mmio 锁，无 ABBA）。
5. **PPI 27 的说法撤回**：当前代码只在 early-VENG1 路径关物理 PPI；
   `GICR_ICENABLER0` 只清影子。本片不改 vtimer 的 HW=1 路径，PPI 的物理线开关
   留作已知缺口（触发条件：guest 关 PPI 后仍收到 vtimer 的报告）。
6. **spi_pending 单槽的第二个来源**：`HC_VM_INJECT_IRQ` 也会注入任意 SPI。
   单槽下两个不同 INTID 同时被屏蔽会覆盖；接受并记录，扩成位图的触发条件 =
   第二个被屏蔽的 SPI 来源。
7. **测试改为显式握手**（消除 200 ms 竞态）：
   VM1 先只使能 group、不使能 40，打印 `IRQINJ VM1 masked`；runner 发 `i`；
   VM0 注入并（延迟后）打印 `inject ok`；runner 发 `e`；VM1 收到 `e` 时断言
   `got == 0`（未投递），再写 `GICD_ISENABLER`，等 IRQ，打印 `count=1`。
   修复前该测试会在 `e` 处看到 got==1 而失败。
8. **SGI 自查子测试不进 irqinj**：vspi 已覆盖 IPI；SGI 的 enable 过滤由既有 vspi
   场景回归（SGI 默认使能，行为不变），另在 host 侧覆盖纯过滤函数的位判断。

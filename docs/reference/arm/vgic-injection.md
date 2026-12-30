# vGIC 中断注入与跨核交付

注入是把虚拟中断写进本 pCPU 的 `ICH_LR<n>_EL2`，由硬件虚拟 CPU 接口呈现给 guest。
但**远程目标不能直接写本核 LR**：需要先发布目标 vCPU 的影子状态，再通知其所属 pCPU。

源码入口：

- `hypervisor/arch/arm64/vgic/vgic.c`：四种注入、SPI 远程交付、save/restore。
- `hypervisor/arch/arm64/vgic/vgic_sgi.c`：guest IPI 解析与 pending bitmap。
- `hypervisor/arch/arm64/irq/irq_handler.c`：物理 IRQ 分发。
- `hypervisor/arch/arm64/guest/vm.c`：virq 钩子 `vm_arch_virq_route()` / `vcpu_arch_virq_raise()` 的 arm64 实现。
- `hypervisor/dm/console.c` / `vuart.c`：控制台 RX 仲裁与虚拟设备状态。

## 1. LR 与状态归属

一条 LR 描述符的关键字段（定义在 `vgic/vgic.h`）：

| 字段 | 位 | 含义 |
| --- | --- | --- |
| State | [63:62] | `0b01` = Pending |
| HW | [61] | 0 = 软件注入；1 = 链接物理 INTID |
| Group1 | [60] | Group 1 |
| Priority | [55:48] | 虚拟优先级 |
| pINTID | [44:32] | HW=1 时关联的物理 INTID |
| vINTID | [31:0] | guest 看到的 INTID |

影子位于 **`vcpu->arch.ich_lr[4]`**，定义在 `arch/arm64/include/arch/vm.h`。影子不是硬件 LR
的持续镜像：guest 消费中断会改变 live LR，内存不自动回写；只有本 pCPU 写自己的 live LR，远端
发布者只改 pending 集合，从不碰影子。

分配（HV-042/ARM 第一片，2026-12-01）：**LR0 = timer**；**LR1–LR3 由 SGI 与 SPI 共用**。待投的
SGI 在 `sgi_pending`，待投的 SPI 在 `spi_pend[16]`（1024 位），都由这个 vCPU 自己的 `spi_lock` 保护
（2026-12-29 前 SGI 用一把全局锁，见[SGI 的锁](../../superpowers/specs/2026-12-30-sgi-lock-per-vcpu.md)）；
二者都是集合，同号边沿合并，不会丢。`vgic_flush` 按 INTID 从小到大放进空 LR（见第 2、4 节）。

**直通 SPI（HV-019/ARM）**：`vm_arch_ptdev_bind` 在分发器影子里记 `pt_phys[virt] = phys`（2026-12-24 补：经 `vgicd_spi_bind`）。flush
取到这条线时交给 `vgic_lr_place` 的是 `VGIC_LR_WANT(virt, phys)`，放进去的是 `HW=1 | pINTID`：
guest 的 deactivate 经 LR 链接直接 deactivate 物理 SPI，EL2 对它只做 priority-drop（同 vtimer，
ADR-0001）。HW 项不置 EOI（EOI 位是 pINTID 的一部分）；有放不下的项时 flush 另置
`ICH_HCR_EL2.UIE`，无剩余时清掉。guest 改这条线的 IROUTER 时，物理 IROUTER 跟着改到新目标
vCPU 的 pCPU。

> 2026-12-24 补：HW=1 的 LR 从不写成 Pending+Active。同一个 vINTID 在它的 HW 槽 Active 时又来一次 pend（PMU 的 PPI 被 guest 手动 pend，或直通 SPI 在 ICACTIVER 竞争里再次触发），flush 把它记到物理 INTID 的 pending 上，guest 停用之后物理中断再触发（[报告](../../reports/2026-12-24-arm-vgic-hw-lr-state.md)）。

> 2026-12-25 补：HW=1 的直通 SPI 项可能比它的绑定活得久（Service VM 在 VM 运行时释放这条线）。EL2 按 LR 的 pINTID 代做的物理动作（DIR 陷入的 `gic_deactivate`、ICACTIVER / ICPENDR 清掉 HW 副本、CPU_OFF、HW 副本 Active 时交给物理 pending）都经 `vgicd_spi_hw`，在 `pt_lock` 下核对 `pt_phys[vINTID] == pINTID` 才动硬件。每次释放让 VM 的 `pt_gen` 加 1；`vgic_flush` 开头（`pt_check`）发现它变了，就把 LR1..3 里绑定已变的 HW 项改成软件副本（`vgic_lr_unlink`：保留 Active，丢掉 Pending、HW 位和 pINTID，只有 Pending 的整项清掉），再记下 `pt_seen`；没变时只多一次 acquire 读和比较。线给另一个 VM 之前要等这次确认（`ptdev.c` 的 `drained`，见[报告](../../reports/2026-12-25-arm-pt-lr-withdraw.md)）。2026-12-28 补：EL2 代发 DIR 之后先 `isb; dsb ish`，再 `vgic_flush`，否则可能在停用还没完成时就记下 `pt_seen`；guest 自己的停用由陷入入口的 `dsb nsh` 覆盖（[spec](../../superpowers/specs/2026-12-28-passthrough-release-gaps.md)）。

> 2026-12-24 补：物理 IROUTER 跟着改时，先 `gic_spi_disable`（ICENABLER，等 RWP），写完再 `gic_spi_enable`（2026-12-29 改：经 `spi_rearm`，目标不是当前 vCPU 时等它换入）：GIC-600 勘误 1494863（只有搜索摘要）说写已使能 SPI 的 IROUTER 可能卡住，Linux 也是先 mask 再写。物理一侧的 bind、unbind（`vgicd_spi_bind`：按此刻的 IROUTER 配置、使能、记 `pt_phys`；`vgicd_spi_unbind`：清 `pt_phys`、关线）和这一段整段在同一把叶子锁（`vgic_v3_mmio.c` 的 `pt_lock`）下（2026-12-25 补：guest 写 `ISPENDR` / `ICPENDR` 时，绑定了直通线的位在这把锁下再读一次绑定并操作物理线，逐位取放，软件 SPI 和 word 0 不取锁，`ICPENDR` 在 `vgic_lock` 之内取；见[spec](../../superpowers/specs/2026-12-25-arm-pt-spi-owner.md)），EL2 按 HW 项代做的物理动作也在这把锁下核对绑定（2026-12-25 补，`vgicd_spi_hw`，见上一条），改路由落不到它们的两步之间，所以不会重新打开已释放的线，bind 也不会用中途改掉的路由。目标 vCPU 没变的 IROUTER 写不算改路由，不碰硬件，也不搬 pending 集合（`irouter_write`）。guest 改路由后在另一个 PE 上失活，是规范允许的（IHI 0069G §4.1.1）。见[改路由报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)。

```mermaid
sequenceDiagram
    participant G as 物理 GICD
    participant E as el2_irq_handler
    participant P as ptdev（通用）
    participant F as vgic_flush
    participant V as guest
    G->>E: SPI phys（路由到目标 vCPU 的 pCPU）
    E->>P: ptdev_irq(phys) → virq 线拉高 → spi_pend
    E->>G: 只 priority-drop，物理保持 Active
    F->>V: LR = HW | pINTID | vINTID
    V->>G: EOI/deactivate 经 HW 链接释放物理 SPI
```

## 2. 四种注入

| 函数 | LR | HW | 当前用途 |
| --- | --- | --- | --- |
| `vgic_inject_sw(v, vintid, prio)` | LR0 | 0 | secondary 启动早期的 timer 回退路径 |
| `vgic_inject_hw(v, vintid, pintid, prio)` | LR0 | 1 | guest vGIC 已启用后的 timer PPI 27 |
| `vgic_inject_spi(target, intid)` | LR1–LR3 | 0 | 置 `spi_pend`；本核目标立即 `vgic_flush`；远程目标是它的 pCPU 的当前 vCPU 才 kick（`vgic_kick`，2026-12-29 改），BLOCKED 的由 `sched_wake` 唤醒。优先级取 guest 设置的值（`vgic_prio`，见下） |
| `vgic_flush(v)` | LR1–LR3 | 0 | 从 `sgi_pending` 与 `spi_pend` 取已使能的项，用纯函数 `vgic_lr_place` 按优先级从高到低放进空 LR（已在 LR 的同号只 OR pending——2026-12-24 起有例外：Active 的 HW 槽不合并，挡回来的 pend 交给它的物理 INTID；软件 Pending 槽遇到 PMU 溢出换成 HW 槽，见[报告](../../reports/2026-12-24-arm-vgic-hw-lr-state.md)；没有空槽时挤出更低优先级的 pending 槽，被挤出的 HW 项带着 pINTID 放回 pending 集合）；放不下的和被挤出的放回集合，已占用的 LR 置 EOI，guest deactivate 触发维护 PPI 25 再 flush。只在 `v` 是本核当前 vCPU 时生效 |

sw/hw 路径写**当前核**的 LR0，调用方必须保证目标在本核。

LR 里的优先级由 `vgic_prio(v, intid)` 给出：SGI/PPI 取该 vCPU 重分发器的 `IPRIORITYR`，SPI 取分发器的 `IPRIORITYR`，LPI 取缓存的属性表配置字节的 [7:2]，都截到虚拟接口实现的优先级位数（`ICH_VTR_EL2.PRIbits`）。`IPRIORITYR` 可按字节或按字读写；复位值是 0xA0，从不设优先级的 guest 与固定 0xA0 时一样。写 `IPRIORITYR` 后，或 ITS `INV`/`INVALL` 重新载入 LPI 配置、`MOVI` 移动 LPI 后（对全部非 OFF 的 vCPU，[spec](../../superpowers/specs/2026-12-12-arm-vits-inv-reprio.md)），相关 vCPU 做一次 flush（`vgic_vm_reprio`），flush 把还只 pending 的 LR 槽的优先级换成当前值（active 的槽不改）；[spec](../../superpowers/specs/2026-12-12-arm-vgic-reprio.md)。`vgic_flush` 一次最多取 8 个：在所有可投递的 SGI、PPI、SPI、LPI 里取优先级最高的 8 个（同优先级按 SGI→SPI→LPI、编号从小到大；纯函数 `vgic_want_keep`，[spec](../../superpowers/specs/2026-12-12-arm-vgic-take-by-prio.md)），按优先级从高到低占槽；LR 都被占用时，新到的中断挤出优先级比它低、guest 还没取走（只 pending）的槽里优先级最低的那个，被挤出的放回 pending 集合，等 EOI 维护中断（表里有 HW 槽时是下溢维护中断）触发的 flush 再放进来；active 的槽属于 guest 正在处理的中断，不挤（[spec](../../superpowers/specs/2026-12-12-arm-vgic-lr-evict.md)）。

虚拟 `GICD_CTLR` 的 ARE 和 DS 都读 1、写忽略（与 KVM 一致）：guest 只看到一个安全状态，所以 Linux 写进分发器的优先级和它用的 PMR 是同一套不移位的值，pseudo-NMI 的屏蔽才成立（`make test-linux` 让 VM0、VM1 开 pseudo-NMI，检查关中断忙等时 NMI 照样送达）。Group 0 不模拟，两个使能位都当作 Group 1 的使能（`shortcut:`）。打开 `GICD_CTLR` 的使能位、把 `GICD_IGROUPR`/`GICR_IGROUPR0` 的位改成 Group 1，和 `ISENABLER` 一样，当场投递因此变得可投递的 pending（[spec](../../superpowers/specs/2026-12-13-arm-group-write-drain.md)）；反过来，`ICENABLER`、改回 Group 0、关闭 `GICD_CTLR` 让已列入 LR、仍只是 pending 的软件中断由 `vgic_flush` 撤回 pending 集合，不再被 guest 取到（HW 链接的 LR 不撤回，[spec](../../superpowers/specs/2026-12-13-arm-disable-retracts.md)）。

arch 外的注入都经通用 virq 核心（ADR-0033）：
`vuart_rx → virq_pulse(vm, vuart_irq, VIRQ_SRC_VUART) → vcpu_arch_virq_raise → vgic_inject_spi`；
`HC_VM_IRQLINE`（ADR-0034）以 `VIRQ_SRC_DM` 拉低、拉高或脉冲；arm64 上 virq 号就是 SPI 号。
**io_req upcall（HSM-007/ARM）**：用户 VM 的 MMIO 请求发布到 io_req 页、vCPU 转入 BLOCKED_IO 后，
`mmio_forward` 调 `vm_service_upcall()`，以 `VIRQ_SRC_HV` 脉冲 Service VM 配置的 `upcall_irq`
（`BOARD_HSM_UPCALL_IRQ` = 96，启动时由 hypervisor 认领）。HSM 的消费者线程被它唤醒后，或自己处理（内核
模式，测试用），或经 `IO_REQ_ATTACH` / `IO_REQ_WAIT` / `IO_REQ_COMPLETE` 交给用户态 DM（HSM-007/通用）。

**路由（HV-042/ARM 第二片）**：`vm_arch_virq_route` 调 `vgicd_spi_target`，读分发器影子里
guest 写的 `GICD_IROUTER`。vCPU 的 `VMPIDR_EL2` 就是 `vcpu_idx`，所以 Aff3.Aff2.Aff1 为 0
且 Aff0 小于 `VCPUS_PER_VM` 时送到 `vcpu[Aff0]`；IRM=1 与不存在的亲和值落到 vCPU0
（pending 集合按 vCPU 存，没有分发器级的停放处）。分发器写的配套动作都在 `vgic_lock`
之外经 `vgic_post` 执行（2026-12-28 起，`IROUTER` 搬待决集合这一步例外，在锁内）：

| guest 写 | 动作 |
|----------|------|
| `IROUTER[n]` | 其他 vCPU 集合里还没进 LR 的 `n` 取走、放进新目标的集合（`vgic_spi_follow`，与写路由在同一段 `vgic_lock` 内；放锁后 `vgic_spi_notify`）；已在 LR 的留在原 vCPU 完成（原 vCPU 若先 CPU_OFF，由 `vgic_cpu_off` 转交）。2026-12-24 补：只在目标 vCPU 变了时；直通 SPI 的物理路由在关着这条线时改（见上） |
| `ISENABLER` | 每个有 pending SPI 且不是 OFF 的 vCPU：本核当前则 flush，别的 pCPU 的当前 vCPU 则 kick，都不是的等换入（2026-12-29 改） |
| `ISPENDR` | SPI 32..1019（不含第 0 字，它在 ARE 下是 RES0）按路由投到目标 vCPU 的集合，与外设来的 SPI 同一条路；未使能的先留在集合里，使能后再送。直通 SPI 改为在物理分发器上置 pending（`gic_spi_set_pending`），由 EL2 照常 ack 后以 HW 链接注入 |
| `ICPENDR` | 从每个 vCPU 的集合里清除；直通 SPI 还要在物理分发器上清掉未 ack 的 pending，且若集合里确有一份被丢弃的副本（EL2 已 ack），再 deactivate 物理 SPI（2026-12-29 补：先关线，之后由 `spi_rearm` 打开或扣住，见第 4 节的屏障规则）；软件电平线在集合里被清掉时，和 LR 里完成一样报告重采样（`virq_eoi`），线仍拉高就重新 pending；已在 LR 里的副本也清掉 pending（`vgic_lr_clear_vcpu`，见下） |
| `ICACTIVER` | 清掉 LR 里副本的 active（`vgic_lr_clear_vcpu`） |
| `ISACTIVER` | 路由到写者自己、且不是直通的 SPI，在它的 live LR 里置 Active（`vgic_activate`）；其余忽略（`shortcut:`） |

读 `ISPENDR`/`ICPENDR` 和 `ISACTIVER`/`ICACTIVER` 时，`vgic_spi_state` 从中断实际所在的位置汇总，不再读 guest 写入的影子：

- pending：各 vCPU 的 pending 集合、各 LR 的 pending 位，以及直通 SPI 在物理侧还没被 ack 的 pending；
- active：各 LR 的 active 位；
- 当前 vCPU 读它的 live LR，其它 vCPU 读它们上次保存的 LR。这次读还会让那些不是 OFF 的 vCPU 冲刷一次（`state_asked`，经 `vgic_post_flush` 踢它们的 pCPU），把 LR1..LR3 重新保存（LR0 的 vtimer 仍是上次换下时的，`shortcut:`）。所以单次读可能晚一步，但轮询的 guest 在一次踢之后就能看到（Linux 的 `synchronize_irq` 就这样轮询 `ISACTIVER`；[状态读取同步一片](../../superpowers/specs/2026-12-13-arm-vgic-state-read-sync.md)）。GICR SGI 帧的这四个寄存器同理，只踢帧所属的 vCPU。

GICR SGI 帧的第 0 字（SGI/PPI）同理，由 `vgic_ppi_state` 汇总：pending 是还在排队的 SGI（`sgi_pending`）加 LR0..LR3 的 pending 位，再加 `timer_ppi_pend` 为真时的第 27 位（LR0 是 Active 的 HW 槽时手工 pend 的 vtimer，[读回一片](../../superpowers/specs/2026-12-13-arm-vtimer-pend-readback.md)），active 是 LR0..LR3 的 active 位。写 `GICR_ISPENDR0` 会像发送一样把 SGI 放进队列：目标 vCPU 不是 OFF 时，经 `drain` 送达。PPI 位走同一个队列（`sgi_pending` 的第 16..31 位），只有 vtimer PPI 例外：它只放在 LR0，本 vCPU 自己帧上的 `ISPENDR0`/`ICPENDR0` 由 `vgic_vtimer_set_pending` 直接改 LR0；LR0 是 Active 的 HW 槽时改的是物理 PPI 27 的 pending（[vtimer ISPENDR 一片](../../superpowers/specs/2026-12-13-arm-vgic-vtimer-ispendr.md)），同时记在 `timer_ppi_pend` 里，`vgic_restore` 按它把物理 pending 放回给这个 vCPU、对别的 vCPU 清掉（[随 vCPU 换下、换回一片](../../superpowers/specs/2026-12-13-arm-vtimer-pend-switch.md)）；LR0 是只 pending 的 HW 槽时，`ICPENDR0` 把它置 Invalid 并 `gic_deactivate` 物理 PPI 27（[撤销已列入的 vtimer 一片](../../superpowers/specs/2026-12-13-arm-vgic-vtimer-icpendr-hw.md)）。别的 vCPU 的帧上仍然忽略（`shortcut:`）。`GICR_ICPENDR0`/`ICACTIVER0` 除了清队列，也清该 vCPU LR 里的副本（LR1..LR3）；2026-12-28 补：vtimer 在 LR0，`ICACTIVER0` 的第 27 位在写自己的帧时由 `vgic_vtimer_clear_active` 清掉 LR0 的 Active，HW 链接的再停用物理 PPI 27，pending 不动（[spec](../../superpowers/specs/2026-12-28-irq-lifecycle-leftovers.md) P2）；`GICR_ISACTIVER0` 只在写自己的帧时生效，与 `GICD_ISACTIVER` 一样置 Active。

`vgic_lr_clear_vcpu` 持 `vgic_lock` 处理一个 vCPU 的 LR1..LR3：当前 vCPU 改 live LR；不是任何 pCPU 当前 vCPU 的，逐槽 compare-and-swap 保存的 LR；当前 vCPU 改过的槽同时写回保存的 LR（和 `vgic_flush` 一样）：BLOCKED 或被暂停的当前 vCPU 已经保存过，它的 pCPU 换走时不会再保存一次（2026-12-28 补：确认暂停之后它不再是当前 vCPU）。其它 pCPU 的当前 vCPU 只能由那个 pCPU 改：清除按位记进它的 `lr_clr`，post 阶段 kick 那个 pCPU，由 kick 处理或这个 vCPU 下次 `vgic_restore` 调 `vgic_lr_clear_asked` 在 live LR 上执行（[远程清除一片](../../superpowers/specs/2026-12-13-arm-vgic-remote-lr-clear.md)）。清空的 HW 槽立刻 deactivate 它的物理 SPI；清空的软件电平线在锁外 `virq_eoi` 重采样，有槽空出时锁外 `vgic_vm_refill`。

2026-12-27 补：~~逐槽 compare-and-swap 保存的 LR~~ 对任何别的 vCPU（换出的也是）都只记 `lr_clr`，列表只由它自己的 pCPU 写。ICPENDR 先记 `lr_clr`，再清待决集合，都在 `vgic_lock` 内。副本离开 LR 时按记录丢掉，但记录留着，供同一中断的另一份副本用；`vgic_flush` 不取记录未执行的 SPI。记录在 kick、换入、阻塞、CPU_OFF 开头执行，或被新的 raise 撤回，或由 `vgic_init` 清空（[清除之后仍投递](../../superpowers/specs/2026-12-27-vgic-late-clear.md)）。

```mermaid
sequenceDiagram
    participant G as guest vCPU0
    participant D as vgic_v3_mmio（影子）
    participant P as vgic_post_run
    participant A as 旧目标 vCPU
    participant B as 新目标 vCPU
    G->>D: 写 IROUTER[n]（以下到放锁，持 VM 的 vgic_lock）
    D->>A: vgic_spi_follow(n)：从集合取走
    D->>B: 取到了就放进集合
    D-->>P: post.moved、post.reroute（放锁后）
    P->>B: vgic_spi_notify：本核 flush / 远端 kick，唤醒
```

2026-12-28 补：图里 D 的各步原先有两步在放锁之后做，中间来的 ICPENDR 清不到手里的副本。CPU_OFF 和迟到的 raise（`off_move`）也用 `vgic_spi_follow`，
因此调 `vgic_inject_spi` 时不得持 `vgic_lock`、`pt_lock` 或 `spi_lock`。见[SPI 转交的缺口](../../superpowers/specs/2026-12-28-spi-handover-gaps.md)。
同日补：迟到的 raise 不只看 `lr_off`，目标是 `VCPU_OFF` 就转交。从未上线的 vCPU `lr_off` 为假，SPI 会留在没人看的集合里（[lpi-passthrough-model](../../superpowers/specs/2026-12-28-lpi-passthrough-model.md) F3）。

`stats.line` 在 `vcpu_arch_virq_raise` 计数，搬移不算新注入。

## 3. timer：为什么 HW 转发只 drop，不 deactivate

电平触发的 PPI 27 在 guest 处理定时器前可能一直拉高。若 EL2 过早 deactivate，
它会立即重新 pending，使 guest 得不到处理机会。

稳态路径用 `vgic_inject_hw(..., 27, 27, vgic_prio(v, 27))`，EL2 **只做 priority-drop**，保持
物理 Active。guest 对虚拟 IRQ 的 deactivate 经 LR 的 HW 链接释放物理中断。
这是 [ADR-0001](../../adr/0001-vtimer-hardware-forwarding.md) 的核心约束。

guest 的 group 1 关着（`ICH_VMCR_EL2.VENG1 == 0`）时也一样：中断等在 LR0，物理 PPI 停在 Active，不会风暴；
guest 打开 group 后自己应答、停用。`ICC_IGRPEN1_EL1` 不陷入，EL2 不知道它何时打开，所以不能靠软件注入加屏蔽
（2026-12-28 之前的做法，时钟从此不来，见 [spec](../../superpowers/specs/2026-12-28-vtimer-group-off.md)）。

物理 PPI 27 的屏蔽只跟随 guest 的使能位，记在 vCPU 上（`timer_ppi_masked`，`vgic_vtimer_mask`）：复位后和
guest 写 `GICR_ICENABLER0` 后为屏蔽，定时器照样触发，线保持拉高，等 `ISENABLER0` 解除屏蔽才送达
（[spec](../../superpowers/specs/2026-12-13-arm-vtimer-disable.md)）；fresh load 按使能位重算。
`vgic_restore` 按切入 vCPU 自己的值写物理 enable（按 pCPU 缓存，状态不变时不写），共享 pCPU 的其它 vCPU 不受影响。
只有写自己的帧才立即屏蔽物理 PPI；写别的 vCPU 的帧只记在那个 vCPU 上，等它下一次切入时由
`vgic_restore` 套用——那个 pCPU 上此刻可能正跑着别的 VM 的 vCPU。定时器 PPI 到来时，
handler 先看当前 vCPU 的屏蔽标志：已屏蔽就不送达、重新关掉物理 PPI（别帧写的屏蔽尚未套用时会这样；
2026-12-29 起 `ISENABLER0` 只替当前 vCPU 远程打开，写的那一刻它正被换下时还会有一次），线保持拉高。

2026-12-28 补：屏蔽标志属于 guest，`vgic_restore` 和 handler 的已屏蔽分支只经 `vgic_vtimer_apply` 套用它，不写它。
两边没有共同的锁，靠次序：使能方（可能在别的 pCPU）写标志、`dsb ish`、目标是当前 vCPU 才开物理 PPI（2026-12-29 改）；套用方关物理 PPI、
`dsb sy`、**再读一次标志**，已变成使能就重新打开。写标志的只有 guest 对使能寄存器的写和
`vgic_init`（[spec](../../superpowers/specs/2026-12-28-irq-lifecycle-leftovers.md) P1）。

同日补（[lpi-passthrough-model](../../superpowers/specs/2026-12-28-lpi-passthrough-model.md) F1、F2）：应答会带走物理 PPI 的 pending，所以手工置位的中断没送达就要补回去。
PPI 27：`timer_ppi_pend` 只在列入 LR0 时清；已屏蔽的分支重新置物理 pending，等 `ISENABLER0`。
PPI 23：没有当前 PMU vCPU 时，关掉物理 PPI 之后重新置 pending，由这个 vCPU 的 resume 打开；fresh load 清掉（`vgic_pmu_reset`）。
两处物理 PPI 都关着，不会风暴。

2026-12-30 补（[realtime-cntp-wake](../../superpowers/specs/2026-12-30-realtime-cntp-wake.md)）：实时 VM 的 PPI 30（CNTP）走 PPI 23 同一条路，差别只在物理使能。PPI 23 换入后一直开着；PPI 30 跟着 guest 的
`GICR_ISENABLER0`，否则“禁用期间到期、又被关掉”的定时器事后还会送达。读 guest 的使能位和写物理使能在同一段 `vgic_lock` 里，
写 `ISENABLER0` / `ICENABLER0` 的一方、全新装载和换入都这样做，所以兄弟 vCPU 的写不会被较早读到的值盖掉。
直通 PPI 等在 `spi_pend[0]`，不在 `sgi_pending`：让它变得可送达的写（`ISENABLER0`、`IGROUPR0`）两处都要看，否则物理 PPI 一直 Active，再也不响。

代价：PPI 27 直接写 LR0，PPI 30 要走一整次 `vgic_flush`。RK3588 上 CNTP 的唤醒中位比 CNTV 多：A76 0.6–0.9 µs；A55 三次为 1750、2042、2042 ns，
**没有达到“≤ 2 µs”的门限**（缺口 G6；提速见 [vgic-flush-enable-mask](../../superpowers/specs/2026-12-30-vgic-flush-enable-mask.md)，不改判这一条）。另外三个缺口：PPI 30 关着时到期的 CNTP 在 `GICR_ISPENDR0` 里读 0（G7）；
等待中的 PPI 30 被关掉后，CPU_SUSPEND 立即返回（G8）；已列进 list register 的，写 `ICENABLER0` 之后仍会送到一次（G9）。

## 4. SPI：锁、发布与跨核通知

物理 PL011 由 EL2 独占。`console_rx_drain()` 排物理 FIFO，并按 shell / 焦点 VM
把字节送给 `hv_shell_rx()` 或 `vuart_rx()`；物理 UART IRQ 随后 drop + deactivate。
虚拟 UART IRQ 为 **HW=0**，guest 完成它不应再次释放物理 IRQ。

`vuart_rx()` 的设备锁保护 FIFO、RIS 和 IMSC 快照；**先释放设备锁，再调用注入钩子**。
IMSC 判断在快照时生效，当前没有“以后 unmask 就补送已有 RX”的逻辑。

SPI 的 pending 集合由 `target->arch.spi_lock` 保护；live LR 只由目标所在 pCPU 写：

- **本地**：锁内置位，解锁后 `vgic_flush(target)`。
- **远程**：锁内置位，解锁后 `vgic_kick`：`dmb ish`，再看目标是不是它的 pCPU 的 `cur_vcpu`，是才 `gic_kick_pcpu`（2026-12-29 改，见下面的屏障规则）。
- **目标核**：kick 分支调用 `vgic_flush(current_vcpu())`。flush 在 `spi_lock` 下分两段**取走**已使能的
  SGI/SPI 位，放置后把放不下的**放回**；这些段互不嵌套，`spi_lock` 之内不再拿任何锁。取走与放回之间发布者
  新置的位留在集合里，由随后的 kick 或下一次 flush 处理。2026-12-28 补：确认暂停之后 `current_vcpu()` 是 NULL，kick 不 flush；
  位留在集合里，等目标下一次换入（[spec](../../superpowers/specs/2026-12-28-lifecycle-model.md) D3）。
  同日补：flush 在 kick 分支任何离开之前做。一次 kick 可能同时带来别的 VM 的暂停，先离开的话，循环重选同一个 vCPU 时不 restore，中断就没人列入（[lost-wakes](../../superpowers/specs/2026-12-28-lost-wakes.md) F1）。
  2026-12-29 补：物理 kick 在 flush 期间保持 Active，直到 EL2 第二次应答之后才 deactivate；这段时间到的 kick 留作待决，返回后再来一次异常，再 flush 一次（[kick-priority](../../superpowers/specs/2026-12-29-kick-priority.md)）。

2026-12-28 补，屏障规则（[逐对核对表](../../superpowers/specs/2026-12-28-sched-wake-order.md)）：

- **置待决对阻塞**：靠同一把锁，不靠 kick 的屏障。目标先写 BLOCKED，再在锁里取集合（`vgic_block`）；例外是 `lr_clr`，它不在 `spi_lock` 里，靠 `vgic_kick` 的 `dmb ish`（2026-12-29 前是 `vgic_spi_notify` 的 `dsb ish`）与 `vgic_block` 开头的全屏障配对。
- **写使能或分组对置待决**：不在同一把锁里，写完必须 `dmb ish` 再看待决集合（`vgic_vm_refill`、GICR_ISENABLER0、GICR_IGROUPR0）。
- **flush 撤回对写使能**（F1）：撤回的副本先放回集合，再 `dmb ish`，然后才读使能位、取中断；次序反过来，中间来的使能会漏掉它。2026-12-28 补：LPI 也撤回（`spi_enabled` 对 LPI 读配置缓存）。INV / INVALL 之后让每个 vCPU flush，所以刚关掉的 LPI 回到待决集合（[lpi-passthrough-model](../../superpowers/specs/2026-12-28-lpi-passthrough-model.md) F4）。Pending+Active 的副本不撤回。DISCARD、CLEAR 在每个 vCPU 的 `lpi_drop` 里置位，之后离开 LR 的副本丢掉，不回集合；再次列入时清位（同一 spec F6）。 2026-12-30 补：SGI 和 PPI 的使能由 `vgicv3_priv_enabled` 一次算成 32 位掩码（`GICD_CTLR` 的组使能有一个开着，再取 `isenabler0 & igroupr0`，每个字只读一遍），代替逐个问 32 次。掩码也在这个屏障之后读，不能与撤回循环的那次读合并（[vgic-flush-enable-mask](../../superpowers/specs/2026-12-30-vgic-flush-enable-mask.md) 3.2）。
- **唤醒**：睡着的 vCPU 待决集合为空，所以往集合里加东西的一方必须 `sched_wake`，只 kick 不够（目标可能不是那个 pCPU 的当前 vCPU）；MOVI、ICACTIVER、PMU 溢出也是（F2）。只改使能、分组、优先级的不必唤醒（2026-12-29 补：使能 PPI 30 例外，CNTP 的截止时间在睡下时才装）。2026-12-28 补：不必唤醒，是因为 WFI 和 CPU_SUSPEND 在写下 BLOCKED 之后重查待决集合，有未使能的待决中断就不睡；这次重查不能去掉（[wfx-exit-jump](../../superpowers/specs/2026-12-28-wfx-exit-jump.md)）。
  同日补（[lost-wakes](../../superpowers/specs/2026-12-28-lost-wakes.md)）：重查是 `vgic_must_wake`，也看手工置位的 PPI 27。它未使能或 Active 时不算，否则 vCPU 会和邻居来回让；所以使能 PPI 27 是上面“不必唤醒”的例外，写 ISENABLER0 的一方要唤醒。没有当前 vCPU 时的 PMU 溢出，由 PPI 23 的处理函数唤醒绑定在本 pCPU 的 PMU vCPU。
- **kick**：发送前 `dsb ishst`；接收方读 IAR 后 `dsb sy; isb`，因为一次应答可能合并了后到的 kick。
- **置待决对换入**（2026-12-29 补，[kick-storm](../../superpowers/specs/2026-12-29-kick-storm.md)）：发送方置位，`dmb ish`，读 `cur_vcpu`；换入方写 `cur_vcpu`，`vgic_restore` 开头的全屏障，再看 `lr_clr` 和待决集合。至少一方看见对方：要么发 kick，要么换入时列入。所以目标不是当前 vCPU 时不 kick，别的 VM 的时间不被占用。
  判据是 `cur_vcpu`，不是 RUNNING：正在换入的可能已经 flush 过；停在空闲窗口的 BLOCKED_IO 可能不经 restore 就继续跑。
- **物理使能对换入**（2026-12-29 补，[irq-steal](../../superpowers/specs/2026-12-29-irq-steal.md)）：guest 的动作让一个物理中断可能再来时，只有目标是那个 pCPU 的当前 vCPU 才打开物理使能，否则等它换入。次序与上一条相同：
  - 直通 SPI（`ICPENDR` 丢掉 EL2 已接下的副本、改路由）：线已关着，`spi_rearm` 置 `vgicd.pt_held` 的位，`dmb ish`，再看 `cur_vcpu`；是当前就清位并打开，不是就留着并叫醒目标。`vgic_restore` 在全屏障之后由 `vgicd_spi_unhold` 打开路由到自己的线，只清自己打开的位。先看再置位，就可能两边都没看见，线从此关着。
  - 打开线的一方同时写物理路由，写的就是它核对过的那个目标：`irouter` 在 `vgic_lock` 下写，物理路由随后才在 `pt_lock` 下写，兄弟停在两者之间时影子与物理不一致。目标在一次操作里只读一次。
  - 位按 VM 记，写在 `pt_lock` 下，unbind 时清。扣住期间到的边沿或高电平留在物理分发器里待决，不丢。
  - PPI 27：写兄弟帧的 `ISENABLER0` 时先写 `timer_ppi_masked`，`dsb ish`，再看；不是当前就什么都不再写，由换入时的 `vgic_vtimer_apply` 打开。
  - 不能改为让 SPI 保持 Active、欠一次解除：HW 列表寄存器的 EOI 由硬件解除，EL2 拦不住。
  - 直通功能的 MSI（LPI，2026-12-29 补，[MSI 风暴](../../superpowers/specs/2026-12-29-device-interrupt-storm.md)）：`vm_arch_msi_settle` 置 `vm_arch.msi_held` 的位，`dmb ish`，再看槽的 pCPU 的 `cur_vcpu`；
    是本 VM 就清位并打开，不是就关掉并叫醒目标；LPI 到在别的 VM 的时间里时，看的是本 VM 去往这个 pCPU 的全部槽。换入次序是写 `cur_vcpu` → `vgic_restore`（全屏障在开头）→ 看 `msi_held`，非 0 才取 `ptdev_lock` 去打开。看的是 VM 而不是 vCPU：同一 VM 的另一个 vCPU 在那里，花的是它自己的时间。

普通 IPI 也会进入 kick 分支；集合里没有新东西时 flush 不改任何 LR，不会重放已消费的中断。

```mermaid
sequenceDiagram
    participant D as vuart_rx（通常 pCPU0）
    participant V as vgic_inject_spi(target)
    participant K as gic_kick_pcpu
    participant T as 目标 pCPU IRQ handler
    participant R as vgic_flush
    D->>D: 设备锁内写 FIFO/RIS、快照 IMSC，解锁
    D->>V: virq_pulse → vcpu_arch_virq_raise（仅 notify 为真）
    V->>V: spi_lock 内置 spi_pend 位
    V->>V: 解锁，dmb ish，读 percpu.cur_vcpu
    Note over V,K: 目标不是当前 vCPU：不 kick，等它换入
    V->>K: vgic_kick：目标是当前 vCPU
    K->>T: 物理 SGI
    T->>T: drop + deactivate，检查 owner->off
    T->>R: flush 本核当前 vCPU
    R->>R: 在自己的 spi_lock 下分两段取走已使能的 SGI、SPI
    R->>R: vgic_lr_place 放进 LR1–LR3，写 live + 影子
    R->>R: 放不下的放回集合，占用的 LR 置 EOI
    R-->>T: 返回
    Note over T: IRQ 汇编恢复寄存器，直接 eret 回 guest
```

## 5. IRQ 分发与模块边界

```mermaid
flowchart TD
    P["物理 IRQ → el2_irq_handler"] --> A["gic_ack_irq"]
    A --> K["kick SGI<br/>drop，仍 Active"]
    K --> OFF{"所属 VM off?"}
    OFF -->|"是"| HALT["cpu_arch_halt"]
    OFF -->|"否"| RELOAD["vgic_flush<br/>SGI + SPI → LR1–LR3"]
    RELOAD --> PAUSE{"有未确认的暂停?"}
    PAUSE -->|"是"| LOOP["deactivate，hv_restore<br/>回 sched_loop"]
    PAUSE -->|"否"| SECOND["再应答一次，deactivate kick<br/>处理应答到的中断"]
    SECOND --> ERET["eret 回 guest"]
    A --> TIMER{"timer PPI 27<br/>guest 已使能?"}
    TIMER -->|"是"| HW["HW=1 LR0<br/>只 priority-drop"]
    TIMER -->|"否"| MASK["不送达<br/>drop + deactivate + 套用屏蔽"]
    A --> UART["PL011 SPI 33<br/>console_rx_drain<br/>drop + deactivate"]
    UART --> DM["dm: shell / vuart 路由"]
    DM --> HOOK["需要虚拟 IRQ 时<br/>virq_pulse → vGIC"]
    A --> PT{"ptdev_irq？<br/>直通 SPI"}
    PT -->|"是"| PTD["只 priority-drop<br/>HW=1 LR 释放"]
    PT -->|"否"| OTHER["其它（含 1023）<br/>drop + deactivate"]
```

`irq/gic_v3.c` 只拥有物理控制器；`irq_handler.c` 做分发；`vgic/` 拥有虚拟中断状态；
`dm/console.c` 拥有 RX 仲裁。旧文档里的 EL2 virtio used-buffer 注入路径已经不存在，
virtio 后端计划在 M14 的用户态 Device Model 实现。

## 6. save / restore 与调度

- **save**：`vgic_save()` 由 `vcpu_arch_put()`（换下）和 `vcpu_arch_block()`（阻塞）调用，把 ICH_HCR/VMCR、APR、LR0..LR3 和物理 PPI 27 的 Active 状态（`timer_ppi_active`）存进 vCPU。阻塞的 vCPU 原地被重选时不经过 restore，live 状态仍是它自己的。
- **restore**：`vgic_restore()` 由 `vcpu_arch_load()`（全新加载，先 `vgic_init()` 清空）和 `vcpu_arch_resume()`（换回）调用，在 EL2 屏蔽中断时写回上面这些状态，再 `vgic_flush()` 把离核期间到达的中断放进 LR。物理 PPI 27 的 pending 按 `timer_ppi_pend` 写：手工 pend 的 vtimer 放回给它的 vCPU，对别的 vCPU 清掉（[随 vCPU 换下、换回一片](../../superpowers/specs/2026-12-13-arm-vtimer-pend-switch.md)）。
- **为什么直接读 live LR 不会丢中断**：发布者（`vgic_inject_spi`、SGI、LPI）只写目标 vCPU 的 pending 集合（独立内存，`spi_lock` 下），从不写别的 vCPU 的 LR shadow，所以 live LR1..LR3 就是 guest 最后看到的状态，save 直接读它即可。
- **远程清除**：`GICD/GICR_IC*` 清别的 vCPU 的 LR 时，`vgic_lr_clear_vcpu()` 对离核 vCPU 逐槽 compare-and-swap 它保存的 LR；另一个 pCPU 上正在运行的 vCPU，记下请求并 kick 那个 pCPU，由它在 live LR 上执行（`vgic_lr_clear_asked`）。

`make test-qemu-vspi` 覆盖 RX、IPI 压力及无关 kick 不重放旧 SPI；完整回归为
`make test`。调试开关的实际覆盖范围见 [vgic-debug-logging.md](vgic-debug-logging.md)。

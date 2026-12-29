# LPI 与直通中断线：扩展生命周期模型

状态：F1–F4、F6 和中断窗口已修，在 16731c9d（基于 c449c7a7）上，**关卡②通过**（2026-12-29，第 10 节）。**F5（长 ITS 命令队列）没有修**：两次修法都没通过，2026-12-29 停下，等用户决定，见第 11 节；
develop 的行为不变。问题表里的行号以 d2462cff 为准。
范围：经 vITS / 物理 ITS 的 LPI、直通 SPI 的投递，加三个已知缺口。
证据目录：`hv-artifacts/rk3588-gates/lpimodel/arch/`。`p7.py` 从 `lm0.c` 生成原型 `lm.c`，`b.sh` 编译，
`run.sh` 跑种子，`mut.py`/`muts.sh` 跑变异，`fix.diff` 是原型修正。

证据等级：**复现**＝host 模型链接产品源码跑出；**源码**＝只读代码；**推断**＝没有测。缺陷没有一条在 QEMU 或板上复现过；板上测过的只有搁置的 F5 修法（第 11 节）。

## 1. 结论

- 扩展现有 `lifecycle_model_test`，不另建第二个模型：步数固定，默认 40 个种子由 1.43–1.46 s 变为 1.88–1.95 s（约 +0.5 s，上限 +1 s）。
- 发现六处产品缺陷，另有空闲中断窗口关不上。修了五处（F1–F4、F6）和窗口；F1、F2 是原有已知缺口。**F5 发现了，没有修。** 第三个已知缺口（UIE 变异存活）是测试缺口，补一个定向用例。
- 没有发现跨 VM 误投、双投、死 VM 留下的表项或直通线留在 Active。能证明模型看得见这些的变异见第 7 节。

## 2. 现有覆盖

| 测试 | 有 | 没有 |
|---|---|---|
| `vgic_fuzz_test` | 整个 vGIC、HW LR、绑定/释放、CPU_OFF | vITS、run loop、真实中断处理函数 |
| `vgic_race_test` | vGIC + vITS 命令 + ptdev，两条线在 VM 间交接（TSan） | 生命周期、暂停、复位、物理 ITS、直通 MSI |
| `vm_vgic_race_test` | 复位/销毁/重建，一条边沿直通 SPI | BLOCKED/暂停的 vCPU |
| `vits_test` | 寄存器、命令、翻译、越界地址 | vGIC 投递；单条命令的代价 |
| `gic_its_test` / `ptdev_test` / `smmuv3_test` | 编码与分配 / 绑定表 / 格式 | 真实投递 |
| `trap_fuzz_test` | `handle_exit` 分派 | vGIC、调度器是桩 |
| `lifecycle_model_test` | run loop、生命周期、真实 `el2_irq_handler`、vGIC | ptdev、ITS、LPI、物理 SPI 全是桩 |

## 3. 模型

```mermaid
flowchart LR
  dev[设备: 6 条线, 1 个功能的 MSI] --> gic[GIC 桩: 使能/Active/待决/路由, LPI 槽]
  gic --> irq[el2_irq_handler 产品]
  irq --> pt[ptdev.c 产品] --> vgic[vgic*.c 产品]
  svc[Service VM: 绑定/释放/复位/重建, DM 的 MSI] --> pt
  svc --> its[vgic_its.c 产品]
  guest[guest: ITS 命令, 使能/路由/ICFGR, EOI] --> its --> vgic
  guest --> vgic
```

- 新链接 `common/irq/ptdev.c`、`common/irq/irq_owner.c`，定义 `CONFIG_ARM_SMMUV3`。`gic_its_map/unmap` 是槽表桩；`gic_its.c` 用固定 MMIO 地址，仍归 `gic_its_test` 和 QEMU。
- 线 40–45：三条电平、三条边沿。电平线在 guest 处理时才落下，mask、EOI、deactivate 期间保持高。
- VM2/VM3 各有 64 KB guest RAM，启动时像 Linux 一样建表：BASER、CBASER、PROPBASER、EnableLPIs、MAPD、MAPC、INVALL、MAPTI。之后随机发 MAPD、MAPTI、MOVI、DISCARD、CLEAR、INT、INV、INVALL、MOVALL。
- LPI 编号 8192+3n，10 个：前 6 个由 DM 注入，后 4 个来自直通功能，功能会换 VM。
- 中断到达 pCPU 有延迟：已有中断挂起时，guest 仍可能先做一次 EOI（1/4）。没有它，`drained` 变异杀不掉。
- `cfg_load` 读配置表空白部分时不让出，否则一次 INVALL 吃掉上千步。

模型必须允许的已接受行为（`spi-ack-owner`、`passthrough-release-gaps`）：应答早于改绑时，新主人至多多收一个；释放后旧主人可能再收一个软件中断；
改绑前拷出的 MSI 再投一次；MOVI/CLEAR/DISCARD 不动已在 LR 里的副本；改路由后已列出的 SPI 在旧目标上完成；
LR 处于 Pending+Active 时，禁用不撤回 Pending。

原型阶段排除的模型误报，实现时不要重犯：

1. 被拒的 `ptdev_assign`（EBUSY）会短暂占住 owner 表。判断“别的 VM 的线”要看 `vgicd_spi_phys`（已绑定），不能看 `irq_owner_query`。
2. 直通功能换 VM 时，旧主人的 `ptdev_msi_set/clear` 必须已经结束。
3. 同一条线同时只有一个 assign/release。这不只是避开误报：两个并发的 assign/release 因此没有探索过，记为 G9。
4. 只有两种情况不算丢：中断正在服务中；或它在一个正等 DM 应答的 vCPU 的列表或待决集合里。

## 4. 发现与裁定

| # | 问题 | 位置 | 谁能触发，代价 | 等级 | 裁定 |
|---|---|---|---|---|---|
| F1 | 手工置位的 PPI 27 已到 EL2 门口，兄弟 vCPU 写 `ICENABLER0` 只记标志；处理函数先清 `timer_ppi_pend` 再看屏蔽，置位丢失，重新使能也不来 | `irq/irq_handler.c:114` | guest 自己；只丢自己的一次定时器中断 | 复现 | 修 |
| F2 | 手工置位的 PPI 23 在没有当前 vCPU 时被应答，置位随应答消失 | `irq/irq_handler.c:172` | 有 PMU 的 guest 遇上暂停；丢一次 | 复现 | 修 |
| F3 | 注入方读了旧路由，guest 随即把 SPI 改走；旧目标**从未上线**，`lr_off` 为假，SPI 留在它的待决集合里 | `vgic/vgic.c:1085` | guest 改 `IROUTER` 与注入相撞；边沿 SPI 丢失，直到那个 vCPU 上线 | 复现（定向；随机里 SPI 与直通边沿线各见一次） | 修 |
| F4 | LPI 已在 LR 里还没应答，guest 关掉它并 INV，CREADR 已走完，仍会投递 | `vgic/vgic.c:416` | guest 自己；多收一个已禁用的 LPI | 复现（每 34 个种子约一个） | 修 |
| F6 | LPI 在某个 vCPU 的 LR 里，另一个 vCPU 对它 DISCARD（或 CLEAR）：待决集合清了，LR 那份随后被撤回或挤出，又写回集合。INTID 再分给新事件并使能后，会收到一个没人发过的中断 | `vgic/vgic.c` `lr_clr_drop` 不管 LPI | guest 自己；多一个假中断 | 复现（定向 A17，98c4c77f 失败） | 修 |
| F5 | 一次写 `GITS_CWRITER` 在 EL2 里关着中断、持 `its->lock` 跑完整个队列；每条 INVALL 读 1024 次 guest 内存，每次都有 Stage-2 查表、映射和广播 TLBI | `vgic/vgic_its.c:374`、`:342` | **任何后启动的 guest**；可反复触发，同 pCPU 的其他 VM 停摆、暂停不确认；`ptdev_lock` 持有者会等 `its->lock`，牵连所有直通中断 | 次数复现；时间推断 | **未修，搁置**（第 11 节） |

F5 的数字（develop 现在仍是这样）：127 条 INVALL 实测 130556 次访问，每条 1028 次。队列最大 1 MB、32767 条，即约 3370 万次；按每次约 1 µs 推断为几十秒。

规范与 KVM：

- F1/F2：KVM 在电平中断被应答后才清软件置位（`vgic-v3.c:91-94`），未使能的中断不会被应答。
- F4：KVM 的 `vgic_target_oracle`（`vgic.c:200`）不给未使能的中断目标，等于撤回。
- F5：KVM 与 Xen 也是无上限循环，但 KVM 在可抢占的内核线程里持 mutex 执行，代价由发起者承担；我们在 EL2 关中断执行。
  架构允许 ITS 异步处理命令，软件以 `GITS_CREADR` 判断完成。Linux 的队列是 64 KB（2048 项），每次都轮询 CREADR。

记为已知缺口，不修：

- G1 `EnableLPIs` 1→0 不清待决 LPI（`vgic_v3_mmio.c:711`；复现）。KVM 会清。只影响 kexec 类 guest 自己，至多多收旧 LPI。
- G2 MOVALL 不支持，计入 `cmd_err`。KVM 支持，Xen 忽略，Linux 不发。
- G3 guest 关掉一条已列出的 HW 直通线不撤回（代码里已有 `shortcut:`）；屏蔽期间落下的电平线会多投一次。
- G4 guest 写 `GICD_ICFGR` 只改影子，触发方式以绑定时为准。
- G8 `ptdev_msi_retarget` 一次处理本 VM 的全部 MSI 槽（最多 64 个），持 `ptdev_lock`、关中断。比本切片早，一条 MOVI 就触发。64 槽在板上单独计时为 187 µs（1 vCPU）、最长 283 µs（4 vCPU）（902a5f6d，`board2/`）。
  每个槽取一次 `its->lock`，所以还要等兄弟的整个命令队列（F5）。与 F5 一起考虑。
- G9 同一条线上两个并发的 assign/release：模型不探索；`vgic_race_test` 是否覆盖没有核对。
- G10 LPI 被关掉并 INV 之后，两处仍可能收到一次：自己没写 CWRITER、只轮询 CREADR 的 vCPU；以及别的 vCPU 列表里的那份，要等 kick 到达。写的 vCPU 在同一次陷入里自己 flush（**源码**）。比本切片早，只影响 guest 自己，不修。
- G11 **比本切片早，跨 VM；由下一个切片修好**（7e07760a、6c254212，[kick 风暴](2026-12-29-kick-storm.md)）：兄弟 vCPU 不停发 SGI，每次陷入都 kick 目标 vCPU 的 pCPU，不管那里当前跑的是谁。
  模型里时间片到不了期，共用该 pCPU 的别的 VM 上不来（`arch/hp` 探针，50 个时间片内 VM3 没有进 guest）。根因其实是两个，真机数据和修法见那篇 spec。
- G12 x86 的空闲窗口（`lapic.c` 的 `sti; nop` 与 `sti; hlt; cli`）也会把连续到达的 IPI 全部接完才关。成立，**没有修**，另开切片；只在返回时清 IF 不够，还要改定时器向量，见 [kick 风暴](2026-12-29-kick-storm.md) 第 5 节。
- G5 LR 为 Pending+Active 的 LPI 被禁用后，Pending 那次仍会投递，与 SPI 一致。

## 5. 设计

没有新接口。GoF：现有的待决集合够用。

- **F1** 清 `timer_ppi_pend` 移到“未屏蔽”分支。屏蔽分支在 `vgic_vtimer_apply` 之后，若标志还在，对 PPI 27 再 `gic_ppi_set_pending(true)`。物理 PPI 已关，不会风暴；重新使能后它会再来。
- **F2** 关掉 PPI 23 之后、`gic_deactivate` 之前，`gic_ppi_set_pending(true)`。全新 load 的 `vgic_pmu_reset` 会清掉。上一个 VM 留下的溢出也会被重新置位，但它本来就是高电平。
- **F3** `vgic_inject_spi` 里 `off_move` 的条件加上目标 `state == VCPU_OFF`。
- **F4** `spi_enabled` 对 LPI 返回 `vits_lpi_enabled`；撤回循环去掉 `id >= 1020U`；`take()` 里的三目判断随之并掉。INV/INVALL 已经会让每个 vCPU 重新 flush。
- **中断窗口一次最多接一个中断**：`el2_irq_entry` 返回时把 SPSR 的 I 位置上（一条 `orr`）。以前从处理函数返回后仍是开中断，kick 不断的 pCPU 会一直留在空闲窗口（`sched_loop`）里，
  别的 vCPU 上不来。剩下的中断由下一次循环接；`cpu_arch_idle` 的 WFI 见到待决中断立即返回，所以不丢。EL2 只有这一个窗口（**源码**）。
  代价（评审 m2，**推断**）：空闲 pCPU 上每多一个待决中断多等一圈 loop；该 pCPU 正在清 VM 的 RAM 时一圈可达 2 ms（`VM_SCRUB_BUDGET_US`）。选中 guest 后，其余中断在入口照常接。
  放弃：靠速率论证；在窗口里查 kick 或暂停标志（查完到关中断之间仍会接下一个）。
- **F6** 每个 vCPU 加一张 `lpi_drop` 位图，与 `lpi_pend` 同受 `spi_lock` 保护：DISCARD、CLEAR 清待决时置位；从集合里取出放进 LR 时清位；
  LR 里的那份要写回集合时，置位就丢掉，与 SPI 的 `lr_clr` 同一处判断。仍在 LR 里且使能的那份照旧可以投递一次。
  挤出和 CPU_OFF 两条路比本切片早（**源码**）；F4 的撤回让“关掉、INV、DISCARD”这个常见顺序也会碰到，所以在本切片修。放弃：看 `lpi_to` 是否为空，INTID 马上再映射就看不出来。

放弃的方案：

- 第二个独立模型：要重写 run loop、暂停和复位，得不到新东西。
- F3 建 VM 时把 `lr_off` 置真：这个标志另有含义（flush 会提前返回），牵动更多调用方。

## 6. 范围

做：F1–F4、F6、空闲中断窗口；模型扩展与定向用例；Makefile 的源文件、`--wrap` 和 `CONFIG_ARM_SMMUV3`。
不做：**F5**（2026-12-29 移出）；G1–G12；真实 `gic_its.c`；x86；QEMU 新场景；1-of-N 的公平性。过程中新发现的问题记为已知缺口。
时间盒：RED 与 GREEN 合计 1 天，到期未完成的部分记为已知缺口。

## 7. 验收标准

A9、A10、A12–A16、A18、A19、A21–A23 属于 F5，移到第 11 节。定向用例在基线上的结果（原型实测）和修正后的要求：

| # | 用例 | 基线 | 修正后 | 怎样会假通过；防法 |
|---|---|---|---|---|
| A1 | 手工置位 PPI 27 并 EOI，EL2 未应答时兄弟写 ICENABLER0，再写 ISENABLER0 | 失败 [36] | 收到第二次 | 置位没到物理 PPI；先断言线为高、guest 在跑，屏蔽后 PPI 27 已关 |
| A2 | 手工置位 PPI 23 并 EOI，随即暂停，空闲 pCPU 应答，再恢复 | 失败 [36] | 收到 | 溢出电平还在，靠它再来；断言溢出已清，并数接收次数 |
| A3 | 从未上线的目标：读路由、改路由、注入 | 失败 [36] | 新目标收到 | 用了 CPU_OFF 过的目标，基线也过；两种各一个用例 |
| A4 | 三个 LPI 占满 LR，禁用其一并 INV | 失败 [56] | 不在 LR 里，仍待决 | LPI 没进过 LR；先断言第四个留在集合里 |
| A5 | 四条直通线，三个 LR | 通过 | 四条都收到 | 没有占满；断言三个 LR 都是 HW 且待决 |
| A6 | DISCARD 集合里的 LPI | 通过 | 不再待决 | 发出前它不在集合里；先断言 |
| A7 | MOVI 走四个 LPI 后 CPU_OFF | 通过 | 四个都在新 vCPU 上 | 目标没上线；断言它在 guest 里 |
| A8 | 直通电平线在服务中时 CPU_OFF | 通过 | 物理线不再 Active | 线没进 Active；先断言 |
| A11 | vCPU 在 WFI 里睡着，集合里有一个**已禁用**的 LPI；兄弟改配置并发 INV 使能它（RED 已加） | 通过 | 被唤醒并收到 | 新到的 LPI 自带 kick，那次 flush 就会唤醒，`vgic_spi_any` 改坏也看不见；所以必须先待决、后使能，并断言睡着时它在集合里 |
| A17 | 模型：LPI 在 LR 里未应答，一次写入 INV（已禁用）加 DISCARD，然后让它的 vCPU flush | 98c4c77f 失败 [62] | 两个 vCPU 的集合里都没有它 | LR 没撤回；先断言它已离开 LR |
| A20 | 模型：pCPU2 每接一个 kick 马上又有一个；VM2 空闲且已暂停时恢复 | 旧入口（窗口接完全部）失败 [60] | 回到 guest | 没有真的在窗口里；断言 `idle_window` |

随机部分：

- B1 默认 40 个种子通过，总时间比基线多不超过 1 s。
- B2 长跑 `LIFE_SEEDS` 合计不少于 20000，零失败。
- B3 覆盖计数非零：MSI、LPI 接收、物理 LPI、ITS 命令、绑定、EBUSY、释放、换 VM、改路由、UIE、三个 LR 全 HW。缺一个就判失败，沿用现有“混合比例”检查；UIE 与全 HW 由 A5 保证。
- B4 静止时检查：使能且在目标上的中断不欠；已绑定的线使能且不 Active；无主的线关闭且不 Active；死 VM 没有槽；槽指向 LPI 所在的 pCPU。
- B5 原有定向用例全部照旧通过。`run()` 的步数上限不必放宽，前提是 `cfg_load` 不让出。
- 模型只查长命令队列的**结果**，不查它关中断多久（F5）。

变异（在修正后的代码上，必须被杀；数字是 16731c9d 上随机 300 个种子，`green/muts.txt`、`green/oth.txt`）：

| 变异 | 杀手 |
|---|---|
| 去掉 UIE | A5 |
| 撤销 F1 / F2 / F3 | A1 / A2 / A3 |
| 撤销 F4 | A4、A11、A17；随机 [56] 116/300 |
| 窗口接完全部中断 | A20（`stack16/gate/mut-lpimodel.log`）。模型只写明约定，**`orr` 本身没有 host 测试**，靠反汇编和评审 |
| F6 不置 `lpi_drop` / 放进 LR 时不清 | A17 / 随机 [58] 111/300，`vgic_race_test` |
| LPI 待决不 kick / 不 `sched_wake` | 随机 [47] 54/300、284/300 |
| MOVI 不搬待决 | A7；随机 [58] 25/300 |
| DISCARD 不清待决 / CPU_OFF 不搬 LPI | A6 / A7 |
| CPU_OFF 不解除 HW Active | A8 |
| 解绑不清 Active / 改路由后不重新使能 / 复位不重新绑定 | 随机 [59] |
| 旧 LR 不断开 HW 链接 | 随机 [54] 69/300 |
| 跳过 `drained` | `ptdev_test`、`vgic_race_test`、`vm_vgic_race_test`；模型 0/300，不要求 |
| `drained` 不看 `leaving` | `ptdev_test`、`vm_vgic_race_test`；模型杀不掉 |
| MOVI 搬走后不唤醒目标 | `vits_test`、`vgic_race_test`；随机 [47] 2/300 |
| `vgic_spi_any` 不看 LPI | A11；随机 0/300 |
| 复位或销毁不释放 MSI 槽 | 随机 [50] |
| MOVI 后不 retarget | `vits_test`；随机 [61] 5/300 |

另有两个变异在模型和现有五个测试里都存活，记为已知缺口，不要求：

- G6 释放时不清旧主人的待决：结果落在已接受的“释放后多一个软件中断”里。
- G7 `ptdev_irq` 不查 `irq_shut`：拆除期间到达的边沿线可能带进下一次启动，没有测试守着。产品代码有这个检查，本身没有问题。

## 8. 必需的门禁

`make host-test`（含 TSan 竞态测试）、`make test`、`make test-linux`，都在主机 D 上跑；RK3588 板上双 VM 到 shell，加一次直通设备收发。
F1、F2 改的是热路径上的中断处理函数，QEMU 门禁和板子都不能省。x86 只需编译通过。

## 9. RED 与 GREEN

1. RED：先提交模型扩展与用例，不改产品。基线上 A1–A4、A17、A20 失败；随机里只有 [56] 以及偶发的 [36]/[59]（F3）。
2. GREEN：3f21d9a8（F1–F4）、ed2c7fcf（F6）、683c2377（窗口只接一个中断）；测试 16731c9d。
   2fc3b92b（F5）和带 F5 用例的测试提交 c5c2e331 移出，留在本地分支 `feature/vits-goes`。
3. 测试类提交一个，文档类提交一个。

## 10. 结果与没做的

实现者在 16731c9d 上跑的（`green/`），不替代独立验收：

- `make host-test` 116 项通过；arch 边界检查、qemu_virt 与 rk3588 的构建、x86 的 SVM/VMX 桩测试通过，无告警（`builds.sum`）。
- 模型：默认参数重复 50 次输出相同；21000 个种子（200001 起）、种子 218104、100 个 2000 万步的种子零失败（`crit.txt`）。
- `make test`（1008 s）、`make test-linux`（422 s）在主机 D 上 rc=0（`gate.sum`）。
- 变异：第 7 节要求的都被杀。存活的有 G6、G7，和 `heldlost`（因 Active 的 HW 副本而挂回物理 SPI 的 pending 丢失；不是本切片的代码，随机 1/300，其他五个测试杀不掉，没有对 `vgic_fuzz_test` 跑过，记为测试缺口）。

独立评审（`review.md`，风险 R2）：

| 轮 | 对象 | 结论 |
|---|---|---|
| 1，2026-12-29 | d62c6585（含 F5 第一版） | **FAIL**。major 只有 M1，属于 F5（第 11 节）。F1–F4、F6 和窗口没有问题。m1 缺并发写 CWRITER 的测试（随 F5 移出）；m2 窗口的代价，已写进第 5 节 |
| 2，2026-12-29 | c5c2e331（含 F5 第二版） | **PASS**（只是代码），前提是板上重测不超过 500 µs；重测没过，F5 因此移出。m3 spec 写的是旧流程，已随本次重写解决 |
| 3，2026-12-29 | 16731c9d（没有 F5） | **PASS**。三个产品提交与第二轮相同，不依赖 F5，也没有 F5 残留；F1–F4、F6 和窗口规则逐个撤销，都被各自的定向用例抓到。m4：“kick 不断时确认暂停”没有用例了，见“没做的” |

独立验收在合入栈的头 8000b585 上做（本切片四个提交，加后面 kick 风暴的三个），`stack16/gate`、`stack16/board`：

- 主机 D 上 23 个任务全部一次 rc=0：`make test`、`make test-linux` 三次、x86 的 SVM/VMX 各场景、OP-TEE 两项、1800 s 的 `make test-soak`、kick 场景十次。
- 每个提交都构建无告警，`make host-test` 116 项通过。模型另跑 10000 个种子 × 100 万步和 100 个种子 × 2000 万步，零失败。
- 变异结果与实现者的一致：存活的仍只有 `irqshut`（G7）、`pend_left`（G6）、`heldlost`。
- RK3588：第一次上电 rc=0。双 VM 到 shell；VM1 的直通网卡发 200 个包，MSI-X 计数 223 → 424；结束后板上文件恢复原样。

**关卡②裁定（Quality 环架构师，2026-12-29）：通过，可合入。** 范围是 F1–F4、F6、空闲中断窗口和测试；F5 不在内，不算已修。m4 不阻塞：恢复与暂停走同一条循环路径，恢复有用例。
没有把 16731c9d 单独放到板上跑，板上的证据来自包含它的栈头。

没做的：

- F5，见第 11 节。
- `el2_irq_entry` 的 `orr` 没有 host 测试，只有反汇编、评审和 QEMU、板子的启动能看到它。
- 模型里 guest 的 ITS 驱动有锁，随机部分不会让两个 vCPU 同时写 CWRITER；入库的测试也没有专门查这一点。
- m4：kick 不断时，空闲 pCPU 确认暂停没有用例（原来的随 F5 移出）；只有恢复的那个（A20）。可以补一个。
- 已知缺口 G1–G12 见第 4 节；G11 已由 kick 风暴切片修好。

## 11. F5：已发现，两次修法未通过，搁置

**现状：没有修，develop 的行为不变。** 写一次 `GITS_CWRITER` 仍在 EL2 里关着中断、持 `its->lock` 做完整个队列。后果和触发条件见第 4 节。按两次未过即停的规则停下，由用户决定要不要做、怎么做；这里不提第三版。

两版的共同思路：写的 vCPU 在队列做完之前不回 guest；命令按每批 100 µs 做，两批之间回 run loop、开一次中断窗口。INVALL 按 512 字节一块读配置表，1028 次访问降到 20 次。验收上限：从陷入到第一次开中断不超过 500 µs。

| 版 | 做法 | 没过的原因 | 证据 |
|---|---|---|---|
| 1，f80aad15 | 写的那次退出先做一批，进 guest 前 `vits_step` 再做；同时只有一个 vCPU 做（`busy`），每条命令后放一次锁 | 2026-12-29 评审 M1：两批（STP 三批）相连，中间没有窗口。host 假时钟：240 µs，STP 360 µs；推断板上最坏约 880 µs。此前板上（`board2/`，902a5f6d）只对单批计时，最长 438.6 µs，看不见 | `review.md`、`rev/` |
| 2，2fc3b92b | 写只记录，只有 `vits_step` 做命令，两个窗口之间至多一批 | host、QEMU 门禁和第二轮评审都过；2026-12-29 板上**不过**，见下表 | `board3/` |

第二版在 RK3588 上（c5c2e331 加 `f5/diag.patch`，从写之前计到开中断或进 guest，每格 8 次写的范围，普通写与 STP 合并）：

| 命令 | 1 vCPU | 4 vCPU（三个 A55、一个 A76） | 3 vCPU（全 A55） |
|---|---|---|---|
| 1 条 INVALL | 69–70 µs | — | — |
| MOVI 加 INVALL | 168–169 µs | 162–173 µs | **30.0–93.9 ms** |
| 全 INVALL | — | 135–258 µs | 129–257 µs |
| 移动 64 个 MSI，加 MOVI 与 INVALL | 346–349 µs | 381–409 µs | **384–747 ms** |

- 不过的情形里，一批本身仍只有 159–164 µs，命令没有被拒。MOVI 的时间耗在批之外；移动 MSI 的耗在批末的 `ptdev_msi_retarget`（384–747 ms），它每个槽取一次 `its->lock`。
- **原因很可能是取票不公平，没有直接证明。** 票号锁的取号是 LDXR/STXR 循环，本身不排队。切片 fairlock（spec `2026-12-29-el2-lock-fairness.md`）在板上测到：一个 A55 紧循环取放同一把锁，另一个 A55 超过 300 ms 取不到号；换成 LDADD，最坏 0.2 µs。
  形状和量级与上表相符，但它用同一份 ITS 诊断没有复现毫秒级的失败（干活的核是 pCPU2，不是 pCPU0），所以仍是推断。
- 那次没有饿死，移动 64 个 MSI、3 vCPU 仍要 490–665 µs，**也超过 500 µs**；换成 LDADD 是 360–362 µs（`fairlock/arch/run2-its.txt`）。
- 第一次上电（驱动 rc=5）是诊断被 VM0 的空转进程拖过 120 s 等待，没有测到 3 vCPU 的部分；数字取自第二次（rc=0）。

留给接手的人：

- **材料**：`rk3588-gates/lpimodel/f5/`：`product.patch`、`tests.patch`、两份提交说明、`diag.patch`、`docs/`（当时的文档页，和本 spec 改写前写有完整设计的版本）；本地分支 `feature/vits-goes`（c5c2e331）。
- **先合入 fairlock 的修正（LDADD）**，再决定第二版能否重测；重测要用原来的位置：干活的在 pCPU0，兄弟在 pCPU2、3。
- **板上测法**：从陷入计到开中断，不对单批计时；普通写和 STP 都测；必须有“全 A55、多个 vCPU 同时写”这一组，只测混合核会得到假的通过。
- **已否决**：不前移 ELR 让写指令再陷入（中断处理函数写的新值会被旧值盖掉）；挂到 `hv_timer`（时间记在别的 VM 头上，销毁要另加同步）；每次陷入固定做 2048 条（最坏约 10 ms，推断，而且不保证做完）；
  抢不到锁就走（写丢失，没有公平性）；缩小 CBASER.Size（guest 会读回核对）；只合并 INVALL、不设预算（32767 条普通命令仍有约 30 万次访问）。
- **批末的 retarget（G8）不在预算内**：一段关中断超过 500 µs 时，要把它单独成批。
- **模型陷阱**：读配置表空白部分时不让出，标志必须在最后一块清掉，否则模型卡死。

用例（都在 `tests.patch` 里）：

| # | 查什么 |
|---|---|
| A9 | 127 条 INVALL，每条不超过 20 次访问（develop：共 130556 次） |
| A10 | `vits_test` 假时钟：每批至少一条、超出不过一条，最后做完；VM 复位后没有剩余。从写到第一个窗口至多一批，含 STP |
| A12–A16 | 模型，做到一半时：来 SPI、来 kick、别的 VM 共用 pCPU、暂停再恢复、销毁重建。两个窗口之间至多一批 |
| A18、A19 | 一次持锁只做一条命令；兄弟在做时写入，不读内存、不越过自己的写 |
| A20 另一半 | kick 不断时，队列做到一半的暂停仍得到确认 |
| A21、A22 | 兄弟代做了 INV：放行前先 flush 自己；放行后兄弟再写不拖住它，自己再写仍要等 |
| A23 | `vits_race_test`（TSan）：四个线程同时写 CWRITER |

变异（c5c2e331 上）：

| 变异 | 杀手 |
|---|---|
| `nobudget` 不设预算、`nostep` 不续做、`noirq` 不开窗口、`noyield` 不让出 | A12–A16 中相应的用例 |
| `go_in_write` 写时也做一批（即 M1）、`twosteps` 两批相连 | A12–A16、A21，随机 [60] 约 260/300 |
| `nowait`、`waitclear`、`ctlr_nowait` 等待位不置、早清 | `vits_test`；前两个模型也杀 |
| `nobusy`、`busyearly`、`nomorebusy` | A19、`vits_race_test` |
| `noflush`、`clearall`、`nodrained`、`drainedkept` | A21、A22 |
| `onehold` 不逐条放锁、`cfgwords` 逐字读表 | A18；A9 |
| `budget_late` 预算从拿到锁之后算起 | **存活**。第二轮评审说“不要紧，锁上只有短等待”，第三轮已撤回这条推断：没有算上兄弟反复取锁。重做时不要沿用，要在板上量 |
| `vminit_drained` 复位不清 `drained` | 等价，存活 |

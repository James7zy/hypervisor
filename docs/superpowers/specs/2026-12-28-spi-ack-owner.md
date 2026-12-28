# 应答与换主的竞争；固件留下的 MSI

- 状态：已实现；独立审查 PASS；共用门禁与 RK3588 回归通过（一项 `gfuzz` 配置失败，基线相同，见“结果”）。缺口 1 接受，不改代码；缺口 2 已修，只动 `common/pci/pci.c`
- 提交：a8dc76d1（2a）、278d849f（2b）、6f611076（测试），叠在 b295c7d3 上。审查和单片门禁跑的是变基前的 5dd35ffc、cc87be90、5451a906：产品代码相同，之后只改了注释和提交正文
- 基线：7a2e9917，行号都是它的；路径省略 `hypervisor/`，`A/` = `arch/arm64/`，`P/` = `common/pci/`
- 来源：`2026-12-28-passthrough-release-gaps.md` 已知缺口 1、3、5 及其审查第 3 条
- 实验（一次性，不提交）：`rk3588-gates/spiack/arch/`：`race_patch.py`、`race.txt`；`pci_test_patch.py`、`pci.txt`；设计草图 `sketch-pci.diff`（实现与它不同，见“结果”）
- 日志：`rk3588-gates/spiack/` 的 `red/`、`green/`、`review.md`

证据等级：**复现** = host 上用产品代码按固定交错得到；**读**；**推断**。QEMU 和真机上都没有观察过。

## 结论

| # | 缺口，在哪 | 谁能触发 | 代价 | 证据 | 裁定 |
|---|---|---|---|---|---|
| 1a | 换主前查表没查到，换主后才停用，`A/irq/irq_handler.c:212-215` | Service VM 用另一个 pCPU 释放再分配，两次 hypercall 都落在这几条指令之间 | 电平：新主人最多多一次。边沿：不多也不丢 | 复现 | 接受 |
| 1b | 换主前应答，换主后才查表，查到新主人，`common/irq/ptdev.c:258-279` | 同上 | 新主人最多多一次，电平、边沿都是；不丢 | 复现 | 接受 |
| 1c | 查表得到旧主人，换主后才注入，`ptdev.c:276` | 同上 | 旧主人自己多一次**软件**中断，它的 EOI 不碰物理线 | 复现 | 接受 |
| 2a | 固件留下 MSI / MSI-X Enable = 1，影子却从 0 开始，`P/pci.c:78-94`、`P/pci_vdev.c:346-349` | 固件用过 MSI 的设备，交给只用 INTx 的 guest | 这个 guest **收不到任何中断** | 位：复现；设备不发 INTx：PCI 规范，推断 | **已修**；MSI-X 表放不进 BAR 的设备还有一条路，见已知缺口 1 |
| 2b | 设备表满后，没记录的功能连 bus master 都没关，`P/pci.c:182-188` 在关位之前就返回 | 功能数超过 `PCI_PDEV_MAX`（32；RK3588 为 8）的机器，且固件留下在跑的设备 | AMD-Vi 放行它的 MSI（`arch/x86/svm/amdvi_tbl.h:39-43`，IV = 0）；向量没有 IDT 门就**停掉整机**（`arch/x86/common/cpu.c:66-77`、`:154`）。IOMMU 打开前 DMA 也不受限 | 位：复现；停机：读 | **已修**；INTx 见已知缺口 2 |

## 1. 应答与换主：不改

窗口：某 pCPU 读了 IAR，还没查表或还没停用；此时线被释放，并交给别的 VM。只有这个 pCPU 上没有旧主人的在跑 vCPU（正跑第三个 VM，或空闲）时，`drained` 才不等它。同一个 VM 释放后重新绑定，后果相同，只伤自己。

**边沿会不会丢**：绑定完成之后到的不会；绑定本身清掉之前锁存的边沿，这是既定设计。停用（DIR）只清 Active，不清 Pending。
- 新边沿在停用前到：Pending 还在，停用后立即再次送达。
- 送达时旧副本在 LR 里还没被 guest 应答：合并，guest 随后的处理覆盖它。
- 旧副本已是 Active：`vgic_flush` 把它写回物理 Pending（`A/vgic/vgic.c:485-501`），guest EOI 后再来一次。
- 新主人的 EOI 停用一条已不 Active 的线：没有效果（现有代码已依赖这一点）。

| 实验（`race.txt`；迟到的动作与第二次中断插在每个位置，共 5600 种次序 × 每类） | 丢 | 卡住 | 多 |
|---|---|---|---|
| 边沿，迟到的停用 | 0 | 0 | 0 |
| 边沿，迟到的查表 | 0 | 0 | 最多 1 |
| 电平，迟到的停用 | 0 | 0 | 最多 1（EL2 在处理函数让设备安静之前又取到一次） |
| 电平，迟到的查表 | 0 | 0 | 最多 1 |
| 对照：迟到的动作连 Pending 一起清 | **785 / 1143** | 0 | — |

“多”取自按序的两种步进。随机步进里 guest 会在设备安静之前就 EOI，没有竞争时电平也会重复，那里不能用来归因；“丢”“卡住”三种步进都是 0。迟到的动作只插在粗步骤之间，不在 `vgic_flush` 内部；内部的次序由上面的推导覆盖（读；审查另推了一遍，结论相同）。对照说明检查真能看见丢中断。

**为什么接受**
- 换主要走两次 hypercall，还有 `GICD` 写和 RWP 等待；另一边只有几条指令，EL2 中断屏蔽，而且通常正排在同一把 `ptdev_lock` 上。只有外层抢占这个 pCPU 才可能（推断）。guest 单独做不到。
- 代价是一次多余的中断，驱动必须能容忍；没有隔离问题。
- 215 行的停用**不能简单删掉**：线没有主人时，它是唯一保证不留 Active 的地方；留下 Active，下一个主人就永远收不到。

**重新考虑的条件**：真机上见到交接后中断停住或反复；或释放与分配合成一次 hypercall（窗口变短很多）；或不再依赖“DIR 不清 Pending”。

x86 没有对应问题（读）：`lapic.c:241-243` 先屏蔽引脚再查表，绑定会重新打开；EOI 是本地 LAPIC 的，不认主人。迟到的查表同样只多一次。

**别人**：Linux VFIO 用 `free_irq`（内部 `synchronize_irq`）、Xen（`arch/arm/irq.c:387`）等 INPROGRESS 清掉再放手，等于等处理函数跑完。KVM 解绑只清 `hw` 位。ACRN `ptirq_deactivate_entry` 删映射后 `free_irq`，不等。xvisor 的 `vgic_irq_map_host2guest` 没有交接规则。

| 放弃的方案 | 为什么不 |
|---|---|
| 查表落空时，在 `ptdev_lock` 内停用 | 只关掉 1a；共用代码要多一个 arch 钩子，还要在锁里等 DIR 完成 |
| 应答时取代数，注入前比较 | 代数要在读 IAR 之前取，每个直通中断都付钱；代数变了还得停用，又回到 1a |
| `drained` 等每个 pCPU 离开中断处理 | 能全关，但每个 EL2 中断加两次原子写，换来少一次多余中断 |

## 2. 固件留下的 MSI

7a2e9917 的栈已在扫描时关 bus master，所以记录过的设备在 guest 打开它之前发不出 MSI。剩下两处：

- **2a**：guest 读到 Enable = 0，Linux 的 `pci_msi_init` 因此什么也不写；驱动打开 bus master，设备仍是 Enable = 1，于是走 MSI，被重映射或 ITS 挡掉，INTx 从不发出。再次分配时，记录过的能力没有这个问题：`pci_vdev_quiesce` 已经关了（`P/pci_vdev.c:989-993`）。没记录的 MSI-X 它不关，见已知缺口 1。
- **2b**：真的 AMD 台式机和服务器功能数常超过 32（推断）。

**设计**（`pci.c` +24 −14）

1. `pci_scan_caps`：走能力链时，每个 MSI、MSI-X 能力的 Enable 若为 1 就写回 0，其余位不动；为 0 就不写。直接写在循环里，没有新函数。`msi_ctl` 里也不留 Enable。不看这个能力记不记录：第二个 MSI-X、`msix_fits` 不成立的都关。后者**不是**对 guest 隐藏，而是不记录（`msix = 0`），配置空间原样透传；扫描时关掉对它同样必要，但只管到第一个 VM。
2. 不设例外：桥、IOMMU 自己的 MSI，hypervisor 都不用。
3. `record`：表满时 `p` 指向栈上的 `spare`，照常填好、算出命令字，然后写命令字、跑一遍 `pci_scan_caps`、返回 NULL。没满的路径不变。bus master 的规则同一条：type 0 且不是 `pci_pt_hyp`。不关解码，不探测 BAR。
4. `pci_scan_caps` 的另一个调用者是借出 VF（`P/pci_vdev.c:314`）：在 `vdev_lock` 内，VF 还没借出，关掉正合适，影子也从 0 开始。

先例：Linux 枚举时关 MSI 和 MSI-X（`drivers/pci/msi/pcidev_msi.c:12-43`）；ACRN 关桥的 MSI（`hw/pci.c:554-563`）；Xen 发现 MSI-X 开着就警告并关掉（`drivers/passthrough/msi.c:51-64`）。VFIO 依赖前者。没有新模式、新接口。

| 放弃的方案 | 为什么不 |
|---|---|
| 在 `pci_vdev_assign` 里关 | 管不到没分配、没记录的功能；三处调用者之前各有一段窗口 |
| 影子照抄固件的 Enable | guest 会以为 MSI 已配置好，地址却是固件的 |
| 给所有向量装 IDT 门 | 挡住停机，但要新的汇编桩，坏设备仍能打断任何 pCPU；关源头更小。见已知缺口 3 |
| 未分配的 DTE 设 IV = 1 | I/O APIC、HPET 用自己的 requester id 发中断，会被挡（`amdvi_tbl.h` 已写明） |
| 加大 `PCI_PDEV_MAX` | 只推远，不消除 |

## 范围

改：`P/pci.c`；测试 `pt_pci_test.c`、`x86_pci_test.c`；`include/pci.h` 里 `pci_scan`、`pci_scan_caps`、`msi_ctl` 的说明。
文档：ADR-0043、ADR-0044、x86 与 arm 架构页各补一句；来源 spec 的已知缺口 1、3、5 和 [MSI 直通/通用 spec](2026-12-05-hv061-common-design.md) 指向本文。
不做：`irq_handler.c`、`ptdev.c`、vGIC；IDT；IOMMU 后端；首次交出时复位；ID 寄存器过滤（另一片）。

## 验收标准

“基线”= 7a2e9917，除注明外都应失败。

**AC1** 扫描前固件置位，`pci_scan` 之后（`pt_pci_test` 两种编号方式；`x86_pci_test` 用 `pci_scan(false)`）：
- 普通功能同时有 MSI（Enable，MME = 7）和 MSI-X（Enable）：两个 Enable 都为 0，MME、64 位能力位、表大小不变；
- MSI-X 表放不进 BAR 的功能（`pt_pci_test` 的 00:03.0）：Enable 为 0，`pdev()->msix` 仍为 0；
- 一个桥的 MSI：Enable 为 0，桥的命令字不变；
- `pdev()->msi_ctl` 的位 0 为 0。

**AC2** 固件没开的功能：扫描对它的 Message Control 一次也不写（在假的 `pci_cfg_write` 里数）。基线通过，是防回归。

**AC3** `pt_pci_test`：AC1 的 00:01.0 分给 VM。guest 读两个 Enable 都为 0；只写 Command = 6、不碰 MSI 之后，设备的两个 Enable 仍为 0。随后 guest 打开 MSI-X，设备的 Enable 变 1。

**AC4** `x86_pci_test`：摆出多于 `PCI_PDEV_MAX` 个功能，命令字全为 6，都带 MSI Enable = 1；排在表满之后的至少有一个普通功能、一个 0604 的桥。扫描后：
- `pci_n_pdevs == PCI_PDEV_MAX`，这两个都没有被记录；
- 普通功能命令字为 2，桥仍为 6，两者 MSI Enable 都为 0；
- 它们的 BAR 与扫描前一样，也没有被写过全 1。

**AC5** `pt_pci_test`：VF 的 MSI-X Enable = 1，借出后为 0。

**AC6** 每个提交单独构建（qemu_virt、RK3588、x86 SVM / VMX，0 警告）并通过 `make host-test`；原有断言不改。

| 标准 | 怎样会假通过 | 怎样防 |
|---|---|---|
| AC1、4、5 | 位本来就是 0，或能力链没接上（Status 位 4、0x34） | 扫描前断言为 1；断言 `pdev()->msi` 非 0 |
| AC1 | 整个 Message Control 被清零 | 比较其余位，不只看 Enable |
| AC2 | 计数点不在真正的写路径上 | 同一计数器在 AC1 的功能上必须非 0 |
| AC3 | `rd` 走影子，永远是 0 | 看设备的配置空间，不看 guest 读到的 |
| AC4 | 表其实没满，或没记录是因为总线没扫到 | 断言表满；断言那两个功能的 BDF 在扫描范围内、排在最后 |
| AC4 | 假配置空间不区分两个功能 | 桥为 6、普通功能为 2，同时要求 |

**要杀掉的变异**

| 变异 | 谁杀 |
|---|---|
| M1 不关 MSI；M2 不关 MSI-X | AC1、AC3 |
| M3 只在 `msix_fits` 成立时关 | AC1 第二条 |
| M4 写回 0 而不是只清 Enable；M5 清成 Function Mask（0x4000） | AC1 |
| M6 总是写，不看原来是否为 1 | AC2 |
| M7 桥除外 | AC1 第三条、AC4 |
| M8 表满时不关 bus master；M9 表满时不关 MSI | AC4 |
| M10 表满时连桥的 bus master 一起关 | AC4 |
| M11 `msi_ctl` 留着 Enable | AC1 末条（行为上等价：`MSI_RO` 会滤掉） |

这是设计时的清单，实际跑了 23 个，见“结果”。

## 门禁

| 门禁 | 在哪 | 说明什么 |
|---|---|---|
| `make host-test`（每个提交），变异 | 本机，限线程，或 D | 唯一能证明这两处的 |
| `make test`、`test-linux`、`test-x86`、`test-x86-dm`、`test-x86-linux`（SVM 与 VMX） | D | 直通的 MSI / INTx 回归；真 Linux 驱动自己打开 MSI |
| RK3588，`linux_smmu` 镜像，两个 VM 到 shell，VM1 网卡 MSI-X 计数前进 | 板子 | 回归 |

服务器 S 已停用，全部改在 D 上跑。全绿不证明缺口已修：门禁里没有摆出固件留下 MSI 的设备。

## 计划（已执行）

1. **RED**：在基线上写 AC1–AC5，确认 AC1、3、4、5 按写明的原因失败，AC2 通过。不为缺口 1 加用例：没有改动，竞态的结论在 `race.txt`。
2. **GREEN**，两个修复提交，再一个测试提交：
   - `[kernel][fix] pci: MSI and MSI-X off from the scan on`
   - `[kernel][fix] pci: quiet a function the table has no room for`
   - `[tests][test]`：AC1–AC5。
3. 变异、门禁、板测，合入时改上面列的文档。

时间盒：半天。到期没做完的记为已知缺口。

## 结果

**与设计的差异**：设计草图有一个辅助函数 `msg_off` 和一份先填好的局部结构；实现把清 Enable 写进循环，用 `spare` 代替，更短。行为有一处更宽：同一功能的第二个 MSI、MSI-X 能力也关（草图只看第一个 MSI，以及记录下来之前的 MSI-X）。设计写错的一处，“表放不下的 MSI-X 对 guest 隐藏”，由审查测出，上文已改。

| 项 | 结果 |
|---|---|
| RED，基线 7a2e9917，10 遍（`red/base10-*.log`） | `pt_pci_test`、`x86_pci_test` 每遍都因 AC1、3、4、5 写的原因失败；AC2 通过 |
| 草图，50 遍（`red/sketch50.log`） | 0 次失败 |
| 变异（`green/mutants.txt`） | 23 个杀掉 21 个。活下来的：表满时先关 MSI 后关 bus master（等价）；第二个 MSI-X 不关（只有不合规的设备才有两个，不加用例） |
| 每个提交单独（`green/builds.sum`） | qemu_virt、RK3588（各含 SMMU 配置）、x86 SVM / VMX 构建 0 警告，arch 边界检查和 `make host-test` 通过 |
| `test-x86`（D，`green/sum`） | SVM、VMX 都通过 |
| `make test`（D） | 第一次停在 `throttle`（“vm1 throttle shortened the stall”）；单独重跑通过，1029 s。归因于主机负载，是推断：本片不在这条路径上，同一断言在没有本片代码时也失败过。让这个用例不受主机抖动影响，应另开一片（2026-12-28 补：已修，见 [spec](2026-12-28-wall-clock-scenarios.md)） |
| 独立审查（`review.md`） | PASS，无 blocking、major。2 条 minor 是已知缺口 1、2；2 条 nit（`pci.h` 的说法、S）已改 |
| 共用门禁（D，栈顶 6f611076，与 ID 寄存器过滤那一片叠在一起，`stack9/gate/sum`） | `make test`（868 s，`throttle` 这次第一遍就过）、`test-soak`、`test-linux` 两遍、`test-x86`、`test-x86-linux`、`test-x86-dm`（各 SVM 与 VMX）、OP-TEE 都通过。直通设备在真 Linux 驱动下收到中断：arm64 的 INTx、MSI、MSI-X（含 root port 后和 SR-IOV VF），x86 的 INTx、MSI、MSI-X |
| 同一轮里唯一的失败 | `test-qemu-gfuzz`，`GFUZZ_CPU=max,sve=off,sme=off`：guest 读 SMIDR_EL1 得到 EC 0x18。基线 d9d94e83 在同一步同样失败，与本片无关，未修；`GFUZZ_CPU=max` 通过 |
| RK3588，`linux_smmu` 镜像（`stack9/board/`，2026-12-28） | 两个 VM 都到 shell。VM1 的 RTL8125B 由 r8169 打开 MSI-X（Message Control 0x801f，与基线镜像相同）；VM1 重启、网卡 unbind / bind 之后仍可用，发 200 个包，中断计数 1 → 202。没有对端，只验证了发送。板子已恢复原镜像 |

真实固件是否留下 MSI，没有证据：板测和门禁都是回归，不证明缺口已修；证明在 host 测试和变异。

## 已知缺口

1. **没记录的 MSI-X 原样透传**（审查 m1，host 上测得；原有，不是本片引入）。表或 PBA 放不进 BAR 的 MSI-X 只是不记录，guest 能看到它、能写 Enable；`pci_vdev_quiesce` 只在 `msix != 0` 时关，所以 Enable 可以留到 VM 之后，再次分配时仍为 1。没有 FLR 的这种设备，下一个只用 INTx 的 VM 又会收不到中断，除非它的驱动自己看并关掉（它读到的是真值，Linux 会关）。消息仍被 IOMMU 或 ITS 挡住，没有隔离问题。**后续**：已修，VM 看到的是写不进的 Null Capability，见[没记录的 MSI / MSI-X 能力，与没人用的功能的 INTx](2026-12-28-msix-unfit-table.md) R1。
2. **表满的功能没有关 INTx**（审查 m2，读 + 推断）。关 bus master 和 MSI 都不拦 INTx；MSI 关掉后，有未处理中断的设备反而可能拉起它。没绑定的引脚是屏蔽的，只有和直通设备共用引脚时，那个 VM 才会反复收到没人处理的电平中断。记录了但没分配的功能也不关，后果相同。**后续**：两种情况都已修，扫描时就置 INTx Disable，见[同一份 spec](2026-12-28-msix-unfit-table.md) R2。
3. 没有 IDT 门的向量仍会停掉整机。修复后剩下的发送者：表满时没记录的 PF，固件又打开了它的 VF（VF 不应答扫描）；头类型 2 的 CardBus 桥；没编号的桥后面的功能，扫描不到（x86）。重做条件：任何真机出现 `EXCEPTION vector 13`（或 11）且错误码指向 IDT，或 PCI segment 不止一个。
4. 缺口 1a、1b、1c，见第 1 节的条件。
5. 首次交出仍不复位设备，见来源 spec 的已知缺口 2。**后续**：已修，见[首次交出也复位](2026-12-28-first-handover-reset.md)第 1 节。

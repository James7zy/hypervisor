# 直通设备交接的三个小缺口：清待决、EL2 代发 DIR、固件留下的 bus master

- 状态：已实现；独立审查、共用门禁、RK3588 回归通过。2、3 的效果只在 host 上证明，见“门禁”
- 基线：b6156e02，行号都是基线的；`A/` = `hypervisor/arch/arm64/`，`P/` = `hypervisor/common/pci/`
- 来源：spihand 审查第 4 条与复审末条；SMMUv3 配置次序 spec 的已知缺口 3
- 实验（一次性，不提交）：`rk3588-gates/ptrel/arch/`：`exp-vgic_race_test.c`、`exp-pt_pci_test.c`、结果 `exp.txt`、草图 `sketch-*.diff`、草图下的 `host-test.log`（rc 0）
- 日志：`rk3588-gates/ptrel/` 的 `red/`、`green/`、`review.md`；共用门禁与真机在 `rk3588-gates/stack8/` 的 `gate/`、`board/`

证据等级：**复现** = host 上用产品代码确定地复现；**读** = 读代码或源码；**推断** = 由规范或代码推出，没有观察到。三项都没有在 QEMU 或真机上观察过。

## 结论

| # | 缺口，在哪 | 谁能触发 | 代价 | 证据 | 裁定 |
|---|---|---|---|---|---|
| 1 | 释放时逐个清 vCPU 的待决集合，不持 `vgic_lock`，`A/guest/vm.c:652-653` | guest 改这条线的路由，同时 Service VM 释放它 | 旧主人多一次软件中断。不出本 VM | 复现（A） | **接受，不加锁**；只改过时的注释 |
| 2 | guest 的 DIR 由 EL2 代发，之后没有 `isb` + `dsb` 就可能写 `pt_seen`，`A/vgic/vgic.c:601-603` | EOImode = 1 的 guest，且同一次陷入中该线被释放。Linux 在 EL1 用 EOImode 0，不走这里 | 下一个主人的中断被提前停用 | 次序：复现；真的晚到：推断，窗口极小 | **已修**，两行 |
| 3 | 首次交出不关 bus master，`P/pci.c:204-205` 扫描后写回固件的命令字 | 固件留下在跑的设备（如 PXE 之后的网卡）；RK3588 的链路由 hypervisor 拉起，arm64 的 QEMU 没有固件，所以那里没有；x86 的 QEMU 有 SeaBIOS，没有查它留下什么 | 见下：隔离基本成立，但 guest 的 RAM 会被写坏；AMD 上一条旧 MSI 能停掉整机 | 位保留：复现；后果：读、推断 | **已修**，一处，在扫描里 |

## 1. 清待决：不值得改

`vgic_spi_follow`（`vgic.c:732`）在 `vgic_lock` 下把副本从 vCPU 1 搬到 vCPU 0；释放刚清过 vCPU 0，副本就留下了（复现 A）。加锁后 A 消失。

但加锁不能兑现“释放后没有残留”：`ptdev_irq` 过了 `virq.lock`、还没写待决集合时（`common/irq/virq.c:100、:140`），整个释放可以插进来，锁下仍然残留（**复现 B**，加锁前后结果相同）。`vgic_flush` 手里取出又放回的副本同理（读）。这些只要设备恰好发中断就行，不比 A 少见。

残留为什么无害：
- 待决集合属于 VM，到不了别的 VM。`pt_phys` 已是 0，列出时是软件副本，EOI 不碰物理线。
- 同一个 VM 又绑定同一条虚拟线时，残留会带上 HW 链接，EOI 可能提前停用本 VM 自己的线，电平线多来一次（读）。
- 重启与销毁不受影响：vCPU 已停，`irq_shut` 挡住在途的投递。

KVM 解绑只清 `hw` 位，待决状态根本不动（`vgic.c:492`）。ACRN 屏蔽引脚后删表项，没有每 vCPU 的集合。

只改了注释：`vm.c:636-647` 原来说清集合“不需要排斥改路由，改路由不碰它们”，6ce225dd 之后这不再是真的。

## 2. EL2 代发的 DIR

规范 IHI 0069H.b 12.1.6：系统寄存器发出的停用，要在上下文同步事件之后再有一个 DSB（共享域不限），才保证被观察到。guest 自己的停用由 `el1_sync_handler` 入口的 `dsb nsh` 覆盖；EL2 代发的在它之后。`vgic_flush` 开头的 `pt_check` 就写 `pt_seen`，`ptdev.c` 的 `drained` 据此把线交给别的 VM。

**逐处核对 EL2 的停用写入**（读）：

| 位置 | 之后有谁依赖它完成 | 结论 |
|---|---|---|
| `vgic.c:601`，guest 的 DIR，SPI | `pt_seen` → 别的 VM 的绑定 | **修** |
| `vgic.c:599`，guest 的 DIR，PPI | 本 pCPU 的切换（`vgic_save` 读 Active） | 返回 guest，下次陷入入口有 DSB；修复顺带覆盖 |
| `vgic.c:650`、`:675`，vtimer | 同上 | 同上，同一次陷入里不切换 |
| `irq_handler.c:42`、`:116`、`:143`、`:168`、`:193`，SGI、PPI、EL2 自己的线 | 无：线不换主；`gic_ppi_set_enable` 自带 DSB | 不改 |
| `irq_handler.c:157`，PMU | `vgic_pmu_reset`：使能前已有两组 `dsb sy; isb` | 不改 |
| `irq_handler.c:215`，没有绑定的 SPI | 见已知缺口 1；那是软件竞争，屏障治不了 | 接受 |
| 各处 `gic_priority_drop`（EOIR1） | EOImode = 1，只降优先级，不停用 | 不改 |
| `GICD_ICACTIVER`：`vgic.c:355`、`:802`、`:974`，`vgic_v3_mmio.c:503`，`vm.c:651` | 下一次绑定写同一个 Distributor | 不改：前四处在 `pt_lock` 内，`vm.c:651` 在 `ptdev_lock` 内；同一外设的 Device 写按解锁、加锁的次序到达（Linux 在 arm64 上不需要 `mmiowb` 也是靠这个） |
| `gic_ppi_set_active` | 自带 `dsb sy; isb` | 不改 |

别人：Linux 与 xvisor 写 DIR 后只有 `isb`，但它们不用一个内存标志把线交给别人。KVM 在 SRE = 1 时退出不加 DSB，同样没有这种交接。

**设计**：`vgic_deactivate` 的 `if (HW)` 块末尾加 `asm volatile("isb"); dsb_ish();`，在 `vgic_flush` 之前。用 `dsb_ish()` 而不是裸 `dsb nsh`：强度足够，而且 host 测试能看见它。

## 3. 固件留下的 bus master

**“DMA 落进新主人自己的 RAM”成立吗**（读）：

| 时段 | DMA | MSI |
|---|---|---|
| 扫描之后、IOMMU 打开之前 | **不受任何限制** | 不受限制 |
| IOMMU 打开、未分配 | 挡住 | VT-d 挡住。**AMD-Vi 放行**（`amdvi_tbl.h:39-43`，`IV` = 0）：没有 IDT 门的向量（`x86/common/cpu.c:69-77`）引起异常，`x86_exception` 停掉整机 |
| attach 之后 | 固件的物理地址被当作 GPA。只落在本 VM 的域里，域外被挡并记录；域先映射后 attach，没有半张表 | 重映射项全空，挡住；ARM 上门铃页在域里，但没有映射的 EventID 被 ITS 丢弃 |

- 所以不越过隔离，但**不等于无害**：静态 VM 的镜像在首次创建前就已在 RAM 里，之后不再清零（只有重启才清零再 attach，那时设备已静默）；旧接收环会把网络上的包写进 guest 内核。DM 拉起的 VM 同理，页是它自己的。
- guest 的期望：PCI 规定 Command 复位值为 0，Linux 驱动自己调 `pci_set_master`。VFIO 打开设备的第一步就是 `pci_clear_master`（`vfio_pci_core.c:517`），再复位。没有正常驱动依赖固件留下的 1。
- ACRN 首次交出时不关（`pci_pt.c:622` 只对 pre-launched VM 关 INTx）；Xen 只在设备故障过多时关（`passthrough/pci.c:1206`）；xvisor 的直通没有这一步。这里跟 VFIO。

**设计**：`record()` 里，关解码之前，`if (type == 0U && !pci_pt_hyp(p)) cmd &= ~4`。三个架构共用。
- 放在扫描里，因为那时没有任何设备有主人，一处就盖住表里前两行和首次交出。
- 先关再探测 BAR：后面的配置读把在途的 posted 写推完（PCIe 次序规则，推断）。
- 除外 `pci_pt_hyp`：桥（06xx）靠这一位转发；AMD 的 IOMMU 本身是 PCI 功能（0806）。它们从不交给 VM。
- 头类型为 1 的也除外：有的根端口类码是错的（RK3588 的就要修，`pcie_link.c:118`）。只看类码会关掉它的转发，后面的设备照样能分配，DMA 和 MSI 却停在端口上，没有日志（评审发现；命令字复现，真机后果推断）。
- 再次交出不变：`pci_vdev_quiesce` 已经关了。VF 的这一位复位为 0。

## 放弃的方案

| 方案 | 为什么不 |
|---|---|
| 1：清集合时持 `vgic_lock` | 只堵一个窗口，另外的还在（复现 B），还让人以为没有残留 |
| 2：把屏障放进 `gic_deactivate` | 每个 EL2 中断都付钱，而那些线不换主 |
| 2：放进 `vgicd_spi_hw` | 它的另外几个动作是 MMIO，不需要 |
| 3：在 `pci_vdev_assign` 里关 | 在 attach 之后，窗口还在；也盖不住 IOMMU 打开之前和 AMD 的 MSI |
| 3：在 `iommu_assign` 之前关 | 那时还不知道设备有没有别的主人，会关掉别人的；还要改三个调用点 |
| 3：首次交出也做 FLR | 每个功能约 100 ms；关 bus master 已够，见已知缺口 2（**后续**：不够，已改为也做） |

## 范围

改：`A/vgic/vgic.c`（2）、`P/pci.c`（3）、`include/pci.h` 里 `pci_scan` 的约定、`A/guest/vm.c` 的注释（1）；测试 `tests/host/vgic_race_test.c`、`pt_pci_test.c`、`x86_pci_test.c`；ADR-0043 一条修订（首次交出）。
不改：`ptdev.c`、`irq_handler.c`、`pci_vdev.c`、IOMMU 后端。不加新文件、新接口。

## 验收标准

**AC1（缺口 2）** `vgic_race_test` 加一个定向用例。
- 摆放：线 0 绑给 VM 0、路由到 vCPU 0，投递并列出；把那个 LR 从 Pending 改成 Active（HW = 1）；`ICH_VMCR.VEOIM`（位 9）= 1；`vm[0].pt_gen` 加 1（代表另一条线的释放）；调 `vgic_deactivate(线 0 的虚拟号)`。
- 在假的 `gic_deactivate` 里设 `host_on_barrier`，钩子记下当时的 `pt_seen`。
- 要求：DIR 发出一次；钩子跑过；钩子里 `pt_seen` 还是旧值；返回后等于 `pt_gen`。
- 基线：钩子没跑，`pt_seen` 已更新，失败。

**AC2（缺口 2）** 反汇编 `vgic_deactivate`：HW 路径上，`bl vgicd_spi_hw` 与 `bl vgic_flush` 之间依次有 `isb`、`dsb ish`。

**AC3（缺口 3）** 扫描前命令字为 6（内存、bus master），`pci_scan` 之后：
- 普通功能（含桥后面的）为 2：只少了 bus master，解码保留；
- 0600、0601、0604、0806，以及类码为 0 的 type 1 桥，仍为 6；
- 普通功能的 BAR 第一次写全 1 时，命令字的位 0–2 都是 0。

`pt_pci_test` 与 `x86_pci_test`（`pci_scan(false)`，固件编过号）各查一遍。基线：普通功能仍为 6，失败。

**AC4（缺口 3）** `pt_pci_test`：上面那样的设备分配给 VM 后，guest 读 Command 的位 2 为 0；写 6 后设备为 6。

**AC5（缺口 1）** `vm.c` 的注释不再说改路由不碰待决集合，并写明可能留下一次软件中断、为什么无害。代码不变。

**AC6** 每个提交单独构建并通过 `make host-test`；原有用例不改断言。

### 可能的假通过

| 标准 | 怎样会假通过 | 怎样防 |
|---|---|---|
| AC1 | `vgic_flush` 自己的屏障触发了钩子 | 必须在钩子里比较 `pt_seen`，不能只看钩子跑过 |
| AC1 | `pt_gen` 没变，或 LR 不是 HW + Active，根本没发 DIR | 断言 DIR 次数为 1，返回后 `pt_seen` 确实变了 |
| AC1 | host 看不出屏障强度，也看不见 `isb` | AC2 |
| AC3 | 命令字本来就是 0 | 先断言扫描前为 6 |
| AC3 | 整个命令字被清掉 | 要求等于 2，不是“位 2 为 0” |
| AC3 | 测试板没有 0806 的功能 | 加一个，先断言它被记录 |
| AC4 | `!bus_fake` 时假读恒为 6 | 用真的假配置空间 |

### 要杀掉的变异

这是设计时的清单。最后跑了 25 个，编号以 `stack8/gate/mutants-ptrel.py` 为准，见“结果”。

| 变异 | 谁杀 |
|---|---|
| V1 去掉 `isb` 与 `dsb` | AC1 |
| V2 屏障移到 `vgic_flush` 之后 | AC1 |
| V3 只去掉 `isb`；V4 `dsb` 换成 `dmb` | AC2（host 杀不掉，如实记录） |
| P1 不清 bus master | AC3 |
| P2 去掉 `pci_pt_hyp` 的除外；P3 只除外 0600 | AC3 |
| P4 只在最后写回时清 | AC3 第三条 |
| P5 连内存解码一起清 | AC3 |

## 门禁

| 门禁 | 在哪 | 说明什么 |
|---|---|---|
| `make host-test`（每个提交），上面的变异 | 本机 | 唯一能证明 2、3 的次序与位 |
| `X86=vmx test-x86` | S（之后停用，改在 D） | x86 直通回归：驱动自己打开 bus master |
| `make test`、`make test-linux`、`test-x86`（SVM）、`test-x86-dm`、`test-x86-linux` | D | 同上；真 Linux 驱动在直通设备上做 DMA |
| RK3588，`linux_smmu` 镜像，两个 Linux VM 到 shell | 板子 | 回归。VM1 直通 RTL8125，经真实的 SMMU-600（从 2026-12-13 起就跑这个驱动）：扫描关掉 bus master 之后，网卡驱动要自己打开才能发包。**不能证明 2、3**：没有固件留下在跑的设备，Linux 也不用 DIR |

QEMU 不建模 DIR 的延迟，门禁里也没有摆出固件留下在跑的设备，所以全绿不证明 2、3 修好了。

## 结果

### 提交

叠在 bedcf436 上，和后面另外五个提交一起过共用门禁，叠顶 7a2e9917。

| 提交 | 内容 |
|---|---|
| 5bc9b21f `[arch_virt][fix]` | 缺口 2 的屏障；缺口 1 的注释 |
| aabd0a6b `[kernel][fix]` | 缺口 3，扫描时关 bus master |
| 7ddb0307 `[tests][test]` | AC1、AC3、AC4 |

与草图相比，评审后多了头类型的除外和 `pci_scan` 的约定；其余只有注释措辞不同。比设计多查的：命令字的其他位（I/O、奇偶校验、SERR#）原样保留；没有扫描到的功能不动。

### 证据

| 项 | 结果 |
|---|---|
| RED，基线 b6156e02，10 遍（`red/base.log`） | `pt_pci_test`、`x86_pci_test`、`vgic_race_test` 每遍都以 AC 里写的原因失败；`pt_pci_root_test` 不受影响 |
| 带修复 | 草图 50 遍 0 次失败（`red/sketch.log`）；叠顶 5 遍 0 次失败（`stack8/gate/ptrel-unmut.log`） |
| 变异（`stack8/gate/mutants-ptrel.log`，每个 3 遍） | 25 个杀掉 21 个，含“只按类码除外”和“只按头类型除外”。活下来 4 个，见下 |
| AC2（叠顶，`stack8/gate/disasm.log`） | SPI、PPI 两条路径都经过 `isb`、`dsb ish`，再到 `bl vgic_flush`。基线没有这两条（`red/disasm.log`） |
| 每个提交单独 | qemu_virt、RK3588、x86 SVM / VMX 构建 0 警告，arch 边界检查通过（`stack8/gate/builds.sum`）；`make host-test` 在本机 rc = 0（`sumH`） |
| 独立审查（`review.md`） | PASS，无 blocking、major。1 条 minor：除外要看头类型，已修并加用例；2 条 nit：`pci_scan` 的约定已补，另一条是已知缺口 5。审查看的是 858d2b00；之后的修复没有再送审，由本环架构师核对差异和变异 |
| 共用门禁，叠顶（`stack8/gate/sum`） | D 上 rc = 0：`make test`，`test-linux` 两遍，`test-soak`，`X86=svm` 的 `test-x86`、`test-x86-linux`、`test-x86-dm`，`X86=vmx` 的后两个，OP-TEE tee。`X86=vmx test-x86` 在 S 上 rc = 0（`sumS`）；S 随后宕机，那里没跑成的 host-test 改在本机跑 |
| RK3588，`linux_smmu` 镜像，叠顶，两次上电（`stack8/board/`） | VM1 的 RTL8125：Command 0406，解绑后 0402，再绑定并启用后 0406；发 200 个包，MSI-X 从 1 到 201，两次相同。第一次另跑了 VM1、VM2 重启和 DM 启停等回归，都通过；但总的 rc = 1，因为 CPU1 上下线那一步，见下。第二次改了脚本，只跑那一步和网卡，rc = 0 |

活下来的变异：V3 去掉 `isb`，V4 `dsb` 换成 `dmb`，V8 两者对调。这三个 host 看不见，只有 AC2 的反汇编和注释守着。V7 只对 SPI 加屏障：不是缺陷，PPI 不换主，见第 2 节的表。

### 真机第一次的那一轮

一边给 VM0 的串口打字，一边让 CPU1 上下线 20 轮。第一次的第 1 轮记为坏：搬到 CPU1 后的窗口里 0 次中断。**裁定：不是产品缺陷，是脚本。** 依据是两次的原始控制台：

- **没有丢也没有合并**（观察到的计数）：第一次打了 254 行，收到 254 行，行行完整。每行 16 个字符，共 4064 个；中断增加 5072 次，余 1008。第二次 4672 个字符，中断增加 5691 次，余 1019。余数是命令本身的字符和输出；第二次的命令恰好多 11 个字符（`(sleep 3; ty)` 对 `ty`），差正好是 11。若中断曾被扣住，积下的字符会合并成更少的中断：那个窗口约 80 个字符，差会大得多。
- **没有投错 CPU**（观察到的计数）：第 1 轮关 CPU1 的那一段按所有 CPU 求和，也是 0，其余各轮是 6 到 10。所以那时没有输入，不是中断去了 CPU0。
- **输入开始得晚**（推断：读脚本，控制台没有时间戳）：测试在发出命令约 1.0 s 后开始，脚本 1.5 s 后才打字。第 1 轮关掉 CPU1 之后的窗口有 49 次，其余 58 到 60 次，与打字在这个窗口开头才开始相符。第二次让测试多等 3 s，多出 38 行，按每字符 5 ms 正是 3 s；20 轮全好。
- 另一处失败是结果行前面有提示符，脚本的匹配不认；那一行在控制台里是好的。

这一步用的是 vuart 的软件中断，不是直通线，Linux 也不发 DIR：它是回归，不证明第 2 节。

## 已知缺口（不在本片）

1. **应答与换主**：某 pCPU 应答了 SPI，还没到 `irq_handler.c:215` 的停用时，线被释放并交给了别的 VM，这次停用会打在新主人头上。只有该 pCPU 正跑第三个 VM 时 `drained` 才不等它。窗口是几条指令对两次 hypercall，要靠嵌套虚拟化的抢占才可能；代价是一次电平中断重来（读）。重做条件：真机上见到，或释放与绑定合成一次 hypercall。**后续**：已复核，边沿也不丢，接受不改，见[应答与换主的竞争；固件留下的 MSI](2026-12-28-spi-ack-owner.md)第 1 节。
2. 首次交出不复位：guest 驱动打开 bus master 时，若还没复位设备，旧环会继续跑，落在本 VM 的 RAM。~~Linux 驱动一般先复位（推断）。~~重做条件：某块板的固件留下在跑的设备。**后续**：已修，见[首次交出也复位](2026-12-28-first-handover-reset.md)第 1 节；igb、igbvf、e1000e、nvme 都是先开 bus master 后复位。没有 FLR / AF FLR 的设备仍是缺口。
3. 固件若留下 MSI Enable = 1，影子却显示关：物理 MSI 被挡，设备又不发 INTx，只用 INTx 的 guest 收不到中断（读）。条件同上。**后续**：已修，扫描时关，见[应答与换主的竞争；固件留下的 MSI](2026-12-28-spi-ack-owner.md)第 2 节。
4. 没有 IOMMU 的 x86 机器上，扫描也会关掉显卡等设备的 bus master，固件的画面可能停住。hypervisor 用串口，这类机器也不能直通，接受。
5. **扫描不关的功能**：设备表满时没记录的，以及桥、0806 和其他 06xx。它们不能分配给任何 VM。没记录的功能，IOMMU 打开后 DMA 被挡；但在 AMD 上，固件给这些功能留下的 MSI 照样放行（`IV` = 0），向量没有 IDT 门就停掉整机，第 3 节表里的后果对它们仍然存在（评审，读；没有观察到）。重做条件：AMD 真机上设备表满，或见到这样的 MSI。**后续**：已修，没记录的功能也关 bus master，它们和桥、0806 的 MSI 都关；扫描读不到的功能仍在，见[应答与换主的竞争；固件留下的 MSI](2026-12-28-spi-ack-owner.md)第 2 节和已知缺口 3。

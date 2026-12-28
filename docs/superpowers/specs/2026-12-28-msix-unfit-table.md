# 没记录的 MSI / MSI-X 能力，与没人用的功能的 INTx

- 状态：已实现；独立审查 PASS；共用门禁与 RK3588 见“结果”
- 提交：3360e563（R2）、fe9320e4（R1）、8cb3a242（R3）、c916bed1（测试），叠在 1091095b 上。审查和单片门禁跑的是变基前的 2fecd4f8、3d5422d7、df15422e、7b2ddf31：之后产品代码没有变，只重排了一段注释，加了两处断言
- 基线：6f611076，行号都是它的；`P/` = `hypervisor/common/pci/`
- 来源：spiack 审查 m1、m2，加总架构师追加的一条（记录了但没分配的功能）
- 实验（一次性，不提交）：`rk3588-gates/msixraw/arch/`：用例 `x.inc`，结果 `src-base.txt`、`src-fix.txt`，草图 `sketch.diff`，现有用例配草图 `fix-*.txt`。RED、GREEN 的记录在 `rk3588-gates/msixraw/red/`、`green/`，审查 `review.md`

证据等级：**复现** = host 上用产品代码跑出来；**读** = 读代码或本地源码（Linux 6.12.103、Xen、ACRN、QEMU 11.1.4）；**推断** = 由规范或代码推出。PCI / PCIe 规范条文凭记忆，没有查原文。都没有在 QEMU 或真机上观察过。

## 结论

三处修，产品代码（不算头文件）+44 −6，不改 hypercall、HSM ioctl、DM：

- **R1**：扫描没有记录的 MSI / MSI-X 能力，VM 看到的是 Null Capability（ID 0），写不进去。
- **R2**：扫描之后，没有 VM 在用的功能都关着 INTx（命令字位 10），和收回之后一样；VM 读到的位 10 是复位值 0，直到它自己写命令字。
- **R3**：收回时把 MSI 的 Mask Bits 清零。

其余直通的能力逐个看过，接受，理由和重看条件见下表。

## 分诊

| # | 缺口 | 位置 | 谁能触发 | 代价 | 证据 | 裁定 |
|---|---|---|---|---|---|---|
| 1 | MSI-X 表**或** PBA 放不进 BAR：能力原样直通，Enable 写得进设备，收回不关 | 不记录 `P/pci.c:97-99`；直通 `P/pci_vdev.c:403、427、459`；只关记录过的 `:989-993` | 持有它的 VM；设备要不合规 | 没有 FLR 时，下一个 VM 读到 0x8000，设备不发 INTx。Linux 会自己关，别的驱动收不到中断。本 VM 也受害：它以为 MSI-X 可用。消息仍过 IOMMU / ITS，没有隔离问题 | 复现 | **修**，R1 |
| 2 | 同一功能的第二个 MSI 能力 | 只记第一个 `P/pci.c:87`；直通同上 | 同上；规范禁止一个功能有两个 | 同上；地址、数据也由 guest 写，留给下一个 VM 就是一次写进它 RAM 的 DMA（推断） | 复现（Enable 留下） | **修**，R1 顺带 |
| 3 | 表满的功能 INTx 开着，MSI 又被关了 | `P/pci.c:199-210` | 固件留下有未处理中断的设备 | 引脚与直通设备共用时，那个 VM 反复收到没人认的电平中断，Linux 会关掉这条线。不共用时引脚是屏蔽的 | 位保留：复现；后果：读、推断 | **修**，R2 |
| 4 | 记录了、还没分配过的功能，同 3 | `P/pci.c:199-200、221` | 同上，不需要表满，比 3 常见 | 同 3 | 同 3 | **修**，R2 |
| 4b | 收回之后的功能 | `P/pci_vdev.c:851、988` | — | 没有：位 10 已是 1 | 复现：设备 0400 | 不改 |
| 5 | 收回之后再分配，VM 读到位 10 = 1；只做 `cmd \|= 6` 的驱动收不到 INTx。**重启也一样** | `P/pci_vdev.c:851、988` 写 1，`:472` 沿用 | 不认识位 10 的 guest 驱动；Linux 不受影响 | 首次启动能用，重启后没有 INTx | 复现：0400 → 0406 | **修**，R2。不修的话，修 4 会把它提前到首次启动 |
| 6 | 记录过的 MSI 的 Mask Bits 直通，收回不清 | `P/pci_vdev.c:134`（注释）、`:989` | 上一个 VM 留 Mask = 1，设备没有 FLR | 不看 Mask 的驱动收不到 MSI。Linux 自己设置 | 复现：下一个 VM 读到 1 | **修**，R3 |

Linux 对位 10（读）：`do_pci_enable_device`（`drivers/pci/pci.c:2070`）在有引脚、没开 MSI 时清它。读到 0 或 1 都能工作，所以 R2 对 Linux 没有影响。

### 其余直通的能力：接受

只在设备没有 FLR / AF 复位时才留给下一个 VM，除非另外写明。`flr()` 的注释（`P/pci_vdev.c:814-818`）已经接受“没有复位的设备带着上一个 VM 留下的东西”，这里不另开口子。

| 能力 | 留下什么（host 上都已复现） | 对下一个 VM | 重看条件 |
|---|---|---|---|
| PCIe DevCtl、DevCtl2 | 错误上报、宽松次序、MRRS、超时、LTR。MPS、Phantom、ARI 本来就写不进 | 性能或错误上报；它读到真值，能自己改。有 FLR 时已恢复 | 同一台没有复位的设备在 VM 之间转手 |
| PCIe Link Control | ASPM、时钟位；**FLR 也不清**（注释已写） | 自己这条链路的省电状态 | 某块板上链路因此不稳，或一个多功能设备分给几个 VM。那时照 VFIO 改成只读 |
| PM | PME_En。D 状态已由收回处理 | PME 消息没人收；hypervisor 不开根端口的 PME 中断 | hypervisor 开始用 PME |
| AF | 无状态 | — | — |
| VPD | 地址寄存器；**写数据会改 EEPROM，任何复位都不恢复** | 内容可能被改。VFIO 也放行；VM 经 BAR 通常也能改 | 设备在互不信任的 VM 之间转手 |
| 厂商能力、能力之间的空间 | 任意 | 由设备决定。VFIO、ACRN 都原样放行；virtio 的 PCI_CFG 窗口必须可写 | 见到能从这里打开 MSI 的设备 |
| 扩展能力 | 没有：0x100 以上只有 PF 的 SR-IOV，走 `ext_read` / `ext_write`，其余读全 1、写丢弃 | — | 开放新的扩展能力时 |

## 设计

草图是 `arch/sketch.diff`。它有一处错，由 RED 找到，下面已改，见“结果”。

**R1**（`pci.c`、`pci.h`、`pci_vdev.c`）
- `struct pci_pdev` 加 `u64 nullcap`：位 i 表示 0x40 + 4i 处是一个没有记录的 MSI / MSI-X 能力头。`pci_scan_caps` 开头清零，每个能力处理完后：`en != 0 && c != msi && c != msix` 就置位。VF 借出时走同一个函数，自动覆盖。
- 读：这个双字只留 Next 指针（`& 0xFF00`），ID 和 Message Control 读 0；读到全 1（功能不应答）原样返回。写：丢弃。
- 只管头这一个双字就够：Enable 在里面，扫描时已关，之后再也打不开；后面的地址、数据、表偏移没有作用。所以收回时不需要清理。
- Null Capability 是规范里的 ID 0：没有内容，软件跳过它往下走。Linux 的 `__pci_find_next_cap_ttl` 只在 ID 0xFF 停；VFIO 的注释也写明 “ID 0 is a NULL capability”。

**R2**
- `record()`：`cmd = (cmd & ~4) | 0x400`，条件不变（类型 0，且不是 `pci_pt_hyp`）。记录的和表满的走同一行。命令字先写，之后才关 MSI，所以没有“MSI 已关、INTx 还开着”的窗口。
- `struct pci_vdev` 加 `bool cmd_set`，`shadow_reset` 清、VM 写命令字后置。没置时，VM 读到的位 10 是 0，写时合并的底值也是 0；**设备里仍是 1**，直到 VM 写命令字。
- 读到全 1 原样返回：功能复位后还没应答时，Linux 的 `pci_dev_wait` 靠命令字的双字是不是全 1 来判断；去掉一位，它会以为功能已经好了。
- 写的其他规则不变：在别的 BDF 上看到、线又不是它的，仍然强制为 1，写过之后读真值。

**R3**：`pci_vdev_quiesce` 关掉 MSI 之后，有逐向量屏蔽（`msi_ctl` 位 8）就把 Mask Bits 写 0。

设计模式：没有适用的，也不需要新结构；沿用影子寄存器的做法。

别人怎么做（读）：

| | 表放不进的 MSI-X | 没有虚拟化的能力 | 位 10 |
|---|---|---|---|
| VFIO + QEMU | QEMU 拒绝整个设备（`vfio_msix_early_setup`） | 不认识的从链上摘掉；认识但没有写规则的只读 | 打开时清 0 给用户看，关闭时置 1 |
| Xen vPCI | — | DomU 只看得到 MSI、MSI-X | — |
| ACRN | 不检查，照样记录 | 原样直通 | 只对 pre-launched VM 置 1 |

xvisor 没有查。

## 放弃的方案

| 方案 | 为什么不 |
|---|---|
| Enable 只读，能力仍可见 | 驱动以为 MSI-X 开了，不会退回 MSI / INTx，自己先没有中断 |
| 收回时清理 | 只治下一个 VM，持有者仍受害；还要在收回时再走一遍能力链 |
| 改写前一个能力的 Next 指针 | 要记前驱，链头是 0x34 时另算，连着两个时再合并；Null Capability 效果相同 |
| 不给分配这种功能 | 它的 INTx 或 MSI 是好的，现在能用的会变成不能用 |
| 放不进也虚拟化 | 表在哪里都不可信 |
| 能力白名单（Xen、VFIO） | 更严，但要逐个定写规则，会改变今天能用的设备；上表没有一项值这个价 |
| 收回时恢复整段配置空间 | 有 RW1C 和 VPD 的副作用 |
| 位 10 只对表满的置 1 | 4 比 3 更常见，同一行代码 |
| 分配时把设备的位 10 清 0 | 那时线可能还没绑给它，正好重现缺口 4 |
| 位 10 照实读 1 | 不改 5，还让它提前到首次启动 |

## 范围

改：`P/pci.c`、`P/pci_vdev.c`、`include/pci.h`（字段；`pci_scan` 与 `struct pci_pdev` 的约定；`pci_vdev.c` 那段说明里命令字和能力的两句）。测试：`pt_pci_test.c`、`x86_pci_test.c`、`pci_vdev_test.c`、`pci_cfg_fuzz_test.c`。ADR-0044 加一句修订（R1）。

不做：
- 桥自己的 INTx（热插拔、PME）。桥不给任何 VM，没有 VM 会处理；重看条件：某块板的固件留着热插拔中断，且与直通设备共用引脚。
- PCI 2.2 设备没有位 10，拦不住；重看条件：板上有这样的设备与直通设备共用引脚。
- PF 的 VM 只读地看没借出的 VF（`pci_vdev_vf_read`）：仍是原样，写不进，无害。
- throttle 用例和门禁脚本属于 loadflake。

一处行为变化：固件开着解码、只用 INTx、又从不写命令字的驱动，首次启动不再收到 INTx。它在重启后本来就没有解码。仓库里没有这样的 guest：`smmu.c`、`ptreset.c`、`pt1.S` 都自己写命令字，其余是 Linux。

另一处只在 qemu_virt：VM0 的 ECAM 里有一个不经 `pci_vdev` 的裸窗口（00:03.0），会直接看到位 10 = 1。用它的 guest 自己写命令字，也不用中断。

## 验收标准

用真的假配置空间，经 VM 的 ECAM 陷入访问（`pt_pci_test` 的 `rd` / `wr`）。设备用 00:01.0，运行期分配给 `vm[2]`，没有 FLR。

**AC1（R1）** 三种摆法各跑一遍：表越过 BAR4；只有 PBA 越过；MSI 在 0x50 之外，0x70 再放一个 MSI。对没记录的那个能力头 c：
- c 处 4 字节读：ID 和 Message Control 为 0，Next 是真值；1 字节读 c、c+1，2 字节读 c+2 与之一致；
- 沿链走，仍能到达后面的能力；记录过的 MSI / MSI-X 照旧读写；
- 对 c 做 1、2、4 字节的写（含 Enable），设备里这个双字不变；
- c + 4 处的双字仍是设备的值；
- 收回，再分配，设备的 Enable 仍为 0，VM 读到的与第一次相同。
- 基线：设备变成 0x8000，收回后还在。

**AC2（R1）** VF：没记录过的 MSI-X 在借出后同样是 Null。同一条记录先借出一个放不进的，改成放得进再借出，`msix` 有值且读到 ID 0x11（`nullcap` 清零了）。

**AC3（R2）** 扫描前命令字为 6（一个为 0x0147）。扫描后：类型 0 的普通功能为 0x0402（0x0543），表满之后的也是；桥、0600、0601、0806 不变。任何一次把 MSI / MSI-X Enable 从 1 写成 0 时，若它是上述普通功能，命令字位 10 已经是 1。`pt_pci_test` 与 `x86_pci_test` 各查一遍。

**AC4（R2）** 首次分配、收回后再分配、VM 重启后、guest 自己 FLR 后，四种情况：
- VM 读命令字，位 10 为 0；首次分配时设备里仍是 1，读不改变它；
- VM 写 `读到的值 | 6`，设备位 10 变 0。分别用 2 字节写，和只写低字节（写 0x06）；
- VM 写 0x406，读回位 10 为 1；
- guest FLR 后功能迟迟不应答时，命令字（1、2、4 字节）和 Null 头都读全 1。

**AC5（R2）** 在别的 BDF 上看到、线没有绑给它的功能：写前读 0；写 6 后设备仍为 1，读回 1；绑定后再写，变 0。`pci_vdev_test` 的 `test_cmd` 原断言不变。

**AC6（R3）** 有逐向量屏蔽的 MSI，32 位和 64 位各一个：VM 写 Mask = 1，收回后设备里为 0。没有逐向量屏蔽的 MSI，收回时它后面的那个双字没有被写。

**AC7（fuzz）** `pci_cfg_fuzz_test` 的假板加一个放不进的 MSI-X。每步之后：它的 Enable 恒为 0；没有 VM 持有的非 VF 功能，位 10 为 1。

**AC8** 每个提交单独构建（qemu_virt、rk3588、x86 SVM / VMX）0 警告，并通过 `make host-test`。

### 可能的假通过

| 标准 | 怎样会假通过 | 怎样防 |
|---|---|---|
| AC1 | 能力其实放得进，走的是影子 | 先断言 `msix == 0`，且设备里 c 处的 ID 是 0x11 |
| AC1 | 假设备有 FLR，复位清掉了 Enable | 断言 `flr_n == 0` |
| AC1 | 第二个 MSI 与第一个的 Mask 寄存器重叠（草图实验的第一版就是） | 64 位、带屏蔽的 MSI 占 24 字节，放在 0x70 |
| AC2 | 借出没有重新扫描 | 断言 `msix_n` 变了 |
| AC3 | 位 10 本来就是 1 | 先断言扫描前为 6 |
| AC3 | 没有一次 Enable 从 1 到 0 的写，次序检查空跑 | 计数，要求非 0 |
| AC4 | 测试先写过命令字 | 每种情况的第一个访问必须是读；重启前先写一次，保证标志置过 |
| AC4 | guest FLR 后设备位 10 本来就是 0 | 这一例只证明没有回归，不计入杀变异 |
| AC6 | 设备有 FLR | 同 AC1 |
| AC7 | VF 的位 10 是硬连线 0 | 排除 VF，并要求检查次数非 0 |

### 要杀掉的变异

| 变异 | 谁杀 |
|---|---|
| R1a 只看 MSI-X，不看第二个 MSI；R1b 相反 | AC1 |
| R1c 只挡写；R1d 只改读 | AC1 |
| R1e Next 也读 0 | AC1 沿链走 |
| R1f `nullcap` 不清零 | AC2 |
| R1g 记录过的也算进去 | AC1，现有用例 |
| R1h 只查表，不查 PBA | AC1 |
| R2a 只对表满的置位；R2b 只对记录的 | AC3 |
| R2c 桥或 `pci_pt_hyp` 也置位 | AC3 |
| R2d 先关 MSI，再写命令字 | AC3 次序 |
| R2e 去掉读的视图 | AC4 |
| R2f 写的合并底值用设备真值 | AC4 只写低字节 |
| R2g `shadow_reset` 不清标志 | AC4 重启 |
| R2h 写后不置标志 | AC4 读回 0x406，AC5 |
| R2i 分配时直接清设备的位 10 | AC4“设备里仍是 1” |
| R1i 头后面的双字也藏掉 | AC1 |
| R1p、R2m 不应答时不返回全 1（Null 头、命令字） | AC4 |
| R3a 不清 Mask；R3b 偏移不分 32 / 64 位；R3c 没有屏蔽也写 | AC6 |

## 门禁

| 门禁 | 在哪 | 说明什么 |
|---|---|---|
| `make host-test`（每个提交），变异 | 本机，最多 4 线程 | 唯一能证明 R1、R3，以及 R2 的位 |
| `make test`、`make test-linux` | D | arm64 直通回归；`edu_dma` 走 INTx，证明 Linux 自己打开它 |
| `X86=svm`、`X86=vmx` 的 `test-x86`、`test-x86-dm`、`test-x86-linux` | D | `pt1.S` 查命令字和 INTx；igb / e1000e 的首次分配与再分配 |
| RK3588，`linux_smmu` 镜像，两个 Linux VM 到 shell，网卡解绑再绑定 | 板子 | 回归：RTL8125 仍能初始化、发包 |

不用服务器 S。QEMU 没有表放不进 BAR 的设备，板上也没有，全绿**不证明** R1；没有“固件留下 INTx”的摆法，也不证明缺口 3、4 的后果消失。

## 计划（已执行）

**RED**（测试专家）：写 AC1–AC7，在基线上逐条按写明的原因失败（AC4 的 FLR 一例除外），再配 `sketch.diff` 通过，跑变异。

**GREEN**（修复工程师），叠在 6f611076 上，四个提交：
1. `[kernel][fix] pci: ...` R2，扫描和命令字视图必须同一个提交。
2. `[kernel][fix] pci: ...` R1。
3. `[kernel][fix] pci: ...` R3。
4. `[tests][test] pci: ...` 新用例。

提交 1 会让两个现有用例失败（跑过，只有这两个）：`pt_pci_test.c:1548` 和 `x86_pci_test.c` `test_fw_master` 的期望值，2 改 0x0402，0x0143 改 0x0543。它们随提交 1 一起改，否则它单独过不了 host-test；新用例全部放提交 4。`test_fw_full` 只读命令字的低字节，看不见位 10，所以现在不失败；在提交 4 里改成读两个字节。

时间盒：1 天。到期没做完的按 R2、R1、R3 的次序留下已完成的，其余记为已知缺口。

## 结果

**与设计的差异**：
- 草图对命令字总是去掉位 10，功能不应答时把全 1 读成别的值，Linux 的 `pci_dev_wait` 会提前结束。RED 的用例抓到（`red/summary.txt` 的 `fix` 一栏，`red/sketch-not-answering.diff`）。实现让命令字的全 1 原样通过，Null 头照同一规则。
- `nullcap` 放在 MSI-X 几个字段之后，`cmd_set` 放在 `pm_low` 旁边；只是位置，行为不变。

| 项 | 结果 |
|---|---|
| RED，基线（`red/summary.txt`） | `pt_pci_test`、`x86_pci_test`、`pci_cfg_fuzz_test` 按写明的原因失败；`pt_pci_root_test`、`pci_vdev_test`、`vm_x86_pt_test` 通过 |
| 重复（`red/repeat.txt`） | 三个用例各跑基线 10 遍、修复后 50 遍，每组输出都相同；修复后 0 次失败 |
| 变异 | 7b2ddf31 上 41 个，杀掉 38 个（`green/mutants.txt`）。活下来的 R1i、R1p 由审查指出，补断言后在变基后的代码上各重跑一次，都杀掉（`arch/amended-mutants.txt`）。剩下的 R1g（记录过的能力也标成 Null）是等价变异：影子的判断在前 |
| 每个提交单独（变基前，`green/builds.sum`） | qemu_virt、RK3588（各含 SMMU 配置）、x86 SVM / VMX 构建 0 警告，arch 边界检查和 `make host-test` 通过 |
| 单片门禁（D，7b2ddf31，`green/gate.sum`） | `make test` 1059 s、`test-x86-dm` SVM 与 VMX 通过。后者用真实的 igb / igbvf 驱动做 VF 借出、归还、再借出和 VM 内 FLR |
| 独立审查（`review.md`，7b2ddf31） | PASS，无 blocking、major。1 条 minor（Null 头的全 1 没有测试）和 1 条 nit（R1i）已补断言；1 条 nit（`pci.h` 的行宽）已重排；1 条 nit 是 ADR-0044 的修订，随本文提交 |
| 共用门禁（005b78e3，基线 1091095b，`stack10/gate`） | 每项首次运行就通过：`make test` 877 s、`test-linux` 两遍、`test-soak` 1820 s、x86 SVM 与 VMX 的 `test-x86`、`test-x86-linux`、`test-x86-dm`、OP-TEE、gfuzz 4 组、trap fuzz 3 个种子。每个提交单独构建 0 警告，host-test 111 项通过。日志里有直通 INTx、MSI 送达 VM（arm64、SVM、VMX）和 MSI-X。41 个变异杀掉 40 个，剩 R1g（等价） |
| RK3588（005b78e3，`stack10/board`，一次上电） | 通过（驱动脚本 rc 0）：VM1 重启、网卡解绑再绑定之后，直通的 r8169 发 200 个包，MSI-X 中断 1 → 207。没有测到收包（`rx_packets` 0，ping 没有应答）。命令字见下 |

审查还指出一个附带的好处（推断，没有跑）：root port 后面的功能再次分配时，Linux 的 `pci_intx_mask_broken` 原来会读到清不掉的 1，把设备判成屏蔽有缺陷；现在写之前读到 0。

**板上的位 10**：r8169 打印 `enabling device (0400 -> 0402)`，即 VM 这时读到位 10 = 1，不是 R2 说的 0；stack8、stack9（含 stack9 的基线）也是这一行，不是本切片引入的。原因（读代码，板上没有单独验证）：Linux 探测时 `pci_intx_mask_broken` 已经写过命令字，读回的就是设备里的值；功能在 VM 里换了 BDF、它的线又没有绑给这个 VM 时，`pci_vdev.c:511` 每次写命令字都强制位 10 = 1。这块板没有直通 INTx，网卡用 MSI-X，不受影响。首次写之前读到的 0，这行日志看不到。

**只有 host 证据**：Null 头（R1，QEMU 和板上都没有表放不进 BAR 的设备）、Mask Bits 清零（R3）、VM 读到的位 10（R2 的 `cmd_view`）。QEMU 和板上的运行只证明没有回归。缺口 3、4 的后果（共用引脚上的中断）没有观察到过，修好的证据只是位 10 的值和写入次序。

## 已知缺口

1. “其余直通的能力”表里接受的各项，和“范围”里不做的三项（桥自己的 INTx、没有位 10 的 PCI 2.2 设备、没借出的 VF 的只读视图），条件写在原处。
2. guest 自己复位功能之后，设备的位 10 是 0，直到它写命令字。功能刚复位，没有未处理的中断；在别的 BDF 上看到的功能，也要到那次写才重新强制（读；原有）。

# 桥后设备直通/ARM-b：guest BDF 与桥后 MSI

**状态**：已完成（关卡① 架构师批准；关卡② 第一轮 1 major + 2 minor，已修，复审 approve，2026-12-09；见 D1、D4 与 ITT 池的纯函数）。
**来源**：Linear H-372（HV-064，导出快照 `linear-hyper.json`）；上一片
[桥后设备直通/通用 + ARM](2026-12-09-hv064-arm-bridge-pt.md) 的“不做”里留下的两项：桥后设备的 MSI、Linux guest 看不到桥后设备。
**时间盒**：1 个工作日（2026-12-09 至 2026-12-10）。依据：上一片同规模、一天内完成。到期即止。
**架构覆盖**：通用 `common/pci/pci_vdev.c`、`include/pci.h`、`include/ptdev.h`（只加字段、改传参）；ARM
`arch/arm64/guest/pt_pci.[ch]`、`arch/arm64/guest/vm.c`、`arch/arm64/irq/gic_its*.{c,h}`；DM `core/launch.c`、`arch/arm64/launch.c`（D4）。x86 行为不变（`vbdf` 默认等于主机 BDF）。
**ABI**：不变（`HC_DEV_ASSIGN` 仍传主机 BDF）。
**风险**：R3（中断隔离：物理 ITS 的 Device 表与 ITT 分配改了；一个 VM 不能用别人的 DeviceID 发 MSI）。

## 现状（读代码核实）

- 上一片后，arm64 能把 Root Port 正下方的设备（如 01:00.0）直通，但 VM 的 ECAM 按主机 BDF 呈现它：Linux 从总线 0
  枚举，看不到总线 1，又没有桥可走。
- 物理 ITS 只覆盖 DeviceID 0–255（`ITS_DEVS`，每个 DeviceID 静态一张 ITT），`gic_its_map` 拒绝 0x100：桥后设备没有 MSI。
- `ptdev` 的 MSI 绑定用主机 BDF 同时当物理 ITS 的 DeviceID 和 vITS 的 DeviceID（`vm_arch_msi_bind`、`vm_arch_inject_msi`）。
- DM 的 `guest_pt_intx` 对总线号非 0 的 BDF 返回 `-EINVAL`，`--pt` 因此整个启动失败：桥后设备连 VM 都起不来（实现时 Linux gate 发现）。

## 决定

### D1 guest BDF：Root Port 后的设备出现在总线 0 上 Root Port 的槽位

`pci_vdev` 加 `vbdf`：VM 看到它的 BDF，也是 MSI 绑定和 vITS 用的 DeviceID。通用 `pci_vdev_assign` 设为主机 BDF；
arm64 `take()` 在 VM 还没运行时改成 `guest_bdf(p)`：总线 0 不变；否则为 `00:<上游 Root Port 的槽位>.<自己的功能号>`。
唯一性：上一片 D4 只允许 Root Port 正下方的设备，桥本身永不直通，所以该槽位在任何 VM 的视图里都空着；
同一 Root Port 下的不同功能号互不冲突。**关卡② 评审补充**：同一槽位的两个 Root Port（多功能设备，如 00:08.0 与 00:08.1），或者槽位里另有总线 0 的设备时，两个功能会算出同一个 guest BDF；`take()` 在做任何事之前拒绝（`VM_DEV_EBUSY`，一个 VM 一个），不同 VM 各自持有不受影响。INTx 引脚在该槽位的旋转与主机 Root Port 发出的线一致（以后接 INTx 时不用再算）。
VM 的 ECAM 按 `vbdf` 匹配；主机 BDF 处读全 1。分配时多打一行 `[hv]   seen by VMn at 0:s.f`。

放弃的：给 VM 呈现一个虚拟桥（要模拟 type-1 头、总线号和窗口，代码多一倍）；改 `HC_DEV_ASSIGN` 让 DM 指定 vBDF
（ABI 变更，目前没有需要）。

### D2 MSI：guest 名字进 ptdev，物理名字在 arch 换回

`pci_vdev` 用 `vbdf` 调 `ptdev_msi_set / clear / release_dev`；`ptdev` 记住的、投递时传给 `vm_arch_inject_msi` 的都是 guest
DeviceID，vITS 不用改（仍是 256 个 DeviceID）。arm64 `vm_arch_msi_bind` 用新加的 `pt_pci_host_bdf(m, vbdf)` 换回主机 BDF
去 `gic_its_map`；VM 不持有该 `vbdf` 时返回 `-1`（不绑定，向量保持屏蔽）。`pt_pci_host_bdf` 在 `ptdev_lock` 下读 `vdevs`：
槽位只在 VM 处于 CREATED 时变化，那时没有它的 MSI 绑定。x86 不受影响（`vbdf` 等于主机 BDF）。

### D3 物理 ITS：16 位 DeviceID，ITT 池

Device 表的位数取 `min(GITS_TYPER.Devbits + 1, 16)`，表放在 `its_mem` 里自己的 512 KB 槽（`ITS_DEV_TABLE_MAX`），
按 ITS 的表项大小从 16 位往下试，最少 8 位（覆盖总线 0，原有要求）。ITT 不再按 DeviceID 静态分配（选择逻辑是 `gic_its_tbl.c` 的纯函数 `its_itt_pick`，有 host 测试），而是 `PTDEV_MSI_MAX`
（64）张的池：每张有 DeviceID 和已映射事件计数，计数为 0 即空闲。每张在用的 ITT 至少对应一个在用的 MSI 槽，池永远够用。
`its_mem` 由 524 KB 变为 876 KB（Device 表起点仍 64 KB 对齐），仍在板级 2 MB 块内（静态断言）（`tables_private` 检查不变）。

### D4 DM：桥后设备不绑 INTx，只用 MSI

arm64 `guest_pt_intx` 对桥后设备返回 `-ENOENT`（“没有 INTx”，与“布局里没有这条线”的 `-EINVAL` 分开），DM 打印
`dm: vmN device 0x... INTx: none, MSI only` 后照常启动；其余错误仍终止启动。x86 不变。**关卡② 评审补充**：guest 若清掉 INTx Disable，主机 Root Port 会拉起它槽位的线，那条线可能已绑给别的 VM；所以 `pci_vdev` 对 `vbdf != 主机 BDF` 的功能把命令寄存器的 INTx Disable 保持置位。DM 不知道 Root Port 的槽位
（Service VM 看不到 PCI），所以不在 DM 里算 INTx 线；以后要 INTx 时由 `HC_DEV_ASSIGN` 回报。DM 变了，Linux gate 的
initramfs 只换 `/hyper-dm`，`tests/linux-gate.sha256` 只改第 2 行。

### 设计模式对照

沿用 `vm_arch_msi_bind` 钩子（链接期 Strategy），guest↔主机名字转换在 arch 一侧，等同 ACRN 的 vBDF/pBDF 分离
（`pci_vdev.bdf` 与 `pdev->bdf`）；ITT 池是对既有 `slot[]` 线性扫描模式的复用，不引入分配器。放弃的：Adapter 层
（一张 vBDF↔pBDF 映射表，与 `vdevs` 重复）。

## 验收

- host：`pt_pci_test` 断言 02:00.0 被 VM 在 00:08.0 看到、主机 BDF 处读全 1、`pt_pci_host_bdf` 双向正确；`gic_its_test`
  断言 `its_dev_bits` 与 Device 表在 512 KB 槽里的大小上限。`make host-test` 通过。
- QEMU：`test-qemu-smmu` 的桥启动改为 VM1 在 00:02.0 看到桥后的 edu，主机 01:00.0 处读全 1。
- Linux：`make test-linux` 的 HV-061/MSI-X 场景把 e1000e 挂到 `pcie-root-port`（00:04.0）后，`--pt 0x100`，VM2 的 Linux 在
  00:04.0 绑定驱动，5 个 MSI-X 向量各自投递、屏蔽 / 解屏蔽与 PBA 正确（同一驱动、同一断言）。
- `make test` 与 x86 门禁不回退。

## 不做

桥后设备的 INTx（D4：不绑定，fail-closed）；guest 看到的虚拟桥；交换芯片后的设备（上一片 D4）；x86 的 vBDF 与 x86 列
（AMD-Vi、VT-d 多跳路径、`pt_one` 上游检查）；vITS 超过 256 个 DeviceID。

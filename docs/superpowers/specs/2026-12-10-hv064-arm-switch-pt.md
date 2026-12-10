# HV-064 ARM：交换芯片（多级桥）后面设备的直通（2026-12-10）

HV-064（Jira HV-276）ARM 列的最后一项。前几片见 [桥后直通](2026-12-09-hv064-arm-bridge-pt.md)、
[根端口后 INTx](2026-12-10-hv064-arm-intx-behind-port.md)。

## 背景（已核实）

- **现在只能走一级**：`pci_pt_upstream_ok` 只接受总线 0 上的设备，或总线 0 上一个正在转发的 Root Port 正下方的设备，否则
  `PCI_PT_ETOPO`。当时把交换芯片后面的设备留作已知缺口，理由是需要 ACS 检查。
- **扫描与放置已经是递归的**：`scan_bridge` / `place_bus` 本来就逐级给桥编号、开窗口，深度到 8。SMMU 的 StreamID 和 ITS 的
  DeviceID 都按 16 位处理（`SMMU_SID_MAX`、`ITS_DEV_BITS`），所以更深的总线号不受限。
- **ACS 的必要性**：交换芯片的下行端口（Device/Port Type 6）如果没有打开 ACS 的 Source Validation、P2P Request Redirect、
  P2P Completion Redirect、Upstream Forwarding，它下面的设备就能直接点对点访问兄弟设备的 BAR，不经过 SMMU。
- **QEMU 9.2.4 的现状**：`xio3130-downstream` 没有 ACS 能力，只有通用 `pcie-root-port` 有（`pcie_acs_init`）。所以门禁里的
  交换芯片是“无 ACS”的情形。

## 设计

- **D1 拓扑**：`pci_pt_upstream_ok` 改为逐级往上走。路径上每个桥都必须是正在转发（Memory Space 开）的 PCIe 端口：
  - 设备的上一级是 Root Port（4，且必须在总线 0 上）或下行端口（6）；
  - 下行端口的上一级是上行端口（5）；
  - 上行端口的上一级又是 Root Port 或下行端口。

  PCIe-to-PCI 桥（7/8）、普通 PCI 桥，以及不在总线 0 上的 Root Port，都返回 `PCI_PT_ETOPO`。别名（PCI 桥会把下面所有设备的
  RID 换成自己的）因此不会出现。
- **D2 记录**：`pci_pdev.root_port` 改为 `port`（PCIe Device/Port Type，没有 PCIe 能力时为 0）。
  - 编号的板子（arm64，没有固件）扫描到下行端口时，若它的 ACS 能力有上面 4 位，就全部打开，读回确认后记 `acs = true`。
  - x86 不编号（固件负责），不动 ACS。
- **D3 隔离组**：一个功能的组是一段 RID 区间，算法放在 `pci_pt_group`：
  - 在总线 0 上，或者它所属 Root Port 的子树里每个下行端口都 `acs`：组就是它自己；
  - 否则组是这个 Root Port 的整个子树：`[sec << 8, sub << 8 | 0xFF]`。

  新增 `iommu_assign_group(m, dev, lo, hi)`：在 `iommu_lock` 下，若区间里有别的 VM 持有的设备就拒绝。`iommu_assign` 就是
  `lo = hi = dev` 的特例。这样检查与占用在同一把锁里完成，两个 VM 同时分配兄弟设备也不会都成功。
  `pt_pci.c` 的 `take` 改调它，拒绝时日志写明“同组设备归别的 VM”。
- **D4 INTx**：
  - 主机侧的线：从设备往上逐级做 PCI swizzle（`pin' = (pin - 1 + 子设备的 device 号) % 4 + 1`），直到总线 0 的槽位，
    再查 `BOARD_PCIE_INTX`。算法放在通用的 `pci_intx_route`。
  - VM 侧的线：VM 在 `guest_bdf` 的槽位上看到它，pin 不变，所以是 `BOARD_PCIE_INTX(vslot, pin)`（DM 的 interrupt-map 与板子相同）。
  - 两者可以不同，`ptdev_assign(m, 主机线, VM 线)` 本来就支持；`intx` 仍记主机线，用来释放和查询。
  - 上一片“根端口后 device 号不为 0 就返回 ENODEV”的规则，改为按 swizzle 算出正确的线。VF 仍然没有 INTx。
- **D5 guest_bdf 不变**：取直接上级桥的槽位。对交换芯片后的设备，就是下行端口的 device 号。两个功能落在同一个槽位时仍被
  `take` 拒绝。
- **D6 门禁**：`LINUX_QEMU_ARGS` 加 `rp9`（00:09.0）→ `x3130-upstream` → 两个 `xio3130-downstream`（device 0、1），每个下面一个 edu
  （06:00.0、07:00.0）。新场景：
  - 实时 VM2 `--pt 0x700`；
  - hypervisor 打出 `seen by VM2 at 0:1.0`，以及 `INTx -> line 37 (VM2's 36)`：主机侧 `(9 + 1 + 0) % 4`，VM 侧 `(1 + 0) % 4`；
  - VM2 里 `edu_dma` 的 DMA 正常，`0x80080000` 被挡，VM 的 INTID 36 上收到 4 次中断。

## 设计模式

没有新的结构：
- 拓扑判断与 swizzle 放在通用 PCI 层，是 Strategy 的数据形态（板子只提供 `BOARD_PCIE_INTX`）；
- 隔离组是在既有的 IOMMU 归属表上加一个区间参数，没有另建 group 对象。

## 不做

- 多功能端点内部的点对点（端点自己的 ACS）：与总线 0 上的多功能设备是同一个既有缺口；
- 按下行端口细分的组：没有 ACS 时，整个 Root Port 子树算一个组，比 Linux 粗。`shortcut:` 注明；
- 交换芯片后的 VF；
- 热插拔；
- x86 / AMD 的交换芯片。

## 验收与时间盒

- host-test：
  - 拓扑：根端口 → 上行 → 下行 → 设备通过；PCI 桥、不转发、上行端口直接下挂设备、Root Port 不在总线 0，都拒绝；
  - ACS 打开与记录；
  - 组区间：有 ACS / 无 ACS；
  - `iommu_assign_group` 拒绝同组的别 VM、允许同组同 VM；
  - swizzle 与主机线 / VM 线。
- `make test`、`make test-linux`（含新场景）、x86 SVM/VMX、RK3588 构建都要通过。
- 时间盒 1 天。

## 关卡② 修订

- **major**：组检查只看 IOMMU 归属表，看不到被 VM 通过 `dev_win` 直接访问（没有 StreamID）的设备，这样的设备也能点对点访问组里的兄弟。
  改为：`pt_check` 在组不止一个功能时，若组里有别的功能的 ECAM 页或内存 BAR 落在某个 VM 的设备窗口里，就返回
  `PCI_PT_EOVERLAP`。静态分配与运行期分配都走这条检查。
- **minor**：`configured()` 只保护静态配置里的那个 BDF 本身：运行期把它的组内兄弟给了别的 VM，静态 VM 下次创建会失败。
  改为检查整个组。
- **minor**：补上“Root Port 不在总线 0”的测试。
- **minor**：ADR-0043 的“隔离组不检查”一条补了修订。
- **nit**：几处注释更新；ARI 情况下的 swizzle 写成 `shortcut:`：VF 没有 INTx，hypervisor 也从不打开 ARI 转发。

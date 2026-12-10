# ARM：交换芯片（多级桥）后面设备的直通（2026-12-10）

HV-064（Jira HV-276）ARM 列的最后一项。spec：[2026-12-10-hv064-arm-switch-pt.md](../superpowers/specs/2026-12-10-hv064-arm-switch-pt.md)。

## 做了什么

- **拓扑**：`pci_pt_upstream_ok` 改为逐级往上走，路径上只能是正在转发的 PCIe 端口：设备挂在 Root Port（总线 0）或下行端口下，
  下行端口挂在上行端口下。PCI 桥和 PCIe-to-PCI 桥仍然拒绝。`pci_pdev.root_port` 改为 `port`（Device/Port Type）。
- **ACS 与隔离组**：
  - 扫描时打开下行端口的 ACS 隔离位（SV / RR / CR / UF），读回确认后记为 `acs`。
  - 只要 Root Port 子树里有一个下行端口没有 ACS，组就是整个子树；否则组就是这个功能自己（`pci_pt_group`）。
  - `iommu_assign_group` 在 IOMMU 归属表的锁里，拒绝组里已有别的 VM 的设备。
  - `pt_check` 拒绝组里有被 VM 直接访问（`dev_win`）的设备；`configured()` 改为保护整个组。
  - ADR-0043 的“隔离组不检查”一条补了修订。
- **INTx**：`pci_intx_route` 逐级做 swizzle 到总线 0 的槽位，定出主机线；VM 线按 vBDF 的槽位算，两者可以不同，
  `ptdev_assign(m, 主机线, VM 线)`。上一片“根端口后 device 号不为 0 就返回 ENODEV”的规则因此取消。
- **门禁**：`LINUX_QEMU_ARGS` 加 `rp9` → `x3130-upstream` → 两个 `xio3130-downstream`，每个下面一个 edu（06:00.0、07:00.0）。
  QEMU 的下行端口没有 ACS，所以门禁走的是“整个子树一个组”的路径。新场景：实时 VM2 `--pt 0x700`：
  - hypervisor 打出 `seen by VM2 at 0:1.0` 和 `INTx -> line 37 (VM2's 36)`；
  - VM2 里 edu 的 DMA 正常，`0x80080000` 被挡，VM 的 INTID 36 上收到 4 次中断。

  DM 没有改，门禁镜像也没有变。

## 验证

| 项 | 结果 |
|---|---|
| host-test | 通过：pt_pci 367、iommu 111 条断言。新增 `test_switch`，覆盖拓扑接受与拒绝、ACS 打开、组区间、直接访问的兄弟、swizzle、主机线与 VM 线 |
| `make test-linux` | 修 review 意见之前的版本，第一轮就通过（新场景见上） |
| 门禁 | 修 review 意见之后跑 `gates.sh`：`make test-linux`（含新场景）、x86 SVM、x86 VMX、RK3588 构建 rc=0。`make test` 的 SMMU 被拒场景还按旧日志文本断言（拒绝日志多了组信息），改了期望文件后重跑 host-test 与 `make test`，rc=0（`pause_confirmation` 故障注入轮按设计报 FAIL）。之后只改了注释 |

## 关卡②

独立只读审查（R3：DMA 隔离），第一轮结论为 FAIL，有 1 个 major：组检查只看 IOMMU 归属表，看不到被 VM 通过 `dev_win`
直接访问的设备。这个 major 和 3 个 minor 的处理见 spec 的“关卡② 修订”。复审结论为 PASS；复审提出的两条 nit
（残留注释、交换端口的 ECAM 页被直接访问时可关掉 ACS）已删除或写成 `shortcut:`。

## 已知缺口

- **组的粒度偏粗**：没有 ACS 时整个 Root Port 子树算一个组，比 Linux 粗（`shortcut:`）；
- **未覆盖的点对点**：多功能设备的兄弟功能之间、Root Port 之间的点对点都不检查；
- **ACS 打开的路径没有端到端验证**：QEMU 没有带 ACS 的下行端口，也不模拟交换芯片内部的点对点路由，所以只有 host 测试；
- **范围外**：交换芯片后的 VF、热插拔、x86 / AMD 的交换芯片。

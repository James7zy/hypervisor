# SR-IOV VF 直通（ARM 列）：设计与切片

> 2026-12-10。来源：路线图 HV-065（Jira HV-290），由 [HV-064 的决定](2026-12-09-hv064-sriov-decision.md) 拆出。
> 关卡①：本文。ARM 先，AMD / Intel 列另行切片。

## 背景（已核实）

- ARM 上 PCI 归 hypervisor：`pt_pci_init` 编号总线、放 BAR（`pci_place_bars`），VM 经被截获的 ECAM 窗口看直通功能，
  只看 0x100 以下（`pt_pci.c` `ecam_access`：扩展空间读全 1、写丢弃）。所以今天 PF 直通给 VM 时，VM 看不到 SR-IOV。
- QEMU 9.2.4 `igb`：SR-IOV 扩展能力在 0x160（前面有 AER 0x100、ARI 0x150），First VF Offset 0x80、Stride 2，
  VF BAR0（MMIO 16 KB）与 VF BAR3（MSI-X 16 KB）。PF 在 `01:00.0` 时 VF 在 `01:10.0`、`01:10.2`…，与 PF 同总线。
- Linux 打开 VF（`sriov_enable`）后要为每个 VF 建 `pci_dev`：`pci_setup_device` 读 VF 的配置头，读到全 1 则失败并整体回滚。
  所以持有 PF 的 VM 必须能看见 VF——与 ACRN 一致（Service VM 先持有 VF，再由 DM 转给 post-launched VM）。

## 设计

**模式**：沿用 `pci_vdev` 的“每功能一个影子 + 截获配置写”的结构（GoF Proxy：VM 看的是被代理的配置空间），
VF 的配置空间按 PF 能力合成，同一个 vdev 槽表承载；不新增注册框架或回调表。放弃：为 VF 另建一套设备模型（重复实现 vdev）。

- **D1（第 1 片）放 VF BAR**：扫描时找出 PF 的 SR-IOV 扩展能力，关掉 VF Enable / VF MSE，按 VF BAR 的“每 VF 大小 × TotalVFs”
  放进 PF 所在总线（桥窗口内），对齐取每 VF 大小；每条总线先放各功能自己的 BAR，再放 VF 数组（大数组不挤掉设备，
  与 Linux 把 IOV 资源当可选的做法一致）。登记在 `pci_sriovs`（上限 2 个 PF，`shortcut:`）。扫描时 VF 已开（热启动）的 PF
  只关不登记：关 VF Enable 后 1 s 内不能读能力（PCIe 9.3.3.3.1），arm64 还没有延时（`shortcut:`）。
  只在 hypervisor 自己编号的树上做（`pci_scan(true)`，ARM）：x86 的 0xCF8 碰不到扩展空间，且固件已放好 VF BAR。
- **D2（第 2 片）PF 持有者的视图**（2026-12-10 按实现修订）：PF 直通给某 VM 时，扩展空间只露出 SR-IOV 一项（0x100 处合成
  一个指向它的空头部，它自己的 next 读 0）；VF BAR 寄存器读 D1 放好的值（sizing 照常回掩码），写丢弃；Function Dependency
  Link 按 VM 的编号读（Linux 把它当 PF 的 devfn，PF 在 VM 里换了槽位，不改会 `ENODEV`）；System Page Size 只接受 4 KB；
  NumVFs 只在 VF 关时可写。SR-IOV Control 交给 `pci_sriov_ctl`：只放行 VF Enable 与 VF MSE；ARI Capable Hierarchy 留给
  hypervisor（它改的是整个设备所有 PF 的 VF RID，与 `DEVCTL2_KEEP` 同类）。打开 VF Enable 前校验 NumVFs ∈ [1, TotalVFs]、
  First VF Offset 非 0、多于一个 VF 时 Stride 非 0、VF 的 RID 在主机与 VM 两种编号下都不出 PF 所在总线且不与已有功能重号、
  VF BAR 数组已放且整页（每 VF 小于 4 KB 的不给开）、设备表有空位；再把 VF 记为 pdev（`vf` 字段从预留起就在；首次打开时按
  TotalVFs 预留一段，`shortcut:`）并把 VF BAR 写回（PF 复位会清掉），不读 VF 配置空间（VF Enable 后 100 ms 内不能读）。
  `on` 在 VF Enable 写进硬件之后才发布（release），关时先撤；PF 的 FLR 写先关 VF。
  **VF 在 PF 持有者里是只读桩**，不是它的直通设备：出现在 PF 的 guest RID + Offset + i × Stride，ID 为 PF 的 Vendor 与 VF
  Device ID，BAR 与 ROM 读 0，扩展空间读全 1，其余读 VF 自己的，写全部丢弃；不建 SMMU 表项、不映射 BAR、不占 vdev 槽。
  这样 Linux 的 `sriov_enable` 能枚举出 VF（它要读每个 VF 的配置头），而 VF 的 DMA 与 MMIO 仍是关的，等第 3 片转交给别的 VM。
  原先“交给同一 VM”的写法放弃：每 VM 只有 2 个 vdev 槽（EL2 镜像预算），且 PF 持有者自己用 VF 不是需求。
  `pt_check` 拒绝 VF（`PCI_PT_EVF`），PF 被静默（VM 复位、销毁、收回）时关掉它的 VF。
- **D3（第 3 片）转交**：VF 的 BAR 数组映射前同样要过 `windowed()`（别的 VM 的设备窗口）检查；`HC_DEV_ASSIGN` 按 VF 的主机 BDF 把 VF 从 PF 持有者转给目标 VM（持有者视图里该 VF 读全 1，
  ACRN 的做法）；VM 销毁或 deassign 时还给持有者。Linux 门禁加 `igb` 场景：PF 给 VM1，VF 给 VM2，VM2 里 `igbvf` 起链路
  （门禁内核加 `CONFIG_PCI_IOV` / `IGB` / `IGBVF`，按镜像换装流程）。

## 第 1 片（本片）

- 范围：D1 + host 测试 + 启动日志一行（`PCI: b:d.f SR-IOV, N VFs`）。不改 VM 可见的任何东西：PF 直通照旧，VF Enable 保持关。
- 验收：host-test（放置：PF 与 VF BAR 同在桥窗口内、互不重叠、对齐；非 2 的幂的总长；放不下时置 0 并打印；
  表满时不登记）；`make test`、`make test-linux`、x86 门禁不回退；QEMU 手工跑一次 `igb` 挂 root port 后，日志显示 VF BAR 已放。
- 时间盒：本片半天；三片合计 3 天（HV-064 ARM 两片一天完成）。

## 不做

热插拔；ATS/PRI；ARI 以外的跨总线 VF（VF RID 超出 PF 所在总线时第 2 片拒绝打开）；PF 由 hypervisor 自己驱动。

# HV-064 的 SR-IOV：做，拆成独立需求（决定记录）

> 2026-12-09。来源：路线图 HV-064（Jira HV-276）“SR-IOV：先在 spec 里决定做不做”。本文只记决定与约束，不是实现 spec。

## 决定

**做**，但不在 HV-064 内：另立 HV-065（三家，ARM 先），按切片推进。理由：

- 终局是与 ACRN 功能对等，ACRN 支持 VF 直通；x86 服务器真机上 VF 是常见的直通对象。
- HV-064 的范围锁（CLAUDE.md 里程碑规则）：它要解决的是“桥后设备”，SR-IOV 有自己的枚举、配置空间虚拟化与生命周期，
  塞进来会让 HV-064 无限延长。
- 本地可测：QEMU 9.2.4 带 `igb`（82576 PF，SR-IOV）与 `igbvf`。

## 已核实的约束（决定实现形态）

1. **ARM 上 Service VM 没有 PCI**（设备树无 `pcie` 节点，PCI 归 hypervisor，`current-architecture.md`）。ACRN“Service VM 的
   PF 驱动打开 VF、hypervisor 截获”的做法不能照搬到 Service VM；能截获的是**持有 PF 的 VM**（PF 也直通给某个 VM）。
2. **VF 离不开 PF 驱动**：`igbvf` 等 VF 驱动经邮箱向 PF 驱动要 MAC、复位确认，PF 没人驱动时 VF 起不来。所以 hypervisor
   不能只在启动时自己写 `VF Enable` 了事。
3. VF 的配置空间：Vendor/Device ID 读回 `0xFFFF`，BAR 读回 0；ID 取 PF 的 SR-IOV 扩展能力（`VF Device ID`），
   BAR 取 `VF BARn + i × VF BAR 大小`。VF 只有 MSI/MSI-X，没有 INTx——正好落在已有的桥后 MSI 路径上。
4. VF 的 RID = PF RID + `First VF Offset` + i × `VF Stride`，可能落到 PF 所在总线之后的总线（仍在桥的 subordinate 之内）；
   SMMU StreamID、ITS DeviceID 都按 VF 的 RID。

## 形态（供 HV-065 的 spec 起草，不在此定稿）

- PF 直通给一个 VM；该 VM 对 PF 的 SR-IOV Control / NumVFs 写由 `pci_vdev` 截获（GoF：沿用 vdev 的操作表——
  Strategy；VF 的 pdev 由截获处按能力字段生成——Factory Method 的最小形态，不另造注册框架）。
- 打开时登记 VF 为 pdev（SMMU 先置 abort，等分配）；关掉或改 NumVFs 时，若有 VF 已分配给别的 VM，拒绝这次写。
- VF 按 BDF 经现有 `HC_DEV_ASSIGN` 分给 VM；VF 的 ID / BAR 由 `pci_vdev` 虚拟。
- QEMU 场景：`igb` 挂在 `pcie-root-port` 后，PF 给 VM1、VF 给 VM2；门禁内核需加 `CONFIG_PCI_IOV`、`CONFIG_IGB`、`CONFIG_IGBVF`
  （按门禁镜像换装流程）。

## HV-064 本身

SR-IOV 一项以本决定结案；HV-064 余下的 ARM 项是桥后 INTx、交换芯片（多级桥）与 RK3588 实机验证。

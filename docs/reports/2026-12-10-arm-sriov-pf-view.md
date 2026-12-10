# 切片报告：SR-IOV 第 2 片，PF 持有者的视图（ARM）

> 2026-12-10。路线图 HV-065（Jira HV-290）。spec：[2026-12-10-arm-sriov-vf.md](../superpowers/specs/2026-12-10-arm-sriov-vf.md) D2（本片按实现修订）。

## 做了什么

- `pci_vdev.c`：PF 的扩展空间（arm64 ECAM 转发 0x100 起的访问）只露出 SR-IOV 能力；VF BAR 读放好的值、sizing 回掩码、
  写丢弃；FDL 按 VM 编号；页大小只收 4 KB；NumVFs 只在 VF 关时可写；SR-IOV Control 交给 `pci_sriov_ctl`。
  `pci_vdev_vf` / `pci_vdev_vf_read`：PF 持有者看到的 VF 只读桩。PF 静默时关 VF。
- `pci.c`：`pci_sriov_ctl` 校验后记录 VF（`pci_pdev.vf`），不读 VF 配置；`place_slot` 跳过 VF。
- `pt_pci.c`：ECAM 陷入按 VM 找 VF 桩，扩展空间交给 `pci_vdev`；`pt_check` 拒绝 VF（`PCI_PT_EVF` → `VM_DEV_EPERM`）。

## 验证

| 项 | 结果 |
|---|---|
| host-test | `pt_pci` 238 条断言（新增：扩展空间只剩 SR-IOV、VF BAR sizing 与写丢弃、FDL、页大小、只读字段；5 种拒绝；打开后 VF 记录与预留、桩的 ID/类/BAR/扩展空间、别的 VM 看不到、桩写丢弃、VF 不可分配、开着时 NumVFs 与 ARI 不变；关、再开复用记录、静默关）；`pci_vdev` 125 不变 |
| QEMU 手工 | `linux_smmu` 构建；`igb` 挂 `pcie-root-port`（主机 02:00.0），DM 以 `--pt 0x200` 交给 VM2（看到 00:05.0）；VM2 内核为另建的 6.12.103 + `PCI_IOV`/`IGB`（无 `IGBVF`，门禁镜像不动）。`sriov_totalvfs` 7，`echo 2 > sriov_numvfs` 出现 `00:15.0`、`00:15.2` `[8086:10ca]`，`physfn` 指向 00:05.0，VF0 资源 0x10344000 / 0x10364000，SR-IOV Control 读 0x09；`echo 0` 后 VF 消失、`IOV Disabled` |
| 门禁 | 见 Jira 评论 |

首次运行 `sriov_enable` 返回 `ENODEV`：Linux 对非 RC 集成端点把 FDL 原样当 devfn，PF 在 VM 里在 00:05.0，FDL 0 指向 00:00.0，
`pci_get_slot` 找不到。改为按 VM 编号读 FDL 后通过（host 测试覆盖）。

## 关卡②

独立只读审查第一轮 **changes requested**：1 major、8 minor，均在本片修复。

- **M1**：ARI Capable Hierarchy 改的是整个设备所有 PF 的 VF RID（两 PF 分给两个 VM 时可跨 VM），改为始终保留硬件值。
- **m1**：`on` 原在写 VF Enable 前置位且无屏障 → 改为硬件写之后 release 发布、读侧 acquire，关时先撤。
- **m2**：VF 记录重建时 `vf` 可能短暂为 0，无锁的 `pdev_of` 会放过 `pt_check` → `vf` 从预留起就在，只更新其余字段，计数 release 发布。
- **m3**：Stride 0 的单 VF 枚举不到、多 VF 重号 → 单 VF 允许、多 VF 拒绝。
- **m4**：VF RID 未与已有功能比对 → 重号拒绝。
- **m5**：PF 复位后 VF BAR 丢失 → 每次打开前写回；PF 的 FLR 写先关 VF（D3hot 复位记 `shortcut:`）。
- **m6 / m7**：TotalVFs 预留与 32 项表、VF Enable 后 100 ms 内读 VF 配置，均记 `shortcut:`。
- **m8**：补齐负例与生命周期测试（238 → 268 条断言）。

nit 全部处理。复审 **approve**，另 3 条 nit（`pdev_of` 的 acquire 读、比对注释、测试不依赖表序）已处理。

spec D2 按实现修订：VF 在 PF 持有者里是只读桩而不是交给它（每 VM 2 个 vdev 槽；持有者自用 VF 不是需求），审查认可这一偏离。

## 已知缺口

- VF 只在 PF 持有者里枚举，不能用：转交给别的 VM 是第 3 片。
- 门禁没有 SR-IOV 场景（门禁内核无 `PCI_IOV`），第 3 片随换装镜像加入。
- 热启动时 VF 已开的 PF 不提供 SR-IOV；上限 2 个 PF。

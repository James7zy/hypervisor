# 切片报告：SR-IOV 第 1 片，放 VF BAR（ARM）

> 2026-12-10。路线图 HV-065（Jira HV-290）。spec：[2026-12-10-arm-sriov-vf.md](../superpowers/specs/2026-12-10-arm-sriov-vf.md) 第 1 片。

## 做了什么

- `pci.c`：hypervisor 自己编号的树上（arm64），扫描时对每个 type 0 功能找 SR-IOV 扩展能力（`ext_cap`，至多 48 项、
  指针须 ≥ 0x100），关掉 VF Enable / VF MSE，按能力里的 VF BAR 定大小（`probe_bar` 按寄存器基址参数化），登记到
  `pci_sriovs`（上限 2）。VF 已开（热启动）的 PF 只关不登记（1 s 等待未实现，`shortcut:`）。
- `pci_place_bars`：每条总线先放各功能自己的 BAR，再放 VF 数组（每 VF 大小 × TotalVFs，按每 VF 大小对齐），都在桥窗口内。
- `pt_pci.c`：启动日志列出放好的 VF 数组。VM 可见的东西不变：扩展空间仍不露，VF 保持关。

## 验证

| 项 | 结果 |
|---|---|
| host-test | 见下方门禁；`pt_pci` 161 条断言（新增 SR-IOV：AER/ARI 之后找到能力、VF 关、PF BAR 在前且数组对齐留白、无 VF 的 PF、表满、VF 已开、能力链自环与指向 0x100 以下、窗口只够 PF 时数组置 0） |
| QEMU 手工 | `linux_smmu` 构建 + 门禁设备 + `igb` 挂 `pcie-root-port`：`PCI: 2:0.0 SR-IOV, 8 VFs`，`VF BAR0 0x10344000, 8 x 0x4000`，`VF BAR3 0x10364000`，均在 PF 自己的 BAR（0x10300000 起）之后；两个 Linux VM 照常启动 |
| 门禁 | 见 Jira 评论（host-test、make test、test-linux、x86 SVM / VMX、RK3588 构建） |

## 关卡②

独立只读审查：approve，5 条 minor、5 条 nit，均在本片处理：

1. 清 VF Enable 后未等 1 s 就读能力 → VF 已开的 PF 只关不登记，`shortcut:` 写明上限。
2. 表满时 VF 仍开 → 先关再判表满。
3. 大 VF 数组可能挤掉设备自己的 BAR → 每条总线两遍，VF 数组在后。
4. 测试没覆盖留白、只差数组放不下、能力链异常 → 补齐。
5. 每 VF 小于 4 KB 时多个 VF 共页 → 写入 spec D2：第 2 片拒绝开 VF。

nit：`pci.h` 配置访问注释补上 arm64 可到 0xFFF；能力遍历改为有界 `for`（ACRN 循环规则）。未做：`probe_bar` 的 2 的幂检查
（PF BAR 早已如此，不属本片）。

## 已知缺口

- 热启动时 VF 已开的 PF 不提供 SR-IOV（缺 arm64 延时）。
- 上限 2 个 PF。
- 第 2、3 片：PF 持有者看到 SR-IOV、开 VF、VF 转交与 `igb`/`igbvf` 门禁场景。

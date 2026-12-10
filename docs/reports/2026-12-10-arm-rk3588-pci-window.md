# ARM：RK3588 的 BAR 窗口与 guest 看到的 ECAM（2026-12-10）

HV-292（RK3588 PCIe 端点经 SMMU-600 直通，真机）的切片 2b，不需要板子。
spec：[2026-12-10-hv292-rk3588-pcie-pt.md](../superpowers/specs/2026-12-10-hv292-rk3588-pcie-pt.md) 的“切片 2b”。

## 做了什么

- **两个 ECAM 分开**：新增 `BOARD_VPCI_ECAM` / `_SIZE`，是持有直通功能的 VM 看到的 ECAM。
  - qemu_virt 上它等于主机 ECAM，行为不变；
  - rk3588 上取 DM 布局的 `0x3F000000`（1 MB）。
  - `pt_pci.c` 注册、注销、查询虚拟 ECAM 的 3 处都改用它，`BOARD_PCIE_ECAM` 只留给主机侧。
- **RK3588 的 BAR 窗口**：`BOARD_PCIE_MMIO` = `0xF4200000`，大小 `0xE00000`。`BOARD_HYP_MMIO` 加上配置窗口和 DBI，任何 VM 都申请不到。
- **静态断言改成“不重叠”**：原来要求 BAR < ECAM < VM RAM，这是 QEMU 的布局。现在检查 BAR 窗口和虚拟 ECAM 都不碰 VM RAM、
  不碰 hypervisor 自己服务的页，并且两者互不重叠。`EL2_DEV_END` 那条保留。
- **guest 侧窗口**：Service VM 的 hsm 节点加可选属性 `hyper,guest-pci-mmio`（ADR-0039 修订）。DM 给持有直通功能的 VM 建 PCI 节点时，
  `ranges` 用这个主机窗口。窗口为 0、不按页对齐、超过 4 GB 或和 DM 自己的布局冲突时，DM 拒绝建树。
  `rk3588.dts` 的 VM0 写上这个属性。

## 验证

| 项 | 结果 |
|---|---|
| host-test | 通过：`guest_fdt_test` 98 条断言（含 4 个非法窗口）。`pt_pci_root_test` 把两个 ECAM 分开，核对运行期分配注册的是 VM 看到的那个；把关卡② 的修复退回时测试崩溃（已确认） |
| `make test` | 通过（`pause_confirmation` 故障注入轮按设计报 FAIL） |
| `make test-linux` | 通过（`Linux XVM PASS`） |
| x86 SVM / VMX | 都通过 |
| RK3588 构建 | 通过 |
| 关卡② 独立审查 | 第一轮 FAIL，第二轮 PASS，风险 R3，见下 |

全量门禁跑在 f7da1ce4 上。QEMU 部分第一次在远程主机 D 上跑，D 的环境已和本机逐项对过。

关卡②：
- **第一轮 FAIL**：运行期分配 `pt_pci_dev_assign` 还在按主机 ECAM 注册。RK3588 上这会注册一个长度为 0 的区域：VM 看不到功能，每次分配还泄漏一个 MMIO 槽。
  漏掉的原因是所有 host 测试里两个 ECAM 的值相同。已改正，测试也改成两个值不同。
- **第二轮 PASS**：剩一条 nit 没改。它建议测试的假 MMIO 表在处理函数为空时先断言，这样失败会报成断言而不是段错误；
  现在的写法也能抓到错误，只是报错不够直观。

## 已知缺口

- 窗口和 ECAM 的布局只经过读代码、host 测试和交叉编译，没有上板。上板在切片 2。
- 静态 VM（VM1）直通需要的 dts 节点没做：板上还没有静态直通配置。
- MSI 留到切片 4。

# 切片报告：桥后设备直通（通用 + ARM）

> 2026-12-09。来源：Linear H-372（HV-064）“直通 PCI 拓扑：桥后设备与 SR-IOV VF（三家）”，本片只做通用 + ARM 一列。
> 设计见 [spec](../superpowers/specs/2026-12-09-hv064-arm-bridge-pt.md)，用法见 [devlog](../devlog/2026-12-09-hv064-arm-bridge-pt.md)。

## 选题（架构师裁定）

GitHub 路线图仓库 `James7zy/hyper-roadmap` 今天返回 404，不在账户仓库列表里；用户指示按 Linear 需求推进。Linear
没有可用的 API 访问（迁移时的 key 已删除），需求取自本地导出 `linear-hyper.json`（2026-12-08 快照）。

剩下的 ARM 票：HV-014 carveout（H-122）、HV-013 MemAttr/FWB（H-127）、HV-029 set/way（H-170）、OP-TEE 中介（H-283）、
GICv4（H-143）都写明“随 XL-007 在 RK3588 真机验证”或被 H-175 阻塞，QEMU 上没有可验证的对象。HV-064 是唯一含 ARM、
能在 QEMU 上验收、又是 RK3588 直通前提的票，所以先做它的通用 + ARM 部分。

## 提交

| commit | 内容 |
|---|---|
| `8d971d4` | `[kernel][feat] pci`：桥编号（仅 arm64）、桥记入 `pci_pdevs`、逐总线放置 BAR 与桥窗口、只直通 Root Port 正下方的设备；host 测试、x86 期望计数 |
| `9673e38` | `[arch_virt][feat] smmuv3`：两级流表（SPLIT 6，L2 用表池页）；host 测试 |
| `a9ea457` | `[tests][test] smmu`：`test-qemu-smmu` 第三次启动，VM1 的 edu 挂在 root port 后 |

## 验证

全部在 head `a9ea457` 上，逐个串行运行（同一时刻只有一个 QEMU）：

| gate | 结果 |
|---|---|
| `make host-test` | 全部 PASS；`pt_pci PASS (141 assertions)`、`smmuv3 PASS (49 assertions)`、`x86_pci PASS (46 assertions)` |
| `make test` | rc=0，46 组 `ALL PASS`（含 `test-qemu-smmu` 的第三次启动） |
| `make test-qemu-smmu` 另跑 2 次 | rc=0、rc=0；桥后启动连续 3 次绿 |
| `make test-linux` | rc=0，`Linux XVM PASS`（含 `HV-037/ARM: static VM1 given 00:02.0 at run time ...`） |
| `make test-x86`（SVM，修好的 QEMU） | rc=0，11 个场景 PASS；`pt.txt` 的 `x86: PCI: 9 devices` |
| `make X86=vmx test-x86`（KVM） | rc=0，11 个场景 PASS；`vmx-pt.txt` 的 `x86: PCI: 8 devices` |

桥后启动的关键行（`tests/svm/expect/smmu-bridge.txt`）：

```
[hv] PCI: 5 devices, BARs placed from 0x10000000
[hv] PCI 1:0.0 1234:11e8 -> VM1
[hv]   BAR0 mem 0x10200000 +0x100000
[vm1] [svm] smmu: DMA inside the domain arrived
[vm1] [svm] smmu: DMA to its own backing PA blocked
[hv] IOMMU: DMA blocked: dev 0x100 (VM1) write 0xc0302000 (fault 1)
[svm] smmu: VM0's unassigned device: DMA aborted
```

时间盒：当天完成（2026-12-09），未超。度量：关卡② 第一轮 changes requested（1 major），修复后复审 approve；
QEMU 门禁首次即通过。

## 架构师评审（关卡②）

独立评审（只读 subagent，REVIEW.md，风险 R3），base `9727700`。

- 第一轮（head `3aac851`）：**changes requested**。1 条 major：桥后设备不检查别名 / 点对点（PCIe-to-PCI 桥后 DMA 带
  别名 StreamID，可走进别的 VM 的域；交换芯片无 ACS 时可点对点绕过 SMMU）。4 条 minor：x86 也会编号可能撞号；
  总线号可超出 ECAM；窗口可越过板级窗口末端；桥不转发时设备仍可直通。1 条注释。
- 处理（架构师裁定）：major 与“桥不转发”合并修复为 spec D4（只直通总线 0 或转发中的 Root Port 正下方的设备，
  `PCI_PT_ETOPO`，host 测试覆盖）；x86 编号改为 `pci_scan(bool number)`，x86 行为不变；ECAM 与窗口末端两条记为已知缺口；
  注释修正。修复 squash 进 `8d971d4`、`9673e38`。
- 复审（head `a9ea457`）：**approve**，条件是文档提交落地、QEMU 门禁在 `a9ea457` 通过；新 minor 一条（x86 列也要
  调用 `pci_pt_upstream_ok`），已写进下面的已知缺口。

## 已知缺口

- **AMD-Vi、VT-d 的桥后直通**（含 VT-d 多跳路径）：H-372 的另外两列，未做。x86 由固件编号，扫描已能看到桥后设备，
  缺的是 IOMMU 侧；x86 的 `pt_one`（`arch/x86/common/pci.c`）也还没有上游别名 / ACS 检查（本片前就如此：q35 场景
  已能直通 root port 后的 edu），x86 列开工时要同样调用 `pci_pt_upstream_ok`。
- **SR-IOV**：spec 决定本片不做；做不做在 x86 列开工时一并决定。
- **桥后设备的 MSI**：物理 ITS 与 vITS 的 DeviceID 只到 255（`ITS_DEVS`），`gic_its_map` 对更大的 DeviceID 失败，
  guest 打开 MSI 时向量保持屏蔽（fail-closed）。
- **桥后设备的 INTx**：DM 的 `guest_pt_intx` 与板级 INTx 映射不做引脚旋转。
- **Linux guest 看到的桥**：guest 的 ECAM 只呈现设备本身；Linux 从总线 0 枚举，找不到总线 1 的设备。SVM 测试 guest
  直接按 BDF 访问，不受影响。直通给 Linux guest 的桥后设备需要一个虚拟桥（或把设备重映射到 guest 的总线 0）。
- **交换芯片、PCIe-to-PCI 桥后的设备**：被 `pt_check` 拒绝（`PCI_PT_ETOPO`，spec D4）。要支持需 ACS 检查与别名
  StreamID 处理。
- **总线号超出板级 ECAM**（QEMU 低 ECAM 只有 16 条）：子树读作空，fail-closed，但桥仍占用该号。
- **桥窗口越过板级窗口末端**：窗口按 1 MB 收口，不再和板级窗口末端比较；QEMU 上要约 750 MB 的 BAR 才会碰到。
- **混合编号的板子**（`shortcut:`，只在 arm64 的编号路径上）：一部分桥有固件编号、一部分没有时可能撞号。
- **真机**：RK3588 的 PCIe 控制器、SMMU-600 的 `SIDSIZE` / 两级流表支持都未验证。

## GitHub / Linear 同步

未同步：GitHub 路线图仓库 404，Linear 无 API 访问。待用户恢复其中之一后，在 H-372 / 对应 issue 上补记本报告与
commit。

## 下一步

HV-064 的 ARM 列还差一个能在 QEMU 上验收的缺口：**桥后设备的 MSI**（物理 ITS 与 vITS 的 DeviceID 扩到 16 位，
ITT 按需分配）。它是 RK3588 上 NVMe / 网卡直通的前提，下一片做它（HV-064/ARM-b）。x86 列（AMD-Vi、VT-d 多跳、
`pt_one` 的上游检查）排在其后。

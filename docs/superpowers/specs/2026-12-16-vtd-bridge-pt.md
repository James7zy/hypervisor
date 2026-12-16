# VT-d：根端口后功能的直通（HV-064 Intel 列）

关联：HV-064（Jira HV-276），接 [AMD 列](2026-12-16-amd-bridge-pt.md)。

## 背景

AMD 列（develop 3f395871）把 x86 的根端口后直通做成与 IOMMU 无关的形态：`pt_one` 的上游与隔离组检查、
每次分配的 vBDF、按主机 BDF 绑 MSI、bus ≠ 0 只走 MSI，都在 `arch/x86/common` 与 `vm_x86.c`，
VT-d 与 AMD-Vi 共用。`test-x86-dm` 的根端口轮只在 svm 下跑（`if not vmx`），VT-d 一侧从未验证。

VT-d 自身：

- context table 覆盖全部 256 条总线（vtd.c `ctx_tbl[256][256]`），bus > 0 的 source-id 没有结构性障碍；
- DMAR device scope 只接受一跳路径（vtd_tbl.c `scopes()` 的 shortcut）。QEMU 9.2 的 DRHD 不带
  INCLUDE_PCI_ALL（acpi-build.c `build_dmar_q35` flags 0），为每个根总线功能写一跳 scope，桥写 type 2；
  根端口后的总线靠 `vtd_drhd_covers` 读桥的 secondary/subordinate 覆盖。多跳路径只有真实板子的 DMAR 会给出。

## 范围

1. **gate**：`test-x86-dm` 的根端口轮在 vmx 下也跑（同一台 q35 + `pcie-root-port` + edu，换 intel-iommu），
   断言与 svm 对应：0:8.0 可见、GPA = HPA、DMA ok、0x41000000 被拦（VT-d fault，SID 0x100）、
   4 个 MSI 经 VT-d IRTE（SID 校验为 1:0.0）、INTx 拒绝、销毁时 quiesce。
2. **若 vmx 轮失败**：在共同实现处修根因（RED 之后补定）。
3. **DMAR 多跳 device scope**：`scopes()` 按 VT-d 规范 8.3.1 沿路径（start bus + 若干 (dev, fn)）
   读各级桥的 secondary bus 解析出终点 BDF；解析时机须在固件编号之后。只做 host 测试，gate 无法覆盖。
   若解析须推迟到 PCI 扫描之后而改动面过大，则保持拒绝，记为已知缺口（RED 之后补定）。

## 不做

- 交换芯片后的功能（x86 不读 ACS，仍一律拒绝，见 AMD 列）；
- 真实 Intel 硬件（HV-275）。

## 验收

1. `test-x86-dm` vmx 连续 3 次通过且根端口轮出现；svm 不回退。
2. 关卡② 8 项。

## RED 之后补定

RED（test 3bdd5ac5）审计结论：

1. **根端口后功能在 VT-d 上无需改代码。** `pci_scan` 在 `x86_iommu_init` 之前（cpu.c:140-142），
   0:8.0 的 type-2 scope 经 `vtd_drhd_covers` 覆盖 bus 1；context table 覆盖全部总线，attach/detach
   按主机 BDF 索引；IRTE 的 SVT=01/SQ=00/SID = 主机 BDF，QEMU 的 MSI SID 是 `pci_requester_id`（实时 BDF）；
   fault 的 SID 来自 FRCD，QEMU 实时计算。QEMU intel_iommu 按 (PCIBus*, devfn) 建 AS，每次实时取
   `pci_bus_num`，没有 AMD-Vi 那个 stale bus_num 问题。证据靠 vmx 下的根端口轮。
2. **多跳 scope 本片实现。** 解析本就在固件编号与 `pci_scan` 之后，改动小：`vtd_dmar_parse` 增加
   `cfg_read_fn` 参数（与 `vtd_drhd_covers` 一致），按 VT-d 8.3.1 沿路径逐跳读桥（header type & 0x7F == 1、
   secondary bus ≠ 0）得到终点。
3. **决定：路径经过非桥或未编号的桥时跳过该 scope，不拒绝整张表。** 真实 DMAR 会列出被禁用或不存在的
   根端口，拒绝会让这类板子整个关掉 VT-d；跳过是安全的——该 scope 不覆盖任何功能，而 `uncovered()`
   仍会在有在场功能未被覆盖时拒绝这个单元。长度畸形（半跳、零跳）仍拒绝整张表。
4. 测试：`test-x86-dm` 的根端口轮在 vmx 下也跑（DMA fault 为 dev 0x100，不得出现 dev 0x100 的中断拦截）；
   vtd_test 覆盖两跳、三跳、经非桥/端点/未编号桥的跳过、半跳与零跳。

## 结果

- RED `3bdd5ac5`。第 1 轮 feat `f6c2925d`、test `45a811ab`：审查 PASS，2 个 minor 已在第 2 轮修掉：
    - 解析不了的 I/O APIC scope 原先也被跳过。改为拒绝整张表：I/O APIC 一定在场，跳过会让 IRTE 的 SID 校验指向错误的设备。
    - 跳过 scope 时没有日志。改为打印 `[hv] VT-d: DMAR scope from bus … left out: … is not a numbered bridge`。
- 第 1 轮门禁：vmx `test-x86-dm` 3 次、svm 1 次都通过，带 root port 一轮。之后 `test-x86-linux`（svm）的 VM0 IPI 检查以 44 < 45 失败一次。本片只改 VT-d 代码，第 2 轮重跑通过，记为偶发，阈值不变。
- 第 2 轮 delta 审查 PASS。1 个 nit 接受为已知缺口：停下的用例都在 bus 0，`left out` 日志里的总线号没有被测到（只影响日志）。
- 最终 feat `006adf9b`、test `fa80e9e9`：验收与关卡② 全部 rc=0，见[报告](../../reports/2026-12-16-vtd-bridge-pt.md)。gate 镜像不变。

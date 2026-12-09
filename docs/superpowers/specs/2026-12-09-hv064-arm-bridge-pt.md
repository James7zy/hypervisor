# 桥后设备直通/通用 + ARM：总线号、桥窗口与两级 StreamID 表

**状态**：实现完成（关卡① 架构师批准，2026-12-09；关卡② 评审后加 D4）。
**来源**：Linear H-372（HV-064，导出快照 `linear-hyper.json`，2026-12-08）。本片只做“通用 + ARM”一列；AMD-Vi、VT-d
多跳路径和 SR-IOV 不在本片。
**时间盒**：1 个工作日（2026-12-09）。依据：HV-037/ARM（总线 0 直通）和 HV-028/ARM（SMMUv3）各用不到一天；本片只扩它们的
边界条件。到期即止，剩余记已知缺口。
**架构覆盖**：通用 `common/pci/pci.c`、`include/pci.h`；ARM `arch/arm64/iommu/smmuv3*.c`、板级 `qemu_virt/board.h`、
`tests/svm/cases/smmu.c`。x86 代码不改（x86 由固件编号总线，见 D1）；但桥现在也记进 `pci_pdevs`，x86 门禁的
设备计数各加一（q35 场景有一个 root port），x86 门禁要复跑。
**ABI**：不变。
**风险**：R3（隔离：SMMU 的 StreamID 表结构变了，默认 abort 必须保持）。

## 现状（读代码核实）

- `pci_scan` 已经递归进桥，但只认固件写好的 secondary 总线号。arm64 的 QEMU `virt` 没有固件，桥的总线号是 0，桥后设备扫不到。
- `pci_place_bars` 只放总线 0 的 BAR（`shortcut: bus 0 only`）；桥的 memory 窗口和命令寄存器没人设置。
- SMMUv3 用 256 项线性 StreamID 表，只覆盖总线 0；StreamID ≥ 256 被 SMMU 以 `C_BAD_STREAMID` 终止，`iommu_arch_attach` 拒绝。
- 物理 ITS 与 vITS 的 DeviceID 只到 255（`ITS_DEVS`），`gic_its_map` 对更大的 DeviceID 返回失败（fail-closed）。

## 决定

### D1 总线号：没编号的桥由 hypervisor 编号

`scan_bus` 遇到 secondary ≤ 当前总线号的桥（没编号），把 primary / secondary / subordinate 写成“当前总线、已见最大总线 + 1、
0xFF”，扫完子树再把 subordinate 收成子树的最大总线号。固件已编号的桥（x86）照旧递归，只更新“已见最大总线”。
`shortcut:` 混合板（一部分桥有编号、一部分没有）可能撞号；现有平台要么全有（x86 固件）要么全无（arm64 virt）。

桥本身记进 `pci_pdevs`（类码 06xx，`pci_pt_hyp` 已拒绝直通），多记 `sec` / `sub` 两个字段，只探测它的 2 个 BAR。这样桥自己的
BAR（QEMU `pcie-root-port` 的 MSI-X BAR）和设备 BAR 同一套放置逻辑，不另建表。

### D2 BAR 放置：按总线递归，桥窗口包住子树

`pci_place_bars` 从总线 0 开始：先把本总线的 memory BAR 按原规则（大的先、按大小与页对齐）放下，再按顺序给每个桥开一个
1 MB 对齐的窗口，递归放它的子树，窗口收口到 1 MB 边界，写桥的 non-prefetchable memory base/limit（0x20）。prefetchable
窗口与 I/O 窗口写成关闭（base > limit）。桥后的 BAR 只能放在 4 GB 以下（non-prefetchable 窗口只有 32 位）。
桥的命令寄存器打开 Memory Space 与 Bus Master（转发用；设备自己的 Bus Master 仍归 guest 经 `pci_vdev`，DMA 仍过 SMMU）；
桥自己的 BAR 没放下时不打开。

### D3 SMMUv3：两级 stream table，L2 用表池的页

`STRTAB_BASE_CFG.FMT = 2-level`，`SPLIT = 6`：每张 L2 是 64 个 STE，正好一个 4 KB 页，直接从 SMMU 已有的表池
（`pg_pool`，原来只放 Stage-2 表）里取，不另设静态数组。L1 固定 1024 项（8 KB，覆盖 16 位 StreamID），
`LOG2SIZE = min(IDR1.SIDSIZE, 16)`。初始化时所有 L1 描述符为 0（无效）：SMMU 终止这些 StreamID（`C_BAD_STE`），
和原来“全部 abort”一样 fail-closed。`iommu_arch_attach` 第一次碰到某组 64 个 StreamID 时取一页，先全写 abort STE，
再写 L1 描述符（`Span = 7`），发 `CFGI_ALL`（无效描述符可能被缓存）。L2 页取了不还（detach 只把 STE 写回 abort）；
池空时 attach 失败（fail-closed）。需要 `IDR0.ST_LEVEL` 支持两级，否则拒绝启用（与其他 ID 检查同处）。

**改动原因（实现时）**：最初设想的 `SPLIT = 8` 静态 L2（每张 16 KB，4 张）会让镜像多出约 50 KB；`svm_smmu`
只剩约 13 KB 余量（HV-061/ARM spec）。`SPLIT = 6` 用池页，L1 8 KB 反而比原线性表（16 KB）少 8 KB。

### D4 只直通 Root Port 正下方的设备（关卡② 评审后加）

独立评审指出：桥后设备如果在 PCIe-to-PCI 桥后，它的 DMA 带桥的别名请求方 ID（`sec:00.0`），会走别的 VM 的域；
在没有 ACS 的交换芯片后，设备之间可以点对点访问 BAR，绕过 SMMU。本片之前 StreamID ≥ 256 一律终止、桥不转发，
这个问题不存在。决定：`pt_check` 只接受总线 0 上的设备，或总线 0 上一个**正在转发**（Memory Space 开）的
PCIe Root Port（PCIe 能力的 Device/Port Type = 4）的正下方设备，否则 `PCI_PT_ETOPO`。顺带覆盖“桥自己的 BAR 没放下、
窗口没开”的情形。交换芯片后的设备（需要 ACS 检查）留作已知缺口。

同一评审：x86 原来不走没编号的桥，本片若在 x86 上也编号会和固件编号撞号。决定：`pci_scan(bool number)`，只有
arm64（无固件）编号；x86 行为不变。

### 设计模式对照

沿用已有的 `iommu_arch_*` 钩子（链接期 Strategy）与 `smmuv3_tbl.c` 的“纯编码 / MMIO 分开”结构；桥树的递归放置是对既有
`pci_pdevs` 的遍历，不引入 Composite 节点类型。放弃的：独立的桥表（与 `pci_pdevs` 重复）、L2 页的引用计数回收（页数以设备组为上限，回收不值得）、
`SPLIT = 8` 的静态 L2（见 D3）。

## 验收

- host：`pt_pci_test` 里没编号的桥被编号，桥后 BAR 放进桥窗口，窗口与命令寄存器正确；`smmuv3_test` 校验 L1 描述符编码、
  `ST_LEVEL` 检查与 StreamID 位数。`make host-test` 通过。
- QEMU：`make test-qemu-smmu` 增加第三次启动：VM1 的 edu 挂在 `pcie-root-port` 后（01:00.0），配置空间、域内 DMA 到达、
  域外 DMA 被拦截并报 fault；VM0 在总线 0 的 edu 仍被 abort。连跑 3 次绿。
- `make test`、`make test-linux` 不回退。

## 不做

AMD-Vi、VT-d（含多跳路径）、SR-IOV（另行决定）、热插拔、ATS / PRI；桥后设备的 MSI（ITS DeviceID 只到 255，fail-closed）；
桥后设备的 INTx 引脚旋转；交换芯片或 PCIe-to-PCI 桥后的设备（ACS / 别名检查，D4 拒绝）；
编号超出板级 ECAM 的总线（读作空，fail-closed，但仍会占用总线号）；桥窗口按 1 MB 收口时可能越过板级窗口末端（要约 750 MB 的 BAR 才会碰到）；Linux guest 看到的桥（guest 的 ECAM 只呈现设备本身，Linux 从总线 0 枚举找不到总线 1 的设备）。

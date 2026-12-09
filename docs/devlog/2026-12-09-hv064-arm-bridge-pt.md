# 桥后设备直通（通用 + ARM）：总线号、桥窗口、两级 StreamID 表

> 2026-12-09。结果见[切片报告](../reports/2026-12-09-hv064-arm-bridge-pt.md)，设计见
> [spec](../superpowers/specs/2026-12-09-hv064-arm-bridge-pt.md)。来源：Linear H-372（HV-064）。

## 做了什么

- `pci_scan`：没编号的桥（secondary 不大于所在总线，arm64 `virt` 没有固件时就是这样）由 hypervisor 编号：
  primary / secondary / subordinate 先写成“当前总线、下一个号、0xFF”，扫完子树再收 subordinate。固件编好的号不动。
- 只有 arm64 编号（`pci_scan(true)`）；x86 由固件编号，`pci_scan(false)` 照旧跳过没编号的桥。
- 直通只接受总线 0 上的设备，或总线 0 上正在转发的 PCIe Root Port 正下方的设备（`pci_pt_upstream_ok`）：
  PCIe-to-PCI 桥后 DMA 带别名请求方 ID，交换芯片后可以点对点绕过 SMMU。
- 桥也记进 `pci_pdevs`（两个 BAR，`sec` / `sub`，是否 Root Port）；类码 06 本来就被 `pci_pt_hyp` 拒绝，所以桥不会被直通。
- `pci_place_bars`：逐条总线放 BAR。先放本总线的（规则不变：大的先、按大小与页对齐），再给每个桥开一个 1 MB
  对齐的 memory 窗口包住它的子树，prefetchable 与 I/O 窗口关闭，打开桥的 Memory Space 与 Bus Master。桥后的 BAR
  只能在 4 GB 以下。
- SMMUv3：线性 256 项流表换成两级（SPLIT 6）。L1 1024 项覆盖 16 位 StreamID；L2 是表池里的 4 KB 页（64 个 STE），
  某组 StreamID 第一次 attach 时才取，先全写 abort 再发布 L1 描述符，然后 `CMD_CFGI_ALL`。没有 L2 的 StreamID 由
  SMMU 终止。

## 怎么用

QEMU 上把设备挂到 root port 后面，VM 的 `pt_bdf` 写桥后的 BDF：

```sh
qemu-system-aarch64 -M virt,iommu=smmuv3,highmem-ecam=off ... \
    -device pcie-root-port,id=rp0,addr=2,chassis=1 -device edu,bus=rp0,dma_mask=0xffffffff
# 板级：.arch.pt_bdf = { 0x100 }   /* 01:00.0 */
```

启动日志里 `[hv] PCI 1:0.0 1234:11e8 -> VM1` 与它的 BAR 表示已直通；越界 DMA 打印
`[hv] IOMMU: DMA blocked: dev 0x100 ...`。回归：`make test-qemu-smmu`（第三次启动，`SMMU_BRIDGE=1`）。

## 怎么排查

- 桥后设备没扫到：看桥的 0x18–0x1A（primary / secondary / subordinate）。总线号用完（255）时不再编号；超出板级 ECAM
  的总线读作空。
- 设备 BAR 有地址但访问无响应：看桥的 0x20（memory base / limit，各 16 位的 15:4 位是地址 31:20）和命令寄存器
  Memory Space；桥自己的 BAR 没放下时会打印 `bridge ... its own BAR unset, not forwarding`。
- 直通被拒、日志 `refused (-8)`：设备不在 Root Port 正下方，或该 Root Port 没有转发（自己的 BAR 没放下）。
- attach 返回失败：SMMU 表池空（L2 页也从这里取）或 StreamID 超出 `IDR1.SIDSIZE`。
- SMMU 不启用并打印 `no two-level stream table`：硬件不支持两级流表（`IDR0.ST_LEVEL`）。

## 为什么这样做

- 真机的 PCIe 设备几乎都在 root port 或交换芯片后面；不能编号、不能开窗口，RK3588 上的直通就无从谈起。
- 桥记进同一张表，桥自己的 BAR（QEMU root port 的 MSI-X BAR）就和设备 BAR 用同一套放置逻辑，不另建桥表。
- SPLIT 6 让 L2 正好一页，复用 SMMU 已有的表池；静态的 SPLIT 8 L2 会让 `svm_smmu` 镜像超出余量。
- 默认 fail-closed 不变：L1 描述符无效即终止，L2 页发布前已全是 abort STE。

## 已知缺口

见切片报告：AMD-Vi / VT-d 的桥后直通、SR-IOV、桥后设备的 MSI（ITS DeviceID 只到 255）、INTx 引脚旋转、
Linux guest 看到的桥、混合编号的板子。

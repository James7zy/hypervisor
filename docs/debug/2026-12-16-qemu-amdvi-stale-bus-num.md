# x86：root port 后面的 edu DMA 失败、MSI 却正常（QEMU 的 amd-iommu 记住了过时的总线号）

**结论**：根因在 QEMU 9.2.4 的 `hw/i386/amd_iommu.c`，不在 hypervisor。QEMU 在建设备的 DMA 地址空间时（machine-done，早于 SeaBIOS
给 root port 的次级总线编号）把 `pci_bus_num(bus)` 记进 `AMDVIAddressSpace.bus_num`，还用它做 `address_spaces[]` 的下标。那时 root
port 后面的总线号还是 0，于是 1:0.0 和 0:0.0 共用同一个地址空间，DMA 按 DeviceID 0x0000 翻译；hypervisor 没有给 0x0000 建 DTE 项，
DMA 被挡住（fail-safe）。MSI 用的是访问当时的 `attrs.requester_id`（0x0100），所以照常经 1:0.0 的中断表重映射送达。修复是 gate 用的
QEMU 的第三个补丁：地址空间按 `PCIBus*` 索引，用到 DeviceID 时再现读 `pci_bus_num`，与 `intel_iommu.c` 相同。hypervisor 不改。

## 现象

AMD root port 直通那一片（[报告](../reports/2026-12-16-amd-bridge-pt.md)）第 1 轮门禁（d88f7c68）：`make test-x86-dm`（svm）里，实时 VM2
用 `--pt 0x100` 拿到 root port 0:8.0 后面的 edu（1:0.0），VM2 里的 `edu_dma` 报告：

```
edu_dma: 0000:00:08.0 irq 27
edu_dma: own RAM copy BAD
edu_dma: outside 0x41000000 READ ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff
edu_dma: 4 interrupts
```

- 往自己 RAM 的 DMA 失败，往窗口外的 DMA 照常被挡住：两者结果一样，像是整个设备都没有域。
- 4 次 MSI 都到了，说明中断重映射表用对了 DeviceID 0x0100，设备的 DTE 是有效的。
- 同一套 hypervisor 对总线 0 上的 edu（0:6.0）一直正常。

## 定位过程

1. **hypervisor 侧排除**：AMD-Vi 的 DTE 按 16 位 DeviceID 覆盖全部 65536 项，1:0.0 的 DTE 与 0:6.0 的走同一段代码；MSI 能经 1:0.0 的中断表
   送达，说明 DTE 写对了位置。PCIe root port 不产生请求者别名（不像 PCIe-to-PCI 桥）。DMA 若按 0x0100 查表，应当和 MSI 一样成功。
2. **DMA 用的是哪个 DeviceID**：在 QEMU 里看 DMA 的翻译路径。`amdvi_do_translate` 的 DeviceID 是
   `PCI_BUILD_BDF(as->bus_num, as->devfn)`，`as->bus_num` 来自 `amdvi_host_dma_iommu`（9.2.4 的第 1428 行附近）建地址空间时的
   `pci_bus_num(bus)`，并在第 1444 行附近存进结构体。
3. **那时的总线号**：`amdvi_host_dma_iommu` 在 machine-done 时为每个设备调用一次，SeaBIOS 还没运行，root port 的次级总线号寄存器是 0，
   所以 1:0.0 的 `bus_num` 记成 0；而且 `address_spaces[0][devfn 0]` 已经是 0:0.0 的地址空间，1:0.0 拿到的就是它。DMA 按 0x0000 翻译，
   hypervisor 没有为 0:0.0（主桥）建可翻译的 DTE 项，于是被挡。
4. **MSI 为什么没事**：中断重映射走 `amdvi_mem_ir_write`，DeviceID 取自写访问当时的 `attrs.requester_id`，此时 SeaBIOS 早已给总线编号，
   值是 0x0100。
5. **对照**：`hw/i386/intel_iommu.c` 的 `VTDAddressSpace` 存的是 `PCIBus *bus`，用 `pci_bus_num(vtd_as->bus)` 现算，所以 VT-d 没有这个问题。

## 修复

补丁 `hv-artifacts/qemu-ignne-fix/amdvi-busnum.patch`（`hw/i386/amd_iommu.c`、`amd_iommu.h`，+12/-10）：

- `AMDVIAddressSpace` 存 `PCIBus *bus`，不存 `bus_num`；
- `address_spaces` 改成以 `PCIBus*` 为键的哈希表；
- `amdvi_do_translate` 与 trace 用到 DeviceID 时现读 `pci_bus_num(as->bus)`。

它是 gate 用的 QEMU 的第三个补丁，前两个是 [IGNNE](x86-mttcg-ignne-race.md) 与 [EVENTINJ](2026-12-04-x86-vmrun-intr-redeliver.md)：

- 本机：`hv-artifacts/qemu-ignne-fix/qemu-system-x86_64.fixed` 换成带三个补丁的版本（`41187708`），旧版留作 `.pre-amdvi`（`ecb0e361`）。
- D：gate 容器的 `/opt/qemu` 换成同样的三补丁版本（旧版留了备份）；`remote-gate/rootfs-setup.sh` 依次打 IGNNE、EVENTINJ、amdvi-busnum 三个补丁，
  重建容器时自动带上。
- 本机 `/usr/local/bin` 的 stock QEMU 不动，向上游报告也没有做：两者都由用户决定。

## 验收

- **单独验证 QEMU**：同一个 d88f7c68，只换 QEMU 二进制，`make test-x86-dm`（svm）通过，root port 那一轮 DMA 正常
  （gate 日志目录 `x86bridge/amdvi-check/`）。
- **之后的正式门禁**（05ee8ae5，D 的新 QEMU）：`test-x86-dm` svm 连续 3 次，root port 一轮都是
  `DMA through its RAM ok, 0x41000000 blocked, 4 MSIs remapped through its AMD-Vi interrupt table`；关卡② 8/8。

## 教训

- **DMA 坏、MSI 好**，而且两者经过同一个 IOMMU 时，先看两条路径取请求者 ID 的方式是否一样：一个可能是缓存的，一个是现读的。
- 模拟器在 machine-done 时记下的总线号，对 bridge 后面的设备都是 0；任何按总线号缓存的结构都要怀疑。
- 两个 IOMMU 模型对照着读：`intel_iommu.c` 已经用 `PCIBus*` 解决了同一个问题。

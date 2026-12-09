# 桥后设备直通/ARM-b：guest BDF、桥后 MSI 与 16 位 ITS DeviceID

> 2026-12-09。结果见[切片报告](../reports/2026-12-09-hv064-arm-b-guest-bdf-msi.md)，设计见
> [spec](../superpowers/specs/2026-12-09-hv064-arm-b-guest-bdf-msi.md)。来源：路线图 HV-064（Jira HV-276）。

## 做了什么

- `pci_vdev.vbdf`：VM 看到的 BDF。通用代码设为主机 BDF；arm64 `take()` 把 Root Port 正下方的设备改成
  `00:<Root Port 的槽位>.<自己的功能号>`，VM 的 ECAM 按它匹配，主机 BDF 处读全 1。同一 VM 里两个功能算出同一个
  guest BDF 时，第二个被拒绝（`VM_DEV_EBUSY`）。
- MSI：`pci_vdev` 用 guest BDF 调 `ptdev_msi_*`，vITS 也用它当 DeviceID；arm64 `vm_arch_msi_bind` 用
  `pt_pci_host_bdf()` 换回主机 BDF 去映射物理 ITS（SMMU StreamID 与物理 DeviceID 仍是主机 BDF）。
- 物理 ITS：Device 表按 `GITS_TYPER.Devbits` 取到 16 位（最少 8 位），放在 `its_mem` 里自己的 512 KB 槽；ITT 改成
  64 张的池（`PTDEV_MSI_MAX`），按 DeviceID 复用、事件数为 0 即空闲，重新取用前清零。
- DM：桥后设备没有 INTx，`guest_pt_intx` 返回 `-ENOENT`，DM 打印 `INTx: none, MSI only` 后照常启动。
  `pci_vdev` 对这类功能把命令寄存器的 INTx Disable 保持置位。

## 怎么用

QEMU 上把设备挂到 root port 后，DM 仍按主机 BDF 直通：

```sh
qemu-system-aarch64 -M virt,iommu=smmuv3,highmem-ecam=off ... \
    -device pcie-root-port,id=rp4,addr=4,chassis=4 -device e1000e,bus=rp4,romfile=
# Service VM 里：hyper-dm ... --pt 0x100
```

启动日志：`[hv] PCI 1:0.0 8086:10d3 -> VM2`、`[hv]   seen by VM2 at 0:4.0`、`dm: vm2 device 0x100 INTx: none, MSI only`；
`arm64: GIC ITS: DeviceIDs 0-0x..` 是 Device 表覆盖的范围。回归：`make test-linux`（e1000e 在 root port 后）、
`make test-qemu-smmu`（桥启动）。

## 怎么排查

- 分配被拒、日志 `not assigned: VMn sees 0x.. there`：同一 VM 里已有设备占了这个 guest BDF（同槽位的另一个
  Root Port，或该槽位本身的设备）。分给不同 VM 即可。
- guest 里驱动打开 MSI 但没有中断：看 `gic_its_map` 是否失败——DeviceID 超出 `dev_ids`（启动行 `DeviceIDs 0-0x..`），
  或 ITT 池满（64 张，每张至少对应一个在用的 MSI 槽，正常不会满）。
- Linux 在该槽位什么都没探测到：设备的功能号不是 0，guest 在该槽位看不到 fn 0。
- DM 启动失败且不是 `MSI only`：`guest_pt_intx` 返回了 `-ENOENT` 以外的错误（总线 0 设备在布局里没有线）。

## 为什么这样做

- 把设备挪到总线 0 的 Root Port 槽位，比呈现一个虚拟桥少一半代码，也不改 `HC_DEV_ASSIGN` 的 ABI；该槽位在任何
  VM 里都空着，因为桥永不直通。
- guest 名字与主机名字只在 arch 的 `vm_arch_msi_bind` 里转换，ptdev 和 vITS 不用知道主机拓扑（ACRN 的 vBDF / pBDF 分离）。
- ITT 按 DeviceID 静态分配时，16 位 DeviceID 要 64K 张；池的大小与 MSI 槽数相同，永远够用。

## 已知缺口

见切片报告：x86 列、桥后 INTx、分配时不主动置 INTx Disable、虚拟桥与交换芯片、vITS 256 个 DeviceID、只有 fn≠0 的
设备、真机的 DeviceID 映射。

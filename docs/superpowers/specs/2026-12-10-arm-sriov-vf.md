# SR-IOV VF 直通（ARM 列）：设计与切片

> 2026-12-10。来源：路线图 HV-065（Jira HV-290），由 [HV-064 的决定](2026-12-09-hv064-sriov-decision.md) 拆出。
> 关卡①：本文。ARM 先，AMD / Intel 列另行切片。

## 背景（已核实）

- ARM 上 PCI 归 hypervisor：`pt_pci_init` 编号总线、放 BAR（`pci_place_bars`），VM 经被截获的 ECAM 窗口看直通功能，
  只看 0x100 以下（`pt_pci.c` `ecam_access`：扩展空间读全 1、写丢弃）。所以今天 PF 直通给 VM 时，VM 看不到 SR-IOV。
- QEMU 9.2.4 `igb`：SR-IOV 扩展能力在 0x160（前面有 AER 0x100、ARI 0x150），First VF Offset 0x80、Stride 2，
  VF BAR0（MMIO 16 KB）与 VF BAR3（MSI-X 16 KB）。PF 在 `01:00.0` 时 VF 在 `01:10.0`、`01:10.2`…，与 PF 同总线。
- Linux 打开 VF（`sriov_enable`）后要为每个 VF 建 `pci_dev`：`pci_setup_device` 读 VF 的配置头，读到全 1 则失败并整体回滚。
  所以持有 PF 的 VM 必须能看见 VF——与 ACRN 一致（Service VM 先持有 VF，再由 DM 转给 post-launched VM）。

## 设计

**模式**：沿用 `pci_vdev` 的“每功能一个影子 + 截获配置写”的结构（GoF Proxy：VM 看的是被代理的配置空间），
VF 的配置空间按 PF 能力合成，同一个 vdev 槽表承载；不新增注册框架或回调表。放弃：为 VF 另建一套设备模型（重复实现 vdev）。

- **D1（第 1 片）放 VF BAR**：扫描时找出 PF 的 SR-IOV 扩展能力，关掉 VF Enable / VF MSE，按 VF BAR 的“每 VF 大小 × TotalVFs”
  放进 PF 所在总线（桥窗口内），对齐取每 VF 大小；每条总线先放各功能自己的 BAR，再放 VF 数组（大数组不挤掉设备，
  与 Linux 把 IOV 资源当可选的做法一致）。登记在 `pci_sriovs`（上限 2 个 PF，`shortcut:`）。扫描时 VF 已开（热启动）的 PF
  只关不登记：关 VF Enable 后 1 s 内不能读能力（PCIe 9.3.3.3.1），arm64 还没有延时（`shortcut:`）。
  只在 hypervisor 自己编号的树上做（`pci_scan(true)`，ARM）：x86 的 0xCF8 碰不到扩展空间，且固件已放好 VF BAR。
- **D2（第 2 片）PF 持有者的视图**（2026-12-10 按实现修订）：PF 直通给某 VM 时，扩展空间只露出 SR-IOV 一项（0x100 处合成
  一个指向它的空头部，它自己的 next 读 0）；VF BAR 寄存器读 D1 放好的值（sizing 照常回掩码），写丢弃；Function Dependency
  Link 按 VM 的编号读（Linux 把它当 PF 的 devfn，PF 在 VM 里换了槽位，不改会 `ENODEV`）；System Page Size 只接受 4 KB；
  NumVFs 只在 VF 关时可写。SR-IOV Control 交给 `pci_sriov_ctl`：只放行 VF Enable 与 VF MSE；ARI Capable Hierarchy 留给
  hypervisor（它改的是整个设备所有 PF 的 VF RID，与 `DEVCTL2_KEEP` 同类）。打开 VF Enable 前校验 NumVFs ∈ [1, TotalVFs]、
  First VF Offset 非 0、多于一个 VF 时 Stride 非 0、VF 的 RID 在主机与 VM 两种编号下都不出 PF 所在总线且不与已有功能重号、
  VF BAR 数组已放且整页（每 VF 小于 4 KB 的不给开）、设备表有空位；再把 VF 记为 pdev（`vf` 字段从预留起就在；首次打开时按
  TotalVFs 预留一段，`shortcut:`）并把 VF BAR 写回（PF 复位会清掉），不读 VF 配置空间（VF Enable 后 100 ms 内不能读）。
  `on` 在 VF Enable 写进硬件之后才发布（release），关时先撤；PF 的 FLR 写先关 VF。
  **VF 在 PF 持有者里是只读桩**，不是它的直通设备：出现在 PF 的 guest RID + Offset + i × Stride，ID 为 PF 的 Vendor 与 VF
  Device ID，BAR 与 ROM 读 0，扩展空间读全 1，其余读 VF 自己的，写全部丢弃；不建 SMMU 表项、不映射 BAR、不占 vdev 槽。
  这样 Linux 的 `sriov_enable` 能枚举出 VF（它要读每个 VF 的配置头），而 VF 的 DMA 与 MMIO 仍是关的，等第 3 片转交给别的 VM。
  原先“交给同一 VM”的写法放弃：每 VM 只有 2 个 vdev 槽（EL2 镜像预算），且 PF 持有者自己用 VF 不是需求。
  `pt_check` 拒绝 VF（`PCI_PT_EVF`），PF 被静默（VM 复位、销毁、收回）时关掉它的 VF。
- **D3（第 3 片）转交**（2026-12-10 按实现修订）：`HC_DEV_ASSIGN` 接受 VF 的主机 BDF，把它从 PF 持有者**借**给目标 VM
  （`pci_vf_lend`，`pci_sriov.lent` 按 VF 记位，`shortcut:` 前 64 个）。只借开着（VFE 与 VF MSE 都置位）、没借出的 VF，不借给 PF 持有者自己；
  借出时 hypervisor 才扫 VF 的能力（`pci_scan_caps`；此前只有持有者视图原样读它），然后与 PF 一样过 `pt_check`（BAR 的 `windowed()` 检查）和
  `take()`（SMMU、BAR 映射、MSI-X 陷入；VF 在目标 VM 里放在功能 0，槽位取其根端口的槽，被占时顺延到该 VM 下一个空槽，见第 5 片）。DM 拿到的 VF 记录若在查找与借出之间被持有者关开改写成别的 RID，借出撤回、返回 EBUSY。
  VF 自己的 Vendor/Device ID 读 FFFFh、BAR 读 0（PCIe 9.3.4.1），所以借出的 VF 在目标 VM 里 ID 与 BAR 读记录里的值；
  它的 Memory Space Enable 是 PF 的 VF MSE（`decodes()` 据此决定能否碰 MSI-X 表）。
  借出期间：持有者视图里该 VF 读全 1（ACRN 的做法）；持有者关 VF Enable / VF MSE、对 PF 发 FLR / AF FLR、把 PF 置 D3hot、
  持有者被静默，都不会把 VF 从目标 VM 手里拿走——VFE、VF MSE 与 PMCSR PowerState 保持硬件值，两个 FLR 位被丢弃。这一点比 ACRN 严（ACRN 照关，目标 VM 的 MMIO 读全 1）：
  ARM 上访问不存在的设备可能是 SError，一个 VM 不应能这样打倒另一个。持有者借出期间清掉的 VF Enable 记为 `off_due`，
  最后一个 VF 还回时补做。VF 在 deassign 或目标 VM 销毁时还回（销毁路径在 `pt_pci_vm_release` 里先静默、解除 SMMU，再还）；
  静态配置里不能写 VF（`PCI_PT_EVF`）。
  **场景**：`linux_smmu` 构建里 VM1 静态持有 igb PF（`BOARD_LINUX2_PT`，主机 02:00.0，LINUX_QEMU_ARGS 加根端口 00:05.0 与 igb），
  VM1 的设备树加 PCI 与 vITS 节点（DTS 按 `CONFIG_ARM_SMMUV3`，Makefile 把 `-DCONFIG_*` 传给 DTS 的 cpp）；
  DM 以 `--rtvm --pt 0x280` 把 VF 0 交给 VM2。
  **门禁场景拆到第 4 片**（2026-12-10 决定）：门禁内核要加 `PCI_IOV` / `IGB` / `IGBVF` 并按换装流程重编全部模块与 initramfs，
  规模与风险都超出本片；本片的验收是 host 测试加 QEMU 手工实测（另建内核，门禁镜像不动），门禁只验证新增的 igb 与 VM1 的
  PCI 节点不让既有场景回退。

## 第 5 片：借出的 VF 放在功能 0

- **问题**：借出的 VF 原来在目标 VM 里沿用自己的功能号。igb 的 VF 步长是 2，VF 1 是 02:10.2，目标 VM 在 00:05.2 看到它。
  Linux 不扫没有功能 0 的槽，所以这个 VF 等于看不见；同槽的两个 VF 也不能借给同一个 VM（第 3 片的 `shortcut:`）。
- **做法**：`guest_bdf()` 对 VF 返回功能 0：先用其根端口的槽，该 VM 已占用就顺延到下一个空槽，过了槽 31 从槽 0 继续（每个 VM 至多 `PT_MAX` 个功能，`PT_MAX < 32` 有静态断言，总有空槽）。
  - 换槽没有副作用：VF 没有 INTx（SR-IOV 规定 VF 的 Interrupt Pin 为 0），槽号不决定任何中断线。
  - MSI 不受影响：vITS 的 DeviceID 就是 VM 看到的 BDF，SMMU 和物理 ITS 仍按主机 RID。
  - 之后分给同一 VM、并且会落在同一 BDF 的功能，照旧由 `take()` 拒绝。
- **测试**：
  - `test_vf_lend`：VF 1 借给 VM1 时出现在 00:01.0，00:01.2 读全 1；再借 VF 0，它顺延到 00:02.0。
    deassign 和销毁时还回的 vITS DeviceID 分别是 0x10 和 0x08。把“跳过已占槽”去掉，测试会失败（已确认）。
  - `make test-linux` 的 SR-IOV 场景改为借 VF 1（`--pt 0x282`），日志要出现 `seen by VM2 at 0:5.0`，VM2 的 igbvf 要拉起链路、收到 MSI-X。
    改动前，同一场景里 VM2 根本看不到这块设备。
- **不做**：
  - ~~DM 一次只带一个 `--pt`，所以“同槽两个 VF 借给同一 VM”只有 host 测试覆盖。~~ 2026-12-24 补：DM 现在接受两个 `--pt`，选 slot 的代码和 x86 共用一份（`pci_pt_vbdf_free`）；arm64 门禁仍然没有两个 VF 的场景，只有 host 测试（[报告](../../reports/2026-12-24-x86-two-vfs.md)）。
  - 找空槽时不考虑该 VM 持有的 PF 的 VF 占的槽（`shortcut:`）。这种冲突只在板上有两个 SR-IOV PF 时出现；而且 VF 随 VF Enable 出现和消失，借出时检查一次也不够。碰上时，借来的 VF 会遮住其中一个 VF。到有两个 SR-IOV PF 的板子时，改为在 VF Enable 时检查 VF 范围。
  - 回绕到槽 0 的分支没有 host 测试：假拓扑里没有槽 31 的根端口。
- **设计模式**：不新增结构，只改 `guest_bdf` 的放置规则。

## 第 4 片

- 范围：`make test-linux` 加 VF 转交场景，把第 3 片的手工实测变成门禁固定项。
  - 门禁内核在原配置上只加 `PCI_IOV`、`ETHERNET`、`NET_VENDOR_INTEL`、`IGB=m`、`IGBVF=m`（`olddefconfig` 连带 `PCI_ATS`、`I2C_ALGOBIT=m` 和约 70 个只是菜单的 `NET_VENDOR_*=y`，不开别的驱动）。
    igb 用模块：编进内核会让 `IGB` 把 `I2C` 拉成 `y`，既有场景要 insmod 的 `i2c-core.ko` 就没了。
  - 换内核即重编全部模块（树内模块与 `guest/` 下的外部模块），重打 initramfs：VM0/VM1 一层加 `i2c-algo-bit.ko`、`igb.ko`，
    `vm2/initrd` 加 `igbvf.ko`，`vm2/Image` 换成新内核。按换装流程替换并更新 `tests/linux-gate.sha256` 与
    `guest/linux-6.12-qemu_virt.config`。
  - 场景放在 e1000e MSI-X 场景之后（VM1 仍持有 PF）：VM1 载入 igb、拉起链路、开 2 个 VF；DM `--rtvm --pt 0x280` 起 VM2，
    VM2 载入 igbvf、链路 up、3 个 MSI-X 向量经 vITS 有投递；VM1 读 `00:15.0` 全 1、关 `sriov_numvfs` 后 VM2 读 VF 配置 0x08 仍是硬件的类代码、VF 仍开着（链路不再恢复：VM1 的 igb 关了 VF 后不再应答 VF 邮箱，这是 PF 驱动的行为）；
    VM2 关机、销毁后 hypervisor 打出静默与 StreamID 0x280 解除，VM1 读 PF 的 SR-IOV Control（0x168），VFE 与 VF MSE 已清（补做的关闭）；借出期间读到的还是置位。
- 不做：RK3588 真机（依赖 HV-292）；板上暂存的镜像随下次上板更新。
- 设计模式：无新结构，沿用门禁脚本的场景写法。
- 时间盒：半天；新增门禁时长目标不超过 30 s。

## 第 3 片

- 范围：D3 的 hypervisor 部分、VM1 持有 PF 的板级与设备树配置、host 测试、QEMU 手工实测。
- 不做：门禁里的 SR-IOV 场景（第 4 片）；持有者被丢弃的 FLR 不重放；借出期间持有者改 NumVFs 仍被丢弃（VF 开着）。
  2026-12-26 补：hypervisor 现在在借出的 VF 还回之前对它做 FLR；PF 在有 VF 借出时仍不复位，记为欠复位，VF 还回前不给别的 VM，见[直通设备复位](2026-12-26-pt-device-reset-on-reboot.md)。
- 设计模式：沿用 D2 的 Proxy（VF 在目标 VM 里仍是 `pci_vdev`，只在 ID、BAR、解码判定三处按 `vf` 分支）；
  借出状态放在已有的 `pci_sriov` 记录上，不另建所有者表（SMMU 的 `iommu_assign` 仍是唯一的 DMA 所有者记录）。
- 时间盒：本片 1 天；第 1、2 片当天完成，三片合计仍在 3 天内，第 4 片另计半天。

```mermaid
sequenceDiagram
    participant VM1 as VM1（持有 PF）
    participant DM as VM0 的 DM
    participant HV as hypervisor
    participant VM2 as VM2
    VM1->>HV: SR-IOV Control 写 VF Enable（pci_sriov_ctl）
    HV-->>VM1: VF 记录建好，VM1 看到只读桩 00:15.0
    DM->>HV: HC_DEV_ASSIGN(VM2, 0x280)
    HV->>HV: pci_vf_lend：VF 开着且未借出，读能力，lent 置位
    HV->>HV: pt_check + take：SMMU StreamID 0x280、BAR、MSI-X 陷入
    HV-->>VM1: 00:15.0 读全 1；关 VFE / FLR 不生效（off_due 记下）
    VM2->>HV: ECAM 读 00:05.0：ID、BAR 取自记录
    DM->>HV: VM2 销毁（或 deassign）
    HV->>HV: 静默 VF，解除 SMMU，lent 清位；off_due 则关 VF
```

## 第 1 片

- 范围：D1 + host 测试 + 启动日志一行（`PCI: b:d.f SR-IOV, N VFs`）。不改 VM 可见的任何东西：PF 直通照旧，VF Enable 保持关。
- 验收：host-test（放置：PF 与 VF BAR 同在桥窗口内、互不重叠、对齐；非 2 的幂的总长；放不下时置 0 并打印；
  表满时不登记）；`make test`、`make test-linux`、x86 门禁不回退；QEMU 手工跑一次 `igb` 挂 root port 后，日志显示 VF BAR 已放。
- 时间盒：本片半天；三片合计 3 天（HV-064 ARM 两片一天完成）。

## 不做

热插拔；ATS/PRI；ARI 以外的跨总线 VF（VF RID 超出 PF 所在总线时第 2 片拒绝打开）；PF 由 hypervisor 自己驱动。

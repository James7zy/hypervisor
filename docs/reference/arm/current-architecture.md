# 当前架构 / Current Architecture（ARM64）

> **本文是当前实现的入口。** 描述已经落地并在 QEMU `virt` 上验证过的东西：Service VM（VM0）、静态 Linux VM1、
> 由用户态 DM 拉起的 VM2 和 VM3，每个 VM 两个 vCPU，带时间片的调度器，EL2 拥有物理控制台和调试 shell；以及 arch 边界
> 重构（ADR-0015）之后的模块划分。x86 的对应内容见 [x86 架构](../x86/architecture-x86.md)。
>
> 下面按时间倒序的“修订”块记录各票的增量；§1–§9 的正文已在 XL-013（2026-12-03）对齐到当前代码。
>
> **第二个由 DM 拉起的 VM（2026-12-30）**：Linux profile 有 4 个槽位。VM3（槽位 3，VMID 4）与 VM2 只差 VMID，默认亲和也是 {2,3}，按时间片共享；
> 每个 VM 一个 `hyper-dm` 进程，virtio-net 的 MAC 末字节是 vmid。由 DM 拉起的 VM 从 `SET_AFFINITY` 或 `START` 成功起占有它的 pCPU（`vm_lifecycle.c`：在
> `affinity_lock` 内检查并记下取得占有的创建号 `pcpus_held`；下一次创建换号，旧占有自动作废），跨过复位，到销毁为止；只创建的 VM 不挡别人。SMMU 池 160 页，编译期断言它不大于 Stage-2 池的 192。
> 见 [ADR-0038](../../adr/0038-dm-launched-vm-ram-from-service-vm.md) 文末与 [spec](../../superpowers/specs/2026-12-30-second-dm-vm.md)。
>
> **交换芯片后直通修订（HV-064，2026-12-10）**：`pci_pt_upstream_ok` 改为逐级往上走，路径上只能是正在转发的 PCIe 端口：
> 设备挂在 Root Port（总线 0）或下行端口下，下行端口挂在上行端口下。`pci_pdev.root_port` 改为 `port`（Device/Port Type）。
> 扫描时打开下行端口的 ACS 隔离位（SV / RR / CR / UF），记为 `acs`。只要 Root Port 子树里有一个下行端口没有 ACS，这个功能的
> 隔离组（`pci_pt_group`）就是整个子树；`iommu_assign_group` 在 IOMMU 归属表的锁内拒绝组里别的 VM 的设备。INTx 由
> `pci_intx_route` 逐级 swizzle 到总线 0 的槽位定出主机线，VM 线按 vBDF 槽位算，两者可以不同。见
> [spec](../../superpowers/specs/2026-12-10-hv064-arm-switch-pt.md)。
>
> **根端口后 INTx 修订（HV-064，2026-12-10）**：根端口后面的直通功能也能用 INTx 了。DM 的 `guest_pt_intx` 对它回 `-ENOENT`，
> 改发 `SET_PTDEV_INTR(phys = BDF, virq = 0, LEVEL | PCI)`；hypervisor 的新钩子 `vm_arch_dev_intx` 在 arm64 上走
> `pt_pci_dev_intx`：读功能的 Interrupt Pin，用 vBDF 的槽位（即端口的槽位）按 `BOARD_PCIE_INTX(s, p)` 定线，再以同号
> `ptdev_assign`；之后 `pci_vdev` 不再强制它的 INTx Disable。没有 pin（包括 VF）回 `ENODEV`，DM 仍打出 `MSI only`。
> ABI 见 ADR-0035 的 2026-12-10 修订，设计见 [spec](../../superpowers/specs/2026-12-10-hv064-arm-intx-behind-port.md)。
>
> **MSI 直通/AMD 修订（2026-12-05，[ADR-0044](../../adr/0044-msi-passthrough.md)）**：只动 x86 与通用的版本号（ABI 1.11，x86 的
> `HC_VM_INJECT_MSI` 可用）；ARM 一侧不动。x86 一侧见 [x86 架构](../x86/architecture-x86.md) 与
> [spec](../../superpowers/specs/2026-12-05-hv061-amd-design.md)。
>
> **MSI 直通/ARM 修订（2026-12-05，[ADR-0044](../../adr/0044-msi-passthrough.md)）**：`CONFIG_ARM_SMMUV3` 构建里 EL2 驱动物理 GICv3 ITS
> （`irq/gic_its.c`，纯编码在 `gic_its_tbl.c`）：表在镜像外的板级 2 MB 块 `BOARD_GIC_ITS_MEM_PA`（`el2_mmu.c` 恒等映射），每 pCPU 一个
> collection 与 `EnableLPIs`（`gic_its_cpu_init`）。它不认识 VM：`guest/vm.c` 的 `vm_arch_msi_bind` 核对 guest 的消息是 vITS 门铃后调
> `gic_its_map(BDF, 向量, k, 目标 pCPU)`（`MAPD` / `MAPTI` / `SYNC`），设备写 EventID = 向量号到门铃；`iommu_arch_msi_window` 把门铃页
> 2026-12-27 补：MSI 的 EventID 是 `PCI_MSI_IDX`（32），不是 0；ITS 要 6 位 EventID，每设备 ITT 1 KB（[PCI 配置空间随机测试](../../superpowers/specs/2026-12-27-pci-config-fuzz.md)）。
> 放进 SMMU 域。LPI 8192 + k 到达时 `el2_irq_handler` 直接 `ptdev_msi_irq(k)` → `vits_inject_msi`（中断上下文可调，见 spec D5），只做
> priority drop。有 `pt_bdf` 的静态 VM 也有 vITS；DM 给 `--rtvm --pt` 的 VM2 加 ITS 节点与 `msi-map`。`pt_pci.c` 编译期断言 BAR 窗口在
> EL2 的 1 GB 设备映射里（`EL2_DEV_END`）。见 [spec](../../superpowers/specs/2026-12-05-hv061-arm-design.md)。
>
> **MSI 直通/ARM-b 修订（2026-12-06）**：目标 pCPU 是 guest 的 vITS 把 (BDF, guest 的 EventID) 翻译到的 vCPU 所在 pCPU
> （`vits_msi_vcpu`，翻译不出取 vCPU0），LPI 在那里到达，`vits_inject_msi` 本地注入、不 kick。vITS 补上 `MOVI`（待投递位随之挪）；
> `MOVI` / `MAPC` / `MAPTI` 之后 `vits_mmio` 在 vITS 锁外调 `ptdev_msi_retarget`，对本 VM 每个 MSI 槽用原消息重调 `vm_arch_msi_bind`，
> ~~`gic_its_map` 对在用的槽发 `MOVI` + `SYNC`（旧 RDbase）~~（2026-12-29 改，见下条）。锁序 `ptdev_lock → vITS 锁 → 物理 ITS 锁`（2026-12-27 补：MSI 现在在 vITS 锁内置待决，和 INT 一样；flush、kick、唤醒在放锁之后，见[vITS 多线程测试](../../superpowers/specs/2026-12-27-vits-race-test.md)）。见
> [spec](../../superpowers/specs/2026-12-06-hv061-arm-b-lpi-target.md)。
>
> **MSI 风暴（2026-12-29，[spec](../../superpowers/specs/2026-12-29-device-interrupt-storm.md)）**：目标 VM 换下后，它的 LPI 至多再占别的 VM 一两次，然后关到换入。
> 别的 VM 在运行时收下第一个、注入、唤醒目标，再在 LPI 配置表里把目标 VM 去往这个 pCPU 的槽（`vm_arch.msi_slots` 里挑）全部关掉，`vm_arch.msi_held` 记下，换入时打开；`cur_vcpu` 为空时只关收到的那个。新绑定或搬动的槽先关着，看过新 pCPU 才决定。
> 命令不再逐条等，也不逐条写 `CWRITER`：`its_send` 不等待时只写进队列，由这一步的 `SYNC` 一次发布。`gic_its_enable`、`gic_its_map`（搬动）只排队或记账，`gic_its_sync` 按「全部关闭 → 全部 `MOVI` → 全部 `INV`」分步，每步对每个相关 Redistributor 等一个 `SYNC`；
> 之后打开再等一次。所以搬 64 个槽每个 Redistributor 至多 4 个 `SYNC`，换入打开 64 个槽只有 1 个。
> 锁序不变（`ptdev_lock` → vITS 锁 → 物理 ITS 锁），但中断处理和换入现在也会走 `ptdev_lock` → 物理 ITS 锁；唤醒在放开 `ptdev_lock` 之后（guest 写 MSI / MSI-X 寄存器绑定向量时仍拿着 vPCI 的 `vdev_lock`，`spinlock.h` 列为例外）。
>
> **MSI 直通/通用 修订（2026-12-05，[ADR-0044](../../adr/0044-msi-passthrough.md)）**：`pci_scan` 记下 MSI / MSI-X capability；
> `pci_vdev` 的 MSI 控制 / 地址 / 数据与 MSI-X 控制字、表项改为 guest 自己的影子（Multiple Message Capable 读 0，Table Size 最多 32），
> 设备里只放 hypervisor 的消息。MSI-X 表与 PBA 所在的页不进 Stage-2 / NPT / EPT，挂在 VM 的 MMIO 总线上陷入。BAR 映射、表页注册、
> 静默合成通用的 `pci_vdev_assign / release / drop / quiesce`，arm64 `pt_pci.c` 与 x86 `vm_x86.c` 都改用它们。`ptdev.c` 有了第二张表：
> 64 个 MSI 槽，键 (VM, BDF, 向量)，槽号就是各家的物理句柄；reset / destroy / deassign 清掉。新钩子 `vm_arch_msi_bind / unbind`、
> `iommu_arch_msi_window` 三家都是拒绝的桩：guest 打开 MSI 得到的是物理上关着 / 屏蔽的向量，仍然没有 MSI 能到 guest。见
> [spec](../../superpowers/specs/2026-12-05-hv061-common-design.md)。
> 2026-12-28 补：`pci_scan` 关掉固件留下的 bus master（桥和 `pci_pt_hyp` 除外）和 MSI / MSI-X Enable（都不除外），设备表满后没记录的功能也一样；借出 VF 时同样关它的 MSI / MSI-X（[spec](../../superpowers/specs/2026-12-28-spi-ack-owner.md)）。
> 2026-12-28 再补（[spec](../../superpowers/specs/2026-12-28-msix-unfit-table.md)）：扫描还置 INTx Disable，除外的与 bus master 相同，所以没有 VM 在用的功能都不发 INTx，和收回之后一样。VM 分配到、重启或自己复位功能之后，读到这一位是 0，直到它写命令字（`pci_vdev.cmd_set`）；设备里的 1 留到那时。没有记录的 MSI / MSI-X（表或 PBA 放不进 BAR，或第二个）对 VM 是 Null Capability，头写不进（`pci_pdev.nullcap`）。`pci_vdev_quiesce` 还把 MSI 的 Mask Bits 清 0。功能不应答时，这两处都照样读全 1。
> 2026-12-26 补：`pci_vdev_quiesce` 最后对 function 做 FLR（PCIe，否则 AF），之后写回扫描时的 Device Control (2)、INTx Disable、PF 的 ARI Capable Hierarchy，非 VF 还写回 BAR、Cache Line Size、Interrupt Line（解码仍关），再 `iommu_release`；两种复位都没有的只静默、照常可分配；复位不了的（不应答、有 VF 借出的 PF、离上次复位不到其耗时的九倍）记为欠复位，`pci_vdev_assign` 先重试，仍欠着就不交给别的 VM（[spec](../../superpowers/specs/2026-12-26-pt-device-reset-on-reboot.md)）。2026-12-28 补：首个 VM 拿到功能之前也复位一次（`pci_pdev.fw`，扫描时置位），静态 VM 不例外；assign 里的复位不启动频率限制（[spec](../../superpowers/specs/2026-12-28-first-handover-reset.md)）。
> 2026-12-22 补：表页上的一次访问只同步所在表项一次（`msix_mmio` 在所有 dword 写完后调 `msix_sync`），所以 8 字节写不会先用半新半旧的消息绑定一次（[spec](../../superpowers/specs/2026-12-22-msix-qword-bind.md)）。
>
> **直通 DMA 与 INTx 修订（2026-12-05）**：DM 拉起的 VM 的 PCI 功能可以 DMA 了。`iommu_assign` 对 post-launched VM 在 attach 前
> 按 Stage-2（`vm_arch_gpa2hpa`）把 RAM 窗口里已有的页逐段映射进 SMMU 域；`hypercall.c` 在 `HC_VM_MEM_REGION` 的 MAP / UNMAP 成功后、
> 返回前调 `iommu_vm_map` / `iommu_vm_unmap` 跟进（新钩子 `iommu_arch_unmap`，SMMU 改表后 `CMD_TLBI_S12_VMALL`）；跟不上时 VM 的设备
> 全部被挡住并打一行日志。`linux_smmu` 的两个表池改为 CPU 192 / SMMU 80 页（VM2 128 MB 的 4 KB 页；2026-12-30 起 160 页），镜像仍在 2 MB 内。DM 对
> `--pt BDF` 在 assign 之后用 `SET_PTDEV_INTR` 绑 INTA（`guest_pt_intx`：QEMU virt 的 swizzle，host INTID = guest INTID，
> `BOARD_PCIE_INTX_SPI`），实时 VM2 的 `pcie` 节点因此也有 `interrupt-map`（仍无 `msi-map`）。见
> [DMA 与 INTx spec](../../superpowers/specs/2026-12-05-hv037c-pt-dma-intx-design.md)。
> 2026-12-28 补：域只跟地址，RAM 一律读写、Normal WB。所以 RAM 窗口里的只读页与直通设备互斥，后来的一方得到 `HC_EBUSY`；VM 的 Device 或 Non-cacheable 页，设备按 WB 访问，这是规则（[spec](../../superpowers/specs/2026-12-28-dma-permissions.md)）。
>
> **HV-037/ARM 修订二（2026-12-05，Linux gate 与 `--rtvm --pt`）**：`make test-linux` 改用新 profile `linux_smmu`（`linux` +
> `CONFIG_ARM_SMMUV3`，SMMU 表池减半以留在 EL2 的 2 MB 内；后改为两池拆分，见上一条），QEMU 加 `iommu=smmuv3,highmem-ecam=off` 与 `edu,addr=2`。Service VM 没有
> PCI：设备树没有 `pcie` 节点，Stage-2 里没有 ECAM 和 BAR 窗口。arm64 的 `vm_arch_dev_assign` 把 ≤ `0xFFFF` 的 id 当 PCI BDF 交给
> `pt_pci_dev_assign`：与静态 `pt_bdf` 同一套 `pt_check` 和 `take`（`iommu_assign` → BAR GPA = HPA → `vdevs` 槽），再给该 VM 的 MMIO 总线
> 注册 ECAM 窗口；最后一个功能 deassign 或 VM destroy 时用新的 `mmio_bus_unregister` 撤掉（否则下一个非实时 VM2 的 DM PCI 总线被盖住）。
> `vm_arch_dev_quiesce` 对 PCI 功能关命令寄存器。DM 对 `--rtvm --pt BDF` 在 VM2 的树里给一个没有 INTx（后来有了，见上一条）/ MSI 的 `pcie@3f000000`，并在
> `/chosen` 放 `linux,pci-probe-only`（BAR 是 hypervisor 放好且不能动的）。DM 拉起的 VM 的功能只记归属，DMA 被 SMMU 挡住（后来跟着 Stage-2 进域，见上一条）。见
> [spec](../../superpowers/specs/2026-12-05-hv037-arm-pci-linux-design.md)。
>
> **HV-037/ARM 修订（2026-12-05）**：arm64 有了 hypervisor 侧的 PCI，做法与 x86 相同。架构中立的部分（枚举 `pci_scan`、
> 配置空间模拟 `pci_vdev`）从 `arch/x86/common/` 搬到 `common/pci/`，头文件是 `include/pci.h`。新写的 `pci_place_bars` 也放在这里：
> 没有固件，hypervisor 给没编号的桥编总线号（HV-064），逐条总线把内存 BAR 按从大到小放进 `BOARD_PCIE_MMIO`，每个至少独占一页；
> 每个桥开一个 1 MB 对齐、包住其子树的 memory 窗口并打开转发。桥也记在 `pci_pdevs` 里，但不能直通。arm64 的配置访问由板子的 `board.mk` 选：
> qemu_virt 用 `guest/pci_ecam.c`，直接读写 ECAM，不加锁；rk3588 用 `guest/pci_dwc.c`，根端口读写 DBI，下一级总线经一个固定为 CFG0 的
> iATU 区域访问，链路拉起（`pci_dwc_start`）之前一律不存在。只有 `CONFIG_ARM_SMMUV3` 构建在启动时扫描：那台机器要用 `iommu=smmuv3,highmem-ecam=off` 启动。
> `vm_config_arch.pt_sid[]` 改名 `pt_bdf[]`，`vm_arch_create` 对其中每个功能调 `pt_pci_vm_assign`（`guest/pt_pci.c`），依次做：
> - 检查：不是 hypervisor 自己的功能；它的 ECAM 页和 BAR 不在任何 VM 的 `dev_win` 下；BAR 已放置且是整页；
> - `iommu_assign`；
> - 把 BAR 按 GPA = HPA 映射进 Stage-2；
> - 占一个 `vdevs` 槽。
>
> 有 `pt_bdf` 的 VM 在自己的 MMIO 总线上注册 ECAM 的 16 MB 窗口（`ecam_access`）。本 VM 的功能交给 `pci_vdev`，其余访问读全 1、写丢弃：
> 别的 BDF、0x100 以上、8 字节或不对齐的访问。smmu 场景的 VM1 改走这条路，VM0 仍原样拿着 `00:03.0`，作为 SMMU 的反向判据。
> 链接脚本的 `.bss` 改按对齐排序，否则 `svm_smmu` 镜像会压到 SVM 的 RAM。没有 quiesce，也不支持运行期 assign。见
> [spec](../../superpowers/specs/2026-12-05-hv037-arm-pci-design.md)。
>
> **HV-021 修订（2026-12-04）**：DM 拉起的 VM 有了虚拟 ITS 与 LPI（`vgic/vgic_its.c`，只做物理 LPI，没有 GICv4）。ITS 帧在
> `0x0808_0000`（128 KB，QEMU virt 的位置），挂在 VM 自己的 MMIO 总线上；寄存器只有 CTLR、IIDR、TYPER、CBASER、CWRITER、CREADR、
> BASER0/1（Device、Collection，平坦表）与 TRANSLATER（guest 自己写被忽略）。Device 表、Collection 表与 ITT 都在 guest 内存里（Xen 的做法），
> 每次读写是一个 8 字节字，先查对齐、落在本 VM RAM 窗口内、Stage-2 有映射、物理页属于 Service VM 管的那段 RAM（`its_mem`），否则当作
> 无效项。命令只做 MAPD、MAPC、MAPTI/MAPI、INV、INVALL、SYNC、DISCARD（/ARM-b 加 MOVI，2026-12-12 加 INT、CLEAR），其余跳过并计数。GICR 加 PLPIS、PROPBASER、PENDBASER、
> `CTLR.EnableLPIs`；LPI 配置（使能位和优先级）在 INV / INVALL / EnableLPIs 时从 guest 的属性表读进缓存，待投递位图 `its.lpi_pend` 与 SPI
> 共用 `vgic_flush` 的取位路径（优先级取属性表配置字节的 [7:2]）。2026-12-29 补（已知，未改）：写 `GITS_CWRITER` 的那次陷入一次做完整个队列，期间 EL2 屏蔽中断；一条 INVALL 要读 guest 内存 1024 次，队列长时屏蔽时间也长（[spec](../../superpowers/specs/2026-12-28-lpi-passthrough-model.md) 第 11 节）。VM 复位时 `vgic_vm_reset` 把分发器、各重分发器里 guest 可写的寄存器和 vITS 都恢复到复位值（直通绑定和重采样位保留）。
> MSI 由 DM 发起：`HC_VM_INJECT_MSI(vmid, addr, data, devid)`（`0x0403`，ABI 1.10）/ HSM ioctl 31 `INJECT_MSI` /
> `vm_inject_msi`；翻译不出的回 `ENODEV`（丢弃并计数），x86 回 `ENOSYS`。2026-12-26 补：`HC_VM_INJECT_MSI`、`HC_VM_IRQLINE`、直通的 INTx / MSI 与限流的延迟投递都在目标 VM 的 `irq_lock` 下检查 `irq_shut` 再投递；reset / destroy 拆除前置 `irq_shut`，这期间 DM 的调用回 `ENODEV`、直通与限流的中断丢弃（电平源保持 asserted）；reset 在 `ptdev_reset_vm` 之前重开；（2026-12-27 补：destroy 不再在结束时重开，`irq_shut` 留到下一次 create 把 VM 建好之后，见[vITS 多线程测试](../../superpowers/specs/2026-12-27-vits-race-test.md)）~~vUART 的脉冲不经这道门~~（2026-12-26 补：`vuart_rx` 与 `vwdt_fire` 的脉冲也经这道门，见 [spec](../../superpowers/specs/2026-12-26-irq-state-gaps.md)；同日补：`vwdt_fire` 的复位请求也在同一段 `irq_lock` 里，`irq_lock` → 看门狗锁，见 [spec](../../superpowers/specs/2026-12-26-guest-stop-race.md)）；锁序 `lc_lock` → `irq_lock` → virq / vITS / vGIC / Stage-2 / 定时器 / 调度队列（[spec](../../superpowers/specs/2026-12-26-hypercall-fuzz.md)）。DM 的 PCI 核心有了 MSI-X（`pci_emul_add_msixcap`、
> `pci_generate_msix`，PBA 补发），ivshmem 在 arm64 上成了 ivshmem-doorbell：BAR1 一个 MSI-X 向量，BAR0 `0x0C` 门铃写自己（peer 0）
> 就发这个向量。DM 的设备树给 GIC 加 `its@8080000` 子节点，`pcie` 加 `msi-map = <0 &its 0 0x100>`（DeviceID = RID）。
>
> 2026-12-26 补：GITS_CBASER、GITS_BASER0/1、GICR_PROPBASER、GICR_PENDBASER 的属性字段不再原样读回，写入和复位时都规整成 EL2 读表实际用的属性：Shareability 为 Inner Shareable，OuterCache 为 0，InnerCache 的 Device/nC 读回 RaWaWb、可缓存的值原样保留。Linux 写的值读回不变。改写 InnerCache 偏离 IHI0069 原文，见 [spec](../../superpowers/specs/2026-12-26-arm-vits-table-attributes.md)。
>
> 2026-12-22 起 x86 的 `HC_VM_INJECT_MSI` 经 vLAPIC 送达（ABI 1.11 起不再回 `ENOSYS`），x86 DM 的 `pci_msix_supported()` 也返回 true：ivshmem 在两个架构上都是 ivshmem-doorbell，xhci 都用 MSI-X（[spec](../../superpowers/specs/2026-12-22-x86-dm-msix.md)）。
>
> ```mermaid
> flowchart LR
>     G["VM2 门铃写<br/>BAR0 0x0C"] -->|io_req| DM["DM ivshmem<br/>pci_generate_msix"]
>     DM -->|"ioctl 31 INJECT_MSI"| HSM["HSM"]
>     HSM -->|"HC 0x0403"| ITS["vITS<br/>DTE → ITE → CTE"]
>     ITS -->|"LPI 待投递"| VG["vgic_flush → LR"]
> ```
>
> 见 [spec](../../superpowers/specs/2026-12-04-hv021-vits-lpi-design.md)。
>
> **DM-017 修订（2026-12-04）**：VM 有了看门狗，由 hypervisor 模拟（`dm/vwdt.c`），不经 DM，实时 VM 也有。前端是 ARM SP805
> （PrimeCell `0x141805`，Linux `sp805_wdt`），在 `vm_config.vwdt_base`（qemu_virt：VM1、VM2 的 `0x090c0000`，SPI 10），挂在 VM 自己的
> MMIO 总线上，页不进 Stage-2；后端是 `hv_timer` 上的两级倒计时（按设备树 `apb-clk` 24 MHz）。第一次到 0 拉中断（边沿投递），没清中断
> 又到 0 且 RESEN 置位就 `vm_guest_stop(GUEST_RESET)`，再自 kick 一次本 pCPU：静态 VM 由 hypervisor 重启（HV-047），DM 拉起的 VM 由
> DM 复位（DM-003）。create / reset / destroy 调 `vwdt_reset`。DTS（`HV_VM != 0`）与 DM 的树（含实时 VM 的最小树）各有
> `watchdog@90c0000`。ABI 不变。见 [spec](../../superpowers/specs/2026-12-04-dm017-vwdt-design.md)。
> DM-017/AMD 起 `dm/vwdt.c` 分成后端（`hv_timer`、到期、复位）与两个前端，按构建二选一：arm64 是 SP805，x86（`CONFIG_VWDT_I6300ESB`）
> 是 i6300ESB PCI 功能，见 [x86 spec](../../superpowers/specs/2026-12-04-dm017amd-i6300esb-design.md)。ARM 行为不变。
> 2026-12-28 补：两次到期至少相隔 500 µs（`vwdt_arm`），guest 不能用 0 装载值占住 pCPU（[spec](../../superpowers/specs/2026-12-28-lifecycle-model.md) D4）。
>
> **DM-013 修订（2026-12-04）**：实时 VM 不依赖 DM。`hyper-dm --rtvm` 拒绝所有由 DM 模拟的设备选项（`--vcon`、`--vblk`、`--vnet`、
> `--vrnd`、`--vinput`、`--ivshmem`、`--vi2c`、`--vgpio`），在打开 HSM 之前就退出 1；也不再给它 DM 自带的 PL031 与 PCI 总线（arm64 设备树没有
> `rtc@9010000`、`pcie@3f000000`；x86 用静态 VM 的表与命令行，没有 PCI0、`pci=off`）。于是 DM 不为它挂 io_req client，只等 guest 的
> 电源事件；x86 的 `x86_io_forwards` 对实时 VM 返回 false。DM 停住（SIGSTOP）时 VM2 照常运行；DM 收到 SIGTERM / SIGINT 时不销毁仍在运行的
> 实时 VM（ACRN 同样不让 DM 销毁运行中的 RTVM），打印 `dm: vm2 real-time, left running` 后退出，VM 的 RAM 仍由 HSM 钉住（2026-12-28 补：被别的进程 RESET 过、已不在运行的，DM 退出时销毁它）；guest 自己关机后由
> Service VM 暂停并销毁。见 [spec](../../superpowers/specs/2026-12-04-dm013-rtvm-dm-design.md)。
>
> **DM-022 修订（2026-12-04）**：DM 有了 virtio-gpio 后端（`hw/virtio_gpio.c`，`--vgpio CHIP:LINE[,LINE...]`，与 `--kernel` 一起），实现
> virtio 1.2 §5.20 的标准设备（设备号 41，`requestq` + `eventq`，`VIRTIO_GPIO_F_IRQ`）。ACRN 的 `virtio_gpio.c` 是私有协议（0xFFF7），Linux
> 的 `gpio-virtio` 不认，所以不 vendor，只取它“DM 在 Service VM 的 gpiochip chardev 上做中介”的角色。DM 打开 `/dev/gpiochipCHIP`，用一个
> GPIO v2 line request 拿下所有允许的线（输入；被 Service VM 占着就拒绝启动），方向、值、沿都经这个 request；guest 线号就是 Service VM
> 线号，`ngpio` 是最大允许线 + 1，表外的线一律 `STATUS_ERR`、不碰芯片。中断只做沿：eventq 上每条线挂一个缓冲，line request 的 fd 是 DM
> 循环的 fd 源（gate 里 4/4），沿到了交还缓冲，没缓冲就锁存。计数退出时打印。arm64 的 gate 里是线 103、`virtio_mmio@b000c00`、`virtio6`；
> x86 走 virtio-pci（只编过）。gate 内核开 `GPIOLIB=y`、`GPIO_CDEV=y`、`DEBUG_FS=y`、`GPIO_VIRTIO=m`、`GPIO_MOCKUP=m`，**Image 重建**，模块树
> 合成 `../hv-artifacts/linux-build-gpio` 一棵，DM-021 的 i2c-boardinfo 补丁撤掉；Service VM 的线源是 gpio-mockup，VM2 侧用 `tests/guest/vgpio/`。见
> [spec](../../superpowers/specs/2026-12-04-dm022-virtio-gpio-design.md)。
>
> **DM-021 修订（2026-12-04）**：DM 有了 virtio-i2c 后端（`--vi2c BUS:ADDR[:ADDR...]`，与 `--kernel` 一起）。代码移植自 ACRN 的
> `virtio_i2c.c`（`devicemodel/hw/virtio_i2c.c`，`NOTICE` 登记 14d244b99），去掉请求线程、ACPI 与多总线：DM 打开 Service VM 的
> `/dev/i2c-BUS`（必须是 plain I2C；允许的地址被 Service VM 驱动占着就拒绝启动），在 `qnotify` 里对每个请求做一次 `I2C_RDWR`（2026-12-26 补：改在 i2c 自己的 worker 线程里，一次一个 job、一条消息经 8192 B 的 bounce buffer；复位与停队列换代后立即返回，见 [spec](../../superpowers/specs/2026-12-26-dm-loop-stall.md)）。允许表只收
> `0x08`–`0x77`；不在表里的地址回 `VIRTIO_I2C_MSG_ERR`、不碰适配器；描述符链严格校验，不合格整条拒绝（used 0，不写状态；环处理拒绝的链——超过 3 段、缓冲在 RAM 外——2026-12-15 起让设备进入 `DEVICE_NEEDS_RESET`，见[报告](../../reports/2026-12-15-virtio-broken-chain-needs-reset.md)）；`FAIL_NEXT` 按规范
> 传给组内下一个请求。都有计数，退出时打印。走 io_req，不开 eventfd（2026-12-26 补：worker 的完成经一个 eventfd 交回主循环）。arm64 的 gate 里是线 102、`virtio_mmio@b000a00`（virtio-input 之后）；x86 走 virtio-pci（只编过）。
> gate 内核加 `I2C=m`、`I2C_CHARDEV=m`、`I2C_VIRTIO=m`，Image 不变（`i2c-boardinfo.o` 链进 `i2c-core.ko`）；Service VM 的后备适配器是树外测试模块
> `tests/guest/i2c_regchip/`。见 [spec](../../superpowers/specs/2026-12-04-dm021-virtio-i2c-design.md)。
>
> **DM-020 修订（2026-12-04）**：DM 有了 virtio-input 后端（`hw/virtio_input.c`，`--vinput EVDEV[,SERIAL]`，与 `--kernel` 一起），把 Service VM 的
> 一个 evdev 设备转给 VM2。打开时 `EVIOCGVERSION` 验明、`EVIOCGRAB` 独占（Service VM 自己的读者不再收到）；driver 写 select / subsel 时按
> `EVIOCGNAME/GID/GPROP/GBIT/GABS` 回答一次（serial 来自命令行；不答 EV_REP）；evdev 是 DM 循环的 fd 源，每个事件一个 eventq 缓冲，没缓冲时留住
> 当前事件、停看 evdev，等 eventq 的 notify——不丢事件；statusq 只把 EV_LED、EV_SND 写回 evdev。两个队列的链逐段校验方向与长度，坏链 used 0、
> 计 `refused`。通知走 io_req（eventfd 会让 gate 的 DM 用到 5 个 fd 源，超过 4）。arm64 的 gate 里是线 101、`virtio_mmio@b000800`；x86 走
> virtio-pci（类码 0x098000，只编过）。gate 内核加 `INPUT_EVDEV`、`INPUT_UINPUT`、`VIRTIO_INPUT` 三个模块，Image 不变。见
> [spec](../../superpowers/specs/2026-12-04-dm020-virtio-input-design.md)。
>
> **HSM-010 修订（2026-12-03）**：HSM 有了 ACRN 式的 ioeventfd 与 irqfd（新文件 `guest/hsm/hsm_eventfd.c`，纯规则在
> `hsm_ioeventfd.h`；ioctl 24 / 25，ABI 1.6，hypervisor 只升版本号）。ioeventfd：io_req 线程把匹配（地址、≤ 长度、可选数据）的 guest MMIO 写
> 就地完成——signal eventfd、`kernel_handled = 1`、COMPLETE、照常 DONE——不交给 DM。irqfd：eventfd 的唤醒回调每次 signal 用
> `HC_VM_IRQLINE(PULSE)` 打一次该 VM 的线（通用 virq 路径，不写死 SPI）。每 VM 每种 8 个静态槽，归登记它的 file；deassign、file 关闭、
> VM 的 DESTROY（不是 RESET）释放，释放时 dmesg 打计数。两张表一把 `fd_lock`：线程在锁内 signal，释放在锁内 put；irqfd 先摘等待队列再 put。
> DM 的 virtio-mmio 传输按 `virtio_where.eventfds` 给设备登记每队列一个 QueueNotify ioeventfd（DATAMATCH 队列号，进 `dm_run` 的 fd 源）
> 和一个线的 irqfd；arm64 上 virtio-rnd、virtio-net 和 virtio-blk 开（2026-12-14 起 net、blk 也开，net 两个队列各一个 ioeventfd；退出时按设备 ID 各打一行 notify 计数；`dm_run` 的 fd 源上限 12，设备全开（含 vsock）时用 11；2026-12-14 起上限 14，全部设备挂上正好用满；USB 直通插回后 15，借出多个 USB 设备后 17，见事件源表）。见
> [spec](../../superpowers/specs/2026-12-03-hsm010-ioeventfd-irqfd-design.md)。
>
> **DM-016 修订（2026-12-03）**：DM 有了 VM 间共享内存设备 ivshmem-plain（`hw/ivshmem.c`，`--ivshmem NAME[,SIZE]`，与 `--kernel` 一起）：
> `1af4:1110`、class `0500`，BAR0 是 256 字节寄存器（IntrMask/IntrStatus/IVPosition 读 0），BAR2 是 64 位的共享内存，后备是 Service VM 的
> POSIX 共享内存对象 `/dev/shm/NAME`（2 的幂，4 KiB–512 MiB，默认 1 MiB；已存在就打开并核对大小）。两个 arch 共用，放在 bus 0 第一个空槽；
> arm64 的 gate 里是 ECAM 总线上的 00:01.0。**BAR2 不映射进 VM2**：和其他 BAR 一样陷入，DM 用自己的 mmap 服务每次访问（只接受 1/2/4/8 字节、
> 对齐、在内存之内）；直接映射要改 ADR-0038 规则 4 与 HSM，拆到 H-284。guest 只能用不带写回的单寄存器 LDR/STR 访问它（ISV=0 的访问会停住
> vCPU），原子指令无效。PCI 核心新增可选回调 `vdev_baraddr`（bhyve 的 `pe_baraddr`），BAR 进出 MMIO 范围表时调用；并修了一个随第一台多 BAR
> 设备暴露的问题：BAR 搬动或设备关解码后，之前因重叠而没登记的 BAR 会重试登记（Linux 逐个寄存器搬 BAR，中途会短暂重叠）。`pci_core.c`、
> `hostbridge.c` 移进两个 arch 共用的源文件表。见 [spec](../../superpowers/specs/2026-12-03-dm016-ivshmem-design.md)。
>
> **HSM-003 修订（2026-12-04）**：DM 启动的 VM 可以在 start 之前声明 vCPU 亲和与实时（ABI 1.8，`HC_VM_SET_AFFINITY`、
> ioctl 28、`hyper-dm --cpu_affinity 3,2 [--rtvm]`）。post-launched VM 在 create 时拿到板级配置的一份可写副本
> （`vm_lifecycle.c` 的 `launch_cfg`），亲和直接写进 `vcpu_pcpu`，所有读 `m->config` 的地方不变。
> 2026-12-26 补：~~所有读 `m->config` 的地方不变~~。整个副本只在 `m->config` 还没指向它时复制，指针用 release 发布；锁外的读方（调度器的 `vm_has_pcpu`、`VM_QUERY`、亲和检查）用 acquire 读指针，pCPU、vCPU 数、rt 用 relaxed 原子读写。生命周期状态 `lc` 也改成原子写，create 的那次是 release（[spec](../../superpowers/specs/2026-12-26-host-race-hypercalls.md)）。
> **每 VM vCPU 数（2026-12-13）**：`vm_config.nr_vcpus` 是 guest 看到的 CPU 数，`VCPUS_PER_VM` 只是槽位容量。
> 超出数量的槽永远 OFF，guest 看不到对应的重分发器帧、PSCI 目标和 ITS 集合目标；`HC_VM_SET_AFFINITY` 的
> `a3` 可以给出 1..容量。容量为 4，板级配置都是 2；DM 启动的 VM 可以用 `--cpu_affinity` 给出至多 4 个，DM 按个数
> 生成设备树的 CPU 节点。PSCI CPU_ON 先用 CAS 认领目标（`vcpu.on_claim`），两个兄弟 vCPU 同时 CPU_ON 同一目标时
> 只有一个写它的寄存器（x86 的 SIPI 同样）。guest 自己停机时（`vm_guest_stop`）先置 `vm.stopping`，再逐个在认领下把
> vCPU 置 OFF：正在进行的 CPU_ON / SIPI 先做完、随之被停，之后的认领者看到标志就拒绝；`vcpus_off` 清除标志。
> 见 [spec](../../superpowers/specs/2026-12-13-per-vm-vcpu-count.md) 与
> [停机与启动的竞争](../../superpowers/specs/2026-12-13-vm-stop-start-claim.md)。
> - 校验（`affinity_check`）：设置时查一次，start 时再查一次，由 `affinity_lock` 串行。
>   拒绝：超出范围、Service VM 的 pCPU、RT VM 的 pCPU、RT 与任何其他 VM 共用 pCPU、不在 CREATED 状态。
> - 实时 VM 的 vCPU 各自独占一个 pCPU，`sched_loop` 不为它设 10 ms 量子。仍是同一个调度器，没有 noop 调度器。
> - `HC_VM_QUERY` bit 48 报告实时。
> - 新 trace 事件 `TRACE_SCHED_NEXT`（0x20）记录每次挑选并进入 vCPU，两个 Linux gate 用它证明 pCPU 归属和“没有被抢占”。
>
> 见 [spec](../../superpowers/specs/2026-12-04-hsm003-vcpu-affinity-design.md)。
>
> **DM-016b 修订（2026-12-04，H-284）**：ivshmem 的 BAR2 不再陷入，而是把 Service VM 的共享内存页直接映射进 VM2（ABI 1.9）。
> - hypervisor：post-launched VM 的 MAP 目标可以落在 RAM 窗口或 DM 声明的 PCI MMIO 窗口里（`HC_VM_SET_MMIO_WINDOW`，只在 CREATED 时，
>   存在 `launch_cfg`，create 时清掉；ADR-0038 修订）。来源检查不变。
> - HSM：每个 VM 至多 4 段 `SET_MEMSEG`，不许重叠；`UNSET_MEMSEG`（ioctl 29）先 UNMAP，成功后才解除固定；`VM_SET_MMIO_WINDOW`（ioctl 30）。
> - DM：`launch_create` 在 RAM 之后调用 `pci_vm_created`，声明总线窗口并经新的可选回调 `vdev_vm_created` 通知设备；ivshmem 此时映射 BAR2。
>   2026-12-26 补：Guest 重启时 ivshmem 的 `vdev_reset` 先停止跟随 BAR，总线复位后 `vdev_vm_created` 把 BAR2 映射回原位，不暂停（[spec](../../superpowers/specs/2026-12-26-dm-pci-input-fuzz.md)）。
>   运行中 guest 关解码或挪 BAR2 时，`vdev_baraddr` 里暂停到静默 → 解除旧映射 → 映射新地址 → 恢复。`vm_pause_quiesced` 从 `launch.c`
>   移到 `vmmapi.c`。停止统计改为 `ivshmem maps / unmaps / trapped`。
>
> ```mermaid
> flowchart LR
>     DM["DM ivshmem<br/>vdev_baraddr / vdev_vm_created"] -->|"SET / UNSET_MEMSEG<br/>VM_SET_MMIO_WINDOW"| HSM["HSM<br/>memseg[vm][4]"]
>     HSM -->|"MEM_REGION MAP/UNMAP<br/>HC_VM_SET_MMIO_WINDOW"| HV["hypervisor<br/>RAM 窗口 或 PCI 窗口"]
>     HV --> S2["VM2 Stage-2 / NPT<br/>BAR2 → /dev/shm 页"]
> ```
>
> 见 [spec](../../superpowers/specs/2026-12-04-dm016b-ivshmem-share-design.md)。
>
> **HSM-011 修订（2026-12-03）**：Service VM 能收集 hypervisor 的 trace / log 了。`hsm.ko` 改成两个源文件（`hsm.c` 改名 `hsm_main.c`，
> 新增 `hsm_trace.c`）：加载时按 pCPU 探测（到 EINVAL 为止），每 pCPU 各分配一个 128 KB 的 trace 和 log 缓冲区（`alloc_pages_exact`，丢弃模式），
> 用 `HC_SETUP_SBUF` 登记，并建 mmap 专用、单读者的 `/dev/acrn_trace_<n>`、`/dev/acrn_hvlog_<n>`；卸载时先注销再释放，关机 / 重启时注销。
> release hypervisor（ENOSYS）或非 Service VM（EPERM）只打一行，模块照常加载。HSM 报告的 ABI minor 升到 5。用户态收集器
> `misc/debug_tools/hyper_trace/`：`hyper-trace` 每个设备一个读者进程，校验每次读到的 head/tail，损坏就停；`trace_format.py` 解析并检查记录。
> 布局进了 `hsm_uapi.h`（`struct hv_hsm_sbuf`、`hv_hsm_trace_entry`）。arm64 Linux gate 覆盖全链路。见
> [spec](../../superpowers/specs/2026-12-03-hsm011-trace-log-collector-design.md)。
>
> **DM-019 修订（2026-12-03）**：DM 有了 virtio-rnd 后端（`--vrnd`，与 `--kernel` 一起）。代码移植自 ACRN 的 `virtio_rnd.c`
> （`devicemodel/hw/virtio_rnd.c`，`NOTICE` 登记 14d244b99），去掉 rx 线程与 VBS-K，在 `qnotify` 里同步处理：每条链的
> 设备可写段用一次 `readv` 从 Service VM 的 `/dev/urandom` 填满，used 长度是实际读到的字节；链里有设备只读段就整条拒绝（used 0）。
> 2026-12-30 起，DM 在创建 VM 之前先等 Service VM 的内核随机数有种子（`virtio_rnd_open`），主循环里的 `readv` 因此不会阻塞，也不会给出弱随机数；
> 见 [spec](../../superpowers/specs/2026-12-30-dm-rng-seed-wait.md)。
> 经 `virtio_attach` 挂在本 arch 的传输上：arm64 的 gate 里是线 100、`virtio_mmio@b000600`；x86 走 virtio-pci（只编过，gate 未接）。
> gate 内核加 `HW_RANDOM=m`、`HW_RANDOM_VIRTIO=m`，Image 不变，两个模块放进 VM2 的 initrd。见
> [spec](../../superpowers/specs/2026-12-03-dm019-virtio-rnd-design.md)。
>
> **HV-032 修订（2026-12-03）**：debug 构建有了 ACRN 格式的 trace / log 缓冲区（`debug/sbuf.c`）。Service VM 在自己的 RAM 里初始化 `shared_buf`，用
> `HC_SETUP_SBUF(pCPU, id, GPA)`（ABI 1.5，GPA 0 = 注销）给每个 pCPU 登记 trace（32 字节条目）和 log（80 字节条目）。登记时检查头和 RAM 边界，
> 之后经新的 arch 钩子 `cpu_arch_map_ram_slot` 长期映射（`L1[256+NR_CPUS]`，4 KB 页，XN）；每次 put 重新校验 head/tail，出错就停下并计数。
> 探针：`hypercall_dispatch`（VMCALL）、arm64 的 `handle_exit` 与 `el2_irq_handler`、x86 SVM 的退出分发。`printk` 成了 `LOG_INFO`，
> 新的 `printk_level` 分级；级别够、且本 pCPU 登记了 log 时，消息另外进 log 缓冲区。release 构建整个编译掉（调用返回 ENOSYS）。
> HSM/DM 还没接（HSM-011）。门禁是 `test-qemu-sbuf`。见 [spec](../../superpowers/specs/2026-12-03-hv032-sbuf-trace-log-design.md)。
>
> **2026-12-22 修订（ABI 1.15）**：`HC_SETUP_SBUF` 返回的 word 加了 `HC_SBUF_REGISTERED`（bit 33）：只要这个 slot 原来有注册，就带上这一位，不管 dropped 是多少。所以 word 为 0 只表示原来没有注册。在此之前，没有丢弃过条目的旧注册也返回 0，HSM 的 “replaced a registration” 检查看不到它。低 32 位（dropped）和 `HC_SBUF_STOPPED`（bit 32）的含义不变；hsm.ko 不用改，两个架构共用这段代码（[spec](../../superpowers/specs/2026-12-22-sbuf-registered-bit.md)）。
>
> **DM-012/ARM 修订（2026-12-03，顺带 H-282）**：DM 拉起的 VM2 有了 PCI 总线。DM 的 PCI 核心（`core/pci_core.c`、`hw/hostbridge.c`，
> 原先只有 x86 用）接到 arm64 上：新文件 `arch/arm64/pci_ecam.c` 在 `0x3F00_0000` 注册 1 MB 的 ECAM 范围（只有 bus 0），把偏移拆成
> bus/dev/fn/reg 交给 `emulate_pci_cfgrw`；BAR 窗口 `0x1000_0000`–`0x3F00_0000`；INTx 走 SPI 3–6（QEMU 的 swizzle）。设备树多一个
> `pcie@3f000000`（`pci-host-ecam-generic`，`bus-range = <0 0>`，`interrupt-map`，`dma-coherent`，没有 `msi-parent`：MSI 要 vITS）。
> 总线上只有 00:00.0 主桥。这两段 IPA 在 VM2 的 Stage-2 里不映射，访问转给 DM。gate 内核开了 `PCI`、`PCI_HOST_GENERIC`，以及 H-282 的
> `RTC_CLASS`、`RTC_DRV_PL031`、`RTC_HCTOSYS`：VM2 用自带驱动枚举总线，并把 DM 的 PL031 绑定为 `rtc0`。见
> [spec](../../superpowers/specs/2026-12-03-dm012-arm-ecam-pci-design.md)。
>
> **HV-010 修订（2026-12-03，ADR-0017 修订）**：guest 的 `smc`（EC 0x17）按 SMCCC 功能号路由（`vmexit/smc_route.c`，查表，host 测试覆盖）：
> PSCI、SMCCC 架构调用、hypervisor 服务交给 hvc 的同一个处理函数 `handle_hvc`，回答与 hvc 相同；Trusted OS / Trusted App 调用只在
> Service VM 发出且板级声明 `BOARD_SMC_FIRMWARE` 时由 EL2 转给固件（只传 x0–x7，只带回 x0–x3），QEMU 上接住它的是 QEMU 的 PSCI
> 模型（回 `NOT_SUPPORTED`）；其余回 `NOT_SUPPORTED` 并打印 `denied`。同时修掉 `handle_smc` 不推进 ELR 的 bug（陷入的 smc 的
> ELR 指向指令本身）。DM 设备树的 psci `method` 仍是 `hvc`。见
> [spec](../../superpowers/specs/2026-12-03-hv010-arm-smc-routing-design.md)。
>
> **OP-TEE 调用过滤（HV-010/ARM-b 第 1 片，2026-12-09）**：转发不再原样：FORWARD 之后先过 `vmexit/optee_med.c` 的白名单（照 Xen）。
> 只转发不带内存的 OP-TEE 调用（UID、版本、OS UUID / 版本、SHM 缓存开关），x1–x7 清零；`GET_SHM_CONFIG` 本地回 `ENOTAVAIL`；
> `EXCHANGE_CAPABILITIES` 双向过滤；其余（`CALL_WITH_REGD_ARG` / `CALL_WITH_RPC_ARG`、`VM_CREATED` 等、Trusted App、其他 Trusted OS）
> 在 EL2 拒绝并打印 `[hv] optee: VM<n> call 0x... refused`（封顶 64 行）。见
> [spec](../../superpowers/specs/2026-12-09-arm-optee-filter.md)。
> 2a 片：Service VM 创建时以客户端 0 发 `VM_CREATED` 登记（[spec](../../superpowers/specs/2026-12-09-arm-optee-vm-register.md)）。
> 2b 片：`CALL_WITH_ARG` / `RETURN_FROM_RPC` 经影子页转发——参数结构拷进 hypervisor 的页，NONCONTIG 页表逐页译成 PA 且必须是该 VM
> 的可写 Normal-WB RAM（`s2_lookup_ram`），且落在该 VM 的 RAM 窗口（`mem_base/mem_size`）里，MMIO 窗口里的 BAR 和 Service VM 的 peer 窗口都不收（2026-12-15，[报告](../../reports/2026-12-15-tee-client-ram-pinned.md)）（[spec](../../superpowers/specs/2026-12-09-arm-optee-call-with-arg.md)）。
> 2c 片：OP-TEE 的 RPC 交给 guest（它是 supplicant）——`RPC_ALLOC` 给 OP-TEE 的是代表 guest 页的影子页（按 VM + cookie 记），
> `RPC_CMD` 前后在影子与 guest 页之间拷贝，回程只取结果字段，`SHM_ALLOC` 交出的缓冲区照 2b 逐页翻译；影子页（含 2b 的）在第一次
> std 调用时从 Stage-2 表页池取（`stage2_page_take`），没有 OP-TEE 客户端时一页不占
> （[spec](../../superpowers/specs/2026-12-09-arm-optee-rpc-shm.md)）。
> DM 启动的 VM（2026-12-15）：`hyper-dm --cpu_affinity … --tee` 经 `HC_VM_SET_AFFINITY` 的 `HC_AFFINITY_TEE`（ABI 1.13，ioctl 28 的 `HV_HSM_AFFINITY_TEE`）把 CREATED 的 VM 标成客户端（`vm_config.tee`）；`vm_set_affinity` 在其余校验都过后最后问
> `vm_arch_tee`，arm64 当场发 `VM_CREATED`，没有 OP-TEE 回 `EINVAL`、OP-TEE 没有空位回 `ENOSPC`（ABI 1.14，此前是 `EBUSY`，见[报告](../../reports/2026-12-15-tee-no-room-error.md)），拒绝时什么都不提交（x86 恒拒）。
> 复位、销毁与静态客户端走同一路径（`vm_tee_client()` 也认 `vm_config.tee`）；DM 在 guest 设备树里加 `firmware/optee`（`method = "smc"`）。
> 见 [spec](../../superpowers/specs/2026-12-15-dm-tee-client.md) 与 [报告](../../reports/2026-12-15-dm-tee-client.md)。
>
> **HV-036 修订（2026-12-03）**：通用 virq 核心加了注入限流。Service VM 用 `HC_VM_IRQ_THROTTLE(vmid, 间隔 µs)`（ABI 1.4）给某个 VM 设一个最小投递间隔：
> 该 VM 的 DM 线和直通线第一次投递立即进行并开一个窗口，窗口内的投递只在 `virq_table.thr_pend` 里置位，窗口结束时由当前 pCPU 的 `hv_timer`
> 一次投出（边沿合并，电平线仍拉高才投）。vuart 和 io_req upcall 不受限。VM 的 create / reset / destroy 关掉限流。没有新的 arch 钩子，
> HSM/DM 还没接这个调用。门禁是 `test-qemu-throttle`。见 [spec](../../superpowers/specs/2026-12-03-hv036-irq-storm-throttle-design.md)。
>
> **HV-038 修订（2026-12-03）**：EL2 Stage-1 加固。
> - **W^X**：镜像所在的 2 MB 改为 4 KB 页。`.text` 只读可执行，`.rodata` 只读，`.data`、`.bss`、栈可读写；除 `.text` 外一律 XN，并置 `SCTLR_EL2.WXN`。
> - **guest RAM 默认不映射**：原来的 `L1[2]/L1[3]` 恒等块撤掉了。三条访问路径（ISV=0 取指、启动镜像拷贝、`vm_restart` 重写 RAM）改走新的 arch 钩子 `cpu_arch_map_ram/unmap_ram`：每个 pCPU 在 `L1[256+cpu]` 有一个私有窗口，用完立即 unmap，并做 `tlbi vae2is`。
> - **仍然恒等映射的**：HV-047 的 boot copy（hypervisor 自己的内存）和 `L1[0]` 的设备块。
> - 新场景 `test-qemu-wx`。见
> [spec](../../superpowers/specs/2026-12-03-hv038-el2-hardening-design.md)。
>
> **DM-015/ARM 修订（2026-12-03）**：DM 拉起的 VM2 有了墙上时钟：DM 在 `0x0901_0000`（QEMU virt 放 PL031 的地方）模拟一个
> PL031（`devicemodel/hw/pl031.c`，走 DM-010 范围表），设备树多一个 `rtc@9010000`（无 `interrupts`，不做闹钟）。计数器 =
> Service VM 的 `CLOCK_REALTIME` 秒 + guest 经 RTCLR 写入的 offset；offset 只在这个 DM 进程里，按 VM、跨 guest 重启保留，宿主
> 时钟从不被写。gate 内核没有 RTC 驱动，Linux 绑定 rtc-pl031 留到下次重建 Image。x86 的对应物是 DM 的 MC146818（2026-12-16，[报告](../../reports/2026-12-16-x86-vrtc.md)）。见
> [spec](../../superpowers/specs/2026-12-03-dm015-arm-pl031-vrtc-design.md)。
>
> **HV-028/ARM 修订（2026-12-03，ADR-0043）**：ARM 有了 DMA 隔离的后端 SMMUv3（`arch/arm64/iommu/`），但只在 `CONFIG_ARM_SMMUV3` 打开时编进去。
> 打开后，`cpu_arch_init` 在 vtimer 之后调用 `smmuv3_init`：板级地址 `BOARD_SMMUV3_BASE` 上的 SMMU 只做 Stage 2，两级流表（SPLIT 6，L1 覆盖 16 位 StreamID，L2 是表池的 4 KB 页，attach 时按需取；没有 L2 的 StreamID 被终止，HV-064），event 队列由 pCPU0 的 100 Hz 定时器轮询，交给 `iommu_fault`。
> `vm_arch_create` 按 `vm_config_arch.pt_sid[]` 调 `iommu_assign`；拿不到设备的 VM 不启动。
> 默认构建不打开这个选项，行为不变：`vm.c` 里的 stub 报告“没有 IOMMU”。
> 门禁是 `test-qemu-smmu`：QEMU 加 `iommu=smmuv3`，两台 edu 设备。ARM 的配置空间模拟（HV-027/ARM）还没有，所以 guest 自己设 BAR。见
> [spec](../../superpowers/specs/2026-12-03-hv028-arm-smmuv3-design.md)。
>
> **DM-014/ARM 修订（2026-12-03）**：DM 给 VM2 的设备树不再全靠写死：psci、cpus、timer 与 GIC 从 Service VM 的
> `/sys/firmware/fdt` 派生（PSCI 与 CPU 的 `compatible`、timer 的 PPI、GIC 的节点名），其余宿主节点——`hsm`、宿主的
> memory / chosen、PCIe、ITS 等——一律不进 guest。宿主 GIC 必须是 GICv3、3 格中断、位置等于 DM 布局，否则 DM 不建树。
> `chosen`、`memory`、`pl011`、`virtio_mmio` 仍由布局生成。见
> [spec](../../superpowers/specs/2026-12-03-dm014-arm-guest-fdt-design.md)。
>
> **HV-027/ARM 修订（2026-12-03）**：无 DMA 设备的 MMIO 直通。沿用 XL-003 的 `dev_win`，冲突规则收窄成 hypervisor 真正服务的地址：GIC 2 MB、本 VM 的 vuart 页、io_req 页。PL011 所在 2 MB 块的其余地址因此可以授权。另加一条：一个窗口不能和其他 VM 的窗口重叠。`svm_xvm2` profile 把 QEMU virt 的 PL061（`0x09030000`，`BOARD_SVM2_PT_MMIO`）授权给 VM1。VM0 访问同一页时 Stage-2 fault 并被 park（`test-qemu-mmio-pt`；2026-12-24 补：现在改为向 guest 注入同步外部 abort，这个没有向量表的桩 guest 随后在向量取指上 fault 才被 park，见[报告](../../reports/2026-12-24-arm-external-abort.md)）。中断、DMA、Linux profile 都不在这次范围内。见
> [spec](../../superpowers/specs/2026-12-03-hv027-arm-mmio-passthrough-design.md)。
>
> **HV-042/ARM-b 修订（2026-12-03）**：DM 驱动的软件电平线在 arm64 上真正按电平工作了。通用层对这类线带 `VIRQ_RAISE_RESAMPLE` 投递，arm64 按 VM 记一张位图，给它们的 LR 置 EOI 位；guest deactivate 会触发维护中断；之后任何一次 `vgic_flush`（维护中断、注入、kick、resume、阻塞前）取走这一位并调 `virq_eoi`，线仍高就再投。直通线（HW=1）不走这条路。见
> [spec](../../superpowers/specs/2026-12-03-hv042-arm-b-level-resample-design.md)。
>
> **HV-034 修订（2026-12-03）**：idle 直通。`vcpu_arch_run` 变成一个 C 包装（汇编改名为 `vcpu_arch_run_asm`），每次进入 guest 时看本 pCPU 的队列：队列空就清 `HCR_EL2.TWI`，guest 的 WFI 直接在硬件上睡；队列不空就置 TWI，WFI 仍是让出点。kick 的处理分支发现有 vCPU 入队时会把 TWI 置回去。`HCR_EL2_GUEST_BASE` 仍带 TWI。陷入的 WFI 只剩前两种情况（有挂起的虚拟中断、让出）：TWI 只在队列不空时置位，`handle_wfx` 的 BLOCK 分支因此走不到，guest 要阻塞就用 PSCI CPU_SUSPEND。RK3588 的调频走 SCMI，留给 XL-007。见
> [spec](../../superpowers/specs/2026-12-03-hv034-cpu-idle-design.md)。
>
> 2026-12-23 补：上面「BLOCK 分支走不到」已经不成立。TWI 打开时（队列不空），`handle_wfx` 先看这个 vCPU 有没有自己的唤醒源（`wfi_own_wake`：VENG1、CNTV 使能且未屏蔽、PPI 未屏蔽）。有就 block，由 `vtimer_wake_arm` 唤醒；没有才 yield，桩 guest 的 ctxsw、debug 就是靠这种 yield 交出 pCPU 的。两个空闲 Linux vCPU 共用 pCPU 时，WFI 退出从每个 vCPU 每秒约 6500 次（QEMU）/ 4.7 万次（RK3588）降到 0（[arm-wfi-block](../../superpowers/specs/2026-12-23-arm-wfi-block.md)）。
>
> 2026-12-28 订正：上一条的条件只剩 VENG1，不再看定时器。VENG1=1 就 block，叫醒它的是中断；VENG1=0 而且有人排队才 yield。所以 VENG1=1、在 WFI 前后轮询 CNTP 或内存的 guest，共用 pCPU 时会一直睡到有中断；独占时每 10 ms 的时间片中断仍让它往下走（实时 vCPU 没有时间片，除外）。Linux 的空闲 CPU 没有定时器可等时会停掉 CNTV，两个这样的 vCPU 按旧条件会一直互相 yield。只想交出 pCPU 的桩 guest 用 `svm_yield()`：关掉 CPU 接口再 WFI（[wfx-exit-jump](../../superpowers/specs/2026-12-28-wfx-exit-jump.md)）。
>
> 2026-12-29 订正：等 CNTP 的 guest 不再一直睡。PPI 30 在本 vCPU 的 GICR 里已使能时，`vtimer_wake_arm` 取 CNTV 和 CNTP 中较早的截止时间，WFI 和 CPU_SUSPEND 都到期返回。PPI 30 仍不投递（2026-12-30 起实时 VM 除外：物理 PPI 30 叫醒它不陷入的 WFI，并投递给它，[realtime-cntp-wake](../../superpowers/specs/2026-12-30-realtime-cntp-wake.md)）；只轮询内存的 guest 仍会睡到有中断（[arm-guest-visible-gaps](../../superpowers/specs/2026-12-29-arm-guest-visible-gaps.md)）。同日补：睡下之后才由兄弟 vCPU 使能 PPI 30 也会醒，那次 `ISENABLER0` 写叫醒它，再 WFI 时装上截止时间（[irq-steal](../../superpowers/specs/2026-12-29-irq-steal.md)）。
>
> 2026-12-26 补：清 TWI 的条件从“队列空”改为 `sched_idle_may_sleep`：队列空，而且没有欠着的暂停或重启。否则空闲 guest 的 wfi 不陷入，重启写回只能每个时间片做 2 ms（[spec](../../superpowers/specs/2026-12-26-reboot-scrub-idle-neighbour.md)）。
>
> **HV-033 修订（2026-12-03）**：采用 ACRN 的 S5 规则，最后一个关机的 VM 让平台断电。`vm_guest_stop` 收到 OFF 事件时检查是否所有 VM 都已关机：没有开着的 vCPU，也没有挂着的重启请求。如果是，调用新的 arch 钩子 `cpu_arch_system_off()`，ARM 上就是通过 SMC 发 PSCI SYSTEM_OFF，QEMU 随之退出。S3（SYSTEM_SUSPEND）仍不支持。见
> [spec](../../superpowers/specs/2026-12-03-hv033-system-power-design.md)。
>
> **HV-030 修订（2026-12-03）**：上面说的“EL2 拥有物理控制台和调试 shell”只对 debug 构建成立。release 构建（`qemu_virt_release_defconfig`，不设
> `CONFIG_DEBUG_UART`）下 EL2 不碰物理 PL011：不初始化它，不开它的中断，`printk` 不输出，`dm/console.c` 和 `hv_shell.c` 不编译。
> UART 那一页作为 VM0 的设备窗口直接映射，SPI 33 按 `vm_config_arch.pt_spi[]` 在 `vm_arch_create` 里 HW=1 直通给 VM0。
> 其他 VM 保留 vuart，但输出被丢掉。§5 的时序只描述 debug 构建。见
> [spec](../../superpowers/specs/2026-12-03-hv030-release-console-design.md)。
>
> **DM-003 修订（2026-12-02，ADR-0040）**：guest 的关机 / 重启（lifeline）经 HSM 的 eventfd 交给 DM：DM 拉起的 VM2
> 重启后由 DM 复位、重新装载、再进 shell；关机后 DM 销毁它并退出。HSM 设备 fd 支持 `poll`。
>
> **DM-002/ARM 修订（2026-12-02）**：DM 在运行期创建 VM2 并启动 Linux 到 shell（`hyper-dm --kernel`）：RAM、设备树
> （ADR-0039）、Image 与 initrd 都由 DM 给出，入口是 RAM 起点 `0x4000_0000`。
>
> **DM-004/通用 片 A 修订（2026-12-02，ADR-0038）**：Linux profile 有三个 VM 槽位（2026-12-30 起四个）。VM0（Service VM）768 MB、
> VM1 静态 256 MB，二者照旧共享 pCPU0/1；VM2 是 **post-launched**（`vm_config.load_order`）：启动时 EMPTY、
> 没有 RAM 分区（Stage-2 不映射 RAM），vCPU 亲和 pCPU2/3，由 DM 经 HSM 创建并提供 RAM（窗口 `0x4000_0000` + 128 MB）。
> `HC_VM_MEM_REGION` 的目标：CREATED（从未运行）可以直接改；STARTED 须已暂停且静默；EMPTY 返回 EINVAL；
> post-launched 目标的 MAP 必须落在其 RAM 窗口内；目标是 STARTED（含暂停）的 OP-TEE 客户端（`vm_config.tee`）时，碰到其 RAM 窗口的任何 op 回 EBUSY
> （2026-12-15，[报告](../../reports/2026-12-15-tee-client-ram-pinned.md)）。
>
> **M11 片 C 修订（2026-11-04）**：Linux 演示拓扑为 2×2-on-2——两个 VM 的 vCPU0 共享 pCPU0、
> vCPU1 共享 pCPU1（`vcpu_pcpu = {0, 1}`），协作式轮转（WFI 让出），pCPU2/3 空闲（`-smp 4`
> 保留）。跨 VM 切换保存 EL1 集、vGIC、vtimer 与 FP/SIMD（ADR-0019/0020）。调度器细节以
> ADR-0018/0019 与 M11 spec 为准。
> 2026-12-23 补：Linux vCPU 的空闲 WFI 现在 block，不再让出（见上面 HV-034 修订后的补记）。2026-12-28 补：定时器停着时也一样。
>
> **M11 片 D 修订（2026-11-07）**：协作轮转之上加了 10 ms 时间片抢占。tick 与背景 vtimer
> 共用 CNTHP（PPI 26），`el2_timer_rearm()` 是唯一重编程点，取 min(量子到期, 背景最早期限)；
> 中断上下文只置旗标并 `hv_restore()` 解栈，RUNNING→RUNNABLE 与入队发生在 `sched_loop`
> （ADR-0021）。一个不让出的 vCPU 不再能饿死同 pCPU 的他者。
>
> **HV-050 修订（2026-12-02）**：时间片成了通用 `hv_timer` 队列（`common/timer/hv_timer.c`，ADR-0041 片①）里每 pCPU
> 一个定时器；队列经 `cpu_arch_timer_program` 记下队首，`el2_timer_rearm()` 仍是 CNTHP 唯一的写者，取 min(队首, 背景最早期限)。
> CNTHP 中断：先唤醒到期的背景 vCPU，再 `hv_timer_expire`（到期回调、编程一次），再消费时间片标志，最后 EOI。
> HV-042/AMD 片 A：时间片定时器与它的标志挪进 `common/sched/sched.c`（`sched_slice_take` 消费），`cpu_arch_timer_tick_arm` 钩子删掉。
>
> **HV-051 修订（2026-12-03）**：背景扫描删掉（`el2_timer_rearm`、`vtimer_bg_expire`）。vCPU 挡住时，`vcpu_arch_block` 把它的 CNTV
> 截止时间作为本 pCPU 队列上的一个 `hv_timer` 武装（`vtimer_wake_arm`，回调 `sched_wake`），destroy / reset 时摘下。CNTHP 只由
> `cpu_arch_timer_program` 按队首编程；CNTHP 中断只剩 `hv_timer_expire` 与时间片标志。
>
> **DM-Core 修订（2026-12-01）**：ACRN 模型的第一段已经落地：Service VM 里的 HSM 把 VM1 转发来的
> MMIO 交给用户态 `hyper-dm`（§9），DM 有设备区间表、virtio 核心、virtio-mmio 传输层和 virtio-console
> 后端；Service VM 经对端 RAM 窗口读写 VM1 的内存（ADR-0036），VM1 的 `/dev/hvc0` 由 DM 提供（回环端口）。
>
> **不包含：** [目标架构](target-architecture.md) 里还没落地的部分：直通（ARM 的 MMIO 直通；SMMUv3 见 HV-028/ARM 修订）、MSI、
> vhost / ioeventfd、真机（RK3588）。`arch/x86/` 的 AMD SVM 后端已跑到同一层次（两个 Linux VM、Service VM + DM 拉起的
> VM2、AMD-Vi 后的 PCI 直通），Intel VMX 后端在嵌套 KVM 上也已跑到同一层次（VT-d 后的 PCI 直通），见 [x86 架构](../x86/architecture-x86.md)。
>
> 历史快照 [架构鸟瞰](2026-06-21-architecture-zoom-out.md) 是 M3 时代的单 VM 视图，
> 不反映现状。设计决定见 [ADR-0014](../../adr/0014-multi-vm-static-partition-el2-console.md)、
> [ADR-0015](../../adr/0015-arch-boundary-core-vs-arch.md)。

## 初始 RAM 授权边界（XL-003，2026-11-08）

`stage2_init()` 调用 ARM64 纯逻辑 `stage2_build()`，按真实 `vm_config` 的
`mem_base/ram_pa/mem_size` 精确建表，不再向下取整 PA 或固定授权 1 GiB。

| profile | RAM IPA（半开区间） | VM0 backing PA | VM1 backing PA |
|---|---|---|---|
| Linux | `[0x40000000,0x50000000)` | `[0x80000000,0x90000000)` | `[0xc0000000,0xd0000000)` |
| SVM | `[0x40200000,0x40400000)` | `[0x40200000,0x40400000)` | `[0xc0200000,0xc0400000)` |

生产自检遍历所有有效叶，检查 RAM 覆盖、OA 与属性；设备叶子必须落在本 VM 的授权窗口内
（XL-003/ARM）。
QEMU linker 将含 BSS 与各 pCPU 栈的 HV 末端限制在 SVM backing 起点之前。
`make test-qemu-s2bounds` 分三次启动验证 HV 镜像 IPA、RAM 授权结束地址、peer backing
IPA 的访问被拒绝，且同 pCPU VM1 继续完成；host 另编译真实 Linux/SVM 配置检查全部叶。

低地址设备区自 XL-003/ARM（2026-12-01）起只映射按 VM 授权的窗口。DMA、动态配置授权与
HSM/DM 布局协议仍未解决。见 [ADR-0026](../../adr/0026-initial-stage2-ram-authorization.md)
及[独立验收](../../reports/2026-11-08-xl003-ram-bounds-verification.md)。

## 固件保留内存（HV-014，2026-12-09）

板级 `BOARD_FW_CARVEOUT` 列出固件自留的物理区间（TF-A BL31、TEE；真机上是主机 DT `/reserved-memory`
的 no-map 区），任何 VM 的 Stage-2 都不能指向它：`stage2_build` 与自检拒绝碰到它的静态 RAM、设备窗口和
Service VM 的 peer 窗口（该 VM 留在 OFF，其他 VM 照常；被拒的若是 Service VM 的 peer，Service VM 也被拒），`stage2_region_op(MAP)` 在运行时兜底拒绝。
qemu_virt 没有 EL3 固件，列表为空；`make test-qemu-carveout` 用测试配置验证。见
[spec](../../superpowers/specs/2026-12-09-arm-fw-carveout.md)。

## guest 的 FEAT_MOPS（HV-289，2026-12-09）

每个 pCPU 在 EL2 初始化时（`cpu_arch_init` / `secondary_main`，紧跟 `MDCR_EL2_INIT()`），若有 FEAT_HCX，就把 `HCRX_EL2` 完整写成
`MSCEn`：guest 在 EL1 / EL0 可以执行 ID 过滤器报告的 FEAT_MOPS 指令（memcpy / memset），否则这些指令 UNDEFINED，guest 的 libc 会 SIGILL。
MCE2 保持 0，前提是 vCPU 不在 pCPU 间迁移。回归：`make test-qemu-mops`（`-cpu max`）。见
[spec](../../superpowers/specs/2026-12-09-arm-hcrx-mops.md)。

## Stage-2 强制写回（HV-013，2026-12-09）

核有 FEAT_S2FWB（`ID_AA64MMFR2_EL1.FWB`）时，`stage2_init` 把 `stage2_fwb_attr` 设为 `S2_FWB`：CPU Stage-2 的 Normal WB 叶子
改用 MemAttr `0b0110`（强制写回），guest 的 `HCR_EL2.FWB` 跟随它置位，guest 对自己 RAM 的 Device / NC 映射也按写回访问；
set/way 陷入不再 clean。SMMU 的表保持旧格式。没有 FWB 的核（QEMU 默认 `cortex-a72`）行为不变；`make test-qemu-fwb` 在
`-cpu max` 与 `cortex-a72` 上各跑一次。前提：FWB 核上直通的 DMA 设备必须 cache 一致。见
[spec](../../superpowers/specs/2026-12-09-arm-s2-fwb.md)。

## Abort 分类与启动前权限（HV-012，2026-11-09）

ARM abort 入口共享单次 ESR/FAR/HPFAR/ELR 快照。合格的 Data translation fault
（S1PTW=0、CM=0、有效 IPA）允许 MMIO 模拟：ISV=1 直接读 syndrome；ISV=0 先取指解码
（HV-023a，[ADR-0029](../../adr/0029-isv0-mmio-instruction-fetch.md)）。permission、
access-flag、Instruction Abort 或未支持类别不模拟，报告后只停当前 vCPU。普通 permission 的
HPFAR 不可靠，日志必须结合 `ipa_valid` 解读；FAR/WnR 也附有效性字段。

> 2026-12-24 补：模拟和转发的 MMIO 都按访问宽度处理（`vmexit/data_abort_mmio.c`）。写交给设备或 DM 的值只有访问宽度的字节（`width_mask`）；读回的值先截断到访问宽度，LDRS* 再符号扩展，W 寄存器只留 32 位（`load_value`，同 KVM 的 `kvm_handle_mmio_return`）。ISV=1 按 ESR 的 SAS/SSE/SF，ISV=0 按解码出的指令，转发的读在完成时按存下的 `io_esr`。以前 ISV=1 的读和所有写都把整个值交过去。只支持小端 guest（[报告](../../reports/2026-12-24-arm-mmio-access-width.md)）。

正常生产 RAM 权限不因本片改变。`make test-qemu-s2perm` 专用 profile 在首次激活前
设置两页 RO/XN，分两次启动验证真实写入/取指被拒绝，以及 fault 后同核 VM1 新进度。
checker 同时验证完整事件行、身份/地址、raw ESR 一致性、禁止穿透与顺序。
见 [ADR-0027](../../adr/0027-abort-classification-and-startup-permissions.md) 与
[验收报告](../../reports/2026-11-09-hv012-abort-permissions-verification.md)。

当前 `make test` 为 4 项非 QEMU 检查 + 15 个 QEMU 目标/18 次启动；`host-test` 和
`test-linux` 仍独立。以上不代表运行期改权限/TLBI、LPA2 或真机属性已验收。

## 1. 模块关系

代码分成**架构中立层**和 **`arch/`**。中立层只通过 `*_arch_*` 钩子和 `<arch/xxx.h>` 访问
架构（`make test` 里的 `check-arch-boundary.sh` 强制，零容忍）。架构由 `ARCH` 变量在编译期选定（和 Linux 一样，`export ARCH=...`；Makefile 据此
`include hypervisor/arch/<arch>/Makefile`，板子由 `make <board>_defconfig` 写出的 `.config` 决定，
其 `CONFIG_ARCH_*` 必须与 `ARCH` 一致），并把该架构的 `include/` 放进 `-I`，
`<arch/vm.h>` 才解析到对应版本）。公共头文件只有一个目录
`hypervisor/include/`，`-I` 里没有 `dm/` 和 `common/vm/`，所以模块私有头文件别处够不到。

```mermaid
flowchart TB
    subgraph NEUTRAL["架构中立层"]
        BOOT["boot/main.c<br/>hypervisor_main"]
        VMC["common/vm<br/>vm.c vm_configs.c"]
        PCPU["common/percpu.c"]
        HVT["common/timer/hv_timer.c<br/>每 pCPU 截止时间队列"]
        MMIO["common/io/mmio.c<br/>MMIO 总线"]
        PCI["common/pci/<br/>pci.c 枚举与 BAR 放置<br/>pci_vdev.c 配置空间"]
        DM["dm/<br/>console vuart vwdt hv_shell"]
        DRV["drivers/uart/pl011.c<br/>物理 UART"]
        LIB["lib/<br/>printk string"]
        INC["include/<br/>公共头文件与钩子原型"]
    end
    subgraph ARM["arch/arm64"]
        HEAD["boot/<br/>head.S vectors.S"]
        CPU["cpu/<br/>cpu.c secondary.c psci.c"]
        GUEST["guest/vm.c<br/>vm_arch_* vcpu_arch_*"]
        PTPCI["guest/pt_pci.c pci_ecam.c<br/>PCI 直通与 ECAM 陷入"]
        MMU["mmu/stage2.c<br/>stage2_build.c：初始建表与授权自检"]
        EXIT["vmexit/<br/>vmexit.c data_abort.c<br/>vpsci.c vmexit_asm.S"]
        IRQ["irq/<br/>gic_v3.c irq_handler.c"]
        VGIC["vgic/<br/>vgic.c vgic_sgi.c vgic_v3_mmio.c vgic_its.c"]
        TIMER["timer/vtimer.c"]
        BOARD["board/qemu_virt<br/>board.mk board.h linker.lds"]
    end
    subgraph X86["arch/x86（XL-018/019、HV-052；make test-x86）"]
        X86C["common/<br/>head.S entry.S cpu.c uart_16550.c<br/>acpi.c lapic.c smp.c"]
        X86S["svm/（X86=svm）<br/>svm.c svm_run.S vmcb.h npt.c"]
        STUB["board/qemu_pc<br/>（stub/hooks.c 已在 HV-019/AMD 删除）"]
    end

    BOOT -->|cpu_arch_init| CPU
    BOOT --> VMC
    VMC -->|vm_arch_* vcpu_arch_*| GUEST
    VMC --> PCPU
    GUEST --> MMU
    GUEST --> VGIC
    GUEST --> PTPCI
    PTPCI --> PCI
    PTPCI -->|ecam_access| MMIO
    CPU --> IRQ
    CPU --> TIMER
    EXIT -->|mmio_bus_dispatch(出错 VM 的总线)| MMIO
    MMIO --> DM
    MMIO --> VGIC
    IRQ -->|console_rx_drain| DM
    IRQ --> VGIC
    VGIC -->|gic_kick_pcpu| IRQ
    DM --> DRV
    DM -->|virq_pulse| GUEST
    DM -->|vwdt 到期：hv_timer_add| HVT
    HEAD --> CPU
    BOARD -.->|board_info 数据| BOOT
    STUB -.->|实现同一组钩子| VMC
```

**依赖方向的几条规则**（违反就会被检查脚本或编译器拦下，或在 review 中被拒）：

| 规则 | 说明 |
|---|---|
| 中立层不碰架构 | 不允许内联汇编、系统寄存器名、PSCI、`gic_*` `vgic_*` `stage2_*`、`BOARD_*`（`vm_configs.c` 除外） |
| 物理 GIC 与 vGIC 分开 | `irq/gic_v3.c` 不能知道 VM、vCPU 或 vGIC；~~`vgic/` 只通过 `gic_ppi_set_enable()` 和 `gic_kick_pcpu()` 调用它。~~ 2026-12-24 补：`vgic/` 调用的 `gic_*` 早已不止这两个（直通 SPI 的 `gic_spi_set_pending`、`gic_spi_clear_active`、`gic_deactivate` 等），改路由本来就调 `gic_spi_route`，本片又加了 `gic_spi_disable`、新的 `gic_spi_enable`，bind 的 `gic_spi_config` 也搬进了 `vgic_v3_mmio.c` 的 `vgicd_spi_bind`（[改路由报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)）；参数只有物理 INTID、pCPU 号和开关，`gic_v3.c` 仍然不知道 VM。不要新建两边共用的 GIC 寄存器头文件：`gic_v3.h` 只放 EL2 写的寄存器，`vgic_v3_mmio.h` 放模拟的 `VGICD_`/`VGICR_` 偏移，两边取的是互不重叠的用途子集 |
| `irq_handler.c` 只做分发 | ack、判断、注入、EOI；设备逻辑（控制台 RX 仲裁）在 `dm/console.c` |
| 电源策略属于 PSCI | 下电时踢同 VM 其它 pCPU 是 `vpsci.c` 的事，不是 vGIC 的事 |
| 设备状态归设备模型 | `struct vuart` 私有于 `dm/vuart.c`，`struct vwdt` 私有于 `dm/vwdt.c`，`struct vm` 不嵌入它们 |

## 2. 对象与所有权

`struct vm` 和 `struct vcpu` 在通用头 `include/vm.h` 里定义；架构相关的字段放进嵌入的
`struct arch_regs` / `struct vcpu_arch`（`arch/arm64/include/arch/vm.h`），汇编偏移宏也在那里，
由 `tests/checks/check_offsets*.c` 钉住。HV-045/ARM 起每 VM 的架构状态在 `struct vm` 末尾的 `struct vm_arch`：
Stage-2 根页（从表页池分配）、vGIC 分发器 / 重分发器影子及其锁，由 `vm_arch_create` 建、`vm_arch_destroy`
拆（ADR-0037 HV-045/ARM 修订）；每个 VM 还有自己的 MMIO 总线 `vm.mmio`（XL-012，启动时注册 vGICv3 与
vuart，数据中止按出错 VM 查找）；vuart 设备状态仍是按 `vm->id` 下标的 static 数组。

```mermaid
classDiagram
    class vm_config {
        uintptr_t entry
        uintptr_t mem_base
        uintptr_t ram_pa
        size_t mem_size
        vm_config_arch arch
        u8 vcpu_pcpu[VCPUS_PER_VM]
        u8 nr_vcpus
        uintptr_t vuart_base
        u32 vuart_irq
        uintptr_t vwdt_base
        u32 vwdt_irq
    }
    class vm_config_arch {
        <<arm64：XL-003/通用>>
        u16 vmid
        uintptr_t bootinfo_ipa
    }
    vm_config *-- vm_config_arch
    class vm {
        u32 id
        u32 lc
        spinlock lc_lock
        spinlock irq_lock
        bool irq_shut
        u32 lifeline
        vcpu vcpu[VCPUS_PER_VM]
        mmio_bus mmio
        vm_arch arch
    }
    class mmio_bus {
        <<XL-012：每 VM 一条>>
        mmio_region regions[8]
        u32 count
    }
    class vm_arch {
        <<arm64：HV-045/ARM>>
        u64* s2_root
        spinlock vgic_lock
        vgicv3_dist vgicd
        vgicv3_redist vgicr[VCPUS_PER_VM]
        vits its
    }
    class pg_pool {
        <<Stage-2 表页池，256 页；qemu_virt 在板级 2 MB 预留块>>
    }
    class vcpu {
        arch_regs regs
        vcpu_arch arch
        vm* owner
        u32 vcpu_idx
    }
    class arch_regs {
        u64 x[31]
        u64 sp_el1
        u64 elr_el2
        u64 spsr_el2
    }
    class vcpu_arch {
        u64 hcr_el2
        u64 vttbr_el2
        u64 ich_lr[4]
        u64 spi_pend[16]
        u16 sgi_pending
        spinlock spi_lock
    }
    class percpu {
        vcpu* cur_vcpu
        u32 cpu_id
        volatile u32 online
    }
    class vuart {
        spinlock lock
        u8 rx_buf[4096]
        u32 imsc
        u32 ris
    }
    vm "1" *-- "2" vcpu : 静态 2 个
    vm *-- vm_arch : 末尾成员
    vm *-- mmio_bus : 每 VM 的设备
    vm_arch --> pg_pool : s2_root 与所有表页
    vcpu *-- arch_regs : 第一个成员
    vcpu *-- vcpu_arch
    vcpu --> vm : owner
    vm --> vm_config : config 指针
    percpu --> vcpu : cur_vcpu 当前运行
    vuart ..> vm : vuarts 数组按 vm.id 下标
```

几个要点：

- **`percpu.cur_vcpu` 必须是 `struct percpu` 的第一个字段，`PERCPU_SIZE` 固定**：arm64 汇编通过
  `TPIDR_EL2` 读到 `&percpu[id]`，再按偏移取当前 vCPU。这是"arch 汇编读通用结构"的契约，
  `_Static_assert` 钉住（ADR-0015"已知语义耦合"表里接受保留）。
- **`cur_vcpu` 可以是 NULL**（2026-12-28）：`sched_loop` 首次装载之前，以及确认一次暂停之后到下一次取出之前。确认之前的次序是
  保存 → `cur_vcpu = NULL` → `pause_ack`，此后这个 pCPU 不碰那个 VM 的 vCPU（图见 [ADR-0037](../../adr/0037-vm-lifecycle-state-machine.md) 规则 6，
  [spec](../../superpowers/specs/2026-12-28-lifecycle-model.md)）。NULL 只在 EL2 的循环和 idle 窗口里出现；guest 退出的路径上总是非 NULL。
- **亲和与调度**：每个 vCPU 的 pCPU 由 `vm_config.vcpu_pcpu` 给出，多个 vCPU 可以共用一个 pCPU；
  每个 pCPU 一条运行队列，`sched_loop` 选下一个 vCPU（`common/sched/sched.c`，ADR-0018/0021）。
  post-launched VM 的 `m->config` 是 create 时拷出的副本，DM 在 start 之前可以改其中的亲和与 `rt`（HSM-003），
  改成或启动成功后就占有这些 pCPU，直到销毁；
  `rt` 的 vCPU 独占 pCPU，不设量子。
  只有“pCPU0 承载 VM0 的 vCPU0”仍是启动约定，`vm_run` 会检查。
- **板级数据**：pCPU 数量只有一个来源，`board.mk` 里的 `board-nr-cpus`，同时提供给编译
  （`-DCONFIG_NR_CPUS`）和 QEMU 的 `-smp`；运行期板级数据通过 `include/board_info.h`
  （`board_name`、`board_uart_base`）进入通用代码。

### VM 的运行期创建与销毁（HV-045，ADR-0037）

```mermaid
sequenceDiagram
    participant S as Service VM（hypercall）
    participant L as vm_lifecycle（lc_lock）
    participant A as arm64 钩子
    participant P as stage2（s2_op_lock）
    S->>L: HC_VM_DESTROY(1)：已暂停且静默
    L->>A: vm_arch_destroy
    A->>P: stage2_destroy
    P->>P: s2_teardown，根页还回池
    P->>P: msr vttbr(VMID1); isb; tlbi vmalls12e1is（锁内，页可重用之前）
    L->>A: vcpu_arch_destroy ×2（寄存器、EL1、FP、定时器清零）
    L-->>S: EMPTY
    S->>L: HC_VM_CREATE(1)
    L->>A: vm_arch_create
    A->>A: vgic_vm_init（影子重置）
    A->>P: stage2_init：池中取根页、建表、失效 VMID1
    L->>A: vcpu_arch_reset(vcpu0)
    L-->>S: CREATED
```

**2026-12-27 补（改表与失效）**：`s2_table.c` 的表项用 store-release 写，新表页的内容先于指向它的表项可见，因为 SMMU 域会在设备 DMA 时改。
`stage2_region_op` 在 `s2_op_lock` 内改表，只要动过描述符就做整个 VMID 的 `tlbi vmalls12e1is`；失败的 MAP 也一律做，它可能还回了刚挂上的表页。
见 [spec](../../superpowers/specs/2026-12-27-stage2-race-test.md)。

**HV-047 修订（2026-12-03）**：静态 VM 的 guest reset 由 hypervisor 自己完成（ADR-0037 HV-047 修订）。配置了
`boot_len` 的 VM（今天是 VM1）在 `vm_init` 时把启动窗口（Image、DTB、initramfs，`0xC0000000` 起 80 MB）拷到
`0xD0000000`。guest 发 PSCI SYSTEM_RESET 后，`vm_guest_stop` 请求重启并暂停它；VM1 的 vCPU0 所在的 pCPU0 在调度循环
的安全点之后执行 `vm_restart`：

```mermaid
sequenceDiagram
    participant G as VM1 vCPU（pCPU1）
    participant L as vm_lifecycle（lc_lock）
    participant P0 as pCPU0 sched_loop
    participant P1 as pCPU1 sched_loop
    G->>L: SYSTEM_RESET → vm_guest_stop：vCPU 全 OFF，暂停，restart = 暂停字，kick pCPU0
    L-->>L: lifeline GUEST_RESET（Service VM 照常收到）
    P1->>P1: 安全点：放手（cur_vcpu = NULL），确认暂停
    P0->>P0: 安全点：放手，确认暂停
    P0->>L: restart_poll → vm_restart（两个 pCPU 都已确认）
    L->>L: destroy 主体（EMPTY），scrub_left = 内存大小，做第一块
    loop 每轮调度循环一批（64 KB 一步，约 2 ms 为止）
        P0->>P0: 运行本 pCPU 上的其他 vCPU（Service VM 的 vCPU0），最多一个时间片
        P0->>L: restart_poll → vm_restart → scrub_step：窗口内拷回、窗口外清零、cpu_arch_dcache_clean
    end
    L->>L: 最后一块之后 create 主体 → STARTED
    P0->>P0: 入队 vCPU0，vcpu_arch_load，从 Image 入口重新启动
```

RAM 分块写回（[2026-12-13 分块重写](../../superpowers/specs/2026-12-13-chunked-reboot-scrub.md)）：以前 256 MB 一次写完，
pCPU0 关着中断停几秒（TCG 上重写内核代码页尤其慢），和它共用 pCPU0 的 Service VM vCPU0 也跟着停。现在每轮调度
循环只写约 2 ms，中间照常调度。
写回期间这个 VM 是 EMPTY 且 `scrub_left` 非 0：`create`、`destroy`、`reset` 返回 EBUSY（Service VM 重试，作用在
重建好的 VM 上），`vm_all_off` 当它还开着。

## 3. 启动时序

pCPU0 是唯一的启动核。`vm_run` 用物理 PSCI `CPU_ON` 拉起**全部**其它 pCPU，它们落在
`secondary_entry`，初始化本核后进入各自的 `sched_loop`。启动时 RUNNABLE 的只有各 VM 的 vCPU0
（post-launched 的 VM2、VM3 一个都没有，由 DM 运行期启动）；guest 的 `CPU_ON` 只是把目标 vCPU 置为
RUNNABLE 并踢它亲和的 pCPU，不再有物理上电。

```mermaid
sequenceDiagram
    participant Q as QEMU
    participant B as head.S
    participant M as hypervisor_main
    participant V as vm_init vm_run
    participant S as secondary_main
    participant G as Linux guest

    Q->>B: 进入 _start，只有 pCPU0
    B->>B: 检查 CurrentEL，清 BSS，装 vectors
    B->>M: hypervisor_main
    M->>M: uart_init，打印 banner
    M->>M: cpu_arch_init，物理 GIC 和 vtimer
    M->>V: vm_init
    V->>V: 每个 VM 做 vm_create（vm_arch_create、vcpu_arch_reset）与 vm_start（ADR-0037）
    V->>V: vm_arch_devices_init 和 vuart_bus_init
    M->>V: vm_run
    V->>V: 设置 percpu[0]，检查 pCPU0 承载 VM0 vCPU0
    V->>V: uart_rx_irq_enable
    V->>S: cpu_arch_power_on 每个 pCPU 1..N-1，物理 PSCI CPU_ON
    S->>S: 初始化本核 GIC 和 timer，发布 online
    S->>G: sched_loop：亲和本核且 RUNNABLE 的 vCPU0 进入 guest
    V->>G: sched_loop(0)：vcpu_arch_load 后进入 VM0 vCPU0
    G->>V: PSCI CPU_ON 请求拉起 vCPU1
    V->>S: vCPU1 置 RUNNABLE，cpu_arch_kick 它亲和的 pCPU
    S->>G: sched_loop 选中 vCPU1 进入
```

之后绝大多数同步异常在 `el1_sync_handler` 里处理完直接 `eret` 回 guest；需要换 vCPU 的退出（时间片到期、
WFI 让出、阻塞、下电、暂停）经 `hv_restore()` 回到本核的 `sched_loop`。

## 4. 退出与中断分发

**同步异常**（`vmexit.c` 的 `handle_exit`，按 ESR 的 EC 字段）：

| EC | 含义 | 处理 |
|---|---|---|
| `0x16` | guest 的 HVC | SMCCC 基础探测（`0x8000000x`）；PSCI（`0x84`/`0xC4`）交给 `psci_handle`，PSCI_FEATURES 报告 SMCCC_VERSION，guest 走 SMCCC 1.1；厂商 hypervisor 段 `0x8600xxxx` 是 hypercall（`hypercall_dispatch`），`0x8600FF01` 回本 hypervisor 的 Call UID（ADR-0022 H-244 修订）；其它返回 `SMCCC_NOT_SUPPORTED`。2026-12-24 补：未知 HVC、`HC_GUEST_DONE`、被拒 SMC、未知 PSCI 的日志行，和 0x18 的 `unhandled sysreg`、`TID3` 行一样，每 VM 每类只打前 8 行，之后每 1024 次一行，行尾带 ` vm=N`（`vm_log_ok`，[报告](../../reports/2026-12-24-arm-guest-log-throttle.md)） |
| `0x17` | guest 的 SMC（`HCR_EL2.TSC`） | ELR 加 4，再按 `smc_route` 路由：LOCAL 交给 `handle_hvc`；TEE 客户端（Service VM、配置了 `arch.tee_client` 的 VM 与 DM 用 `--tee` 标的 VM）的 TEE 调用（OEN 48–63）在 `BOARD_SMC_FIRMWARE` 板子上经 `optee_mediate` 白名单过滤后转给固件（不在白名单的拒绝）；其余 `SMCCC_NOT_SUPPORTED`（HV-010） |
| `0x18` | 系统寄存器 trap | set/way 指令（`HCR_EL2.TSW`：DC ISW/CSW/CISW）改为整 VM clean 到 PoC 并对该 vCPU 打开 `HCR_EL2.TVM`（2026-12-24 补：每次陷入最多清 2 MB，没清完不跳过指令，回 guest 时关掉它的虚拟 CPU 接口（`vgic_deliver`，`ICH_HCR_EL2.En = 0`），同一条指令再陷入时从 `vcpu_arch.sw` 的游标接着清，别的 PC 上的任何退出让清理作废并重新打开送达（`setway_void`）；`SCTLR_EL1` 的写和 TVM 的变化在清完后才生效，见[set/way 分段报告](../../reports/2026-12-24-arm-setway-preempt.md)）；`TVM` 陷入的 EL1 MMU 控制寄存器写直接写回硬件，`SCTLR_EL1` 的 cache 开关再 clean 一次、cache 打开即关 TVM（`setway.c`）；`ICC_SGI*` 写入交给 `vgic_sgi_trap`（IPI；`SGI0R`/`ASGI1R` 只发 Group 0 的 SGI）；`ICC_PMR/CTLR` 映射到 `ICH_VMCR_EL2`（CTLR 读带 `ICH_VTR_EL2` 的只读字段），`ICC_RPR` 由 active priority 寄存器算出；`ICC_DIR` 在 guest EOImode=1 时由 `vgic_deactivate` 清 LR 的 Active 位（HW 链接的同时 deactivate 物理 INTID）；ID 组（`TID3`）经 `id_reg_filter` 转发：白名单 `id_show[]` 里的字段才给 guest，其余（包括以后新增的字段）读 0；`id_most[]` 再给部分字段定上限（断点/观察点 6/4 对，DebugVer 到 v8p8 等）；PMU 透传的 VM 另见 PMUVer、PerfMon，最高 PMUv3p8（[spec](../../superpowers/specs/2026-12-28-id-hidden-features.md)）；自托管调试寄存器（MDSCR_EL1、断点/观察点对、OS lock）是每个 vCPU 的影子，写入即写回硬件，load/resume 时写回（`vdebug.c`，[spec](../../superpowers/specs/2026-12-12-arm-guest-debug.md)）；断点值按写入的 64 位保存，观察点值去掉 [1:0]（2026-12-28 补，[spec](../../superpowers/specs/2026-12-28-arm-debug-trace-gaps.md)）；其余中架构上存在的（DCC 等调试寄存器、`HCR_EL2.TERR` 陷入的 ERR* 记录、其他 ICC 寄存器）读作 0、写丢弃、打印日志；被隐藏特性的寄存器（PMU——带 `vm_config.pmu` 的实时 VM 除外（静态的来自板级配置，DM 启动的由 `hyper-dm --rtvm --pmu` 经 `HC_AFFINITY_PMU` 给出）：它的 vCPU 的 `MDCR_EL2` 不陷入 PMU，冷启动加载时把 pCPU 的 PMU 清成复位状态，见 [spec](../../superpowers/specs/2026-12-13-arm-pmu-passthrough.md)；`CPTR_EL2.TTA/TAM` 陷入的 trace 与 AMU、`MDCR_EL2.TPMS`、`TTRF` 陷入的 SPE 寄存器与 `TRFCR_EL1`（2026-12-28 补，所有 VM）、`HCR_EL2.TLOR` 陷入的 LORegion 寄存器、FGT 陷入的）打印日志并向 guest 的 EL1 注入 UNDEF（EC 0，`inject_undef`，[spec](../../superpowers/specs/2026-12-13-arm-sysreg-undef.md)）（HV-009、HV-038 寄存器陷入）。2026-12-24 补：`unhandled sysreg`（读零与 UNDEF 分开计数）和两行 `TID3` 日志每 VM 每类只打前 8 行，之后每 1024 次一行，行尾带 ` vm=N`（[报告](../../reports/2026-12-24-arm-guest-log-throttle.md)） |
| `0x24` | lower-EL Data Abort | ARM 先分类/检查地址有效性，仅合格 translation 才调用 MMIO；~~未处理则报告并 park~~ 2026-12-24 补：未处理时报告（按 VM 限流），Stage-2 translation / permission / address size fault 向 guest 的 EL1 注入同步外部 abort（DFSC 0x10，`guest_sea_esr`）；CM=1 的缓存维护在未映射 IPA 或只读页上跳过；其他状态码仍 park（[报告](../../reports/2026-12-24-arm-external-abort.md)）。2026-12-24 补：用户 VM 的无主 ISV=1 访问只在 `dm_serves` 为真时转发（DM 启动的非实时 VM 全部；静态 VM 只在 `arch.fwd_win` 窗口内），其余同样注入外部 abort（[报告](../../reports/2026-12-24-static-vm-forward-window.md)） |
| `0x20` | lower-EL Instruction Abort | 分类与有效性诊断，不模拟 MMIO，~~park 当前 vCPU~~ 2026-12-24 补：与 0x24 同样的规则注入指令 abort（IFSC 0x10，FAR_EL1 = 出错地址）；取指落在 guest 自己的向量表里（`guest_sea_loops`）时仍 park（[报告](../../reports/2026-12-24-arm-external-abort.md)） |
| `0x03`–`0x06`、`0x08`、`0x0C` | 64 位 guest 的 EL0 上 32 位代码被陷入的 CP15 / CP14 / CP10 访问（2026-12-24 补） | 条件成立：向 guest 的 EL1 注入 UNDEF（EC 0，向量 0x600）；条件不成立（`guest_cond_pass`）：跳过。不模拟寄存器，不打印（[报告](../../reports/2026-12-24-arm-aarch32-el0-exits.md)） |
| `0x01` | 被陷入的 WFI、WFIT（`HCR_EL2.TWI` 只在本 pCPU 还有别的事时打开） | WFI：有待处理中断就继续，否则让出或阻塞（`handle_wfx`）。WFIT：直接步过，架构允许它提前结束（2026-12-28 补，[spec](../../superpowers/specs/2026-12-28-trap-fuzz.md)） |
| `0x09`、`0x0A`、`0x14`、`0x19`、`0x1D`、`0x2D` | 不提供给 guest 的特性的指令：PACGA、LS64、MRRS / MSRR / SYSP、SVE、SME、GCSSTR（2026-12-28 补） | 向 guest 的 EL1 注入 UNDEF，不打印：EL0 能反复触发 PACGA（[spec](../../superpowers/specs/2026-12-28-trap-fuzz.md)） |
| 其它 | 未预期 | 打印并 park 当前 vCPU（ADR-0007）。2026-12-24 补：EC 0x07、0x11–0x13 也在这里，EL0 到不了 |
| `0x2F` | lower-EL SError（异步，经 `lower_el_park_entry`，不走 `handle_exit`） | 计入 `SERR`，打印并 park 当前 vCPU（HV-041）；lower-EL AArch32 槽位同样 park（2026-12-24 补：这些槽位只在 EL1 是 AArch32 时用到；64 位内核下 EL0 的 32 位代码走 AArch64 槽位，进 `handle_exit`） |

> 2026-12-24 补：所有跳过指令的地方都调 `guest_skip_insn(regs, esr)`：A64、A32 前进 4 字节；T32 按 ESR 的 IL 前进 2 或 4 字节，在 IT 块里推进 ITSTATE。转发的 MMIO 在完成时用发布时存下的 `vcpu_arch.io_esr`。从 AArch32 来的 ISV=0 数据 abort 不再按 A64 解码，直接注入外部 abort。每个 pCPU 启动时写 `HSTR_EL2 = 0`（[报告](../../reports/2026-12-24-arm-aarch32-el0-exits.md)）。2026-12-28 补：A64 还清 PSTATE.BTYPE（[spec](../../superpowers/specs/2026-12-28-trap-fuzz.md)）。

**物理 IRQ**（`irq_handler.c` 的 `el2_irq_handler`，只分发）：

| INTID | 来源 | 处理 |
|---|---|---|
| kick SGI | 跨核踢醒 | ~~如果本 VM 已下电则停核；~~ 当前 vCPU 是 OFF 或没有当前 vCPU：回到调度循环（2026-12-28 订正）；否则 `vgic_flush` 把当前 vCPU 待投递的 SGI 与 SPI（各自的 pending 集合）放进 LR1–LR3（HV-042/ARM）；有未确认的暂停时，flush 之后才离开去调度循环（2026-12-28 补，[lost-wakes](../../superpowers/specs/2026-12-28-lost-wakes.md)）。vGIC 只在目标是它的 pCPU 的当前 vCPU 时发（`vgic_kick`，2026-12-29 补，[kick-storm](../../superpowers/specs/2026-12-29-kick-storm.md)）；调度、PSCI、暂停和停机经 `cpu_arch_kick`，仍无条件。先只降优先级，上面的事做完，趁它还是 Active 再应答一次，然后才 deactivate，再处理第二次应答到的中断：每次异常至多一个 kick 加一个别的中断；离开去调度循环的两条路先 deactivate（2026-12-29 补，[kick-priority](../../superpowers/specs/2026-12-29-kick-priority.md)） |
| 26 | EL2 定时器 CNTHP（电平） | `hv_timer_expire` 之后才降优先级并 deactivate；时间片到期则回调度循环（空闲窗口里不离开）。物理优先级 0x90（`GIC_PRIO_HYP_TIMER`），其余物理中断都是 0xA0：同级的先后由 GIC 决定，接连不断的 kick 会让时间片到不了期（2026-12-29 补，同上）。同级的设备中断另有办法，不靠优先级：见 kick 一行 |
| 27 | 虚拟 timer PPI | 一律硬件转发（`vgic_inject_hw`），guest 的 group 1 关着时等在 LR0（2026-12-28 改，[spec](../../superpowers/specs/2026-12-28-vtimer-group-off.md)）。guest 自己屏蔽了 PPI 27 时不送达，只套用屏蔽（`vgic_vtimer_apply`，2026-12-28 补，[spec](../../superpowers/specs/2026-12-28-irq-lifecycle-leftovers.md)）。没有当前 vCPU（确认暂停后的 idle 窗口）：只降优先级，留作 Active，下一次 `vgic_restore` 写入新 vCPU 的状态（2026-12-28 补，[spec](../../superpowers/specs/2026-12-28-lifecycle-model.md)） |
| 25 | vGIC 维护中断（电平） | `vgic_flush` 重填或清空已结束的 LR。没有当前 vCPU，或它是 OFF / ON_PENDING：没有人再填，`ICH_HCR_EL2` 写 0，否则电平线会反复触发；下一次 `vgic_restore` 整个重写它（2026-12-28 补，同上） |
| 23 | PMU 溢出 PPI | 当前 vCPU 的 VM 有 PMU 直通：只做 priority drop，挂到它的 PPI 23 上，`vgic_flush` 列成 HW=1 LR，guest EOI 时一并 deactivate（`vgic_ppi_pend`，2026-12-30 前叫 `vgic_pmu_pend`）；否则是走了的 VM 留下的计数器，屏蔽并 deactivate，下一个 PMU vCPU 加载时再使能（`vgic_pmu_reset`，[spec](../../superpowers/specs/2026-12-13-arm-pmu-passthrough.md) 第 3 片）；2026-12-28 补：换入（`vcpu_arch_resume`）时也使能，因为暂停中的 PMU VM 自己的溢出也会走到这里；屏蔽之后还唤醒绑定在本 pCPU 的 PMU vCPU，BLOCKED 的那个才会换入（[lost-wakes](../../superpowers/specs/2026-12-28-lost-wakes.md)） |
| 30 | EL1 物理定时器 CNTP（电平） | 只给实时 VM，走 PPI 23 同一条路：当前 vCPU 实时就只降优先级，列成 HW=1 LR，guest EOI 时一并 deactivate。每个 pCPU 启动时设好 Group 1 和优先级 0xA0，不使能；物理使能跟着当前实时 vCPU 的 `GICR_ISENABLER0` 走（`vgic_cntp_enable`）。没有当前 vCPU（暂停）时到来：屏蔽、保持待决，唤醒本 pCPU 上的实时 vCPU，换入时按 guest 的使能位再开（`vgic_cntp_resume`）；全新装载先清掉上一个 vCPU 留下的待决和 Active（`vgic_cntp_reset`）。其他 VM 收不到（[realtime-cntp-wake](../../superpowers/specs/2026-12-30-realtime-cntp-wake.md)） |
| PL011 SPI | 物理 UART RX | `console_rx_drain()`，设备逻辑不在这里 |

## 5. 控制台时序

（debug 构建；release 构建见文首 HV-030 修订。）EL2 独占物理 PL011。guest 的 PL011 窗口在 Stage-2 里是无效项，所以每次访问都会 trap 到
`vuart`；物理 RX 由 EL2 自己的 IRQ 取走，经 `console_rx_drain()` 仲裁后交给 EL2 shell 或
当前焦点 VM 的 vuart。

```mermaid
sequenceDiagram
    participant U as 物理 UART
    participant I as el2_irq_handler
    participant C as console_rx_drain
    participant H as hv_shell
    participant VU as vuart.c
    participant VG as vgic
    participant G as 焦点 VM

    U->>I: RX 中断
    I->>C: console_rx_drain
    C->>C: uart_getc，读空物理 FIFO（DM-011：从不因环满停读）
    alt 收到 Ctrl-T
        C->>H: hv_shell_enter 或 hv_shell_exit
    else shell 处于活动状态
        C->>H: hv_shell_rx
    else 否则
        C->>VU: vuart_rx 到 console_focus 的 VM（环满：丢弃并计数，不发中断）
        VU->>VG: virq_pulse 经 vcpu_arch_virq_raise 到 vgic_inject_spi
        VG->>G: 置 spi_pend；本核 vgic_flush；远程目标是当前 vCPU 时 vgic_kick，由目标核 flush 进 LR1–LR3，否则等它换入
    end
    G->>VU: 读 DR，Stage-2 trap 到 mmio_bus_dispatch
    G->>VU: 写 DR：焦点 VM 经 console_putc 直出；其他 VM 攒成整行，printk "[vmN] 行"
```

要点（DM-011 修订，2026-12-02）：物理 FIFO 总是读空——焦点 VM 的环满时丢弃并计数（`vm_list` 表后
列出），所以不读输入的 VM（EMPTY、已关机、测试 guest）再也挡不住其后的 Ctrl-T（H-249）；Ctrl-T 在
仲裁层被拦截，不会送达任何一方。TX：焦点 VM（且 shell 不在前台）的字节直出，交互不变；其他 VM 的
输出在各自的 `tx_lock` 下攒成整行（128 字节），以 `[vmN] ` 开头整行 `printk`，不再与别的 VM 逐字节交错；
VM 取得焦点时（`vm_console`、退出 shell）先把它攒着的半行原样吐出。VM create / reset / destroy 时清空
它的 vUART（环、中断状态、半行）。锁序：`lc_lock` → vUART 锁；`tx_lock` → `print_lock`。
整行的 `printk`（hypervisor 自己的行和 `[vmN] ` 行）不会落进焦点 VM 或 shell 回显的半行中间：`print.c`
记着控制台当前未结束的一行（256 字节），整行 `printk` 先换行再输出，被切断的半行在它的源接着输出时
原样重写一遍；焦点 VM 复位时丢掉这一行，不把旧 guest 的半行写到新 guest 前面（2026-12-05）。guest 关掉 RX 中断（16550 的 IER.ERBFI、PL011 的 IMSC）期间到达的字节
不发中断；重新打开时若环里有字节，补发一次，和电平触发的真实 UART 一致。

## 6. 跨核电源管理

- `PSCI_CPU_OFF` 先由 `vgic_cpu_off` 转交 LR1..LR3 里的 SPI：pending 的重新投给路由目标，Active 的 deactivate（直通的在分发器上，电平线走 resample）。下次 CPU_ON 时 `vgic_init` 会清空 LR，所以必须在这之前转交；仍路由给自己的 SPI 只放回自己的 pending 集合。SPI/LPI pending 集合跨 CPU_OFF/CPU_ON 保留（只在 `vcpu_arch_destroy` 和 vGIC 复位 `vgic_vm_reset` 时清），vCPU 处于 OFF/ON_PENDING 时 `vgic_flush` 不动它们。之后只停当前 vCPU（`VCPU_OFF`），pCPU 回到 `sched_loop` 继续跑别的 vCPU；兄弟 vCPU 的
  2026-12-26 补：从 `vgic_cpu_off` 到下一次 load，`lr_off` 让 flush 不往 LR 里放东西（原来再注入的电平线和停回的 SPI 会被放进马上清空的 LR）；已 EOI、维护中断未取的槽留给 resample。远端 ICPENDR 先记清除再清集合，记着的清除在副本离开 LR 时随它带走（在放回集合的同一段锁里），新 pend 之前先撤回；对 OFF / ON_PENDING 的 vCPU，kick 不再改写它留下的旧列表。见 [vGIC 随机测试](../../superpowers/specs/2026-12-26-vgic-fuzz.md)。
  2026-12-26 补：一个 vCPU 的列表（live 或保存的）只由它自己的 pCPU 写：对别的 vCPU（换出的也是）的 ICPENDR / ICACTIVER 只记 `lr_clr`，在 kick 或下一次 `vgic_restore` 执行。`vgic_cpu_off` 转交给另一个 vCPU 的副本，在目标的 `spi_lock` 下取记录并 pend。load 时清 SGI 队列拿 ~~`sgi_lock`~~ 自己的 `spi_lock`（2026-12-29 改，见[SGI 的锁](../../superpowers/specs/2026-12-30-sgi-lock-per-vcpu.md)）。见 [host 真并发测试](../../superpowers/specs/2026-12-26-host-race-test.md)。
  2026-12-27 补：~~仍路由给自己的 SPI 只放回自己的 pending 集合~~ `vgic_cpu_off` 置 `lr_off` 之后，也在一段 `spi_lock` 里扫自己的待决集合（有 vITS 时含 LPI），已路由（SPI）或映射（LPI）到别的 vCPU 的交给 `off_move`：SPI 在目标的 `spi_lock` 下 pend，LPI 经 `vits_lpi_off` 在 vITS 锁下移动（锁序 vITS 锁 → `spi_lock`）。仍指向自己或没有目标的照旧留下。置待决之后看到 `lr_off` 的 raise 自己转交；~~转交到也在下线的 vCPU 时沿路由继续，至多 `VCPUS_PER_VM` 跳。~~（2026-12-28 改，见下）见[vITS 多线程测试](../../superpowers/specs/2026-12-27-vits-race-test.md)。
  2026-12-27 再补：~~记着的清除在副本离开 LR 时随它带走~~ 搬动副本的一方只看 `lr_clr`、不取走。记录只由三处结束：所属 pCPU 执行它（`vgic_lr_clear_asked`：kick、换入，以及新加的阻塞和 CPU_OFF 开头），新的 raise 撤回它，`vgic_init` 在 `vgic_lock` 内清空它。flush 不取记录未执行的 SPI，留在集合里等执行后的那次 flush。CPU_OFF 时 LR 里的 SPI 也先放回自己的集合，由同一次扫描转交；~~沿路由继续的只有 SPI~~，LPI 只转交一跳。见[清除之后仍投递](../../superpowers/specs/2026-12-27-vgic-late-clear.md)。
  2026-12-28 补：改路由和 CPU_OFF 都用 `vgic_spi_follow` 搬 SPI：读路由、从别的 vCPU 的集合取走、放进目标的集合，整跳在 VM 的 `vgic_lock` 内（锁序 `vgic_lock` → `spi_lock`，一次一把），与 ICPENDR 互斥，所以不再看 `lr_clr`，也没有第二跳；目标也在下线时留在它的集合里，由下一次改路由带走。通知（`vgic_spi_notify`）在锁外。见[SPI 转交的缺口](../../superpowers/specs/2026-12-28-spi-handover-gaps.md)。
  `CPU_ON` 可以再把它拉起。
- 2026-12-28 补：`PSCI_CPU_SUSPEND` 写下 BLOCKED 并保存之后重查 LR、`vgic_spi_any` 和 `sgi_pending`，有就自己唤醒、重新入队，和陷入的 WFI 一样；有未使能的待决中断时因此立即返回。阻塞时的 vGIC 步骤在 `vgic_block`（`vcpu_arch_block` 调它）。guest 写使能或分组后，先 `dmb ish` 再看待决集合；`gic_ack_irq` 读 IAR 后 `dsb sy; isb`。`vgic_flush` 先把已禁用的副本撤回待决集合，`dmb ish`，再取中断。睡着的 vCPU 待决集合为空，往里加东西的一方除了 kick 还要 `sched_wake`：MOVI、PMU 溢出也是；ICACTIVER 同样唤醒，因为清除 Active 会引出新中断。见[唤醒与使能的内存序](../../superpowers/specs/2026-12-28-sched-wake-order.md)。陷入的 WFI 不能少了这次重查：之后使能一个已经待决的 SPI，或打开分发器放行一个 SGI，最多 kick 这个 pCPU，叫不醒不是当前 vCPU 的那个（[wfx-exit-jump](../../superpowers/specs/2026-12-28-wfx-exit-jump.md)）。两处重查现在共用 `vgic_must_wake`，它还看手工置位的 PPI 27，但只在它已使能、不是 Active 时才算；写 ISENABLER0 使能它的一方负责唤醒（[lost-wakes](../../superpowers/specs/2026-12-28-lost-wakes.md)）。
- `SYSTEM_OFF` / `SYSTEM_RESET` 停整个 VM：`vm_guest_stop` 把各 vCPU 置 OFF、踢同 VM 的其它 pCPU，并经
  lifeline 通知 Service VM（ADR-0040）。DM 拉起的 VM 由 DM 复位或销毁；配置了启动窗口的静态 VM1 由
  hypervisor 自己重建（§2 的 HV-047 修订）。
  2026-12-28 补：停机时正在跑的 vCPU，先记 `vcpu.leaving = 1` 再置 OFF；它自己的 pCPU 回到 `sched_loop` 看到 OFF 才清掉。清掉之前 `ptdev_assign` 不把它可能还持有的线交给别的 VM（EBUSY）。同步陷入的入口有一条 `dsb nsh`，保证 guest 最后一次硬件停用先于 EL2 说它已离开（IRQ 退出靠 `gic_ack_irq` 的 `dsb sy`）。见[SPI 转交的缺口](../../superpowers/specs/2026-12-28-spi-handover-gaps.md)。

## 7. 钩子清单（ADR-0015）

| 头文件 | 钩子 |
|---|---|
| `include/cpu.h` | `cpu_arch_init` `cpu_arch_halt` `cpu_arch_system_off` `cpu_arch_power_on` `cpu_arch_idle` `cpu_arch_kick` `cpu_arch_irq_enable` `cpu_arch_irq_disable` `cpu_arch_now` `cpu_arch_timer_freq` `cpu_arch_timer_program` |
| `include/percpu.h` | `cpu_arch_this_percpu` `cpu_arch_set_this_percpu`（内联，在 `<arch/percpu.h>`） |
| `include/spinlock.h` | `atomic_arch_fetch_inc_u32` `cpu_arch_relax`（内联，在 `<arch/spinlock.h>`） |
| `include/vm.h` | `vm_arch_create` `vm_arch_destroy` `vcpu_arch_destroy` `vm_arch_devices_init` `vcpu_arch_reset` `vcpu_arch_load` `vcpu_arch_run` `vm_arch_virq_route` `vcpu_arch_virq_raise` `vm_arch_ptdev_bind` `vm_arch_ptdev_unbind` `vm_arch_ptdev_settle`（2026-12-25 加） `vm_arch_ptdev_eoi` `vm_arch_msi_bind` `vm_arch_msi_unbind` `vcpu_arch_put` `vcpu_arch_block` `vcpu_arch_resume` `vcpu_arch_io_complete` `vm_arch_mem_region` `vm_arch_gpa2hpa` `vm_arch_dev_assign` `vm_arch_dev_deassign` `vm_arch_dev_quiesce` `vm_arch_reset` `vm_arch_pmu_ok` `vm_arch_tee` |

没有 weak 默认实现：缺钩子在链接时就失败，`make test-x86-stub` 就是靠这一点做第二道
检查的。新增钩子时要同时给出 x86 实现，并在 [arch 钩子契约表](../arch-hook-contract.md) 里加一行
（三家各自的实现写清楚）。

## 8. 尚未实现与已知缺陷

- **调度器已带抢占（M11 片 D，2026-11-07）**：10 ms 量子，`CNTHP` 到期后由 `sched_loop`
  换下（ADR-0021）；协作 WFI 让出仍是常态路径（2026-12-23 补：现在只对没有自己唤醒源的 vCPU 成立，主要是桩 guest；2026-12-28 订正：只对 VENG1=0 的 vCPU 成立，见 [wfx-exit-jump](../../superpowers/specs/2026-12-28-wfx-exit-jump.md)；Linux 的空闲 WFI 会 block，见 [arm-wfi-block](../../superpowers/specs/2026-12-23-arm-wfi-block.md)）。hypervisor 自身仍 `-mgeneral-regs-only`；
  guest FP/SIMD 由切换路径急切保存（ADR-0020）。已知边界：量子固定、无优先级（只保证
  前向进度，不保证时延）；掩中断构型只在 QEMU 验证（真机 M15）。
- **DM 与 VM 一一对应**：HSM 每个 VM 一个 io_req 消费者，几个 VM 的 DM 可以同时运行（[每 VM 一个消费者一片](../../superpowers/specs/2026-12-13-hsm-per-vm-consumers.md)）；DM 被 SIGKILL 后它拉起的 VM 无人处理（2026-12-24 补：可以用 `hyper-dm --vmid N --reclaim` 销毁它、收回 RAM，但不能接管设备，见[报告](../../reports/2026-12-24-dm-reclaim.md)）；两次 lifeline 事件之间会合并。2026-12-26 补：DM 模式的消费者只有附着它的 fd 能 WAIT、STOP，只有取走 slot 的 fd 能 COMPLETE；测试用的 MEM_CHECK、IO_PROBE 在 Service VM 里回 EPERM（[HSM 随机测试](../../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)）。
- **ARM 有静态配置的无 DMA 设备 MMIO 直通**（HV-027/ARM，`dev_win`），以及 Service VM 在 CREATED 时运行期分配的（HSM-009，`HC_DEV_ASSIGN`，只限 board 的 `BOARD_PT_MMIO_DEVS`，今天是 PL061；destroy 收回，reset 保留，没有设备复位）；**DMA 隔离与 hypervisor 侧 PCI 只在 `CONFIG_ARM_SMMUV3` 构建里有**（HV-028/ARM、HV-037/ARM，只在 QEMU 的测试 profile 里用过：静态 `pt_bdf`、总线 0 或 Root Port 正下方（HV-064；VM 在总线 0、Root Port 的槽位看到它，`pci_vdev.vbdf`，HV-064/ARM-b）、BAR 由 hypervisor 放置；Linux gate 用 `linux_smmu` 构建，其中 Service VM 也有静态 `pt_bdf`：Root Port 00:0d.0 后的 qemu-xhci（主机 08:00.0，`BOARD_SERVICE_PT`，2026-12-14，[报告](../../reports/2026-12-14-service-vm-usb-host.md)）；PCI 功能可在运行期 assign，DM 拉起的实时 VM2 经 `--pt` 拿到它，DMA 仍被挡）；直通设备的 MSI / MSI-X 经物理 ITS（HV-061，物理 DeviceID 为主机 BDF、最多 16 位，ITT 按绑定从 64 张的池里取；vITS 用 guest BDF）。
- **真机未验证**：缓存维护（DM 装载、HV-047 的重建）、TLB / VMID 协议，都只在 QEMU 上跑过。
- **DM 没起来时 VM1 访问转发地址会一直阻塞**：转发的 MMIO 要等 Service VM 交还。2026-12-24 补：只限 VM1 配置里声明的 DM 窗口（qemu_virt：`0x09010000` 4 B、`0x0b000000` 0x400），窗口外的访问不再转发，注入外部 abort（[报告](../../reports/2026-12-24-static-vm-forward-window.md)）。DM 崩溃时（H-245）HSM 按
  fd 记录请求属主，`release()` 把死去的 DM 拿着的请求放回队列，同一 VM 的新 DM 附着后接着服务；不自动重启 DM。

## 9. Service VM 用户态 Device Model（DM-001 / DM-010 / DM-006，2026-12-01）

VM1 访问一个既不在 Stage-2、也不在 EL2 MMIO 总线上的地址时，hypervisor 发布 io_req 并阻塞该 vCPU；
Service VM 的 HSM 经 upcall 中断收到请求，交给用户态 `hyper-dm`。DM 查设备区间表，交给设备处理，
再经 HSM 交还；hypervisor 收到 DONE 后恢复 vCPU。设备要通知 guest 时经 `SET_IRQLINE` 拉 VM1 的中断线。

> 2026-12-24 补：静态 VM 只把落在 `vm_config.arch.fwd_win` 窗口内的访问转发给 DM（qemu_virt 的 `BOARD_VM1_FWD_WIN`：HSM 探针和两个 virtio-mmio 槽；rk3588 没有窗口），DM 启动的实时 VM 一个都不转发，其余注入外部 abort。给 VM1 加 DM 设备时，除了 `qemu_virt.dts` 和 DM，还要把地址加进 `BOARD_VM1_FWD_WIN`；`stage2_build_test` 会核对它（[报告](../../reports/2026-12-24-static-vm-forward-window.md)）。

> 2026-12-24 补：转发的写只把访问宽度的字节交给 DM；读的完成 `vcpu_arch_io_complete` 已从 `guest/vm.c` 移到 `vmexit/data_abort_mmio.c`，按发布时存下的 `io_esr` 截断、符号扩展后写回寄存器，再按 IL 跳过（[报告](../../reports/2026-12-24-arm-mmio-access-width.md)）。

```mermaid
flowchart LR
    subgraph VM1["VM1（guest Linux）"]
        DRV["virtio_mmio.ko"]
    end
    subgraph EL2["hypervisor"]
        DA["data_abort_mmio<br/>mmio_forward"]
        IOR["io_req 页"]
        VIRQ["virq 核心"]
    end
    subgraph VM0["VM0（Service VM）"]
        HSM["HSM<br/>/dev/acrn_hsm"]
        subgraph DM["hyper-dm（devicemodel/）"]
            RUN["dm_run 主循环"]
            API["vmmapi"]
            MEM["mem 区间表"]
            VMMIO["virtio_mmio 传输层"]
            CORE["virtio 核心<br/>+ core/virtio_vq.c 环处理"]
            VCON["virtio_console 后端<br/>（回环端口）"]
        end
    end
    DRV -->|MMIO trap| DA --> IOR -->|upcall| HSM
    CORE --> VCON
    VCON -->|"paddr_guest2host（对端 RAM 窗口）"| VM1
    HSM -->|IO_REQ_WAIT| API --> RUN --> MEM --> VMMIO --> CORE
    RUN -->|IO_REQ_COMPLETE| API --> HSM -->|HC_IO_REQ_DONE| DA
    VMMIO -->|vm_set_gsi_irq| API -->|SET_IRQLINE| VIRQ --> DRV
```

| 层 | 文件 | 职责 |
|---|---|---|
| vmmapi | `devicemodel/core/vmmapi.c` | HSM ioctl 的唯一调用处（ABI major 检查、ATTACH/WAIT/COMPLETE/STOP、`vm_set_gsi_irq`、`paddr_guest2host`；ADR-0038 起 `vm_create / vm_run / vm_pause / vm_destroy / vm_query` 与 `SET_MEMSEG`（`'H'` 22）；H-284 起 `vm_pause_quiesced / vm_resume`、`vm_map_memseg_vma / vm_unmap_memseg`（`'H'` 22/29）与 `vm_set_mmio_window`（`'H'` 30）） |
| 拉起测试 | `devicemodel/arch/arm64/launch.c` | `--launch-test`：创建 post-launched 的 VM2、给它 128 MB、写最小 guest 与设备树、启动、在自己缓冲区里等魔数并核对 guest 在 `x0` 读到的是 DM 的 DTB、销毁（ADR-0038、ADR-0039） |
| 启动 Linux | `devicemodel/core/launch.c` `launch_boot`，装载在 `arch/arm64/launch.c` | `--kernel/--ramdisk/--bootargs [--vcon]`：校验 arm64 Image 头、Image → `0x4000_0000`、initrd → `0x4400_0000`、设备树带 bootargs、initrd 范围与每个已分配槽的 `virtio_mmio` 节点，启动 VM2；有设备时紧挨启动前附着为 io_req 消费者、`dm_run` 服务；信号后先撤消费者再暂停静默并销毁（DM-002/ARM、DM-005/ARM） |
| 回收 | `devicemodel/core/launch.c` `launch_reclaim` | `--vmid N --reclaim`（只能单独用，2026-12-24）：DM 被杀或实时 VM 被留下之后，销毁这个 VM、收回 RAM。Service VM、静态 VM（`SET_AFFINITY` 探测回 EPERM）和空槽拒绝；登记生命周期事件回 EBUSY 表示 DM 还活着，拒绝；之后 ATTACH、pause、把欠着的请求按 unhandled 回答、STOP、等静默、destroy（[报告](../../reports/2026-12-24-dm-reclaim.md)） |
| 日志 | `devicemodel/core/dm_log.c` | DM 的 stdout、stderr 是自己的 `fopencookie` 流（2026-12-30）：VM 运行前一直等读端；主循环里不等，没有位置就丢弃这一行并计数，下一次写得出去时先报 `dm: N lines lost here`；启动、复位、结束时每个流各最多白等一次 1 s。`--reclaim` 与静态 VM 的 DM 相同。忽略 SIGPIPE 和 SIGTTOU；不会阻塞的 fd 先写、EAGAIN 后睡 1 ms 再写，不靠 `poll`；管道和终端重新打开后才设 O_NONBLOCK；关闭的 0–2 号先接到 `/dev/null`。只有 USB keeper 进程仍直接写 2 号（[spec](../../superpowers/specs/2026-12-30-dm-log-never-blocks.md)） |
| 生命周期循环 | `devicemodel/core/launch.c`、`dm.c` | create 后登记 eventfd（HSM `SETUP_VM_EVENT_FD`）；`dm_run` / `dm_wait_event` 用 `ppoll` 同时等 HSM fd 与 eventfd，SIGTERM / SIGINT 只在 `ppoll` 里放开；guest 重启 → 撤消费者、暂停静默、`VM_RESET`、设备复位、重新装载、再启动；guest 关机 → 销毁、退出码 0（DM-003，ADR-0040） 2026-12-26 补：登记被拒就不启动；被唤醒先注销再重新注册，回 EINVAL / EPERM / EBUSY 说明 VM 已被别的进程销毁（HSM 的 DESTROY 会结束登记），这时只放掉自己的设备与 RAM，不动这个 vmid，以 ESTALE 结束（[spec](../../superpowers/specs/2026-12-26-vm-event-after-destroy.md)） 2026-12-28 补：登记紧跟 VM_CREATE；START 之前也问一次归属；所有销毁都经过 `launch_stop`，按 VM 的实际状态暂停，销毁前再确认归属（[spec](../../superpowers/specs/2026-12-28-dm-foreign-lifecycle.md)） |
| virtio-blk 后端 | `devicemodel/hw/virtio_block.c` | `--vblk 镜像`（与 `--kernel` 一起），最多给两次（2026-12-31：guest 里是 vda、vdb，第二块的 ID 是 `hyper-vblk1`；两块盘各有自己的 worker、锁、请求槽、bounce buffer 和 eventfd，不共用任何状态；文件打开后 `flock`，已经是别的盘就回 EBUSY，同一个 DM、另一个 DM、另一条路径或硬链接都算，见 [spec](../../superpowers/specs/2026-12-31-dm-two-disks-two-nics.md)）。每块盘一个队列、文件后端；`preadv` / `pwritev` / `fdatasync` 在这块盘自己的 worker 线程里按提交顺序执行（仿 ACRN `block_if`，每块盘只有 1 个线程），完成后经 eventfd 交回 DM 主循环，主循环做 `vq_relchain` 和中断；~~设备复位先等 worker 空闲~~（2026-12-26 补：worker 只对 256 KiB 的 bounce buffer 做 I/O，在锁下、代际相符时才与 guest 内存互拷；复位与停队列换代后立即返回，状态字节由主循环写，见 [spec](../../superpowers/specs/2026-12-26-dm-loop-stall.md)）；worker 线程屏蔽全部信号（ADR-0040）；请求头先拷后验，读写不越过文件末尾；IN / OUT / FLUSH / GET_ID；提供 `INDIRECT_DESC`、`EVENT_IDX`（2026-12-15）。arm64 上 QueueNotify 走 ioeventfd、中断走 irqfd，vCPU 不再等文件 I/O；x86（virtio-pci）仍走 io_req（DM-008） |
| virtio-net 后端 | `devicemodel/hw/virtio_net.c` | `--vnet tap`（与 `--kernel` 一起）：Service VM 的 tap（`IFF_TAP | IFF_NO_PI | IFF_VNET_HDR`，头 12 字节）。发送 offload `CSUM`、`HOST_TSO4/6`：TX 把 DM 检查过的那份头拷贝连同帧交给 tap，只接受 guest 协商过的；TSO 帧要求带 NEEDS_CSUM、gso_size ≥ 8、不超过 64 KB。接收 offload `GUEST_CSUM`、`GUEST_TSO4/6`：协商完成时 `TUNSETOFFLOAD` 设成 guest 协商的那些，reset 时清零；RX 先取 guest 的缓冲链，tap 的头读进 DM 自己的副本，帧直接读进 guest 缓冲；guest 协商了 `GUEST_CSUM` 才把 tap 的头交给它（`num_buffers` = 1），否则给零头；头里要求未协商的 offload 时丢帧；帧比缓冲长时丢帧，缓冲留给下一帧。提供 `INDIRECT_DESC`、`EVENT_IDX`（2026-12-15，见[报告](../../reports/2026-12-15-virtio-ring-features.md)）；无 `MRG_RXBUF`（测过，TCG 下不划算，见[报告](../../reports/2026-12-15-virtio-net-mrgrx.md)）：guest 用 big-packets 缓冲（每个 19 个描述符），队列深度仍是 256。guest 没有接收缓冲时不读 tap（事件源停用；`vq_has_descs` 先写 avail_event 再看一次环），RX notify 时再启用（DM-009，2026-12-14 起两个方向都有 offload）。`--vnet tap,vhost`（DM-023，2026-12-14）：帧改由 Service VM 的 vhost-net 搬，DM 在 DRIVER_OK（且已 FEATURES_OK）时把两个环、VM 的 RAM（唯一的内存段）、HSM 的两个 ioeventfd（kick）和 tap 交给它；DM 只等 call eventfd，置 ISR 后写 irqfd，reset 时收回环；vhost 有 `MRG_RXBUF`、`INDIRECT_DESC`、`EVENT_IDX` 时设备各自加报。vhost 启动失败时（net 和 vsock 都一样），设备置 `DEVICE_NEEDS_RESET`，并发一次配置变更中断（`virtio_needs_reset`，`core/virtio.c`，2026-12-14）；之后 guest 写非 0 的 status 不再交给后端，要等它写 0 复位。guest 的 TX 头此时只经 Service VM 内核检查，见[报告](../../reports/2026-12-14-virtio-net-vhost.md)。vhost 的公共部分在 `devicemodel/hw/vhost.c`（2026-12-14）。x86（2026-12-16）：经 virtio-pci 挂在 slot 3、GSI 19，doorbell 走 ioeventfd、INTx 走 LEVEL irqfd，用户态 tap 后端，`,vhost` 也可用：vhost 用 doorbell 的 ioeventfd 当 kick（`pci_kick_fd`），call 仍经 DM 置 ISR、拉 INTx，见[报告](../../reports/2026-12-16-x86-virtio-net.md)与 [vhost 报告](../../reports/2026-12-16-x86-vhost-net.md)。 |
| virtio-vsock 后端 | `devicemodel/hw/virtio_vsock.c`、`devicemodel/hw/vhost.c` | `--vsock CID`（与 `--kernel` 一起，需 ioeventfd；2026-12-22 起 x86 的 virtio-pci 上也可用，见 [spec](../../superpowers/specs/2026-12-22-x86-vsock.md)）：设备 ID 19，三个队列。rx、tx 交给 Service VM 的 vhost-vsock（init 时 `SET_GUEST_CID`，DRIVER_OK 时下发环后 `SET_RUNNING 1`，reset 时先 `SET_RUNNING 0` 再收回环）；event 队列留在 DM，从不发事件。CID 须在 3 … 0xFFFFFFFE 之间且未被别的 VM 占用。VM 与 Service VM（CID 2）用 `AF_VSOCK` 通信。见[报告](../../reports/2026-12-14-virtio-vsock-vhost.md)。 |
| virtio-rnd 后端 | `devicemodel/hw/virtio_rnd.c` | `--vrnd`（与 `--kernel` 一起）：移植自 ACRN；一个队列，创建 VM 之前先等内核随机数有种子（`virtio_rnd_open`），之后在 `qnotify` 里同步 `readv` Service VM 的 `/dev/urandom`，used 长度为实际读到的字节；含设备只读段的链整条拒绝（DM-019） |
| vRTC | `devicemodel/hw/pl031.c` | arm64 `--kernel` 启动的 VM 总有：PL031 在 `0x0901_0000`，RTCDR = 宿主 `CLOCK_REALTIME` 秒 + RTCLR 写入的 offset（按 DM 进程即按 VM，跨 guest 重启保留）；无闹钟中断；只认 32 位对齐访问，其余读 0 写丢弃（DM-015/ARM） |
| xHCI 主控制器 | `devicemodel/hw/xhci.c` | `--vusb`（与 `--kernel` 一起）：DM PCI 总线上 ivshmem 之后的第一个空槽，`1b36:000d`，class `0c0330`（2026-12-14）。BAR0 是全部寄存器，中断是 BAR2 里的 1 个 MSI-X 向量（x86 在 2026-12-22 之前用 INTx，见 [spec](../../superpowers/specs/2026-12-22-x86-dm-msix.md)）。4 个根端口（1–2 为 USB 2.0，3–4 为 USB 3.0，由两个 Supported Protocol 能力描述），8 个 slot，1 个中断器，事件环 1 段。门铃写在 MMIO 处理里同步跑完命令环和传输环（设备的 `wake` 从 DM 主循环跑传输环）：slot 和端点命令（状态先写回 guest 的输出上下文，再发事件），EP0 的 Setup / Data / Status TD，其它端点由 Normal TRB 组成的 TD（CH 位串起，至多 2064 个 TRB、1 MiB；多 TRB 的 TD 收集进控制器的 bounce 缓冲区，一次交给设备，IN 数据再散回，短包事件按 Linux 计算 `actual_length` 的方式报），端口复位~~立即完成~~（2026-12-26 补：等端口上的设备复位完成，见 [spec](../../superpowers/specs/2026-12-26-dm-usb-port-reset.md)）。guest 内存越界、段表不合规或事件环满时置 HSE 停机。退出时打印命令、事件、中断计数。见[控制器报告](../../reports/2026-12-14-usb-xhci-controller.md)。2026-12-26 补：HCRST 先清 R/S，复位时回收到的已完成传输不再结束任何 TD；Guest 重启时 DM 对它做一次 HCRST（`vdev_reset`），usbfs 上在途的请求丢弃，借出设备和 tablet 仍连在原端口（[spec](../../superpowers/specs/2026-12-26-dm-pci-input-fuzz.md)）。 |
| USB 设备与 tablet | `devicemodel/include/usb_dev.h`、`devicemodel/hw/usb_tablet.c` | 根端口上的设备是一张 `usb_dev_ops` 表（`request` 处理 EP0 控制请求，`data` 处理其它端点，`-EAGAIN` 表示 NAK），仿 ACRN `usb_devemu`；`xhci_attach` 在 guest 运行前挂上。设备有数据时调 `wake`（`xhci_attach` 填入），控制器重跑该设备 Running 端点的传输环。`--vusb-tablet EVDEV` 在端口 1 挂一个高速 HID tablet（仿 ACRN `usb_mouse.c`，`FB5D:0001`，3 键、X/Y 绝对坐标、滚轮），VM 里由 usbhid 和 hid-generic 驱动；输入来自 Service VM 的 EVDEV（打开、抓取同 `--vinput`），坐标按 evdev 范围缩放到 0..0x7fff，`SYN_REPORT` 后状态变了才生成报告，只留一个待发报告（2026-12-14）。`--vusb-pt USBFS` 经 usbdevfs 把 Service VM 的一个 USB 设备挂到同速度组里第一个空闲的端口（`xhci_attach_free`：低速、全速、高速在 1、2 号，SuperSpeed 在 3、4 号；最多给 3 个 `--vusb-pt`，没有空端口时 DM 报错退出；同一端口的设备不借两次，2026-12-14）：接管当前配置的接口；控制传输~~同步~~发给设备（`SET_ADDRESS` 不下发，`SET_CONFIGURATION` 只认现有配置；2026-12-26 补：普通控制请求改为 EP0 的控制 URB，填在端点 0x80，`request` 返回 `-EAGAIN` 直到完成，超时由 guest 决定；`SET_INTERFACE`、`CLEAR_HALT` 仍是 usbfs 同步调用，所有借出设备合计每轮主循环至多一次，见 [spec](../../superpowers/specs/2026-12-26-dm-usb-control-async.md)）；bulk 和 interrupt 每端点一个异步 URB，完成后唤醒；可选的 `cancel` 回调在 guest 停止、丢弃端点或复位时放弃在途 URB；不支持等时（2026-12-14）。设备从 Service VM 拔出时，usbfs 答 `ENODEV`，usb_pt 经 `usb_dev` 的 `detach` 钩子通知控制器：端口清空（CCS、PED 清零，RxDetect），发一个 Port Status Change Event；slot 留到 guest 发 Disable Slot，其间的 TD 以 USB Transaction Error 完成（2026-12-14）。同一物理端口上插回的设备经内核 uevent（netlink）被认出，重新借出，经 `attach` 钩子回到它离开的 VM2 端口（2026-12-14）。按 usbfs 节点借出的设备只借回它自己：插回时先比较 idVendor、idProduct、bcdDevice 和端口的 sysfs serial，不同就不借，设备留在 Service VM，DM 打印 `back as another device, not lent`；按端口路径借出时不比较（2026-12-14）。按节点借出的设备换一个物理端口插回也借回：uevent 的 `PRODUCT` 与身份相同、新端口没被别的借出设备占着、速度类别相同时才打开比较，借回后它的端口改成新端口，DM 打印 `now on`；按端口路径借出的设备只看自己的端口（2026-12-14）。`--vusb-pt` 也接受端口路径（sysfs 名，如 `2-2`）：端口空着时 DM 照样启动，VM2 的端口保持空，设备插上后经 uevent 借出并接上（2026-12-14）。DM 正常退出时（`atexit`），借出的设备先释放全部接口、再逐个 `USBDEVFS_CONNECT`，回到 Service VM 驱动手里（2026-12-14）。DM 被 SIGKILL 或崩溃时，第一次借出时 fork 的 keeper 进程（经管道记下每个借出设备的 usbfs 节点和接口号）等 DM 的认领消失后逐个 `USBDEVFS_CONNECT`；guest 内存标 `MADV_DONTFORK`，keeper 不复制它（2026-12-14）。Service VM 的 U 盘直通后，VM2 的 usb-storage 和 sd 可以读写（2026-12-14）。2026-12-26 补：guest 的每次端口复位（PORTSC.PR）都经 `usb_dev_ops.reset` 复位端口上的设备：借出设备先丢弃 URB、释放接口，再 `USBDEVFS_RESET`、`DISCONNECT_CLAIM` 取回，算作每轮一次的同步调用，等待时 PR 保持 1；tablet 回到配置 0（[spec](../../superpowers/specs/2026-12-26-dm-usb-port-reset.md)）。见[报告](../../reports/2026-12-14-usb-tablet.md)、[evdev 报告](../../reports/2026-12-14-usb-tablet-evdev.md)、[直通报告](../../reports/2026-12-14-usb-passthrough.md)、[拔出报告](../../reports/2026-12-14-usb-pt-unplug.md)、[归还报告](../../reports/2026-12-14-usb-pt-rebind.md)、[插回报告](../../reports/2026-12-14-usb-pt-replug.md)、[端口路径报告](../../reports/2026-12-14-usb-pt-port.md)、[多设备报告](../../reports/2026-12-14-usb-pt-multi.md)、[身份报告](../../reports/2026-12-14-usb-pt-ident.md)、[换口报告](../../reports/2026-12-14-usb-pt-follow.md)、[keeper 报告](../../reports/2026-12-14-usb-pt-keeper.md)、[链式 TD 报告](../../reports/2026-12-14-usb-chained-td.md)。 |
| 事件源表 | `devicemodel/core/dm.c` `dm_add_fd` | `dm_run` 的 `ppoll` 除 HSM fd 与 eventfd 外还等至多 ~~17~~ 20 个设备 fd（2026-12-26 补：含 virtio 核心的“下一轮再服务”eventfd；同日补：它移到 `devicemodel/core/dm_later.c`，virtio 的队列与 usb_pt 的同步调用共用，总数仍 20，见 [spec](../../superpowers/specs/2026-12-26-dm-usb-control-async.md)）（2026-12-26 补：~~20~~ 21，virtio-i2c worker 的完成 eventfd 多占一个，见 [spec](../../superpowers/specs/2026-12-26-dm-loop-stall.md)）（2026-12-31 补：~~21~~ 23，第二块盘的 ioeventfd 和完成 eventfd，见 [spec](../../superpowers/specs/2026-12-31-dm-two-disks-two-nics.md)）（ACRN `mevent` 的最小形态，跑在主循环线程里；virtio-blk 的 worker 线程经 eventfd 源交回结果）；每个源有自己要等的事件，`dm_add_fd` 等 POLLIN，`dm_add_fd_ev` 可指定（usbfs 的完成是 POLLOUT） |
| 中断线表 | `devicemodel/core/irq.c` | 每 VM 一张，段 97 起 32 条，一线一 virtio-mmio 槽；静态 VM 的固定线 `irq_reserve`，DM 拉起的 VM `irq_alloc`（DM-005） |
| guest 布局与设备树 | `devicemodel/arch/arm64/guest_layout.h`、`fdt.c` | DM 拉起的 ARM guest 的 IPA 布局；FDT Builder，psci / cpus / timer / GIC 从 Service VM 的 `/sys/firmware/fdt` 派生（带边界检查的只读遍历器，白名单），其余节点由布局生成，与 `guest/arm64/qemu_virt.dts`（`HV_VM=2`）相同，memory 节点是 DM 给的 RAM；与 `vm_configs[2]`、`board.h`、DTS 的一致性由 host 测试守住（ADR-0039，DM-014/ARM） |
| 主循环 | `devicemodel/core/dm.c`、`main.c` | 主循环单线程取请求、分发、交还（另有 每块 virtio-blk 盘的一个 I/O worker 线程，只做文件 I/O；2026-12-26 补：virtio-i2c 也有一个，只做 `I2C_RDWR`。卡在 D 状态的 worker 不挡 VM 的销毁，但进程退出要等它返回，见 [spec](../../superpowers/specs/2026-12-26-dm-loop-stall.md)）；信号停止时先服务完欠着的请求 |
| 区间表 | `devicemodel/core/mem.c` | ACRN `register_mem`/`emulate_mem`；整段访问落在区间内才分发，否则空总线 |
| PCI 核心 | `devicemodel/core/pci_core.c`、`hw/hostbridge.c` | ACRN `pci_core.h` 的子集：总线 0 的配置空间读写（头部只读、状态写 1 清除）、内存 BAR 的分配 / 大小探测 / 移动，按命令寄存器的解码位登记进区间表；hostbridge 0x1275:0x1275。~~尚未链进 `hyper-dm`，由 DM-012/AMD 接上（DM-012/通用）~~（2026-12-26 补：早已链进 `hyper-dm`）。2026-12-26 补：Guest 重启时 `pci_reset_all` 把总线恢复成 `pci_vm_created` 记下的状态：先调各设备可选的 `vdev_reset` 并把全部 BAR 移出区间表，再恢复配置空间、BAR、MSI-X 与 INTx 线状态，最后再调 `vdev_vm_created`（[spec](../../superpowers/specs/2026-12-26-dm-pci-input-fuzz.md)） |
| virtio 核心 | `devicemodel/core/virtio.c`、`devicemodel/core/virtio_vq.c` | 状态、feature 协商、队列启用；split ring（移植自 ACRN，补 arm64 屏障；间接描述符看已协商的 feature）。`EVENT_IDX` 的设备一侧：`vq_has_descs` 见环空时写 avail_event = `last_avail`，seq_cst 屏障后再读一次 `avail->idx`；FEATURES_OK 时提供了 ring feature 的设备打印 `<name>: ring features indirect_desc N event_idx N`。2026-12-26 补：环指针只在队列使能期间有效；QueueReady 0 经 `virtio_vq_disable` 先调后端的 `qstop`，再清空环指针，之后不再读写这个环，等同于这个队列复位（blk 收回未开始的请求、只等正在执行的那个，gpio 丢弃持有的缓冲）；走 vhost 的 net 和 vsock 从 vhost 收回环，驱动重新使能队列并写 status 后 vhost 再启动。使能时检查环的对齐。一个队列每轮主循环最多服务一个环的量（qsize 条链），剩下的由一个 eventfd 源（DM 启动时加入）安排到下一轮；virtio-rnd 每条链最多填 4 KiB（[spec](../../superpowers/specs/2026-12-26-dm-guest-input-fuzz.md)） |
| virtio-mmio | `devicemodel/hw/virtio_mmio.c` | v2 寄存器组；配置空间访问先校验再交后端。后端经传输接缝 `virtio_attach`（`virtio.h`）注册，arm64 的 DM 只链接这一个传输层；x86 链接 virtio-pci（DM-006/AMD） |
| virtio-console | `devicemodel/hw/virtio_console.c` | 单端口，回环；`--vcon` 挂在 VM1 的第二个 virtio-mmio 槽 |
| guest 内存 | `vmmapi.c` `vm_setup_memory` | 静态 VM：经 HSM `mmap` 对端 RAM 窗口（ADR-0036）；DM 拉起的 VM：私有匿名 `mmap` 后 `SET_MEMSEG`，HSM 固定这些页直到 `VM_DESTROY` 成功（ADR-0038）；`paddr_guest2host` 线性换算 |

设计与评审记录：DM-001、DM-010、DM-006/通用、DM-006/ARM 各自的 spec 与报告（`docs/superpowers/specs/`、
`docs/reports/` 中 2026-12-01 的 `dm*` 文件）。

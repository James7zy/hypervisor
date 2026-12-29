# 直通设备的 DMA 隔离：通用层管“设备归谁”，arch 管 IOMMU 表

> **Status:** Accepted（架构师，2026-12-02）。**归属:** HV-028/通用（[H-222](https://linear.app/jamestam/issue/H-222)），批次 AMD-Passthrough。
> **前提:** [[0015-arch-boundary-core-vs-arch]]（编译期钩子，无弱符号默认）、[[0032-multi-arch-targets-and-selection]]（三架构、编译期选择）、[[0037-vm-lifecycle-state-machine]]（destroy 路径）。
> 后端：HV-028/AMD（AMD-Vi，本批）、HV-028/ARM（SMMUv3，HV-Extended）、Intel-Passthrough（VT-d，移植 ACRN）。

把一个能做 DMA 的设备直通给 VM，等于把一支能写任意物理地址的笔交给 guest。CPU 的二级页表管不住它：
设备的访问不经过 CPU，只能靠 IOMMU 按请求方（x86 的 BDF、arm64 的 StreamID）查自己的表。三种 IOMMU 的表格式、
失效命令、故障上报各不相同，但“哪个设备归哪个 VM、能碰哪些内存、VM 销毁时设备怎么办”在三家完全一样。
这一部分要在通用层写一次，各 arch 只写硬件。

**Decision:**

* 通用层 `common/mm/iommu.c` 维护“请求方 → VM”表。设备只有两种状态：分给一个 VM，或被挡住。
* VM 的第一个设备到来时，通用层把该 VM 配置的 RAM 窗口（`mem_base` → `ram_pa`，`mem_size`）读写映射进它的域，然后接上设备。
* 释放时先断设备、再在最后一个设备离开时清空域；`vm_destroy` 释放这个 VM 的全部设备。
* 没有 IOMMU 时 `iommu_assign` 一律拒绝，不做 bounce buffer。
* arch 只提供 5 个编译期钩子：`iommu_arch_present / map / unmap_all / attach / detach`，加一个上报入口 `iommu_fault`。

```mermaid
sequenceDiagram
    participant C as 静态配置 / 将来的 DM
    participant I as iommu.c（通用）
    participant A as iommu_arch_*（AMD-Vi / SMMUv3 / VT-d）
    participant L as vm_destroy
    C->>I: iommu_assign(VM1, dev)
    I->>A: present? 否则 -1
    I->>A: map(VM1, mem_base → ram_pa, mem_size)（VM1 的第一个设备）
    I->>A: attach(VM1, dev)（返回时已生效）
    Note over A: 设备 DMA 越界 → 硬件拦截
    A->>I: iommu_fault(dev, addr, write)
    I-->>I: 打印设备、所属 VM、地址；VM 继续跑
    L->>I: iommu_vm_release(VM1)
    I->>A: detach(dev)：先挡住设备
    I->>A: unmap_all(VM1)：再清空域
```

## 三家怎么接

| 钩子 | SMMUv3（HV-028/ARM） | AMD-Vi（HV-028/AMD） | VT-d（Intel-Passthrough，移植 ACRN） |
|---|---|---|---|
| `present` | IORT / 设备树找到 SMMU；启用前 STE 全部为 abort（`GBPA.ABORT` 先置上并等它生效，等不到就不启用） | IVRS 找到 IOMMU；启用前每个 DTE 都写成挡住（`V` = 0 的 DTE 不翻译，设备能碰全部内存） | DMAR 找到 DRHD；启用翻译，上下文表项默认 `P` = 0（`init_iommu`） |
| 域 | 每个 VM 一份 Stage-2 表，一个 S2VMID | 每个 VM 一份 I/O 页表（v1 格式），一个域 ID | 每个 VM 一份二级页表，一个域 ID（`create_iommu_domain`） |
| `map` / `unmap_all` | 填 / 拆 Stage-2 表，`CMD_TLBI_S12_VMALL` | 填 / 拆 I/O 页表，`INVALIDATE_IOMMU_PAGES` + `COMPLETION_WAIT` | 填 / 拆二级页表，IOTLB 失效 |
| `attach` | STE：先写字 1–7，`CMD_CFGI_STE` + `CMD_SYNC`；再写字 0（`Config` = S2 only），`CMD_CFGI_STE` + `CMD_SYNC` | DTE：`V` = `TV` = 1，`Mode`（页表级数）、页表根、`DomainID`、IR = IW = 1；`INVALIDATE_DEVTAB_ENTRY` + `COMPLETION_WAIT` | 上下文表项指向域（`move_pt_device`），上下文缓存失效 |
| `detach` / 默认 | STE：`Config` = abort，`CMD_CFGI_STE` + `CMD_SYNC` | DTE：`V` = `TV` = 1、`Mode` = 0、IR = IW = 0（挡住，同 Linux `clear_dte_entry`），失效同上 | 上下文表项 `P` = 0，上下文缓存与 IOTLB 失效 |
| 故障 | event 队列 `F_TRANSLATION` / `F_PERMISSION` | 事件日志 `IO_PAGE_FAULT` | fault 记录寄存器 |

## Considered Options

- **通用层管归属与顺序，arch 管表（选用）**：Bridge（ADR-0015 的编译期钩子），与 `ptdev.c` / `vm_arch_ptdev_*` 同一模式。归属唯一、
  “先 map 再 attach / 先 detach 再 unmap”、destroy 时释放这三条规则在 host-test 里一次验证，三个后端照着实现就不会各自漏。
- **域直接复用 CPU 的二级页表**（ACRN 的 VT-d 用 EPT 当二级页表；SMMUv3 也能共用 Stage-2 格式）：不用。AMD-Vi 的 v1 页表格式和 NPT 不同，
  做不到；更关键的是 CPU 二级页表里还有 io_req 页、授权的设备窗口、APIC 页（ARM 还有 Service VM 的对端 RAM 窗口，ADR-0036），
  设备不能碰这些。各自建表的代价是同一段 RAM 有两份表项，换来域里只有 RAM。
- **arch 自己维护设备表**（bao 的 `iommu_arch_vm_add_device` 一类）：不用。归属检查和销毁时的释放会在三个后端各写一遍。
- **运行期 ops 表**（Strategy）：不用。ADR-0032 定了编译期选择，一个镜像只有一种 IOMMU。

## Consequences

- 直通有 DMA 的设备，前提是 `iommu_assign` 成功；BAR 映射与中断直通（HV-027、HV-019）在它之后做。没有 DMA 的设备
  （例如 ARM 的 PL061）不经过这里，由 HV-027 的配置标明。
- `iommu_arch_present()` 的含义是“已启用，并且没有接上的请求方一律被挡住”。三家启用后的默认都是不翻译（设备能碰全部内存），
  所以后端必须在启用前把默认改成挡住。`iommu_arch_attach` 失败时设备仍被挡住，通用层因此不回滚其他设备。
- 调用 `iommu_assign` 时持 `vm_lc_lock(m)`，`m` 不是 EMPTY；锁序是“生命周期锁 → 设备表锁”，与 `vm_destroy` 一致。
- 域只含**静态** VM 的配置 RAM，`iommu_assign` 拒绝 post-launched VM：它的 RAM 由 Service VM 经 `HC_VM_MEM_REGION` 提供（ADR-0038），
  `ram_pa` 不是它的后备内存。本批只直通静态 VM 的设备。
  DM 驱动的直通（原 XL-006 的“DM/HSM 声明 DMA 需求”）建票时，在 MEM_REGION 路径上同步域，记录用 HV-046/通用 的 `vm_memmap`；
  代码里以 `shortcut:` 注释标出。
- `vm_destroy` 先挡住设备再让 VM 的 RAM 可被他人使用。被销毁后重建的静态 VM 会在 `vm_arch_create` 里重新拿回设备（x86，见下方修订），但设备本身没有被复位：旧实例还在路上的 DMA 可能到达新实例，影响只在本 VM 内（FLR 未做，HV-027/AMD 记为已知缺口）。
  `vm_reset` 不动设备：旧 guest 发起、还在路上的 DMA 可能写进重启后的镜像，影响只在本 VM 内。复位时对设备做 FLR 是已知缺口（见 HV-027/AMD spec）。
  2026-12-26 补：~~影响只在本 VM 内~~对运行期分配的 function 与借出的 VF 不成立：deassign 或销毁后它们可以给另一个 VM，新 VM 的驱动一打开总线主控，设备就按旧环读写新 VM 的 RAM。
  现在 `pci_vdev_quiesce` 在关总线主控之后、`iommu_release` 之前对 function 做 FLR（PCIe，否则 AF）；复位不了的记为欠复位，不给别的 VM。见[直通设备复位](../superpowers/specs/2026-12-26-pt-device-reset-on-reboot.md)。
  **接受的风险**（同日决定）：两种复位都没有的 function 只静默，照常可以分配给别的 VM（同 Linux vfio），旧 guest 留在设备里的 DMA 仍会到达下一个 VM，hypervisor 打印一行。
  升级路径：有这样的设备在 VM 之间换主时，加 PM 复位（D3hot → D0，`No_Soft_Reset` 为 0 时），或改为显式选择才可分配（`pci_vdev.c` 的 `ponytail:` 注释）。
- `iommu_fault` 不在钩子里调用（钩子持表锁）。HV-027/AMD 之后，guest 能编程自己的设备，可以故意让它不停地出故障，所以 `iommu_fault` 只打印前 8 次，之后每 1024 次打印一行并带上总数；否则串口和 `print_lock` 会被占住，拖住所有 pCPU。AMD-Vi 的其他事件也一样处理。（2026-12-24 补：这份额度原来是全系统共用的，一个设备能掩盖其他设备的故障；改为每个请求者、每种报告各自计数，只在换 VM 归属时清零，从未分配的请求者共用一个计数，见[报告](../reports/2026-12-24-iommu-fault-throttle.md)。）
- **隔离组不检查**：多功能设备的兄弟功能、没有 ACS 的交换机后面的设备之间可以点对点 DMA，不经过 IOMMU。把它们分给不同 VM 会破坏隔离。测试平台没有这种拓扑；真机直通开始之前，要在 XL-022 的扫描里记录拓扑并检查。
  > **2026-12-10 修订（HV-064（Jira HV-276），ARM）**：arm64 开始检查交换机这一半。扫描打开下行端口的 ACS 隔离位；只要 Root Port
  > 子树里有一个下行端口没有 ACS，整个子树就是一个组。`iommu_assign_group` 拒绝组里已有别的 VM 的设备，`pt_check` 拒绝组里有被 VM
  > 直接访问（`dev_win`）的设备。多功能设备的兄弟功能仍不检查。见
  > [spec](../superpowers/specs/2026-12-10-hv064-arm-switch-pt.md)。
  > **2026-12-16 修订（x86，AMD-Vi）**：x86 的直通要求功能自己单独成组（`pci_pt_group` 的 lo == hi），否则 `ETOPO`：交换机后面的功能
  > 拒绝，不按组分配（shortcut，等 x86 板子把设备放在交换机后面再做）。x86 的扫描读不到 ACS（`pci_scan(false)`，CF8 够不到扩展配置空间），
  > 所以今天任何交换机后面的功能都被拒绝；要支持带 ACS 的交换机先要有 ECAM。root port 直接下挂的功能可以直通。见
  > [报告](../reports/2026-12-16-amd-bridge-pt.md)。
  > **2026-12-20 修订（x86 ECAM）**：x86 经 MCFG 的 ECAM 读到扩展配置空间，扫描像 arm64 一样打开并记下下行端口的 ACS。
  > 每个下行端口都有 ACS 的交换机后面的功能自己单独成组，可以直通；有一个下行端口缺 ACS 时仍拒绝，x86 仍不按组分配。
  > 只有 host 测试（QEMU 9.2 的下行端口没有 ACS）。见 [报告](../reports/2026-12-16-x86-ecam.md)。
- 表 8 项、线性扫描，与 `ptdev` 相同的取舍；一块板直通的设备多了再按请求方编号索引。
- 不启用 ATS / PRI / PASID：设备不自带地址缓存，所以不需要设备侧 IOTLB 失效（AMD-Vi 的 `INVALIDATE_IOTLB_PAGES`）。以后启用 ATS 时，
  `unmap_all` 与 `detach` 要加上它。
- arm64 与 x86 的 stub 都报告“没有 IOMMU”，所以在各自后端落地之前，任何直通请求都被拒绝。

## 2026-12-02 修订：AMD-Vi 落地（HV-028/AMD）

- **谁调用 `iommu_assign`**：x86 的静态 VM 由 `vm_arch_create` 的最后一步调用（common 的 `x86_vm_pt_assign`），参数取自 `vm_config_arch.pt`。
  失败时先 `iommu_vm_release`，再销毁这个 VM，VM 不启动。此时 VM 还处在 EMPTY，因为它正在被创建，所以 `iommu.h` 的前置条件加上“或在它的
  `vm_arch_create` 里”。ARM 的调用点由 HV-027/ARM 决定。
- **分给 VM 的设备不能发 MSI**：如果不加限制，guest 可以让设备对 0xFEExxxxx 做 DMA 写，把任意中断发给任意 pCPU。发 NMI，或者发一个
  hypervisor 没有处理的向量，都会让整台主机停机。所以已接上的 DTE 设 IV = 1、IntCtl = 00b、各 pass 位为 0：这个设备的 MSI 一律被目标中止。
  被挡住的 DTE 保持 IV = 0：真机上 I/O APIC 和 HPET 的中断经由它们自己的请求方 ID 送达，不能被挡掉。本批只直通 INTx（HV-019/AMD，
  经 I/O APIC），所以不受影响。要直通 MSI，必须先做中断重映射（不在本批范围）。QEMU 只有在 `intremap=on` 时才会检查 IV，所以 gate 验证不到这一条。
  **VT-d（2026-12-04 修订，[HV-028/Intel-IR spec](../superpowers/specs/2026-12-04-hv028-intel-ir-design.md)）**：VT-d 上对 0xFEExxxxx 的写不经
  二级页表，靠中断重映射拦住。VT-d 后端开启 IR 并清 CFI（兼容格式中断被挡）；IRT 里只有 I/O APIC 引脚的 IRTE，每个都校验 I/O APIC 的源 ID。
  所以已接上设备的 MSI 不论哪种格式都被挡，并作为 fault 上报，满足这一条。没有 IR 的 VT-d 单元整体不启用。HV-028/Intel 首版
  （[spec](../superpowers/specs/2026-12-04-hv028-intel-design.md) D7）没有 IR 时的缺口已关闭。QEMU 9.2 不实现 CFI，兼容格式被挡只在真机上成立。
- **别名**：传统 PCI 桥（以及 PCIe 转 PCI 桥）后面的设备，DMA 用的是桥的请求方 ID。只要别名 ID 没有分给任何 VM，这样的设备 DMA 会被挡住，
  功能上失败，但隔离不会被破坏。只有当同一个传统桥后面的两个设备分给不同 VM 时，它们才会共用一个域。本批不检查这种情况：测试平台只有 PCIe
  root port，没有传统桥。真机上开始直通桥后设备之前，需要在 XL-022 的扫描里记录父桥。
- **QEMU 的差异**（[调试记录](../debug/2026-12-02-qemu-amd-iommu-pt.md)）：
  - `amd-iommu` 默认 `pt=on`，设备 DMA 根本不经过翻译，所以测试要加 `pt=off`；
  - 下一级表项为 0 时只拦截、不记事件，所以 gate 只能验证“被挡住”（内存没被改），验证不到 `IO_PAGE_FAULT` 的上报；
  - 事件里 RW 标志的位置与规范不同。

## 2026-12-03 修订：SMMUv3 落地（HV-028/ARM）

实现在 `arch/arm64/iommu/smmuv3.c`，格式（STE、队列指针、event、ID 寄存器检查）在 `smmuv3_tbl.c`，可在 host 上测。[spec](../superpowers/specs/2026-12-03-hv028-arm-smmuv3-design.md)。
与上面“三家怎么接”一表不同或补充的地方：

- **怎么找到 SMMU**：不读 IORT / 设备树，而是编译期选项 `CONFIG_ARM_SMMUV3` 加板级常量 `BOARD_SMMUV3_BASE`，与本工程其他板级设备一样静态描述。
  原因是 QEMU 以 ELF 启动 hypervisor 时不提供设备树：virt 的 DTB 约 1 MB，放不进 RAM 起点到镜像（`0x40080000`）之间的 512 KB，QEMU 就不放了；
  而 SMMU 不存在时访问它的寄存器会触发外部中止，没法探测。所以打开这个选项的构建，必须跑在有 SMMU 的机器上（QEMU 加 `iommu=smmuv3`）。
  设备树解析建票时（RK3588 或 UEFI 启动），这里改成从设备树取。
- **ID 寄存器不满足就不用**：缺 Stage 2、不是 AArch64 小端表、没有 4 KB 粒度、输出不足 40 位、不是一致性访问（否则每次写表都要做缓存维护），
  或者表和队列的大小 / 位置是固定的，这几种情况都会打印原因，SMMU 原样不动，`iommu_arch_present()` 为 false，所有直通被拒绝。行为与没有 SMMU 时相同。
- **流表只有 256 项**（总线 0）：StreamID ≥ 256 的设备由 SMMU 自己按 `C_BAD_STREAMID` 终止，仍然是被挡住；`attach` 对它返回 -1。
  直通根端口后面的设备时，改用两级流表。
- **调用点**：`vm_arch_create` 按 `vm_config_arch.pt_sid[]` 调 `iommu_assign`，与 x86 的 `pt[].bdf` 对应。失败时先 `iommu_vm_release`，再释放中断直通、销毁 Stage-2，VM 不启动。
  ARM 没有配置空间模拟（HV-027/ARM），所以测试 profile 直接把设备的 ECAM 页和 BAR 当作设备窗口给 guest。这只是测试用的配置，不是直通的设计。
- **MSI**：域里只有 RAM，ITS 的门铃不在其中，所以设备发出的 MSI 写应当被 Stage 2 挡住（按规范推断；QEMU 上没有验证，测试用的 edu 不发 MSI）。直通 MSI 时，需要把门铃映射进域，或者做中断重映射。
- **QEMU 的表现**：9.2 的 virt 默认给 SMMU `stage=nested`，所以有 Stage 2；9.1 及以前的机器类型只有 Stage 1，正好用来验证“拒绝”这条路径。
  `STE.S2R` = 1 时，Stage-2 的翻译故障会写进 event 队列（地址是 DMA 地址，RnW 位与规范一致），所以 gate 能同时验证“被挡住”和“被上报”，这一点比 AMD-Vi 强。
  QEMU 只在第一次 DMA 时才读取并缓存 STE，所以漏发 `CMD_CFGI_STE` 在 QEMU 上看不出来。

## 2026-12-05 修订：AMD-Vi 释放的设备照样挡 MSI（ADR-0044 关卡②条件①）

- `iommu_arch_detach` 写 `amdvi_dte_released()`：DMA 照“三家怎么接”表里的 `detach` 挡住，另置 `IV` = 1、`IntCtl` = 00b，与 attach 一致，
  四个 qword 全写，失效命令不变。启动时的默认表项仍是 `IV` = 0：I/O APIC、HPET、IOMMU 自己和从没分给 VM 的设备，中断照常送达。
  上表 AMD-Vi 一格的“detach / 默认”因此不再相同。旧代码其实没有漏（detach 只写 qword 0、1，attach 的 `IV` = 1 留在 qword 2），
  只是碰巧；ADR-0044 的 /AMD 在 qword 2 放 IRT 指针后就不成立了（[调试记录](../debug/2026-12-05-amdvi-detach-iv.md)）。
- 更正上文“QEMU 只有在 `intremap=on` 时才会检查 IV”：`pt=off` 时 QEMU 对设备的每个 MSI 都读 DTE，`IV` = 1 即丢弃。
  pt 场景据此验证“被释放的设备发不出 MSI”。

## 2026-12-05 修订：AMD-Vi 的 MSI 经重映射送达（ADR-0044 /AMD）

- 上文“分给 VM 的设备不能发 MSI”在 AMD-Vi 上改为“**只能经 hypervisor 填的重映射项送达本 VM**”。attach 的 DTE 从 `IV` = 1、`IntCtl` = 00b
  改为 `IV` = 1、`IntCtl` = 10b、指向本设备的中断重映射表（2048 项，`IntTabLen` = 1011b，覆盖 `data[10:0]` 的全部下标）。表初始全零，
  任何消息都被目标中止，直到 guest 打开 MSI、hypervisor 为那一个向量写 IRTE（主机向量、目标 pCPU 由 hypervisor 定）。设备只能索引自己的表，
  所以伪造的 MSI 至多送到本 VM 已绑定的向量。NMI / INIT / ExtINT / LINT 的 pass 位仍为 0。
- 释放规则不变：detach 写 `IV` = 1、`IntCtl` = 00b、没有表，再 `INVALIDATE_DEVTAB_ENTRY` + `INVALIDATE_INTERRUPT_TABLE`，之后把表清零归还。
- 命令环多了一个使用者（`ptdev_lock` 下的 `x86_iommu_msi`），`amd_iommu.c` 加一把叶子锁；锁序 `iommu_lock` → 叶子、`ptdev_lock` → 叶子。
- VT-d 不变（`x86_iommu_msi` 是拒绝的桩，直通 MSI 仍被挡），由 /Intel 子票改（见下一节）。QEMU 上能验证与不能验证的见
  [调试记录](../debug/2026-12-05-amdvi-msi-remap.md) 与 [spec](../superpowers/specs/2026-12-05-hv061-amd-design.md)。

## 2026-12-05 修订：VT-d 的 MSI 经重映射送达（ADR-0044 /Intel）

- 上文 VT-d 一段的“IRT 里只有 I/O APIC 引脚的 IRTE”改为：引脚 0–23 照旧；guest 打开一个 MSI 向量时，hypervisor 为它的槽 k 写 IRTE 24 + k
  （`SVT` = 01、`SID` = 设备 BDF、主机向量与目标 pCPU 由 hypervisor 定），解绑时 P = 0 并失效。“已接上设备的 MSI 被挡”因此变为
  “**只能经 hypervisor 填的、校验本设备 BDF 的 IRTE 送达本 VM**”；别的句柄（引脚的、空的、越过 87 的）照旧被挡并记 fault。CFI 仍为 0。
- 详见 [/Intel spec](../superpowers/specs/2026-12-05-hv061-intel-design.md)。

## 2026-12-05 修订：DM 拉起的 VM 的域跟着 Stage-2 走

[spec](../superpowers/specs/2026-12-05-hv037c-pt-dma-intx-design.md)。取代 HV-037 的 D4 `shortcut:`（post-launched VM 的设备只记归属、DMA 挡住）。

- **填域**：post-launched VM 的第一个设备 attach 前，`iommu_assign` 按 Stage-2（`vm_arch_gpa2hpa`）把 RAM 窗口里已有的页逐段映射进域；
  静态 VM 不变（配置的一段 RAM）。窗口里还没有 RAM 时 attach 一个空域（后端在 attach 时建表）。
- **跟进**：`HC_VM_MEM_REGION` 的 MAP / UNMAP 成功后、hypercall 返回前，`iommu_vm_map` / `iommu_vm_unmap` 改域（有设备接着时）。
  UNMAP 在返回 Service VM 之前已从域里撤掉并失效，加上 destroy 在返回前 `iommu_vm_release`、HSM 返回后才放 pin（ADR-0038），
  页回到 Service VM 或别的 VM 时任何设备都 DMA 不到它。PROTECT 不镜像，MAP 的权限和类型也不跟；RAM 窗口里的只读页与设备因此互斥，见文末 2026-12-28 的修订。
- **新钩子** `iommu_arch_unmap(m, gpa, len)`：整页，失败 -1。范围端点落在块内时，AMD-Vi 不拆、返回 -1；SMMUv3 和 VT-d 会拆，整段都已映射时只有表页不够才返回 -1（2026-12-27 更正，原写“不拆块”，见[拆块 spec](../superpowers/specs/2026-12-28-stage2-live-split.md)）。`iommu_arch_map` 在设备已接上时由后端失效缓存。
- **降级**：域的 map / unmap 失败时 VM 的设备全部 detach（挡住）、域清空、归属保留、打一行日志；MEM_REGION 本身照常成功
  （Stage-2 已变，挡住设备是安全的一边）。
- **锁序**：`vm_lc_lock` → `iommu_lock` → arch 的 Stage-2 锁（叶子）。
- 与 ACRN 的差异：ACRN VT-d 把 EPT 直接当二级页表，不需要镜像；本工程三家各自建表（见上文），所以镜像。

## 2026-12-05 修订：SMMU 域里有了一页 ITS 门铃（MSI 直通/ARM）

[spec](../superpowers/specs/2026-12-05-hv061-arm-design.md)，依据 [ADR-0044](0044-msi-passthrough.md)。

- 物理 ITS 可用时（`CONFIG_ARM_SMMUV3` 构建、ID 寄存器与表属性都满足），`iommu_arch_msi_window` 返回 ITS 的 `GITS_TRANSLATER` 页
  （IOVA = PA = `0x08090000`，vITS 帧的 GPA 就是物理 ITS 的 PA）；`iommu.c` 在 VM 的第一个设备接入时把它映射进域，`smmuv3.c` 对这一页
  用 Device-nGnRE。上文的“设备不能发 MSI”在 arm64 上变成：设备只能往这一页写，且只能命中 hypervisor 为它的 DeviceID 填的 ITT 项。
- 物理 ITS 不可用时窗口不存在，域仍然只有 RAM，MSI 绑定一律被拒绝（fail-closed，与 SMMU 不可用时相同）。
- 去掉门铃映射的变异：设备的 MSI 写在 SMMU 上得到 `F_TRANSLATION`（地址是门铃 IOVA），由 `iommu_fault` 打印并挡住。

## 2026-12-28 修订：表页先到内存，再挂表项

[spec](../superpowers/specs/2026-12-28-iommu-table-order.md)。设备接着时域会变（上文“跟进”），所以走表的单元随时可能读到改了一半的表。

- **规则**：走表不 snoop 缓存的后端，新表页必须先写回内存，才能写指向它的表项。改完再统一刷不够：脏缓存行随时可能被换出。
- **VT-d**：`npt_fmt` 加 `publish`，`npt.c` 在新表页填好之后、挂上之前调用；`vtd_fmt` 用它 `clflush` 这一页。NPT、EPT 不设，CPU 走表是一致的。不看 `ECAP.C`，一律刷。
- **AMD-Vi**：`Control.Coherent` 保持置位，读设备表时 snoop；以前被驱动清掉。页表靠 `DTE.SD` = 0，不变。
- **SMMUv3**：不变，表在 Non-cacheable 内存里。
- 两个缺陷都只在 host 模型上复现，没有在真机上见过。

## 2026-12-28 修订：SMMUv3 的配置次序

[spec](../superpowers/specs/2026-12-28-smmuv3-config-order.md)。按规范原文（IHI 0070 H.a）核对了每一处要同步的写入，改了三处：

- **STE**：打开翻译前，字 1–7 要先 `CFGI_STE` + `SYNC`（§3.21.3.1）。单元可以只缓存 STE 的一部分，否则新的字 0 可能配上旧的表根或 VMID。
- **`GBPA`**：写之前、写之后都等 `Update` 清零，上限 100 万次读。等不到就拒绝一切直通，而且不动 `CR0`，寄存器保持固件留下的样子；这不是可以依靠的保护，固件的流表可能在后来分给 guest 的 RAM 里。拒绝后，没有分给 VM 的设备与没有 SMMU 的板子一样不受限。
- **事件队列**：读完记录，`dsb ld`，再写 `EVENTQ_CONS`。
- 只在 host 模型上复现；QEMU 看不到。RK3588 的 SMMU-600 上新次序能走完，DMA 正常，但那里没有出现过这些缺陷，只算回归。

## 2026-12-28 修订：扫描时关掉 bus master

[spec](../superpowers/specs/2026-12-28-passthrough-release-gaps.md) 第 3 节。首次交出一个设备之前没有 `pci_vdev_quiesce`，以前它带着固件留下的 bus master 进入 VM 的域。

- **规则**：`pci_scan` 在探测 BAR 之前关掉每个记录下来的功能的 bus master，以后由 VM 的驱动自己打开。三个架构共用。除外的有 hypervisor 自己留着的（`pci_pt_hyp`：06xx 和 0806）和头类型为 1 的：桥靠这一位转发，类码可能是错的；AMD 的 IOMMU 也是一个 PCI 功能。
- **原来的隔离没有破**：attach 之后 DMA 只落在本 VM 的 RAM 里。但它会写坏已经装好的镜像；IOMMU 打开之前它不受限制；AMD-Vi 放行从未分配的设备的 MSI（`IV` = 0），没有 IDT 门的向量会停掉整机。这三条是读代码所得，没有观察到。
- **同日再修订**（[spec](../superpowers/specs/2026-12-28-spi-ack-owner.md) 第 2 节）：扫描还关掉它读到的每个功能的 MSI 和 MSI-X Enable，桥和 IOMMU 也不除外；设备表满时没记录的功能同样关 bus master 和 MSI。原来这两类功能在 AMD 上留下的 MSI 仍然放行，后果同上。
- **同日三次修订**（[spec](../superpowers/specs/2026-12-28-msix-unfit-table.md) R2）：同一处还置 INTx Disable，除外的与 bus master 相同，表满时没记录的功能也置。没有 VM 在用的功能因此不会拉起与直通设备共用的引脚。VM 写命令字之前读到这一位是 0。
- **同日四次修订**（[spec](../superpowers/specs/2026-12-28-first-handover-reset.md) 第 1 节）：首次交出也复位。只关 bus master 不够：驱动在复位设备之前就打开它时，固件留下的环会写进这个 VM 的 RAM。
  - 扫描把记录下来的功能标成 `pci_pdev.fw`；`pci_vdev_assign` 接上 IOMMU 域之后、映射 BAR 之前复位它，成功才清掉标记。静态 VM 不例外。VF 不标：VF Enable 刚建出它。
  - 复位后不应答的，谁也不给，下次 assign 再试；静态 VM 因此起不来，与设备缺失时相同。
  - 频率限制只从受它限制的复位（停机、归还时的）开始计；assign 里的复位不计。否则首次交出后很快重启的 VM 会带着自己的旧环继续，静态 VM 重启和 `HC_VM_RESET` 都没有下一次复位来补。
  - 每个能复位的功能每次开机多等约 100 ms，至多 1.8 s：静态的在启动时，运行期的在 `HC_DEV_ASSIGN` 里，关中断。
- **没有做**：扫描读不到的功能（没记录的 PF 的 VF、头类型 2、x86 上没编号的桥后面的）。没有 FLR 也没有 AF FLR 的功能，首次交出时固件的环仍在，与上面“接受的风险”相同。
- **代价**：没有 IOMMU 的 x86 机器上，固件的画面可能停住。

## 2026-12-28 修订：AMD-Vi 撤页时归还空表；域只跟地址

[spec](../superpowers/specs/2026-12-28-stage2-model.md)。随机操作对照参考映射，查出一处产品缺陷。

- **缺陷**：`amdvi_pt_unmap` 只清叶子，空表留到拆除。同一处以后再 MAP 对齐的 2 MB 会被当作“已映射”而拒绝，于是走上文的降级：VM 的设备全部被挡住，而 hypercall 返回成功。隔离没有破。只有 Service VM 对带直通设备的 DM VM 先撤后映才走得到，仓库里的程序不这样做（读代码所得）。
- **规则**：三个后端的 unmap 都把变空的表还给池。设备可能正在走表，所以先清父项再还页，页在再次分配之前保持为 0；失效（含缓存的目录项）在放开 `iommu_lock` 之前完成。
- **不变**：AMD-Vi 仍不拆 2 MB 叶子，端点落在块内时照旧降级。
- **写明的缺口**（只读一项已由下一节的规则关闭，类型一项改为规则）：域只跟地址。RAM 一律读写，VM 只读的页，它的设备能写。类型也不跟：SMMU 上一律 Normal WB，VT-d、AMD-Vi 的域不带类型，所以 VM 的 Device 或 Non-cacheable 页，设备不按那个类型访问。HSM 只发 RWX、WB，要直接发 hypercall 才走得到。

## 2026-12-28 修订：只读的 RAM 与直通设备互斥

[spec](../superpowers/specs/2026-12-28-dma-permissions.md)。域里的 RAM 一律读写，所以 VM 只读的页，它的设备以前能写，而 `HC_VM_MEM_REGION` 返回成功。DM 拉起的 VM 的 RAM 是 Service VM 借出的，这一页可能 Service VM 自己在用，或同时借给了别的 VM。只有 Service VM 的内核直接发 hypercall 才走得到，仓库里没有程序这样做（读代码所得）。

- **规则**：VM 的 RAM 窗口里有只读页时，没有能 DMA 的设备；反过来也一样。后来的一方得到 `HC_EBUSY`，什么都没变。
  - 被挡住但仍归它的设备也算；静态 VM 也算。
  - 造过只读页的记录保留到 VM 销毁，那一页撤了或改回可写也不清（`shortcut:`，`iommu.c`）。
- **落点**：只在通用层。设备接着时权限不会收紧，三个后端不用管失效次序，也不用拆块。没有新调用、新错误码，ABI 不加 minor。
- **内存类型不进域，是规则，不是缺口**：类型是 CPU 映射的属性，guest 自己在 stage 1 就能造成同样的不一致；KVM + VFIO 也不跟。
- **域跟不上时**（表页用完，或切到 AMD-Vi 的 2 MB 叶子）：设备全部挡住，`HC_OK` 不变，因为撤页已经做到。现在写进了 `hypercall.h`。
- **放弃：域跟随权限**（ACRN、Xen、QEMU + VFIO 的做法）。要改三个后端和一个钩子，跟随 PROTECT 还会拆 SMMU 正在用的块，今天没有人用。有人要给带直通设备的 VM 只读 RAM 时改做它，那时只会放宽现在的拒绝。

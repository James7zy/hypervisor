# 直通设备的 MSI / MSI-X：hypervisor 模拟 vMSI，每个向量一个重映射槽，按 guest 的消息注入

> **Status:** Accepted（2026-12-05，架构师关卡②通过，附两个条件：① 释放设备时 AMD-Vi DTE 的中断设置要显式写成 `IV` = 1、`IntCtl` = 00b，不等 /AMD 先修（修复时查明：旧 detach 只改写第 0、1 个四字，第 2 个四字里 attach 写的 `IV` = 1 碰巧留着，所以当时没有真缺口；/AMD 改写第 2 个四字后才会暴露，见 docs/debug/2026-12-05-amdvi-detach-iv.md）；② /ARM 第一小时确认 `vits_inject_msi` 能在物理中断上下文调用，不能就改成每 pCPU 队列在退出路径注入，不在中断上下文读 guest 内存）。**归属:** MSI 直通（父票待建），子票 /通用、/ARM、/AMD、/Intel，见文末。
> **前提:** [[0015-arch-boundary-core-vs-arch]]（编译期钩子）、[[0032-multi-arch-targets-and-selection]]（三架构、编译期选择）、
> [[0033-generic-virq-core]]（通用层管“线”）、[[0043-arch-iommu-dma-isolation]]（设备归属与 IOMMU 域）、
> [[0012-physical-gicv3-ownership]]（物理 GIC 归 hypervisor）、[[0035-abi-v1-freeze]]（minor 追加规则）。
> 修订（落地时由各子票写回）：ADR-0043 的“分给 VM 的设备不能发 MSI”从“一律挡住”改为“只能经 hypervisor 填的重映射项送达”。

今天三个后端都挡住直通设备的 MSI：AMD-Vi 已接上的 DTE 是 `IV` = 1、`IntCtl` = 00b（ADR-0043）；VT-d 开了中断重映射，但 IRT 里只有
I/O APIC 引脚的 IRTE（[HV-028/Intel-IR spec](../superpowers/specs/2026-12-04-hv028-intel-ir-design.md)）；arm64 的 SMMUv3 域里只有 RAM，
ITS 的门铃不在其中。挡住是为了隔离：不加限制时，guest 可以让设备对 0xFEExxxxx（或 ITS 门铃）写任意值，把任意中断发给任意 pCPU。
代价是多数 NVMe、网卡这类只用 MSI / MSI-X 的设备不能直通。

放开要回答四个问题：guest 写的 MSI 地址 / 数据由谁接住（今天 `pci_vdev` 把 0x40 以上的写原样交给硬件）；设备实际发出的消息由谁决定、
怎样保证它只能落到本 VM；物理中断到达后怎样变成 guest 期望的那个中断；DM 拉起的 VM 由 DM 还是 hypervisor 负责这些。
三家硬件差别很大（AMD-Vi 每设备一张中断重映射表、VT-d 全局一张 IRT 靠源 ID 校验、GICv3 ITS 按硬件给的 DeviceID 查表），
但“截获 guest 的消息、分配一个物理槽、到达时按 guest 的消息注入”三家完全相同，应当在通用层写一次。

**Decision:**

1. **vMSI 由 hypervisor 模拟，所有 VM 都一样**（静态 VM、DM 拉起的 VM、实时 VM）。`pci_vdev` 不再把 MSI capability 的控制、地址、
   数据写进硬件，MSI-X 表与 PBA 所在的页不映射给 guest、由 hypervisor 陷入模拟。guest 读到的是自己写的值（影子），设备里是 hypervisor
   填的物理消息。没有新 hypercall，DM 不参与（与现代 ACRN 的 `hypervisor/dm/vpci/vmsi.c`、`vmsix.c` 一致）。
2. **每个已使能、未屏蔽的向量一个绑定**，放在通用 `ptdev.c` 的第二张表里（与 INTx 共用 `ptdev_lock`），键是 (VM, BDF, 向量号)，
   值是 guest 的 (地址, 数据, DeviceID)。**槽号 k 就是物理句柄**：x86 的主机向量 `X86_VEC_MSI + k`、VT-d 的 IRTE 号、arm64 的主机 LPI
   `8192 + k` 都由 k 直接算出，不另设分配器（与 HV-028/Intel-IR“handle = 引脚号”同一取舍）。
3. **设备里写的是 hypervisor 的消息，并且绑定存续期间不变**：第一次绑定时写进设备，之后 guest 改地址 / 数据只更新重映射项
   （x86 的 IRTE）或只更新绑定（arm64），不再碰设备。guest 的屏蔽位原样落到物理屏蔽位，挂起由硬件 PBA 记住。
4. **物理消息只能落到本 VM**：三家的重映射表都按硬件打上的请求方 ID（BDF / DeviceID）索引或校验，设备（包括伪造 MSI 的 DMA 写）
   只能用到本设备的表项，而表项全部由 hypervisor 填、只指向本 VM 的绑定。
5. **注入复用已有钩子 `vm_arch_inject_msi(m, addr, data, devid)`**：物理中断到达 → `ptdev_msi_irq(k)` 在锁内拷出绑定、锁外按 guest 的消息
   注入。x86 新实现（MSI 地址 / 数据解码成 `vlapic_ipi`，交给已有的 `deliver_ipi`），arm64 用 HV-021 已有的 `vits_inject_msi`
   （按 guest 自己的 ITS 表翻译到 vLPI）。MSI 不是“线”，不进 ADR-0033 的 virq 核心。
6. **arm64 选“hypervisor 持有物理 ITS 的 ITT + SMMU 域里映射门铃”**：设备的 MSI 写到域里一页门铃 IOVA，物理 ITS 按硬件 DeviceID 和
   hypervisor 填的 EventID 翻译成主机 LPI；不把 guest 的 MAPD / MAPTI 镜像到物理 ITS（Xen 的做法，见“arm64 的两种做法”）。

```mermaid
sequenceDiagram
    participant G as guest（vCPU）
    participant V as pci_vdev（通用，vMSI / vMSI-X 影子）
    participant P as ptdev.c（通用，MSI 绑定表）
    participant A as vm_arch_msi_bind / unbind
    participant R as 重映射硬件（AMD-Vi IRT / VT-d IRT / 物理 ITS + SMMU 门铃）
    participant D as 直通设备
    participant H as 物理中断入口（x86_irq / arm64 irq_handler）
    participant C as vm_arch_inject_msi（vLAPIC / vITS）
    G->>V: 写 MSI-X 表项（地址、数据），清屏蔽位（陷入）
    V->>P: ptdev_msi_set(m, bdf, idx, addr, data)
    P->>P: 找到或占用槽 k（ptdev_lock）
    P->>A: bind(m, bdf, idx, k, addr, data)
    A->>R: 写重映射项 k（目标 = 目的 vCPU 所在 pCPU），失效
    A-->>P: 物理消息（第一次绑定时才写设备）
    P-->>V: 0 / -1（-1：向量保持物理屏蔽）
    V->>D: 写物理消息、清物理屏蔽位
    D->>R: MSI 写（硬件带上 BDF / DeviceID）
    R->>H: 主机向量 X86_VEC_MSI + k / 主机 LPI 8192 + k
    H->>P: ptdev_msi_irq(k)：锁内拷出 guest 的 (addr, data, devid)
    P->>C: 锁外 vm_arch_inject_msi(m, addr, data, devid)
    C->>G: vLAPIC 向量 / vLPI（必要时唤醒或 kick 目的 vCPU）
    G->>V: 改地址 / 数据（Linux 改亲和性）
    V->>P: ptdev_msi_set（同一槽 k）
    P->>A: bind：只改重映射项 / 只改绑定，设备不动
```

```mermaid
classDiagram
    direction LR
    class pci_pdev {
        bdf, bar[6]
        msi_cap, msix_cap（扫描时记录）
        msix_n, msix_bir/off, pba_bir/off
    }
    class pci_vdev {
        p : pci_pdev
        m : vm（新增）
        msi：ctrl, addr, data, mask 影子
        msix：ctrl, e[PCI_VMSIX_MAX]（addr, data, vctl）
        pci_vdev_read / write()：MSI capability 改为影子
        pci_vdev_msix_mmio()：表 / PBA 页的陷入
    }
    class ptdev_c["ptdev.c（通用）"] {
        ptdev[PTDEV_MAX]：INTx
        msi[PTDEV_MSI_MAX]（vm, bdf, idx, addr, data, devid）
        ptdev_msi_set() / clear() / release_dev()
        ptdev_release_vm() / reset_vm()：两张表都清
        ptdev_msi_irq(k)
    }
    class vm_arch_msi["vm_arch_msi_*（ADR-0015 钩子）"] {
        bind(m, bdf, idx, k, addr, data, *paddr, *pdata)
        unbind(bdf, idx, k)
    }
    class vm_arch_inject_msi["vm_arch_inject_msi（已有钩子）"]
    class iommu_c["iommu.c（通用）"] {
        第一个设备：map RAM，再 map MSI 窗口
    }
    class iommu_arch_msi_window["iommu_arch_msi_window(*iova, *pa)（新钩子）"]
    class x86_vendor["x86 vendor.h 接缝"] {
        x86_iommu_msi(bdf, k, apic_id, vector, *addr, *data)
        x86_iommu_msi_clear(bdf, k)
    }
    class amd_iommu["svm/amd_iommu.c"] {
        每设备 IRT，DTE IntCtl = 10b
    }
    class vtd["vmx/vtd.c"] {
        irt[24 + k]，SVT = 01，SID = BDF
    }
    class gic_its["arm64 物理 ITS 驱动（新）"] {
        设备表、collection、每设备 ITT
        MAPD / MAPTI(BDF, idx, 8192 + k) / DISCARD
    }
    class vits["vgic_its.c（HV-021）"] {
        vits_inject_msi()
    }
    class vintr["x86 vintr.c"] {
        MSI 解码 → vlapic_ipi → deliver_ipi()
    }
    pci_vdev --> pci_pdev
    pci_vdev --> ptdev_c : 消息变化 / 屏蔽
    ptdev_c --> vm_arch_msi
    ptdev_c --> vm_arch_inject_msi
    iommu_c --> iommu_arch_msi_window
    vm_arch_msi <|.. x86_vendor : x86（vm_x86.c 经接缝）
    x86_vendor <|.. amd_iommu
    x86_vendor <|.. vtd
    vm_arch_msi <|.. gic_its : arm64
    vm_arch_inject_msi <|.. vintr : x86
    vm_arch_inject_msi <|.. vits : arm64
    iommu_arch_msi_window <|.. gic_its : arm64：门铃页；x86 返回 false
```

## 一、vMSI 配置空间模拟（通用，`common/pci/`）

**扫描时记录**（`pci_scan`）：MSI capability 的偏移与 64 位 / 每向量屏蔽（PVM）标志；MSI-X capability 的偏移、Table Size、表与 PBA
所在的 BIR 和偏移。`pci_vdev` 加一个所属 VM 指针（建绑定要用）和影子。

> **2026-12-28 补：** 扫描同时把固件留下的 MSI / MSI-X Enable 关掉：影子从“关”开始，设备若还开着就不发 INTx，只用 INTx 的 guest 收不到中断。见 [spec](../superpowers/specs/2026-12-28-spi-ack-owner.md)。
>
> **同日修订：** 扫描没有记录的 MSI / MSI-X（表或 PBA 放不进 BAR，或同一功能的第二个）没有影子，也不再透传：VM 看到的是 Null Capability（ID 与 Message Control 读 0，Next 保留），写不进它的头，所以 Enable 一直关着，收回时没有东西要清。见 [spec](../superpowers/specs/2026-12-28-msix-unfit-table.md)。

**MSI capability**（读写都按影子，硬件只放 hypervisor 的消息）：

| 字段 | guest 读 | guest 写 |
|---|---|---|
| Message Control | 影子；Multiple Message Capable 读 0（只给 1 个向量，同 ACRN 关掉 MMC），64 位 / PVM 位取硬件 | 只收 MSI Enable；MME 丢弃 |
| Address / Upper Address / Data | 影子 | 只写影子；已使能时立即 `ptdev_msi_set` 重绑 |
| Mask / Pending（有 PVM 时） | ~~Mask 读影子~~（2026-12-28 更正：实现读硬件）；Pending 读硬件 | Mask 原样写硬件（向量号一一对应）；收回或 VM 重启时清 0（2026-12-28） |

MSI Enable 0 → 1：`ptdev_msi_set`；成功则写物理地址 / 数据，再置物理 Enable（物理 INTx Disable 由 guest 自己置，`CMD_PASS` 已放行）。
失败（消息不可投递、表满、arch 拒绝）则物理 Enable 保持 0，打印一次。1 → 0：先清物理 Enable，再 `ptdev_msi_clear`。
没有 PVM 的 MSI（edu 就是）改地址 / 数据时不能先屏蔽：物理消息不变（第 3 条决定），只改重映射项，所以没有半新半旧的窗口。

> **2026-12-27 补：** MSI 的绑定下标原来是 0，与 MSI-X 向量 0 相同，两者会找到对方的绑定；现在 MSI 用 `PCI_MSI_IDX`（排在 MSI-X 的 32 个之后），arm64 的 ITS 因此要 6 位 EventID、每设备 ITT 1 KB。guest 发起的复位（Initiate FLR、AF FLR、D3hot 到 D0 而没有 No_Soft_Reset）同时丢掉影子和这个功能的绑定，否则下面“成功后（只在第一次）写物理地址 / 数据”这条会让恢复流程写不进消息。见[PCI 配置空间随机测试](../superpowers/specs/2026-12-27-pci-config-fuzz.md)。


**MSI-X**：

- Message Control：Table Size 读成 `min(硬件, PCI_VMSIX_MAX)`（`shortcut:` 32 个向量；Linux 的 NVMe / virtio 驱动按读到的大小申请，
  更大的设备在真机直通前放大或改成按需分配）；MSI-X Enable 与 Function Mask 写影子并原样写硬件（Function Mask 期间硬件不发，
  不用逐项屏蔽）。
- 表与 PBA 所在的页**不映射**进 Stage-2 / NPT / EPT，在 VM 的 MMIO 总线上注册 `pci_vdev_msix_mmio`。PCI 规范要求 MSI-X 结构不与其他
  寄存器共用 4 KB 对齐的区间，所以按页挖掉不丢功能；同一 BAR 的其他页照旧 GPA = HPA 映射。挖页的计算是通用辅助函数，x86 的
  `map_bars` 和 arm64 的 `pt_pci_vm_assign` 都按它映射。
- 表项写：地址 / 数据只进影子；Vector Control 的屏蔽位从 1 变 0 时 `ptdev_msi_set`，成功后（只在第一次）写物理地址 / 数据、再清物理屏蔽；
  2026-12-27 补：收回时功能不解码而还有未屏蔽的向量，静默先打开解码再屏蔽它们。功能不应答内存时（不在 D0，或在 guest 发起的 FLR 后 100 ms、D3hot 退出后 10 ms 内），hypervisor 不碰它的表：guest 的表访问读全 1、写被丢掉；静默先把功能放回 D0、等完剩下的时间再屏蔽。仍不应答、又没有复位的功能不再分配给任何 VM。见[PCI 配置空间随机测试](../superpowers/specs/2026-12-27-pci-config-fuzz.md)。
  从 0 变 1 时直接置物理屏蔽，绑定保留（避免重映射项反复分配释放）。未屏蔽时改地址 / 数据（规范说结果未定义，Linux 不这样做）也重绑。
  表项读返回影子；PBA 读返回硬件（向量号一一对应）。按 4 / 8 字节对齐访问，其余读全 1、写丢弃。
- 运行期分配（`HC_DEV_ASSIGN`）的设备要在运行期注册、在 `HC_DEV_DEASSIGN` 时注销这段 MMIO 区间：`common/io/mmio.c` 补一个注销函数，
  这是总线唯一的改动。

**生命周期**：`vm_arch_dev_quiesce`（复位、销毁）与 `HC_DEV_DEASSIGN` 先清物理 Bus Master 与 MSI / MSI-X Enable、置 Function Mask，
再 `ptdev_msi_release_dev` / `ptdev_release_vm` / `ptdev_reset_vm` 释放该设备或该 VM 的全部 MSI 绑定（`vm_arch_msi_unbind` 清重映射项并失效），
最后才 `iommu_release`。复位后 guest 从“MSI 关”开始重新配置，影子清零。

## 二、绑定表与注入（通用，`common/irq/ptdev.c`）

- 表 `PTDEV_MSI_MAX` = 64 项（`ponytail:`，与 `ptdev` 一样线性扫描；也是 x86 主机向量 `0x48`–`0x87` 的上限），键 (VM, BDF, 向量号)，
  值 guest 的地址、数据、DeviceID（arm64 是 guest 的 BDF，现在等于主机 BDF；x86 忽略）。不经 XL-004 的 `irq_owner`：物理句柄是
  hypervisor 自己分的，归属由 `iommu_assign` 的设备归属保证。
- `ptdev_msi_set` 在 `ptdev_lock` 下找已有槽或占空槽，调 `vm_arch_msi_bind`；arch 失败时释放新占的槽、返回 -1。锁序：
  生命周期锁 → `ptdev_lock` → arch 的叶子锁（VT-d `qi_lock`、AMD-Vi 命令锁、ITS 命令锁），与 HV-028/Intel-IR 的 `x86_iommu_rte` 相同。
- `ptdev_msi_irq(k)`：物理中断处理里调用。锁内拷出绑定，锁外 `vm_arch_inject_msi`。槽空（与解绑竞争）则丢弃并计数。
  拷出后绑定又被改，至多按旧消息投一次，等同硬件里已在路上的消息。MSI 是边沿：x86 的 LAPIC EOI 和 arm64 的 LPI 优先级降低都在
  处理函数里立即做，不像 INTx 那样等 guest EOI，也就没有 `ptdev_eoi` 这一段。
- **可投递检查在绑定时做一次**：arch 的 bind 先确认 guest 的消息能投（x86：地址 0xFEExxxxx、投递模式 fixed / lowest、目标命中至少一个
  vCPU；arm64：地址等于本 VM 的 `GITS_TRANSLATER`，且 VM 有 vITS），不能投就拒绝，向量保持物理屏蔽。注入时 `vm_arch_inject_msi`
  照常再查一次（guest 可能已经改了自己的 ITS 表），失败只计数。
- 物理目标：重映射项指向**目的 vCPU 所在的 pCPU**（`vm_config.vcpu_pcpu[]`，静态）。目标不唯一（逻辑目标、广播）时取 vCPU0 的 pCPU，
  软件投递时再按 guest 的消息仲裁。~~这样 guest 让设备发中断风暴，压的是它自己的 pCPU~~（ACRN `vcpumask2pcpumask` 同一思路）。
  2026-12-29 订正：几个 VM 共享一个 pCPU 时，压的是那一刻在上面运行的 VM。arm64 已限制，见「后果」；x86 没有。
- **注入在中断上下文**：x86 的 `deliver_ipi` 已经被 INTx 路径在中断里调用；arm64 的 `vits_inject_msi` 拿 `its->lock`、经 `its_mem`
  读 guest 内存，要在 /ARM 里确认这两样在 EL2 的中断处理里可用（EL2 处理陷入时 IRQ 屏蔽，`its->lock` 不会被同一 pCPU 重入）。

## 三、三家怎么落地

| | AMD-Vi（/AMD） | VT-d（/Intel） | arm64 GICv3 ITS + SMMUv3（/ARM） |
|---|---|---|---|
| 重映射表 | 每个设备一张 IRT（32 项 × 4 字节，静态池；DTE 的 `IntTabRootPtr` 取地址 [51:6]，至少 64 字节对齐），`IntTabLen` = 5（2^5 项） | 全局 IRT（已有 256 项）：0–23 给 I/O APIC，24 + k 给 MSI 槽 k | 物理 ITS：设备表项（DeviceID = BDF）→ hypervisor 的 ITT；EventID = 向量号 → 主机 LPI 8192 + k |
| 表项 | 32 位 IRTE：`RemapEn`、fixed、物理目标 = pCPU 的 APIC ID、向量 `X86_VEC_MSI + k` | 可重映射格式 IRTE：P、fixed、DST = APIC ID、V = `X86_VEC_MSI + k`，`SVT` = 01、`SQ` = 00、`SID` = BDF | `MAPTI(BDF, idx, 8192 + k, ICID = 目标 pCPU)`；首次 `MAPD` 分 ITT，最后一个向量释放时 `MAPD V = 0` |
| 设备里的消息 | 地址 0xFEE00000，数据 = 向量号（IRT 下标） | 地址 0xFEE00000 \| handle[14:0] << 5 \| IF \| handle[15] << 2，SHV = 0，数据 0 | 地址 = 门铃 IOVA（本 VM 的 vITS `GITS_TRANSLATER` 的 GPA），数据 = 向量号 |
| 失效 | `INVALIDATE_INTERRUPT_TABLE(BDF)` + `COMPLETION_WAIT` | IEC（已有，全局）+ wait | `SYNC`；改目标用 `MOVI` |
| 伪造（设备 DMA 写中断地址） | 只能索引本设备的 IRT，`RemapEn` = 0 或越过 `IntTabLen` 被目标中止 | SID 不符被挡（0x26，已有），P = 0 被挡（0x22） | DeviceID 由硬件给，只能命中本设备 ITT 里的事件；未映射的被 ITS 丢弃 |
| 改动已有行为 | 已接上的 DTE 改为 `IntCtl` = 10b + 本设备 IRT（全零即全挡，“未绑定就挡住”不变）；**detach 对 PCI 请求方写 `IV` = 1、`IntCtl` = 00b**（2026-12-05 已先行落地：`amdvi_dte_released` 写全部四个四字；此前 `IV` = 1 只是碰巧留在第 2 个四字里） | 不变：IR 与 CFI = 0 照旧 | 域内容从“只有 RAM”变为“RAM + 一页门铃”，由新钩子 `iommu_arch_msi_window` 交给 `iommu.c` 在第一个设备时映射；静态 VM 有 `pt_bdf` 时也给 vITS |

- x86 两家共用的部分落在厂商中立的 `vm_x86.c` / `vintr.c`：`vm_arch_msi_bind` 解码 guest 消息、选目标 pCPU，经 `vendor.h` 新接缝
  `x86_iommu_msi` / `x86_iommu_msi_clear` 写本厂商的表（与 `x86_iommu_rte` 同一形状）；IDT 加 `X86_VEC_MSI` 起的 64 个门，`x86_irq`
  分派到 `ptdev_msi_irq`；`vm_arch_inject_msi` 的 x86 实现把地址（目标、目标模式）和数据（向量、投递模式、触发方式）解码成
  `vlapic_ipi` 交给 `deliver_ipi`（NMI / SMI / INIT 等由它丢弃，与 IPI 同一规则）。
- 已有绑定的重写只动 IRTE 的低 64 位（向量、目标），一次 64 位写即原子；AMD 的 32 位 IRTE 同理。不需要 VT-d 的 cmpxchg16b。
- arm64 的物理 ITS 驱动是新代码：静态板级常量 `BOARD_GIC_ITS_BASE`（QEMU virt 的物理 ITS 与 vITS 帧同址 `0x08080000`；guest 的
  Stage-2 从不映射这一帧，ADR-0012），只在 `CONFIG_ARM_SMMUV3` 构建里启用（没有 SMMU 就不能直通 DMA 设备，ADR-0043）。启动时建
  命令队列、扁平设备表与 collection 表、LPI 配置表与各 pCPU 的 pending 表，每个 pCPU `MAPC` 一个 collection 并置 `EnableLPIs`。
  ID 寄存器或表属性（非一致性、必须用间接表、`Devbits` 盖不住要直通的 BDF）不满足就整体不用，与 SMMUv3 的做法一致（fail-closed：MSI 直通被拒绝，
  INTx 不受影响）。

## arm64 的两种做法（为什么不镜像 guest 的 ITS 命令）

两种都要 hypervisor 持有物理 ITS、都要把门铃页映射进 SMMU 域，差别在设备发出的 (EventID, 门铃) 由谁决定：

- **A. hypervisor 的消息（选用）**：陷入 MSI / MSI-X 写，设备里写 hypervisor 的 EventID；物理 ITT 只含 hypervisor 的映射；
  到达时按绑定里 guest 的 (地址, 数据, DeviceID) 走 vITS 已有的翻译。guest 之后对 vITS 发的 `MAPTI` / `DISCARD` / `MAPD V = 0`
  在下一次投递时自然生效，没有同步问题；与 x86 共用同一套通用代码。代价：每个中断多一次 guest 表查找（`vits_inject_msi` 读设备表、ITT、collection 表各一个 8 字节项），
  MSI-X 表页要陷入（x86 本来就要）。
- **B. guest 的消息（Xen `gicv3_its_map_guest_device` / `gicv3_assign_guest_event`）**：MSI-X 表直接给 guest，设备发 guest 的 EventID；
  hypervisor 在 vITS 处理 `MAPD` 时为该设备分物理 ITT、预先映射整块主机 LPI（Xen 说运行期不能再发物理命令），在 `MAPTI` 时登记
  “主机 LPI → (VM, vLPI)”。放弃：vITS 的命令处理要同步驱动物理 ITS 并维护反向表，vITS 今天只读写 guest 内存；而且 Xen 至今只给
  dom0 开（`vgic_v3_its_count` 对非硬件域返回 0）。

**隔离（两种做法相同）**：DeviceID 不是设备能写的东西，是 PCIe 请求方 ID 经 `msi-map` / IORT 由互连生成（QEMU 用 `requester_id`）。
设备能控制的只有写哪个地址、写什么数据：门铃之外的地址由 SMMU Stage 2 挡住；写门铃时只能选本 DeviceID 的 ITT 里的 EventID，
而这张 ITT 只有 hypervisor 映射的、指向本 VM 绑定的项。CPU 写不到物理 ITS（不在任何 Stage-2 里）。所以“DeviceID 不可伪造”
在 GICv3 上成立，前提有三：设备在 SMMU 后面（ADR-0043 已要求）；没有传统桥别名（ADR-0043 的别名条款同样适用：同一桥后的两个设备
共用 DeviceID，不能分给不同 VM）；板子的 `msi-map` 不把多个请求方压成一个 DeviceID（真机直通前在 XL-022 的扫描里记录）。
KVM（无 GICv4）是 A 的形状：VFIO 用宿主的 ITS 分配主机中断、宿主填设备消息，guest 的消息进 KVM 的 IRQ 路由表，eventfd 到达后由
`vgic_its_inject_msi`（带翻译缓存）注入。

## Considered Options

- **vMSI 在 hypervisor，所有 VM 一样（选用）**：HV-037 起 `cfg_port` / `ecam_access` 已经在 DM 之前回答直通设备的配置空间，实时 VM
  在 DM 退出后也照常工作；vMSI 放在同一处，DM 不参与，ABI 不加调用。这也是现代 ACRN 的结构：`hypervisor/dm/vpci/` 的 `vmsi.c`、
  `vmsix.c`、`pci_pt.c` 调 `ptirq_prepare_msix_remap`，DM 只做 `assign_pcidev`。
- **DM 模拟 vMSI，经 hypercall 让 hypervisor 建重映射（早期 ACRN 的 `HC_VM_PCI_MSIX_REMAP`）**：放弃。ACRN 自己已经不用（编号还在
  `acrn_hv_defs.h`，`hypercall.c` 里没有分派）；它会让直通设备的中断依赖 DM 存活，并给每次重配多一个 Service VM 往返。
  `HC_VM_INTR_MONITOR` 是中断风暴监控，对应本工程的 `HC_VM_IRQ_THROTTLE`，与 vMSI 无关。
- **KVM 式 irqfd + IRQ 路由**：放弃。每个物理 MSI 要经宿主内核、eventfd 再回到 hypervisor；本工程的 Service VM 不拥有物理中断
  （ADR-0012、XL-004），没有 VFIO 那一层。
- **把 guest 的消息原样写进设备（不重映射，兼容格式）**：放弃。这正是 ADR-0043 挡住的攻击面。
- **把 MSI 做成 virq 线（每个向量占一条 vIOAPIC 引脚或 SPI）**：放弃。x86 只有 24 根引脚；guest 驱动按 MSI 语义编程（向量、目标、LPI），
  做成线还要改 guest 看到的设备。MSI 走已有的 `vm_arch_inject_msi`，与 DM 的 `HC_VM_INJECT_MSI` 共用注入路径。
- **每个物理句柄一个分配器（ACRN 的 `alloc_irtes` 位图 + 主机 irq 分配）**：放弃。槽号 k 同时就是向量 / IRTE / LPI，表满即拒绝。
- **多消息 MSI（MME > 0）**：不做。要 2 的幂对齐的连续向量块和 SHV；ACRN 同样关掉。
- **arm64 做法 B（镜像 guest ITS 命令）**：见上节，放弃。

## 设计模式检查（GoF）

- **复用**：
  - **Bridge**（ADR-0015 / 0032 的编译期钩子）：`vm_arch_msi_bind / unbind`、`iommu_arch_msi_window` 是新钩子，`vm_arch_inject_msi`
    是已有钩子；x86 内再经 `vendor.h` 的 `x86_iommu_msi` 选厂商，与 `x86_iommu_rte` 同一层级。
  - **Proxy**：`pci_vdev` 本来就是配置空间的保护代理，MSI capability 与 MSI-X 表只是多了“影子 + 转写”的字段；不另建 vMSI 设备对象。
  - **Chain of Responsibility**：MSI-X 表页挂在 VM 的 MMIO 总线上，与 ECAM、vuart、vITS 帧同一分派。
  - **Adapter**：`vm_arch_inject_msi` 把“地址 + 数据 + DeviceID”适配到各自的中断控制器模型（x86 转成 `vlapic_ipi`，arm64 走 vITS 翻译）。
- **选用的形状**：绑定表沿用 `ptdev.c` 的“固定数组 + 一把锁 + 线性扫描”，等同 ACRN `ptirq_remapping_info` 一张表两种类型；不引入新模式。
- **放弃**：
  - **Observer**（`pci_vdev` 发布“消息变了”，绑定层订阅）：只有一个订阅者，直接调用。
  - **Strategy / 运行期 ops 表**（按 IOMMU 选重映射格式）：一个镜像只有一种 IOMMU（ADR-0032 / 0043）。
  - **State**（MSI 的关 / 开 / 屏蔽状态机）：两三个位，一个函数里的比较就够。
  - **Template Method**（把 x86 和 arm64 的 bind 抽成带钩子的通用流程）：两边共同的只有“找槽、调 arch”，已经在 `ptdev_msi_set` 里。

## 与参照的差异

| 参照 | 做法 | 这里 |
|---|---|---|
| ACRN `dm/vpci/vmsi.c`、`vmsix.c`、`pci_pt.c` | hypervisor 模拟 vMSI / vMSI-X；MSI 写时先关物理 MSI 再 `remap_vmsi`；MSI-X 表项在解除屏蔽时 `remap_one_vmsix_entry`；关掉 MMC | 同；没有 PVM 时不关物理 MSI（物理消息不变，只改 IRTE）；Table Size 限到 32 |
| ACRN `assign.c` `ptirq_prepare_msix_remap`、`ptirq_build_physical_msi` | 每个向量一个 `ptirq_remapping_info`，分主机 irq，IRTE 逻辑目标 = 目的 vCPU 的 pCPU 掩码，可选 posted；到达后软中断里 `vlapic_inject_msi` | 槽号即主机向量，物理目标取单个 pCPU，处理函数里直接注入（没有软中断）；不做 posted |
| ACRN `vtd.c` `dmar_assign_irte` | 位图分 IRTE，SVT = 01、SID = 设备 BDF，按 index 失效 | IRTE = 24 + k，全局失效（沿用 HV-028/Intel-IR） |
| Xen `x86/hvm/vmsi.c`、`drivers/passthrough/vtd/intremap.c` | `pt_irq_create_bind` 把 guest 的 MSI 绑到 pirq，Xen 拦截设备 MSI 写入改成可重映射格式 | 同一思路（hypervisor 持有物理消息），没有 pirq / 事件通道这一层 |
| Xen `arm/gic-v3-its.c`、`vgic-v3-its.c` | 镜像 guest 的 MAPD / MAPTI 到物理 ITS，门铃页 `iommu_map` 到 guest 门铃地址；只给 dom0 | 门铃映射相同；物理 ITT 只含 hypervisor 的事件，不镜像（见上节） |
| KVM + VFIO | 宿主分中断、填设备消息；guest 消息进 IRQ 路由表；irqfd 注入；ITS 翻译缓存 | 同为“宿主消息 + guest 消息分离”；路由表就在 hypervisor 的绑定里，没有 eventfd；没有翻译缓存（每次走 guest 表） |
| xvisor / bao | 没有 PCI MSI 直通 | — |

## ABI

- 不加 hypercall、不改结构体。`HC_DEV_ASSIGN` 与 `HC_PTDEV_ASSIGN`（INTx）照旧；MSI 绑定由 guest 自己的配置写触发。
- x86 的 `vm_arch_inject_msi` 从 `VM_MSI_ENOSYS` 变成可用，`HC_VM_INJECT_MSI` 在 x86 上随之可用：按 ADR-0035 规则 1 加一次 minor（在 /AMD 里做，
  届时取当前 minor + 1）。HSM 与 DM 不改；DM 的 `pci_msix_supported()` 在 x86 上仍返回 false，DM 自己模拟的设备用 MSI-X 另开 DM 票。

## QEMU 上怎么测，测不到什么

| | 配置 | 正例 | 反例 | QEMU 的局限 |
|---|---|---|---|---|
| AMD | TCG，q35，`amd-iommu,pt=off,intremap=on` | `pt` 场景：VM1 打开 edu 的 MSI（向量 V），触发 edu 中断，guest 在向量 V 收到；HV-037 的实时 VM2 同样（DM 不在也能收到） | edu 的 DMA 往 0xFEExxxxx 写一个越过本设备 IRT 的下标：不送达；`IntCtl` 改回 00b 的变异必须让正例失败 | 中断目标中止大概率只有 trace 没有事件日志（开工第一小时读 `hw/i386/amd_iommu.c` 确认）；IRTE 缓存与失效可能验证不到 |
| Intel | KVM，`kernel-irqchip=split`，`intel-iommu,intremap=on` | `vmx-pt` 同上 | 原 D7 的反例改用 edu DMA 伪造：handle 20（SID 不符，0x26）、未分配 handle（0x22）两行 expect 保留 | 不实现 CFI、没有 IRTE 缓存、只有一个 fault 记录寄存器（HV-028/Intel-IR D6） |
| ARM | TCG virt，`iommu=smmuv3,highmem-ecam=off`，GICv3 + ITS（virt 默认） | DM 拉起的 Linux VM2 `--pt` edu，测试模块（照 `guest/ivshmem_msix` 写一个 edu 版，`PCI_IRQ_MSI`）触发中断，`/proc/interrupts` 的 `ITS-PCI-MSI` 行计数增加 | edu DMA 往门铃写未映射的 EventID：不送达；去掉门铃映射的变异：SMMU event 队列记 `F_TRANSLATION`，地址是门铃 IOVA | 设备 MSI 经 `bus_master_as` 过 SMMU（能测门铃映射）；ITS 翻译失败只在 `-d guest_errors` 里出现，gate 只能验证“没送达” |
| MSI-X | （2026-12-06 修订，原计划的 x86 `virtio-blk-pci` 作废：[spec](../superpowers/specs/2026-12-06-hv061d-msix-e2e.md)）ARM `make test-linux` 与 x86 `make test-x86-dm`（SVM、VMX）：QEMU `e1000e`（5 个 MSI-X 向量，两边的钉住内核都没有它的驱动）直通给 DM 拉起的实时 VM2，DM 退出后 `guest/e1000e_msix` 写 IVAR / IMS / ICS 逐个触发 | 5 个向量各自送达、不串到别的向量；屏蔽（内核 `disable_irq`，非懒屏蔽）中触发不送达、PBA 读回该位，解除屏蔽后恰好送达一次、PBA 清零 | 变异：表项地址 / 数据不写进设备、屏蔽位不写进设备、解除屏蔽不清物理屏蔽位，各让 gate 失败 | QEMU 的 e1000e 节流定时器到期会把向量再发一次，逐向量只能判定 1–2 次；Function Mask 期间的挂起、多于 5 个向量的设备没有端到端判据 |

host 测试（`make host-test`）承担格式与状态：`pci_vdev` 的影子读写、MMC 读 0、Table Size 截断、表页挖除、屏蔽转写、PBA；`ptdev` 的槽分配 /
重绑不换槽 / 表满 / 释放（deassign、reset、destroy）/ 与解绑竞争的空槽；AMD IRTE 与 DTE、VT-d MSI IRTE 与可重映射地址、ITS 命令编码；
x86 MSI 解码成 `vlapic_ipi`。每个新检查做一次变异（CLAUDE.md、agent 规则）。

## Consequences

- 直通需要 MSI / MSI-X 的设备从“功能上不可用”变成可用；ADR-0043 的“设备不能发 MSI”变成“设备只能经 hypervisor 填的重映射项发给本 VM”，
  落地时各子票在 0043 追加修订说明。没有中断重映射能力的平台仍然一律挡住（VT-d 的 D4 fail-closed 不变；arm64 没有可用 ITS 时同样）。
- `pci_vdev` 的规则从“0x40 以上透传，只扣 PCIe Device Control 几位”变成“MSI / MSI-X 字段走影子，其余透传”（2026-12-28 起，没有影子的 MSI / MSI-X 能力头例外，见第一节）。`pci.h` 的注释与
  `current-architecture.md` 随 /通用 更新。
- 新不变量：**设备里的物理消息只在绑定第一次建立时写入，之后只有重映射项变化**；**`vm_arch_msi_bind` 失败时向量保持物理屏蔽 / 物理 MSI 关**；
  **释放顺序：quiesce（Bus Master、Enable 关）→ 解绑（重映射项清除并失效）→ `iommu_release`**。host 测试覆盖前两条，第三条由 lifecycle 测试覆盖。
- 已知限制（`ponytail:` / `shortcut:` 注释写明上限）：全系统 64 个 MSI 槽、每设备 32 个 MSI-X 向量、单消息 MSI、物理目标不随 guest 的亲和性
  移动（逻辑目标取 vCPU0 的 pCPU）、~~arm64 的 LPI 目标固定为 VM 的 vCPU0 所在 pCPU（vITS 翻译到别的 vCPU 时再 kick）~~。
  **修订（2026-12-06，/ARM-b）**：arm64 的 LPI 目标改为 guest 的 vITS 把该事件翻译到的 vCPU 所在 pCPU（翻译不出时 vCPU0）；vITS 补上
  `MOVI`，`MOVI` / `MAPC` / `MAPTI` 之后在 vITS 锁外经 `ptdev_msi_retarget` 重绑，物理 ITS 发 `MOVI` + `SYNC`。锁序加一条
  `ptdev_lock → vITS 锁`。x86 的“物理目标不随 guest 亲和性移动”不变。见
  [/ARM-b spec](../superpowers/specs/2026-12-06-hv061-arm-b-lpi-target.md)。
- **MSI 不受 `HC_VM_IRQ_THROTTLE` 节流**（HV-036 只管线）。~~中断风暴打在目的 vCPU 自己的 pCPU 上；共享 pCPU 的板子上要把节流扩到 MSI
  （窗口内置物理屏蔽），作为后续缺口记在父票。~~
  **修订（2026-12-29）**：arm64 不按速率节流，按换入限制：LPI 到达时别的 VM 正在该 pCPU 上，就投递这一个、唤醒目标，
  然后在 LPI 配置表里把目标 VM 去往这个 pCPU 的槽全部关掉，换入时再打开；期间的 MSI 在 Redistributor 里保持待决，不丢。两次换入之间，一个 VM 的全部槽合起来至多两个算在别的 VM 头上。
  风暴在目标自己的时间片里仍不受限。x86 没有这个限制，仍是缺口。见
  [spec](../superpowers/specs/2026-12-29-device-interrupt-storm.md)。
- 不做：posted interrupt（VT-d PI、AMD AVIC / GA 模式 IRTE）、GICv4 直接注入、x2APIC（IRTE 目标 > 255）、多消息 MSI、SR-IOV、
  桥后设备的别名（SVT = 10 / 总线范围校验）。
- 真机：QEMU 上 CFI、IRTE / ITS 缓存失效、ITS 错误上报都验证不到；RK3588 的 GICv3 ITS 与 SMMU 的 `msi-map` 要在真机直通前单独核对。

## 子票拆分

顺序按项目优先级 ARM > AMD > Intel，但都依赖 /通用。/ARM 还依赖 ARM Linux gate 的 SMMUv3 + DM `--pt` 票（HV-037/ARM 的后续，
`feat/arm-pci-linux` 正在做）；它没合入时先做 /AMD，二者互不依赖。每张都是 R3，按 REVIEW.md 关卡②走。

```mermaid
flowchart LR
    C["/通用<br/>vMSI 影子、MSI-X 表陷入、绑定表、arch 桩<br/>8 h"] --> ARM["/ARM<br/>物理 ITS、LPI 分派、门铃映射<br/>12 h"]
    C --> AMD["/AMD<br/>x86 注入与向量、AMD-Vi IRT<br/>8 h"]
    AMD --> INTEL["/Intel<br/>VT-d MSI IRTE<br/>6 h"]
    PCI["ARM Linux gate：SMMUv3 + DM --pt<br/>（进行中）"] --> ARM
```

1. **MSI 直通/通用：vMSI 配置空间模拟与 MSI 绑定表**（8 小时）
   - 范围：`pci_scan` 记录 MSI / MSI-X capability；`pci_vdev` 的 MSI 影子与 MSI-X 表 / PBA 陷入（`pci_vdev_msix_mmio`）、挖页辅助函数，
     x86 `map_bars` 与 arm64 `pt_pci_vm_assign` 改用它并注册 MMIO 区间；`mmio.c` 加注销；`ptdev.c` 的 MSI 表、`ptdev_msi_set / clear /
     release_dev / irq`，接进 deassign / reset / destroy；新钩子 `vm_arch_msi_bind / unbind` 与 `iommu_arch_msi_window`，三家先给拒绝的桩
     （行为不变：MSI 仍到不了 guest）；`vmx-pt` 的反例改成 edu DMA 伪造 MSI（guest 写 MSI capability 不再到达硬件）。
   - 验收：host 测试覆盖第一、二节的每条规则（含变异）；`make test`、`make test-linux`、x86 三项（SVM 与 VMX）全绿，`vmx-pt` 的两条
     `interrupt blocked` 行仍在。
   - 依赖：无。
2. **MSI 直通/ARM：物理 ITS 与 SMMU 门铃**（12 小时）
   - 范围：EL2 物理 ITS 驱动（发现、命令队列、设备 / collection / LPI 配置 / pending 表、每 pCPU `MAPC` 与 `EnableLPIs`）；`vm_arch_msi_bind`
     （`MAPD` / `MAPTI` / `DISCARD` / `SYNC`）；`irq_handler` 分派 LPI 到 `ptdev_msi_irq`；`iommu_arch_msi_window` 返回门铃页；有 `pt_bdf` 的静态 VM
     也给 vITS；确认 `vits_inject_msi` 在中断上下文可用。
   - 验收：host 测试（ITS 命令编码、表大小计算、ID 寄存器不满足时拒绝）；DM 拉起的 Linux VM2 经 edu 测试模块收到 MSI（正例），
     edu DMA 伪造未映射 EventID 不送达（反例），去掉门铃映射的变异出现 SMMU `F_TRANSLATION`；`make test`、`make test-linux` 全绿。
   - 依赖：/通用；ARM Linux gate 的 SMMUv3 + DM `--pt`。
3. **MSI 直通/AMD：x86 MSI 注入与 AMD-Vi 中断重映射**（8 小时）
   - 范围：x86 `vm_arch_inject_msi`（MSI 解码 → `deliver_ipi`）、IDT 的 `X86_VEC_MSI` 门与 `x86_irq` 分派、`vm_arch_msi_bind` 的 x86 部分与
     `vendor.h` 接缝；AMD-Vi 每设备 IRT、DTE `IntCtl` = 10b、`INVALIDATE_INTERRUPT_TABLE`；detach 对 PCI 请求方写 `IV` = 1、`IntCtl` = 00b；
     ABI minor + 1（x86 的 `HC_VM_INJECT_MSI` 可用）；ADR-0043 追加修订说明。
   - 验收：host 测试（IRTE / DTE 编码、MSI 解码各字段）；`pt` 场景 edu MSI 正例与 DMA 伪造反例；实时 VM2 在 DM 退出后仍收到 MSI；
     x86 Linux gate 直通 `virtio-blk-pci`，读盘成功且 `PCI-MSIX` 计数增加；SVM 三项与 `make test` 全绿。
   - 依赖：/通用。
4. **MSI 直通/Intel：VT-d 的 MSI IRTE**（6 小时）
   - 范围：`x86_iommu_msi` 的 VT-d 实现（IRTE 24 + k、SVT / SID、可重映射格式地址）与清除；`unit_ok` 不变。
   - 验收：host 测试（MSI IRTE 与地址编码，handle 15 位）；`vmx-pt` 的 edu MSI 正例，原两条反例行保留；VMX 三项（经 `sg kvm`）全绿；
     IRTE 不设 SVT 的变异让反例失败。
   - 依赖：/AMD（x86 注入、向量与接缝）。

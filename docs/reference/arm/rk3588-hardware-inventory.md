# RK3588 硬件盘点：IOMMU、GIC、EL2 定时器

> 板子：Firefly ROC-RK3588-RT。来源：厂商设备树（板上原厂系统使用的 DTB，反编译后逐节点统计）
> 加上 2026-12-10 在板上读的寄存器（U-Boot `md`，本仓库 hypervisor 启动前）。
> 用途：决定直通白名单，核实 GICv4 / MPAM / CNTHP 的假设。新板或新 DTB 要重新盘点。

## IOMMU 覆盖

```mermaid
flowchart LR
    subgraph SMMU["ARM SMMU-v3（SMMU-600），DTB 中均为 disabled"]
        PCIE_SMMU["mmu600_pcie @0xfc900000"]
        PHP_SMMU["mmu600_php @0xfcb00000"]
    end
    subgraph RK["rk-iommu（rockchip,iommu-v2 / iommu-av1d）"]
        MM["NPU、VPU、RGA3×2、JPEG×5、IEP、RKVENC×2、RKVDEC×2、AV1D、VOP、ISP/CIF"]
    end
    subgraph NONE["没有 IOMMU"]
        IO["GMAC×2、SATA、RGA2、USB（DWC3×2、EHCI/OHCI）、eMMC、SD、PL330 DMA×3、GPU（Mali 自带 MMU）"]
    end
    PCIE["PCIe 控制器 fe170000 / fe190000（msi-map 到 ITS，无 iommu-map）"] -.->|"DTB 未连接"| PCIE_SMMU
```

| 类别 | 节点 | DTB 状态 | 主设备 |
|---|---|---|---|
| SMMU-v3 | `mmu600_pcie` `iommu@fc900000`，SPI 369/371/374/367（eventq/gerror/priq/cmdq-sync） | disabled | 无节点引用 |
| SMMU-v3 | `mmu600_php` `iommu@fcb00000`，SPI 381/383/386/379 | disabled | 无节点引用 |
| rk-iommu | 15 个 `rockchip,iommu-v2` + 1 个 `rockchip,iommu-av1d` 启用 | okay | 多媒体：NPU、vepu/vdpu/avsd、RGA3×2、jpegd、jpege×4、IEP、rkvenc×2、rkvdec×2、av1d、VOP |
| rk-iommu | ISP、ISPP、CIF 的 6 个 | disabled | 摄像头通路（板上未启用） |
| 无 | — | — | GMAC `fe1b0000`/`fe1c0000`、SATA `fe230000`、RGA2 `fdb80000`、DWC3 `fc000000`/`fc400000`、EHCI/OHCI、eMMC `fe2e0000`、SD `fe2c0000`、PL330 `fea10000`/`fea30000`/`fed10000`、Mali `fb000000` |

PCIe 控制器（板上启用的是 `pcie2x1l0` `fe170000` 与 `pcie2x1l2` `fe190000`）只有 `msi-map`（都指向 ITS0 `fe640000`），没有 `iommu-map`：
厂商系统里 PCIe 设备的 DMA 不经过 SMMU。`mmu600_php` 对应哪些主设备，DTB 里没有写，要查 TRM。

## PCIe 端点与控制器（厂商 SDK，2026-12-10 核对）

来源：SDK `kernel-6.1` 的 `rk3588s.dtsi` / `rk3588.dtsi` / `rk3588-firefly-roc-rk3588-rt.dts(i)`、`u-boot/configs/rk3588_defconfig`。
这些是从 DTS 读出的事实，还没有上板核实。

- **板上焊着一个端点**：`pcie2x1l2` 后面的 RTL8125（2.5G 网卡，`FF_PCIE2_1L2`），是 HV-292 的直通对象。
  `pcie2x1l0` 留给 WiFi/BT 模组（有没有插要看实物）；M.2 槽与 SATA2 复用，默认是 SATA。
- **`pcie2x1l2` 控制器**：

  | 项 | 值 |
  |---|---|
  | APB（client 寄存器，LTSSM 等） | `0xfe190000` +64 KB |
  | DBI（DWC 端口寄存器、iATU） | `0xa41000000` +4 MB |
  | 配置空间窗口 | `0xf4000000` +1 MB |
  | I/O 窗口 | `0xf4100000` +1 MB |
  | 32 位 MEM 窗口 | `0xf4200000` +14 MB |
  | 64 位 MEM 窗口 | `0xa00000000` +1 GB |
  | 总线号 | `0x40`–`0x4f` |
  | `msi-map` | RID `0x4000` 起 → ITS0 DeviceID `0x4000`，共 `0x1000` 个 |
  | 中断 | SPI 253 / 252 / 251 / 250 / 249 = sys / pmc / msg / legacy / err；INTA–D 经 legacy 中断控制器（SPI 250 级联） |
  | 时钟 | `ACLK_PCIE_1L2_{MSTR,SLV,DBI}`、`PCLK_PCIE_1L2`、`CLK_PCIE_AUX4`、`CLK_PCIE1L2_PIPE` |
  | 复位 | `SRST_PCIE4_POWER_UP`、`SRST_P_PCIE4` |
  | PHY | `combphy0_ps`（naneng combphy），经 `php_grf` 选路 |
  | PERST# | GPIO3_D1，高有效 |
  | 电源域 | `RK3588_PD_PCIE` |

  2026-12-24 补：所以 RTL8125 的 INTx 不能直通：INTA–D 不是各自一条 GIC SPI，而是汇总到 legacy SPI，要读 `PCIE_CLIENT_INTR_STATUS_LEGACY`（APB 寄存器）解复用（Linux `pcie-dw-rockchip.c`）。直通它要把控制器的寄存器一起交出去；rk3588 的 `BOARD_PCIE_INTX` 是 0（没有 INTx 可直通），`pci=nomsi` 不可行。RTL8125 在 VM1 里走 MSI-X → vITS → LPI。

- **U-Boot 不初始化 PCIe**：`rk3588_defconfig` 没有 `CONFIG_PCI`。从 U-Boot 直接进 hypervisor 时，控制器、PHY、时钟都还关着。
  所以直通前要有人把链路拉起来：要么 hypervisor 自己做 DWC 初始化（时钟门控、复位、combphy、PERST#、LTSSM、iATU），
  要么交给一个 guest 的 Linux 驱动。前者是 HV-292 的主体工作。
- **`mmu600_pcie` 的依赖**：DTS 节点里没有 `clocks`、`power-domains`，任何 PCIe 节点也没有 `iommu-map` 指向它。它的时钟、电源域和
  RID → StreamID 映射仍要查 TRM 或上板核实。在确认之前，仍然不能在 U-Boot 里 `md` 它（见下方“未核实”）。

## 安全启动与安全存储（厂商 SDK，2026-12-10 核对）

来源：SDK 的 `u-boot/configs/rk3588_defconfig`、`u-boot/scripts/fit-core.sh`、`u-boot/Kconfig`、`rkbin/bin/rk35/`、
`rk3588-firefly-common.dtsi`。没有上板，板上 OTP 的状态未知。

```mermaid
flowchart LR
    ROM[BootROM] -- "OTP 里的公钥 hash" --> LDR[DDR init + SPL]
    LDR -- "SPL_FIT_SIGNATURE" --> ITB["uboot.itb：BL31 + BL32(OP-TEE) + U-Boot"]
    ITB -- "FIT_SIGNATURE" --> HV["签名 FIT：hypervisor + VM0 Image/initramfs/dtb"]
```

- **RK3588 没有 TF-A BL2**：TF-A 只提供 BL31。验签的是 SPL（验 `uboot.itb` 里的 BL31、OP-TEE、U-Boot）和 U-Boot
  （验下一级 FIT）。所以 HV-67 原描述里“BL2 验签 BL33/hypervisor”在这块板上不成立，hypervisor 由 U-Boot 验。
- **出厂配置不验签**：`rk3588_defconfig` 有 `SPL_FIT_HW_CRYPTO`、`SPL_ROCKCHIP_SECURE_OTP`、`RSA`，但没开
  `SPL_FIT_SIGNATURE` 和 `FIT_SIGNATURE`。
- **打开就回不去**：`fit-core.sh --burn-key-hash` 把公钥 hash 烧进 OTP，之后 BootROM 只认这把钥匙签过的 loader。
  这是不可逆的硬件操作，只能由用户决定。
- **和现在的上板方式冲突**：`FIT_SIGNATURE` 会选上 `CONSOLE_DISABLE_CLI`，U-Boot 命令行没了，`boot.scr` 加载和
  `hv-boot*.py` 都不能用。验签版本只能是另一套板级镜像。
- **决定**：要做时，把 hypervisor 和静态 VM0 的 Image/initramfs/dtb 打进同一个签名 FIT，由 U-Boot 一次验完，
  hypervisor 不为静态镜像另写验签代码；DM 启动的 VM 的镜像和 guest UEFI Secure Boot 另算。
- **安全存储**：厂商 OP-TEE 是 `rk3588_bl32_v1.17.bin`。U-Boot 开了 `OPTEE_ALWAYS_USE_SECURITY_PARTITION`，
  也就是安全存储写在 eMMC 的 security 分区，而不是 RPMB。板上 eMMC 接在 `sdhci`（`0xfe2e0000`，8 bit，HS400），
  RPMB 是否已配置要上板看。虚拟 RPMB（HV-65）还依赖 OP-TEE 中介层的上板验收（HV-34）。

## 直通白名单（决定）

- **PCIe 端点**：唯一的候选。要先启用 `mmu600_pcie`，在 guest/host 侧补 `iommu-map`（RID → StreamID），
  再上板核实 SMMU-600 的 IDR 与 StreamID 映射。现有的 SMMUv3 驱动在 QEMU 上可用；2026-12-28 更正：板上的双 Linux 镜像（`linux_smmu`）自 2026-12-13 起就用它隔离 PCIe 网卡（`0xfc900000`）。
- **rk-iommu 后面的设备**：不进白名单。rk-iommu 不是 ARM 架构 IOMMU，本仓库没有驱动；而且都是 GPU/VPU 类多媒体设备，路线图 XL-007（Jira HV-89）已明确不做。
- **没有 IOMMU 的设备**：不进白名单。本仓库的 Linux VM 都是 IPA ≠ PA（VM0 的 IPA `0x40000000` 落在 PA `0x80000000`），
  guest 驱动把 IPA 写进设备的 DMA 地址，设备会写到错误的物理内存。只有 1:1 映射并接受“VM 可 DMA 到任意物理地址”时才可能直通，本仓库不做。

## GIC

| 寄存器 | 读数 | 含义 |
|---|---|---|
| `GICD_PIDR2` `0xfe60ffe8` | `0x3b` | ArchRev = 3：GICv3 |
| `GICD_TYPER` `0xfe600004` | `0x007b040f` | ITLinesNumber 15（512 个 INTID）、SecurityExtn、MBIS、LPIS = 1；DVIS = 0；IDbits = 15（16 位 INTID） |
| `GICD_IIDR` `0xfe600008`（2026-12-24 补） | `0x0201743b` | ProductID 0x02 = GIC-600，Variant 1，Revision 7，Implementer 0x43B = Arm。当作 r1p6，未对照 TRM 核实 |
| `GITS_TYPER` `0xfe640008`、`0xfe660008` | `0x00000013_0001ef31`（两个 ITS 相同） | Physical = 1，**VLPIS = 0**：没有 GICv4 的 vLPI 直接注入 |

结论：GICv4 / v4.1 直接注入在 RK3588 上不可用，路线图 HV-020（Jira HV-114、HV-166）对本板不适用。

> 2026-12-24 补（U-Boot `md.l 0xfe600000 4`，hypervisor 启动前）：GICD_CTLR 读 `0x00000012`（非安全视角：ARE_NS、EnableGrp1NS），TYPER、IIDR 见上表。ITLinesNumber 15 意味着实现了 INTID 0–511，也就是 **480 个 SPI**（INTID 32–511），不是 GICv3 允许的上限 988 个；ESPI = 0。GIC-600 勘误 1494863（写已使能 SPI 的 IROUTER 可能卡住）是否适用于这个版本没有确认，hypervisor 改路由时一律先关这条线（[直通 SPI 改路由报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)）。

## EL2 定时器（CNTHP）

hypervisor 的 10 ms 抢占节拍挂在 hv_timer 上，hv_timer 独占 CNTHP（PPI 26）。板上 VM0、VM1 共用 pCPU0/1。
VM0 两个 vCPU 都跑死循环之后，相隔 5 秒取两次 EL2 `stats`：

| vCPU | WFX 前 → 后 | IRQH 前 → 后 |
|---|---|---|
| VM0.0 | 80195 → 80195 | 552 → 1822 |
| VM0.1 | 150997 → 150997 | 509 → 1779 |
| VM1.0 | 80310 → 80817 | 113 → 117 |
| VM1.1 | 151112 → 151620 | 142 → 152 |

VM0 两个 vCPU 的 WFX 不变（一次都没让出），VM1 的 WFX 仍在增长（在同一对 pCPU 上运行），VM1 随后也正常进 shell 并完成 `sleep 5`。
能让出 pCPU 的只有 CNTHP 节拍抢占，所以 CNTHP 在板上能触发。

## CPU 标识与 EL2 入口的 IMPDEF 控制寄存器（2026-12-25 实测）

develop 的 hypervisor 加只读打印，8 个 pCPU 进入 EL2 时（pCPU0 在 `cpu_arch_init`，其余 7 个在 `secondary_main`）各读一次；
guest 的读取来自同一次上电的探测场景（[spec](../../superpowers/specs/2026-12-25-arm-impdef-sysregs.md)）。

| 项目 | pCPU0–3 | pCPU4–7 |
|---|---|---|
| `MIDR_EL1` | `0x412fd050`：Arm，part `0xd05` Cortex-A55，r2p0 | `0x414fd0b0`：Arm，part `0xd0b` Cortex-A76，r4p0 |
| `ACTLR_EL2`（EL2 入口，固件留下的值） | `0x0` | `0x0` |
| `HACR_EL2`（EL2 入口） | `0x0` | `0x0` |
| `CLUSTERCFR_EL1`（S3_0_C15_C3_0，guest 在 pCPU0 / pCPU4 读） | `0x07bfda77` | `0x07bfda77` |
| `CLUSTERIDR_EL1`（S3_0_C15_C3_1，同上） | `0x41` | `0x41` |

part 号对照 Linux `cputype.h`。2026-12-26 补：按 Linux 6.12.103 的勘误表，本板 A55 r2p0 受 1530923、2441007 影响，A76 r4p0 受 4193800 影响、不受 1165522、1286807 影响（[推测 AT](../../superpowers/specs/2026-12-25-arm-speculative-at.md)、[重复 TLBI](../../superpowers/specs/2026-12-26-arm-repeat-tlbi.md)）。侧信道：A76 受 Spectre-BHB（循环 k=24）和 Spectre-v4（有 SSBS，硬件缓解）影响，Spectre-v2 因 CSV2 不受影响；A55 三者都不受影响（[Spectre-BHB](../../superpowers/specs/2026-12-26-arm-spectre-bhb.md)）。`ACTLR_EL2 = 0` 表示固件没有放开 EL1 对 CPU* / CLUSTER* 控制寄存器的写：探针里 CPUACTLR_EL1 的
写回陷入了 EL2，读则都读到了值。DSU 的 C3 一组的寄存器名凭记忆，没有对照 DSU TRM，两个值也没有按位解读。hypervisor 现在在每个
pCPU 上把 `ACTLR_EL2`、`HACR_EL2` 写 0，不再依赖固件。

## 勘误普查（2026-12-26）

按 Linux 6.12.103 的勘误表、TF-A v2.12 的 CPU 列表和 Arm 公开页面，对照本板的 A55 r2p0、A76 r4p0、DSU、GIC-600、MMU-600，除上面已处理的
以外，**没有需要 EL2 改代码的勘误**。A55、A76、MMU-600 与 GIC-600 的勘误原文（SDEN）没有读到，结论依据上述二手来源。

- GIC-600 的 `GICD_IIDR` 为 `0x0201743b`，Revision 字段 7 对应 r1p6（GIC-600 TRM 的表，网页）。勘误 1494863 在这个版本范围内；它的原文没有找到，
  GIC-600AE 的同类勘误 1568841 给出的规避是先关闭 SPI 再改路由，EL2 的直通 SPI 改路由已经这样做。
- A55 1024718（硬件脏位）：EL2 不用硬件 AF / 脏位；门禁内核没有打开 `ARM64_HW_AFDBM`，也不涉及。
- A76 上的 1791580、1946160 只影响 LSE 原子指令，EL2 的二进制里没有；2743102 只在核下电时出现，EL2 不调用固件的 CPU_OFF。固件是否做了
  这些规避没有核实。

## 未核实

- MPAM：Cortex-A76/A55 的 TRM 没有 MPAM，但没有在板上读 `ID_AA64PFR0_EL1.MPAM`。路线图 HV-031（Jira HV-82）已关闭，不再跟进。
- `mmu600_php` 的主设备列表，以及两个 SMMU-600 的 IDR（要先确认时钟与电源域已打开再读，否则可能挂总线）。

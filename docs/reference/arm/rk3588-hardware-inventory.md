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

## 直通白名单（决定）

- **PCIe 端点**：唯一的候选。要先启用 `mmu600_pcie`，在 guest/host 侧补 `iommu-map`（RID → StreamID），
  再上板核实 SMMU-600 的 IDR 与 StreamID 映射。现有的 SMMUv3 驱动在 QEMU 上可用，板上未跑过。
- **rk-iommu 后面的设备**：不进白名单。rk-iommu 不是 ARM 架构 IOMMU，本仓库没有驱动；而且都是 GPU/VPU 类多媒体设备，路线图 XL-007（Jira HV-89）已明确不做。
- **没有 IOMMU 的设备**：不进白名单。本仓库的 Linux VM 都是 IPA ≠ PA（VM0 的 IPA `0x40000000` 落在 PA `0x80000000`），
  guest 驱动把 IPA 写进设备的 DMA 地址，设备会写到错误的物理内存。只有 1:1 映射并接受“VM 可 DMA 到任意物理地址”时才可能直通，本仓库不做。

## GIC

| 寄存器 | 读数 | 含义 |
|---|---|---|
| `GICD_PIDR2` `0xfe60ffe8` | `0x3b` | ArchRev = 3：GICv3 |
| `GICD_TYPER` `0xfe600004` | `0x007b040f` | ITLinesNumber 15（512 个 INTID）、SecurityExtn、MBIS、LPIS = 1；DVIS = 0；IDbits = 15（16 位 INTID） |
| `GITS_TYPER` `0xfe640008`、`0xfe660008` | `0x00000013_0001ef31`（两个 ITS 相同） | Physical = 1，**VLPIS = 0**：没有 GICv4 的 vLPI 直接注入 |

结论：GICv4 / v4.1 直接注入在 RK3588 上不可用，路线图 HV-020（Jira HV-114、HV-166）对本板不适用。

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

## 未核实

- MPAM：Cortex-A76/A55 的 TRM 没有 MPAM，但没有在板上读 `ID_AA64PFR0_EL1.MPAM`。路线图 HV-031（Jira HV-82）已关闭，不再跟进。
- `mmu600_php` 的主设备列表，以及两个 SMMU-600 的 IDR（要先确认时钟与电源域已打开再读，否则可能挂总线）。

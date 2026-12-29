# 设备或 vCPU 可能在用时的 Stage-2 拆块

- 状态：完成（不改代码）
- 基线：develop 5b4fd1c8，文中行号按基线；`hypercall.c` 只写函数名
- 起因：[Stage-2 并发测试](2026-12-27-stage2-race-test.md) 的 D3 与已知缺口 1

## 结论

1. **CPU 侧：产品代码没有问题。** 目标 VM 的表只在它没有 vCPU 运行时才会改，恢复运行前整个 VMID 已失效。例外只在测试镜像 `svm_fwb`：它的钩子拆正在运行的调用方 VM 的块。
2. **SMMU 侧有一条路径，仓库里没有程序走它。** 带直通设备的 DM 拉起的 VM，撤掉 SMMU 块里的一部分 RAM 时，设备可能正在 DMA。Service VM 里的特权进程用 HSM ioctl 就能做到（见“怎样走到”），内核直接发 hypercall 也行。
3. **走到时，SMMUv3 上隔离不受影响（规范，2026-12-28 补：IHI 0070 H.a §3.20.1），受影响的是这个 VM 自己的设备**：在 BBML 0 的 SMMU 上，它对这一块的 DMA 可能被中止。
4. **VT-d 不适用第 3 条**：同一路径上有隔离缺口，已在另一片修复，见“未决问题”。
5. arm64 只改正文档，写明哪种改动出现时必须重做，以及那时用哪个方案。

任务描述里“SMMU 走同一份 Stage-2 表”与代码不符：SMMU 域有自己的根、页池和 VMID（`smmuv3.c:89-90`、`:100`），由 `iommu.c` 跟着 CPU 的表改。两边的拆块要分开看。

## 谁会拆块

拆块只发生在 `s2_unmap` / `s2_protect` 的范围端点落在块内时（`s2_table.c:351-362`）。`s2_map` 从不拆块；它的回滚按原粒度撤回，也不拆。

| 调用方 | 改哪份表 | 当时谁可能在跑 | 会不会拆 |
|---|---|---|---|
| `stage2_init` 建表、io_req 页（`stage2.c:173-188`） | CPU | 都没有：根还没写进 VTTBR | 不会，只有 map |
| `HC_VM_MEM_REGION` MAP（`mem_region_locked`），含失败回滚 | CPU，随后 SMMU | vCPU：无（CREATED，或暂停且静默，`mem_region_locked` 开头检查）。设备：可能在 DMA | 不会。回滚在各段 map 的边界上 |
| `HC_VM_MEM_REGION` PROTECT（`mem_region_locked`） | 只有 CPU（域不跟，见那里的 `shortcut:`） | 同上 | 会拆 CPU 的块。HSM 不发 PROTECT |
| `HC_VM_MEM_REGION` UNMAP（`mem_region_locked`） | CPU | vCPU：无 | 部分 UNMAP 会拆 |
| 同上，`iommu_vm_unmap`（`iommu.c:167`） | **SMMU** | **已接上的设备可能在 DMA**：暂停 VM 不会停设备 | **部分 UNMAP 会拆。只限 DM 拉起的 VM 的 RAM 窗口**（`in_ram`，`iommu.c:142`） |
| 直通 PCI 的 BAR 映射 / 撤回，绕开 MSI-X 页（`pci_vdev.c:668`） | 只有 CPU | 目标 CREATED 或在 create / destroy 中 | 不会。洞是事先留的，撤回用同样的范围 |
| 平台设备 `pt_mmio.c:73`、`:96` | 只有 CPU | CREATED | assign 整段，不会；deassign 自本批起逐页，窗口含 2 MB 块时会拆（现在没有这样的板子） |
| 测试镜像 `svm_fwb`：`tests/svm/fwb_hook.h`，由 `vmexit.c` 调用（`CONFIG_SVM_FWB`） | CPU | **调用方 VM 自己是活的**：调用的 vCPU 停在 EL2，VM 没有暂停。没有直通设备 | **会**：对一页 PROTECT，拆它 2 MB 的 RAM 块。不进产品镜像 |
| 设备接入：填域、ITS 门铃页（`iommu.c:118-120`） | SMMU | 这个 VM 还没有接上的设备 | 不会，只有 map |
| 设备收回、`block_all`、destroy | SMMU 整体拆除 | 设备先 detach（`iommu.c:70-78`、`:180-191`） | 不会 |
| ivshmem BAR2（`ivshmem.c:65-90`） | 只有 CPU（在 MMIO 窗口，不在 RAM 窗口） | vCPU 已暂停 | 不会，整段 |
| 静态 VM 重启时恢复 RAM；GICD / GICR / ITS 陷入窗口 | 不改表。陷入窗口从来没有映射 | - | 不会 |

**怎样走到**（按代码推出，没有跑过）
1. 用两次 `SET_MEMSEG` 给 CREATED 的 VM 相邻的两段 1 MB，它们在同一个物理连续的 2 MB 大页里，IPA 也按 2 MB 对齐。CPU 侧是两次 map，得到 4 KB 页。
2. `ASSIGN_DEVICE`：`iommu.c` 的 `next_run` / `mirror` 把两段并成一段，SMMU 侧得到一个 2 MB 块。
3. START，guest 让设备开始 DMA，再 PAUSE。
4. `UNSET_MEMSEG` 其中一段：HSM 的整段匹配通过，CPU 侧不拆，**SMMU 侧拆块**。

直接发 hypercall 时，一次部分 UNMAP 就够，两侧都可能拆。

**仓库里的程序都不这样做**
- `UNSET_MEMSEG` 要求基址和长度与某次 `SET_MEMSEG` 完全相同（`hsm_main.c` `hsm_unset_memseg`）。
- `MEM_REGION` ioctl 只撤它自己映射的那一页（`hsm_mem_region_locked`）。
- DM 的 RAM 是一个 memseg（`vmmapi.c` `vm_setup_memory`），运行中不撤；没有 balloon，`--reclaim` 是销毁整个 VM。
- `hsm_fuzz` 会随机 SET / UNSET，但不碰 `ASSIGN_DEVICE`，每次最多 4 页。

**实测**：临时在拆块、SMMU map、SMMU unmap 三处加打印（`rk3588-gates/livesplit/arch/probe.diff`，未提交），在 D 上跑一次 `make test-linux`，全部步骤通过：
SMMU map 154 次，SMMU unmap 0 次，**两份表合计拆块 0 次**（`arch/linux-probe-console.log`）。
这次运行包含实时 VM2 的多次 `--pt`、2 MB 页的 RAM、ivshmem、VM1 重启。同样的打印在 host 用例 `dma_unmap` 里会出现，说明探针有效。
unmap 0 次说明拆块的路径在门禁里**根本没有被试过**：这次运行只证明门禁走不到它，“没有程序走它”靠的是上面的代码阅读。
`arch/linux-probe.log` 末尾的 `rc=2` 不是门禁失败：为了取回控制台日志，探针的 Makefile 在通过标记 `PROBE-GATE-PASS` 之后加了 `; false`（`run.sh` 只带回失败任务的日志）。

## 架构与硬件

Arm ARM（DDI 0487）和 SMMU 规范（IHI 0070）原文没有读到，标“推断”的是按二手来源和已知规则推出的。
**2026-12-28 补**：[SMMUv3 的写入次序](2026-12-28-smmuv3-config-order.md)一片取得了 IHI 0070 H.a，SMMU 侧的两行已按原文改；CPU 侧仍是推断。

| 项目 | 内容 | 依据 |
|---|---|---|
| 级别 0 | 改块大小必须先写无效项、失效，再写新项（BBM）。不这样做，TLB 里可能同时有块和页两种项 | SMMU：规范 §3.21.1，与 Linux 提交说明（见下）一致；CPU 侧为推断 |
| 级别 1 / 2 | 级别 2 允许直接换大小，SMMU 从多个命中项里任选一个即合规；CPU 仍可能报 TLB conflict abort。级别 1 要借助 nT 位（推断） | QEMU 提交 f8e7163d、75d08a40；[Linux BBML2 讨论](https://lkml.iu.edu/hypermail/linux/kernel/2412.1/05981.html) |
| 违反时的后果 | CPU 报 TLB conflict abort，SMMU 中止访问并记 `F_TLB_CONFLICT`（0x20），或者用几个项混合出的结果。不会越出该 VMID 本来能到的地址 | SMMU：规范 §3.20.1，与 BBML 级别无关（§3.21.1）；检测和上报都不是强制的。CPU：推断 |
| Cortex-A55 / A76 | `ID_AA64MMFR2_EL1` = 0x1011，BBM（位 55:52）= 0 | QEMU `tcg/cpu64.c:228`、`:361` 的模型值，没有在板上读 |
| RK3588 的 MMU-600 | SMMUv3.1；BBML 是 v3.2 才有的字段，按级别 0 处理。Intel Agilex 5 的 SMMU TCU 在这几位上也是保留 0 | 推断。板上寄存器没有读，也不允许读 |
| QEMU SMMUv3 | IDR3.BBML = 2；代码里没有产生 `F_TLB_CONFLICT` 的地方 | `hw/arm/smmuv3.c:309` |

所以 **QEMU 上测不出这个问题**，拆块时 DMA 正常不能证明 RK3588 上也正常。

**为什么 SMMUv3 上隔离不受影响**
- 新表 512 项的输出地址和属性与原块逐项相同（`s2_table.c:310-311`），混用新旧项也得到同一个地址（推断）。
- 被撤的页在 hypercall 返回前已清除，并完成了整个 VMID 的 `TLBI_S12_VMALL` + `CMD_SYNC`（`smmuv3.c:252-258`、`:278-286`）。块项和页项都在失效范围内，之后页才会还给 Service VM。
- 拆不成（表页用完）时设备全部 detach（`iommu.c:174-175`）。

**为什么 CPU 侧没有问题**
- vCPU 都不在 guest 里，没有架构上的访问；推测走表不会报 abort（推断）。
- 改表后、放锁前有整个 VMID 的广播 TLBI（`stage2.c` `stage2_region_op`），那时 VM 还没恢复。

**出了事能看到吗**：能。`F_TLB_CONFLICT` 不在 0x10–0x13 内，走 `evt_drain` 的另一支，打印 `[hv] SMMUv3: event 0x20 StreamID …`（限流，`smmuv3.c:162-168`）。前提是硬件选择上报（推断）。

## 参考实现

| 实现 | 做法 |
|---|---|
| KVM | vCPU 可能在跑，所以每次都 BBM：`stage2_try_break_pte` 先写锁定的无效项并失效，再 `stage2_make_pte`（`arch/arm64/kvm/hyp/pgtable.c:782`、`:821`） |
| Linux io-pgtable-arm 6.12 | 拆块，**没有** BBM：填好表后直接换掉块（`arm_lpae_split_blk_unmap`，`io-pgtable-arm.c:584`），和我们现在一样 |
| 之后的 Linux | 去掉拆块：部分 unmap 告警一次并返回 0。理由是 BBM 级别 0 下，SMMUv3 上这样做 “illegal/non-hitless”（[补丁](https://lists.infradead.org/pipermail/linux-arm-kernel/2024-November/976389.html)） |
| Xen | BBM：删旧项、失效、再写新表（`arch/arm/mmu/p2m.c:1020-1027`） |
| Xvisor | 不拆：`mmu_unmap_page` 找不到同粒度的项就返回失败（`arch/common/generic_mmu.c:592`） |
| bao | 拆：`mem_expand_pte` 先把项指向新表、失效，再填表（`core/mmu/mem.c:229`），中间会缺页 |
| 本工程的 AMD-Vi / VT-d | AMD-Vi 不拆，返回 -1，设备被挡住（`amdvi_tbl.c:86-87`）；VT-d 拆（`vtd.c:436`） |

## 这条路径

```mermaid
sequenceDiagram
    participant S as Service VM（HSM ioctl 或直接 hypercall）
    participant H as hypercall.c
    participant C as stage2.c（CPU 表）
    participant I as iommu.c / smmuv3.c（SMMU 域）
    participant D as 直通设备
    S->>H: PAUSE，等到静默
    Note over D: 不受暂停影响，可能还在 DMA
    S->>H: UNMAP SMMU 2 MB 块的一部分
    H->>C: 清掉这部分（CPU 侧是块就先拆），TLBI vmalls12e1is
    Note over C: 没有 vCPU 在跑
    H->>I: iommu_vm_unmap
    I->>I: 块项换成表项（没有 BBM）
    D-->>I: 对同一块 DMA：BBML 0 时可能中止
    I->>I: 清掉这部分，TLBI_S12_VMALL，CMD_SYNC
    I-->>H: 之后设备到不了这部分
    H-->>S: HC_OK，页可以收回
```

## 裁定

**不改代码。** 仓库里没有程序走到，走到时 SMMUv3 上也不破坏隔离，现有行为比几个小改法都好。

| 方案 | 不采用的理由 |
|---|---|
| 设备接着时拒绝部分 UNMAP（EBUSY） | 改变 hypercall ABI 上可见的行为，要由用户决定 |
| SMMU 侧不拆，走 `block_all`（同 AMD-Vi） | 不改 ABI，但把“可能中止几次 DMA”变成“设备一定被挡住，直到收回” |
| 先停设备，或把 STE 改成 abort 再拆 | EL2 没有通用的停设备手段；STE 改 abort 会丢掉窗口内的全部 DMA |
| 对 SMMU 做 BBM | 中间态下设备对整块 2 MB 的访问必然报 `F_TRANSLATION`，比现状更差。暂停 VM 帮不上忙，它停不了设备 |
| **SMMU 域对 DM 拉起的 VM 一开始就按 4 KB 页映射** | 正确，不改 ABI，改动只在 `iommu_arch_map`，**是以后的首选**。现在不做：128 MB 的 VM2 多用约 64 个表页（`linux_smmu` 的池共 88 页），更大的 VM 会接不上设备，SMMU 的 TLB 压力也变大，而今天没有人受益 |

**必须重做的触发条件**（任一出现）
1. 仓库里出现对运行过的、带直通设备的 VM 的部分 UNMAP，或把它的 RAM 分成多个 memseg 再单独撤其中一个：balloon、按页回收、热迁移。
2. 域开始跟随 PROTECT（`mem_region_locked` 里的 `shortcut:`），例如写保护做脏页跟踪。MAP 时的权限和类型现在也不进域（[参考映射测试](2026-12-28-stage2-model.md)的已知缺口 1）；只补这一项不会拆块，不算触发。2026-12-28 再补：有设备时，RAM 上没有 W 的 MAP、PROTECT 现在被拒绝（[spec](2026-12-28-dma-permissions.md)）；改成跟随权限时，这一条照样触发。
3. 真机日志里出现 `SMMUv3: event 0x20`。

**守卫**：不加断言和新测试。
- 断言会让 Service VM 的一次合法 hypercall 停住 hypervisor。
- 拆块后的结果已有测试：`stage2_race_test` 的 `dma_unmap`、`link_order_smmu` 在设备接着时拆 SMMU 的块；`dma_unmap` 还检查撤掉的页到不了、相邻页仍可达（探针确认确实拆了，`rk3588-gates/livesplit/arch/host-probe.log`）。
- 中间窗口在 QEMU 和 host 上都没有可信的模型，写了测试也只是在测模型。

## 范围

做（只有文档，一个 docs 提交）：
1. 本 spec。
2. [2026-12-27-stage2-race-test.md](2026-12-27-stage2-race-test.md) 已知缺口 1 改为“已裁定，见本 spec”。
3. [ADR-0025](../../adr/0025-stage2-allocator-and-vcpu-scoped-fault.md) 2026-12-27 段末尾加本 spec 的链接和触发条件。
4. [ADR-0043](../../adr/0043-arch-iommu-dma-isolation.md) 与 [arch-hook-contract.md](../../reference/arch-hook-contract.md) 的 `iommu_arch_unmap`：现在写“不拆块：失败 -1”，与 SMMUv3、VT-d 的实现不符。改为“AMD-Vi 不拆、返回 -1；SMMUv3、VT-d 会拆，整段都已映射时只有表页不够才返回 -1”。`iommu.h` 的注释已允许两种，不动。

不做：任何 `.c`、`.h`、测试；VT-d 的拆块（见“未决问题”）；PROTECT 不跟随域。

## 验收

| # | 条件 | 怎么查 | 怎样会假通过 |
|---|---|---|---|
| A1 | 产品代码和测试没有变化 | `git diff --stat 5b4fd1c8 -- hypervisor devicemodel guest tests Makefile` 为空 | 漏看未跟踪文件：再看 `git status` |
| A2 | 调用方表没有遗漏 | 重新搜 `s2_unmap(`、`s2_protect(`、`vm_arch_mem_region(`、`iommu_arch_unmap(`，逐个对上表格 | 只搜 `hypervisor/`：`tests/svm/s2perm_fixture.c` 也编入产品镜像（测试构建）。它整段撤掉再按页映射，不拆 |
| A3 | HSM 和 DM 没有部分 UNMAP | 搜 `HV_HSM_MEM_OP_UNMAP`、`vm_unmap_memseg`，核对范围与 MAP 时相同 | 只看 DM，漏了 HSM 的回滚 |
| A4 | 三处旧文档与代码一致 | 对照 `smmuv3.c:278`、`vtd.c:436`、`amdvi_tbl.c:86` | 只加新段落，旧的“不拆块”还留着 |
| A5 | 链接有效，Mermaid 能解析 | 仓库的文档检查；`mermaid-check/check.mjs` | 检查脚本没有扫到未跟踪文件 |

**RED / GREEN**：没有代码，不派。独立审查一次，按 A1–A5。
**门禁**：不需要 QEMU、x86 或 RK3588。触发条件出现、真的改代码时：先写“域里没有块”的 host 测试作 RED，再跑 `make host-test`、`make test`、`make test-linux`，并上 RK3588。

## 未决问题

**VT-d 的隔离缺口：已确认并修复**，见 [IOMMU 表的写入次序](2026-12-28-iommu-table-order.md)（3a5cc69c）。

- 缺口：父表项可能先于它指向的新表页到内存，不 snoop 的单元会按别的域的旧叶子翻译。拆块和 MAP 新增表页都会遇到。host 缓存模型上复现，没有在真机上见过。
- 修法：新表页先刷到内存，再写父表项。
- QEMU 复现不了：它的 IOMMU 直接读 guest 内存。
- AMD-Vi 页表的次序没有问题；另查出设备表的读没有 snoop，一并修了（1ad3e9c3）。

## 没有验证的部分

- 真机上拆块时 DMA 会怎样：没有测，也没有办法不写测试代码就测到。板上现有的直通只有静态 VM1 的网卡（`rk3588/board.h:98`），静态 VM 的域不跟随 hypercall，走不到这条路径。
- Arm ARM、MMU-600 TRM 的原文。SMMU 规范后来读了相关的几节，见“架构与硬件”。

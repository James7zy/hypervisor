# HV-028/通用：arch_iommu 接口与 DMA 归属表

**状态**：完成；独立评审的发现已处理。
**Linear**：H-222（父票 HV-028 / H-144）。**批次**：AMD-Passthrough（12-02 从 HV-Extended 移入，理由写在票上）。
**设计**：[ADR-0043](../../adr/0043-arch-iommu-dma-isolation.md)。本文只记范围、落点和评审。

## 范围

| 做了 | 没做（理由） |
|---|---|
| `include/iommu.h`、`common/mm/iommu.c`：请求方 → VM 表，`iommu_assign / release / vm_release / fault` | 任何 IOMMU 驱动（HV-028/AMD、HV-028/ARM、Intel-Passthrough） |
| 5 个编译期钩子 `iommu_arch_*`；arm64 与 x86 的 stub 报告“没有 IOMMU” | 原 XL-006 的 DM/HSM 声明 DMA 需求的协议：只在 ADR 里定形状，本批没有使用方 |
| `vm_destroy` 调 `iommu_vm_release`（设备先挡住，RAM 才可能给别人） | `HC_VM_MEM_REGION` 同步进域（等 DM 驱动的直通；代码里 `shortcut:` 注释） |
| 钩子契约表 26 → 31 个钩子 | 复位时对设备做 FLR（归 HV-027） |

选用的模式：Bridge（编译期钩子，ADR-0015），与 `ptdev.c` / `vm_arch_ptdev_*` 同形。放弃了运行期 ops 表（Strategy，ADR-0032 已否决），也没有让 arch 自己维护设备表。

```mermaid
classDiagram
    class iommu_c["common/mm/iommu.c"] {
        table[IOMMU_DEV_MAX]: vm, dev
        iommu_assign(m, dev)
        iommu_release(m, dev)
        iommu_vm_release(m)
        iommu_fault(dev, addr, write)
    }
    class arch["iommu_arch_*（AMD-Vi / SMMUv3 / VT-d）"] {
        present()
        map(m, gpa, pa, len)
        unmap_all(m)
        attach(m, dev)
        detach(dev)
    }
    class vm_lifecycle["common/vm/vm_lifecycle.c"] {
        vm_destroy(m)
    }
    iommu_c --> arch : 持 iommu_lock 调用
    arch ..> iommu_c : iommu_fault（不在钩子内）
    vm_lifecycle --> iommu_c : iommu_vm_release
```

## 测试

- `tests/host/iommu_test.c`，49 条断言。假后端按顺序记录每次钩子调用，覆盖以下情况：
  - 没有 IOMMU、没有 RAM、post-launched VM：拒绝，后端一次都没被调用；
  - map 失败、首个设备 attach 失败：回滚到空域；
  - 后续设备 attach 失败：不回滚，已有设备仍归原 VM；
  - 一个设备只能有一个主人，只有主人能释放；
  - 最后一个设备离开才清空域，并且先 detach 再 unmap；
  - `iommu_vm_release` 只影响本 VM；
  - 故障上报写出所属 VM，或写“unassigned”；
  - 表满后拒绝，不改动已有的域。
- `vm_lifecycle_test`：destroy 成功时调用一次 `iommu_vm_release`；arch 无法 destroy 时和 reset 时都不调用。

## 独立评审（关卡②，R3：DMA 隔离）

结论：approve with changes。

| 发现 | 处理 |
|---|---|
| M1 post-launched VM 的 `ram_pa` 为 0，会把从物理地址 0 开始的主机内存映射进它的域 | `iommu_assign` 拒绝非 `VM_LOAD_STATIC` 的 VM，加了 host-test，头文件和 ADR 写明 |
| m1 没写生命周期前置条件 | 头文件写明：调用方持 `vm_lc_lock`，VM 不是 EMPTY；锁序是生命周期锁 → 设备表锁 |
| m2 没写 attach 失败的契约 | 头文件和契约表写明：attach 失败时设备仍被挡住 |
| m3 没写“默认挡住” | `iommu_arch_present` 定义为“已启用，并且没接上的请求方都被挡住”；ADR 表写出三家的做法 |
| m4 reset 不处理在途 DMA | ADR 写明：影响只在本 VM 内，FLR 归 HV-027（2026-12-26 补：~~影响只在本 VM 内~~ 对运行期分配的 function 与借出的 VF 不成立；FLR 已做，见[直通设备复位](2026-12-26-pt-device-reset-on-reboot.md)） |
| m5 测试缺口 | 补了后续设备 attach 失败、已有域的 VM 遇到表满、post-launched 三个用例 |
| nits：AMD `Mode` / `DomainID`、SMMU 的 `CMD_CFGI_STE` / `CMD_SYNC` / `F_PERMISSION`、VT-d 失效、ATS | ADR 表补上；ATS 写为不启用 |
| nit：`iommu_assign` 不检查对齐 | 不改：静态配置的对齐由二级页表构建时检查（arm64 `stage2_build.c`，x86 `npt_map`） |

## 门禁

见 Linear H-222 的收口评论。

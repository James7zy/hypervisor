# 多架构目标：ARM64 主线、AMD 第二、Intel 最后；编译期选择后端

> **Status:** Accepted。**日期:** 2026-12-01。**归属:** XL-011（[H-206](https://linear.app/jamestam/issue/H-206)）。
> **修订:** [[0015-arch-boundary-core-vs-arch]] 的钩子可移植性问题从“x86/RISC-V 能否实现”改为
> “AMD 与 Intel 能否实现”；[[0016-acrn-model-roadmap-decisions]] 的终点形态扩展到三种架构。

## 背景

CLAUDE.md、ADR-0015、ADR-0016 只写“AMD/Intel”，没有说谁先谁后，现有 x86 设想照着 VMX 画；
RISC-V 是否在范围内也没有定论。2026-11-30 的多架构审查发现，公共 ABI 和通用层里还留着 ARM
语义，若不先定下目标和选择机制，AMD 接入时就要返工 ABI。这份 ADR 把 2026-12-01 已在 Linear
项目里执行的决定落到仓库。

## 决策

1. **三种架构都是交付目标，功能对等**：Service VM + HSM + 用户态 DM + virtio + 设备直通。
   优先级 **ARM64 > AMD（SVM/NPT）> Intel（VMX/EPT）**。
2. **Intel 最后做，主要移植 ACRN 的 `arch/x86`**（VMX、EPT、vLAPIC、VT-d）。许可上可行：
   仓库与 ACRN 同为 BSD-3-Clause（[[0031-repository-license]]）。
3. **AMD 先于 Intel 的理由**：ACRN 的 x86 代码是 VMX 形状的。如果第一个 x86 消费者是移植来的
   Intel 代码，通用层的接缝会长成 VMX 的样子；让没有现成参照、必须自己设计的 AMD 先走一遍，
   接缝才是真正架构中立的，Intel 移植时再去适配它。
4. **RISC-V 不做**。只要求 arch 边界（ADR-0015）不阻断它，不再为它回答钩子可移植性问题。
5. **编译期选择后端**：`ARCH=arm64|x86`；x86 再用 `X86=svm|vmx` 选厂商后端。目录约定
   `arch/x86/common`（长模式启动、页表、LAPIC/IOAPIC、ACPI、PIO、16550）+ `arch/x86/svm`
   + `arch/x86/vmx`。现有 `arch/x86/stub` 继续做链接检查，直到 AMD-Core 用真实后端取代它。
   **不引入运行期 ops 表**；只有当同一个 x86 二进制必须同时支持 SVM 和 VMX 时才重新评估。
   （2026-12-02 HV-053 注：这里的“PIO”指物理 `IN`/`OUT` 访问函数；guest 的端口 I/O 总线在通用层
   `common/io/mmio.c`，见 ADR-0006 HV-053 修订。）
6. **guest 平台按架构走各自的标准**：ARM 用 FDT + virtio-mmio + PL011；x86 用 ACPI +
   virtio-pci + PIO + PCI 配置空间（ACRN 模型）。DM 的 virtio 后端只写一份（ADR-0016 第 3 条），
   传输层按架构选。
7. **测试**：x86 场景先放 `make test-x86`，AMD-Core 出口（两个 Linux VM 到 shell）后并入
   `make test`。开发机是 Intel CPU，AMD 只能靠 QEMU TCG 模拟 SVM，够不够用由 AMD-Feasibility
   （HV-048）验证。
8. **通用层禁止出现的架构语义**：GIC 概念（LR、SPI/PPI/SGI、INTID 号段）、SMCCC/PSCI 功能号、
   ESR/EC/syndrome 位域、Stage-2/NPT/EPT 描述符、VMCS/VMCB 字段、vLAPIC 寄存器。通用层只用
   中性词：virq、exit reason、内存属性。ISA 编码归属沿用 ADR-0015（2026-11-27 段）。

```mermaid
flowchart TB
    subgraph common["common/（架构中立：virq、exit reason、内存属性）"]
        C["sched / vm / hypercall / io_req / DM 协议"]
    end
    subgraph arm["ARCH=arm64（主线）"]
        A["vGIC · Stage-2 · PSCI/SMCCC<br/>FDT + virtio-mmio"]
    end
    subgraph x86["ARCH=x86"]
        XC["arch/x86/common<br/>页表 · LAPIC/IOAPIC · ACPI · PIO"]
        S["X86=svm（第二）<br/>VMCB · NPT · AVIC"]
        V["X86=vmx（最后，移植 ACRN）<br/>VMCS · EPT · VT-d"]
        XC --> S
        XC --> V
    end
    C -- "*_arch_* 钩子（编译期绑定）" --> A
    C -- "*_arch_* 钩子（编译期绑定）" --> XC
```

## 现存的通用层架构语义（交给后续票）

| 位置 | 残留 | 处理 |
|---|---|---|
| ~~`common/vm/vcpu_stats.c`、`include/vcpu_stats.h`~~ | ~~按 ESR_EL2.EC 分类退出原因~~ | **已解决（2026-12-01，HV-043）**：EC 表移入 `arch/arm64/vmexit/exit_reason.c`；边界脚本新增 `gic-terms` 规则挡住回归，其余残留以带票号的临时豁免登记 |
| `include/hypercall.h` | ID 空间取自 SMCCC vendor 号段；`INJECT_IRQ` 写 SPI 32..1019；INTID 所有权 | XL-010：ABI 去 ARM 化（中性 virq 号、x86 用 vmcall 约定）——✅ ADR-0034（2026-12-01） |
| `common/irq/spi_q.c`、`include/spi_q.h` | “单个 SPI LR”的等待集合 | HV-042/通用：并入通用 virq 核心 |
| `include/vm.h` 注释、`vm_arch_inject_irq` | ~~vGIC/SPI 措辞~~（HV-043 已改为中性描述）；注入钩子与 `vcpu_arch_inject_irq` 重复 | HV-042/通用（合并钩子） |
| `include/hypercall.h`、`common/irq/intid_owner.*` | `HC_INTID_*`、INTID 所有权表（`gic-terms` 临时豁免） | XL-010——✅ 已改名 `irq_owner` / `HC_IRQ_OWNER_*`，豁免删除（ADR-0034） |

## Considered Options

- **运行期 ops 表（一份 x86 二进制同时支持 SVM 和 VMX）**：否决。没有这样的部署需求；
  函数指针表增加间接层，也让 host 测试和链接检查失去“缺钩子即链接失败”的保护。
- **Intel 先于 AMD（直接移植 ACRN）**：否决。最快拿到 x86，但通用接缝会被 VMX 塑形，
  AMD 接入时要拆（见决策 3）。
- **只做 ARM64，x86 留 stub**：否决。用户目标是三家对等；且只有第二个真实后端才能证明
  arch 边界（ADR-0015 至今只证明了“能编译、能链接”）。
- **保留 RISC-V**：否决。没有目标硬件和使用者，为它回答每个钩子的可移植性问题是纯成本。

## Consequences

- HV-042（通用 virq 核心）、HV-044（钩子契约表加 AMD 列、去掉 x86 stub 的 Intel 偏置）、
  XL-010（ABI 去 ARM 化）、HV-045、HV-047 以本 ADR 为前提，可以开工。
- 新钩子的评审问题变为：“AMD 和 Intel 各自怎么实现？”写进对应 spec。
- x86 构建变量 `X86=` 在 AMD-Core 落地时引入；在那之前 `ARCH=x86` 只构建 stub。

## 2026-12-03 修订：x86 厂商分层，对照 Xen 与 KVM

**问题**：Xen 的 `arch/` 下只有 `x86`，没有单独的 Intel / AMD 目录，本仓库还要不要分厂商？

**结论：要分，分在 `arch/x86` 下面一层，与 Xen、KVM 的做法相同。** Xen 也不是不分，只是没有分在 `arch/` 顶层。对照本地源码（`../xen`、`../linux-6.12.103`）：

| 层 | Xen | Linux KVM | 本仓库 |
|---|---|---|---|
| 厂商中立：exit 的含义、vLAPIC / vIOAPIC、指令模拟、PIO / MMIO、中断直通 | `xen/arch/x86/hvm/*.c`（约 2.3 万行） | `arch/x86/kvm/*.c` | `arch/x86/common/`（`vmexit.c`、`vintr.c`、`vlapic.c`、`vioapic.c`、`instr_emul.c`、`vm_x86.c`、`pci.c`、`pci_vdev.c`、`ioapic.c`…） |
| AMD 后端：VMCB、NPT、ASID、VMRUN | `hvm/svm/` | `kvm/svm/` | `arch/x86/svm/`（`svm.c`、`npt.c`、`svm_run.S`） |
| Intel 后端：VMCS、EPT、VPID、VMLAUNCH | `hvm/vmx/`（两个后端合计约 1.6 万行） | `kvm/vmx/` | `arch/x86/vmx/`（Intel-Core，未实现） |
| IOMMU | `drivers/passthrough/amd/`、`vtd/` | 不在 KVM 里：`drivers/iommu/amd/`、`intel/` | AMD-Vi 在 `svm/amd_iommu.c`、`amdvi_tbl.c`；VT-d 将放在 `vmx/`（Intel-Passthrough） |
| 后端选择 | 运行期：`hvm.c` 按 CPU 厂商调用 `start_vmx()` / `start_svm()`，得到函数表 `hvm_funcs` | 运行期：`kvm_x86_ops` | 编译期：`X86=svm\|vmx`；中立层只经 `common/vendor.h` 调用后端（XL-021） |

```mermaid
flowchart TB
    G["common/（ARM、x86 共用）"] -- "*_arch_* 钩子" --> XC
    subgraph x86["arch/x86"]
        XC["common/：厂商中立<br/>exit 模拟 · vLAPIC/vIOAPIC · PCI 直通 · 物理 IOAPIC"]
        VH["common/vendor.h<br/>访问函数接缝（编译期绑定）"]
        S["svm/：VMCB · NPT · ASID · AMD-Vi"]
        V["vmx/：VMCS · EPT · VPID · VT-d（待实现）"]
        XC --> VH
        VH -. "X86=svm" .-> S
        VH -. "X86=vmx" .-> V
    end
```

**为什么这一层省不掉**：两家的硬件接口本身不同（VMCB 与 VMCS、NPT 与 EPT、ASID 与 VPID、VMRUN 与 VMLAUNCH、AMD-Vi 与 VT-d）。三个项目都只在这些地方分开，其余代码共用。

**与 Xen / KVM 唯一的差别：选择时机。** 它们在运行期选，因为同一个发行版二进制要能在两种 CPU 上启动。本仓库维持决策 5 的编译期选择；重新评估的触发条件不变：同一个 x86 镜像必须同时跑在 AMD 和 Intel 机器上。到那时照 Xen 的 `hvm_funcs` 把 `common/vendor.h` 的后端一半改成函数表，中立层的调用点不用动。

**放置规则**（新代码按此判断）：只要一段逻辑在 VMX 上也成立，就放 `arch/x86/common`；只有读写 VMCB / VMCS、二级页表格式、标签、进入 guest 的指令、退出码解码和 IOMMU 硬件格式的代码才放进后端目录。`make check-arch-boundary` 的 `x86-vendor` 规则拦住 `common` 引用后端的头文件和 `VMCB_*` / `VMCS_*`。

**Linear 里的 AMD / Intel 批次是排期，不是架构。** 分成两条线，是因为验证平台不同（AMD 在 QEMU TCG 上验证，Intel 只能在 KVM 上验证）以及优先级（决策 1），不代表代码要按厂商另起一套。

**决策 5 的一处过时说法**：`arch/x86/stub` 已不存在。AMD-Core 落地后，它的钩子逐个被真实实现取代，最后一个文件 `stub/hooks.c` 在 HV-019/AMD（2026-12-02）删除；`make test-x86` 构建真实的 SVM 后端；`make test-x86-stub` 保留原名，现在只是构建默认配置的 x86 hypervisor，不再链接 stub。

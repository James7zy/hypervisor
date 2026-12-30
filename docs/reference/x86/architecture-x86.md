# 架构对照：x86 基座版 / Architecture on an x86 Baseline

> **本文性质**：这是一份**对照文档**，不是实现计划。本仓库的代码基座是 ARM64 EL2
> （`hypervisor/arch/arm64/`），本文把目标 ACRN 架构的 ARM 底座换成
> **x86-64 VT-x** 基座重画，并给出 ARM↔x86 的术语与机制对照，用途是：
>
> 1. 读 `../acrn-hypervisor`（x86 Type-1，本仓库的结构灵感来源）时能把它的概念映射回来；
> 2. 判断本仓库某个设计是「体系结构无关的通用虚拟化结构」还是「ARM 特有的实现细节」——
>    凡是两栏能一一对上的，通常属于前者，抽象层就该切在那里。
>
> 本文不改变路线图（路线图在 Linear）。`arch/x86/` 现在能在 QEMU TCG 上启动、起多核，并经 AMD SVM
> 跑测试 guest（XL-018/019、HV-052，`make test-x86`），以及单 vCPU 的 Linux 到 busybox shell（HV-054 L1，§6）；
> `make test-x86-stub` 仍把关“缺钩子即链接失败”。

配套阅读：[当前 ARM 架构](../arm/current-architecture.md)、
[目标架构](../arm/target-architecture.md)、
[ADR-0015](../../adr/0015-arch-boundary-core-vs-arch.md)。

---

## 0. 一句话对照

| | ARM64（本仓库） | x86-64（本文） |
| --- | --- | --- |
| Hypervisor 特权态 | **EL2**（独立异常级） | **VMX root operation, ring 0**（正交于 ring，不是新 ring） |
| Guest 内核态 | EL1 | VMX non-root, ring 0 |
| 进/出 guest | `eret` ↓ / 异常 ↑ | `VMLAUNCH`/`VMRESUME` ↓ / VM-exit ↑ |
| 二级地址翻译 | Stage-2（VTTBR_EL2） | **EPT**（Extended Page Tables, EPTP） |
| Guest 上下文存放 | 手写结构体 + 汇编 save/restore | **VMCS**（部分字段由硬件自动切换） |
| 中断虚拟化 | vGICv3 + 列表寄存器 ICH_LR<n> | vLAPIC + **APICv**（Posted Interrupt / virtual-APIC page） |
| 电源/固件接口 | PSCI over HVC | ACPI + **hypercall**（`VMCALL`） |
| DMA 隔离 | SMMU | **VT-d IOMMU** |

一句话：**结构完全同构，硬件把「上下文」这件事的分工划在了不同位置**——ARM 让软件显式
保存几乎所有状态，x86 把一大半塞进 VMCS 由硬件切换。这个差别是后文所有分歧的根源。

---

## 1. 顶层系统图（x86 基座）

对应 [目标架构](../arm/target-architecture.md) 的顶层图。ACRN 模型的形状不变——Service VM 里跑用户态
Device Model，User VM 用 virtio 前端——变的只是底座那一层。

```
+--------------------------------------------------------------------------------+
|                         Applications / Workloads                               |
|                                                                                |
|   +----------------------+     +----------------------+     +----------------+ |
|   | Linux Apps           |     | Android / Linux Apps |     | RT Apps        | |
|   | Mgmt / Cloud / UI    |     | IVI / HMI / General  |     | Control Tasks  | |
|   +----------+-----------+     +----------+-----------+     +-------+--------+ |
|              |                            |                         |          |
+--------------|----------------------------|-------------------------|----------+
               |                            |                         |
               v                            v                         v
+-------------------------------+   +------------------------+   +--------------+
|          Service VM            |   |        User VM          |   |   RTOS VM    |
|       Linux / SOS VM           |   |  Linux / Android Guest  |   | RTOS Guest   |
|                                |   |                         |   |              |
| +----------------------------+ |   | +--------------------+  |   | +----------+ |
| |    Device Model, DM        | |   | | Guest OS           |  |   | | RTOS     | |
| |                            | |   | |                    |  |   | | Kernel   | |
| | - Create / start VM        | |   | | - VirtIO frontend  |  |   | |          | |
| | - Emulate virtual devices  | |<---->| - Virtual devices |  |   | | RT tasks | |
| | - Handle VM exits / PIO    | |   | | - Guest drivers    |  |   | +----------+ |
| | - Provide VirtIO backend   | |   | | - Applications     |  |   |              |
| +-------------+--------------+ |   | +--------------------+  |   |              |
|               |                |   +------------+-----------+   +------+-------+
| +-------------v--------------+ |                |                      |
| | HSM driver (acrn_hsm)      | |                |                      |
| | ioctl + io_req shared ring | |                |                      |
| +-------------+--------------+ |                |                      |
|               |                                |                      |
+---------------|--------------------------------|----------------------|---------+
                |                                |                      |
                | hypercall = VMCALL             | VM Exit              |
                | VM lifecycle control           | EPT viol / PIO / MSR |
                v                                v                      v
+--------------------------------------------------------------------------------+
|                       Hypervisor  (VMX root, ring 0)                           |
|                                                                                |
| +--------------------+  +--------------------+  +----------------------------+ |
| | VM Management      |  | vCPU Scheduler     |  | Memory Manager             | |
| | Create / destroy   |  | vCPU dispatch      |  | EPT: GPA -> HPA isolation   | |
| +--------------------+  +--------------------+  +----------------------------+ |
|                                                                                |
| +--------------------+  +--------------------+  +----------------------------+ |
| | VM Exit Handler    |  | Interrupt Manager  |  | I/O Virtualization         | |
| | Decode exit reason |  | vLAPIC / APICv /   |  | MMIO / PIO bitmap /        | |
| | Forward to DM      |  | Posted Interrupt   |  | MSR bitmap / passthrough   | |
| +--------------------+  +--------------------+  +----------------------------+ |
|                                                                                |
|        CPU / Memory / Interrupt / Device Isolation & Virtualization             |
+--------------------------------------------------------------------------------+
                |
                v
+--------------------------------------------------------------------------------+
|                              x86-64 Platform / SoC                             |
|                                                                                |
| +----------------------+  +----------------------+  +------------------------+ |
| | x86 Cores            |  | Memory               |  | Platform Devices       | |
| | Intel Core / Xeon    |  | DDR RAM              |  | UART 16550 / I2C / SPI | |
| | ring 0-3 x           |  |                      |  | GPU / USB / PCIe       | |
| | (root / non-root)    |  |                      |  | NIC / NVMe / Display   | |
| +----------------------+  +----------------------+  +------------------------+ |
|          |                         |                         |                 |
|          +-------------------------+-------------------------+                 |
|                                                                                |
|        Intel VT-x / VMX root & non-root operation                              |
|        EPT (Extended Page Tables) — second-level address translation           |
|        Local APIC / x2APIC / APICv / IOAPIC                                    |
|        VT-d (IOMMU) for DMA isolation                                          |
|        ACPI / power management                                                 |
+--------------------------------------------------------------------------------+
```

**与 ARM 版的差异只有三处**（其余逐行同构）：

1. **底座那一栏**：EL2 → VMX root；Stage-2 → EPT；GICv3/GICv4 → LAPIC/APICv/IOAPIC；
   SMMU → VT-d；PSCI → ACPI + VMCALL。
2. **"Handle VM exits / MMIO"** 变成 **"Handle VM exits / PIO"**：x86 有独立的 I/O 端口
   空间（`IN`/`OUT`），这是 ARM 完全没有的第二条 I/O 通路，DM 必须同时处理 MMIO 和 PIO。
3. **多出 MSR bitmap**：x86 的大量"系统寄存器"是 MSR，通过 `RDMSR`/`WRMSR` 访问，
   要按位决定哪些陷入。ARM 的对应物是 `HCR_EL2`/`CPTR_EL2` 等一组 trap 使能位——
   粒度粗得多（按功能组，而非按寄存器）。

---

## 2. 特权层次图（x86 基座）

对应 [目标架构](../arm/target-architecture.md) 的特权层次图。**这是两个体系结构差异最大的一张图**：ARM 的 EL0–EL3
是一条线性的特权阶梯，hypervisor 住在比 guest 内核**更高的一级**；x86 的 VMX root/non-root
是**正交于 ring 0–3 的一个新维度**，hypervisor 和 guest 内核都在 ring 0，靠"哪一侧"区分。

```
+--------------------------------------------------------------------------------+
|                    x86-64 Privilege: two orthogonal axes                       |
|                                                                                |
|                 ring 3  (user)          |          ring 0  (kernel)            |
|   -----------------------------------------------------------------------------|
|                                          |                                     |
|   VMX non-root   Guest applications      |   Guest OS kernel                    |
|   (guest side)   Linux / Android / RTOS  |   Linux / Android / RTOS             |
|                  user space              |   - drivers, virtio frontends        |
|                                          |   - traps out on VM exit             |
|   -----------------------------------------------------------------------------|
|                                          |                                     |
|   VMX root       (Service VM userspace   |   Hypervisor                         |
|   (host side)     DM runs here, but as   |   - vCPU scheduling                  |
|                   ring 3 of the Service  |   - EPT (GPA -> HPA)                 |
|                   VM, i.e. still         |   - VM exit decode & emulate         |
|                   non-root — see note)   |   - interrupt virtualization         |
|                                          |   - device passthrough control       |
|                                          |                                     |
+--------------------------------------------------------------------------------+
|                    Optional firmware / security layer                          |
|                    SMM (System Management Mode) — orthogonal again;            |
|                    UEFI / ACPI provide the PSCI-equivalent power interface     |
+--------------------------------------------------------------------------------+
|                              x86-64 Hardware                                   |
|                                                                                |
|  x86 Cores | DDR Memory | LAPIC/x2APIC/IOAPIC | VT-d | PCIe | MMIO+PIO | DMA    |
+--------------------------------------------------------------------------------+
```

> **易错点**：ACRN 的 Device Model 是 Service VM 里的**用户态**程序，所以它在
> `VMX non-root, ring 3`——它并不比 User VM 更特权。它的权力来自 hypervisor 认可它的
> **hypercall 权限**（M12 里的 "Service VM privilege concept"），不来自 CPU 特权级。
> ARM 侧同理：Service VM 的 DM 在 EL0，靠 hypervisor 的 VM 角色标记而非 EL 取得特权。
> **这一点是体系结构无关的**，两边都成立。

对照 ARM 侧的线性阶梯：

```mermaid
flowchart LR
    subgraph ARM["ARM64：线性特权阶梯"]
        direction TB
        A0["EL0 用户态"] --> A1["EL1 Guest 内核"]
        A1 --> A2["EL2 Hypervisor 本仓库"]
        A2 --> A3["EL3 Secure Monitor / TF-A"]
    end
    subgraph X86["x86-64：ring x root/non-root 正交"]
        direction TB
        X1["non-root ring 3 Guest 用户态"] --> X2["non-root ring 0 Guest 内核"]
        X2 -->|"VM exit"| X3["root ring 0 Hypervisor"]
        X3 -->|"VMRESUME"| X2
    end
```

**为什么这个差别对代码有影响**：ARM 侧 hypervisor 有一整套**属于自己的**系统寄存器
（`VBAR_EL2`、`SP_EL2`、`TTBR0_EL2`……），guest 的 EL1 寄存器在硬件上是分离的一组，
但这不提供同核两个 vCPU 之间的隔离。当前 `vcpu_arch_run` 只搬运 GPR 和少量返回状态，
没有 FP/SIMD 保存；M11 还必须切换 EL1 系统寄存器、timer、vGIC 等状态。x86 侧
hypervisor 和 guest **共用同一组**架构寄存器（`RIP`、`RSP`、`CR3`、段寄存器……），
只能靠 VMCS 的 host-state / guest-state area 让硬件在每次 VM entry/exit 时整体换掉。

---

## 3. 世界切换：ARM `vcpu_arch_run` vs x86 `VMRESUME`

对应 [vcpu-run-world-switch.md](../arm/vcpu-run-world-switch.md)。本仓库 `vcpu_arch_run` 的三段式
（进 guest 汇编 / 出 guest 异常向量 / 彻底退出）在 x86 上塌缩成**一条指令边界**。

```mermaid
sequenceDiagram
    autonumber
    participant VR as 〔root〕vcpu_run C 代码
    participant HW as 〔HW〕VMCS + VMX 微码
    participant G as 〔non-root〕Guest 内核
    participant EH as 〔root〕vmexit_handler

    VR->>HW: VMWRITE 更新 guest-state 脏字段
    VR->>VR: 手动恢复 GPR 通用寄存器 VMCS 不管这些
    VR->>HW: VMRESUME
    HW->>G: 硬件加载 guest-state 区 RIP CR3 段 等
    Note over G: guest 正常执行 直到触发退出条件
    G->>HW: EPT violation / IN OUT / RDMSR / VMCALL / 外部中断
    HW->>EH: 硬件保存 guest-state 加载 host-state 回到 root
    EH->>EH: 手动保存 GPR
    EH->>EH: VMREAD exit_reason exit_qualification guest_rip
    EH->>EH: 按 exit_reason 分发 模拟
    EH->>VR: 推进 guest RIP 越过出错指令 返回循环
```

**逐项对照本仓库的实现**：

| 本仓库（ARM） | x86 等价物 | 差异要点 |
| --- | --- | --- |
| `eret` 进 guest | `VMLAUNCH`（首次）/ `VMRESUME`（后续） | x86 区分首次与后续；ARM 不区分 |
| `VBAR_EL2` 向量表接住 exit | 无向量表，VM exit 统一回到 VMCS 的 host `RIP` | x86 只有**一个**退出入口，分发全靠软件读 `exit_reason` |
| `ESR_EL2` 的 EC 字段分流 | `VMCS.exit_reason`（基本原因）+ `exit_qualification`（细节） | 同构：都是"硬件给一个编码，软件查表分发" |
| `FAR_EL2` + `HPFAR_EL2` 重建 IPA | `guest_physical_address` 字段（VMCS 直接给 GPA） | **x86 更省事**：不用拼接，硬件直接给出错的 GPA |
| ISS 解码访问宽度/寄存器/方向 | **无**——x86 必须**软件反汇编** guest 指令 | **x86 更麻烦**：变长指令集，ARM 的定长指令让硬件能把这些填进 ISS |
| `ELR_EL2 += 4` 推过出错指令 | `guest_rip += VMCS.exit_instruction_length` | 同构，但 x86 长度由硬件给（指令变长） |
| 当前仅保存 GPR/返回状态，完整 vCPU 状态待 M11 | VMCS 自动切换一部分，GPR/扩展状态仍需软件处理 | 静态绑核不保存 FP/SIMD 的假设不能直接用于同核调度；x86 也需处理 `XSAVE` 等状态 |

> **当前边界**：相似的流程不等于共同接口。`handle_exit` 解释 ARM EC/sysreg/PSCI，
> 仍在 `arch/arm64/vmexit/vmexit.c`；ISS 解码在同目录 `data_abort.c`。
> 只有 `mmio_access` 和 `common/io/mmio.c` 总线是架构无关的。x86 需要自己的退出
> 解码器，再把设备访问交给通用总线，不应让通用代码认识 ESR 或 VMCS 字段。

---

## 4. 二级地址翻译：Stage-2 vs EPT

对应 [stage2.md](../arm/stage2.md)、[stage2-l1-to-l2.md](../arm/stage2-l1-to-l2.md)、ADR-0004。

```mermaid
flowchart TD
    subgraph S2["ARM64 Stage-2 本仓库"]
        GVA["Guest VA"] -->|"Stage-1 guest 自己的页表 TTBR0_EL1"| IPA["IPA 中间物理地址"]
        IPA -->|"Stage-2 VTTBR_EL2 EL2 掌控"| PA["PA 物理地址"]
        IPA -.->|"无效描述符"| AB["Stage-2 data abort → EL2"]
    end
    subgraph EPT["x86-64 EPT"]
        GVA2["Guest VA"] -->|"guest CR3 页表"| GPA["GPA 客户物理地址"]
        GPA -->|"EPT EPTP hypervisor 掌控"| HPA["HPA 宿主物理地址"]
        GPA -.->|"权限不足或不存在"| EV["EPT violation → VM exit"]
    end
```

**术语对照**：

| ARM64 | x86-64 | 说明 |
| --- | --- | --- |
| IPA（Intermediate Physical Address） | GPA（Guest Physical Address） | 完全同义 |
| PA | HPA（Host Physical Address） | 完全同义 |
| `VTTBR_EL2`（含 VMID） | `EPTP`（EPT pointer） | 页表基址寄存器 |
| VMID | 无直接对应；用 **VPID** 标记 TLB 项 | ARM 的 VMID 同时管 Stage-2 TLB 与 ASID 空间；x86 把这拆成 EPT 缓存 + VPID 两件事 |
| Stage-2 data abort | **EPT violation**（VM exit reason 48） | 触发 trap-and-emulate 的同一个机制 |
| L1 block（1 GB）/ L2 block（2 MB）/ L3 page（4 KB） | 1 GB / 2 MB / 4 KB EPT 页 | **粒度完全一致**（都是 4 级 4 KB granule 页表） |
| "punch hole"：把 1 GB block 拆成 L2 table 再置某项无效 | 同样操作：拆 1 GB EPT 项为 2 MB 表，把目标项权限清空 | **ADR-0004 的整套推导在 x86 上逐字成立** |

> **可复用的是职责，不是寄存器接口**：页表格式、TLB 失效与激活流程需要各 arch
> 实现。当前通用代码经 `vm_arch_create()` / `vcpu_arch_load()` 进入 ARM Stage-2，
> 不直接调用 `stage2_*`；本仓库没有通用 `stage2_map()` API。移植成本尚未实证。

### 4.1 hypervisor 自己的页表（HV-038/x86）

`head.S` 的 4 GB 恒等映射（可读写执行）只用到 BSP 进 C。`cpu_arch_init` 第一行的 `x86_mmu_init`
（`arch/x86/common/mmu.c`）另建一套表再切 `CR3`，SVM 与 VMX 共用：

| 区间 | 权限 |
| --- | --- |
| 镜像（4 KB 页） | `.text` 与 AP 蹦床页只读可执行；`.rodata`、低 1 MB 只读 NX；`.data`、`.bss`（栈、各种池）读写 NX |
| 4 GB 内其余 2 MB 页 | 读写 NX |
| 每个静态 VM 的 RAM | 不映射；只能经 `cpu_arch_map_ram` 的 per-pCPU 窗口（256 GB 起）或 `cpu_arch_map_ram_slot`（512 GB + pa） |

`EFER.NXE` 必需（没有就停机），`CR0.WP` 总是开，`CR4.SMEP/SMAP` 按 CPUID 开。AP 蹦床在进长模式时
置 `LME | NXE`，`CR3` 取自蹦床副本里的 `x86_tramp_cr3`。设计与取舍见
[HV-038/x86 spec](../../superpowers/specs/2026-12-05-hv038-x86-design.md)。

`x86_mmu_init` 在写任何固定 PA 之前（第一处是把蹦床复制到 0x8000），先用 Multiboot 1 内存图核对静态布局（2026-12-21）：
- head.S 在清 `.bss` 之前把 EAX / EBX 存进 `x86_mb_magic` / `x86_mb_info`；Multiboot 头的 flags 置 bit 1，要求 loader 提供内存信息。
- 要核对的区间：镜像 `[__text_start, __bss_end)`、蹦床页、每个静态 VM 的 RAM、`boot_len` 非 0 时的 boot copy。每个区间都必须完全落在 type 1 的条目里（`mb_mmap.h` 的 `mb_mmap_covers`）。
- 任何一项不满足：打印 `x86: PA … is not RAM in the memory map` 并停机。
- magic 不对或没有内存图时，只打印一行警告。
- 布局仍是静态的，只核对，不按内存图放置（[spec](../../superpowers/specs/2026-12-21-x86-mmap-check.md)）。

---

## 5. 中断虚拟化：vGICv3 vs vLAPIC + APICv

对应 [vgic-injection.md](../arm/vgic-injection.md)、ADR-0001、ADR-0012。**这是移植成本最高的
子系统**——两边的硬件模型分歧最大。

```mermaid
sequenceDiagram
    autonumber
    participant DEV as 〔HW〕物理设备
    participant IC as 〔HW〕中断控制器
    participant HV as 〔root〕Hypervisor
    participant G as 〔non-root〕Guest 内核

    Note over DEV,G: ARM 稳态 timer 路径（PL011 不走 HW 转发）
    DEV->>IC: timer PPI 27 到 GICv3
    IC->>HV: 物理 IRQ 陷入 EL2 el2_irq_handler
    HV->>HV: vgic_inject_hw 写 ICH_LR n EL2 列表寄存器
    HV->>G: eret 进 guest 虚拟 IRQ 由 LR 呈现
    G->>G: guest 读 ICC_IAR1_EL1 EOI 全程不退出

    Note over DEV,G: x86 路径 APICv 开启时
    DEV->>IC: MSI / IOAPIC 到 LAPIC
    IC->>HV: 外部中断 VM exit 或 直接投递
    HV->>HV: 写 virtual-APIC page 的 VIRR 位 或 发 Posted Interrupt
    HV->>G: VMRESUME 硬件按 VIRR 自动注入
    G->>G: guest 读写 虚拟 APIC 寄存器 APICv 下不退出
```

| ARM64（本仓库） | x86-64 | 差异要点 |
| --- | --- | --- |
| GICv3 Distributor（GICD） | **IOAPIC**（+ MSI/MSI-X 直接寻址 LAPIC） | 都做"外设中断 → 路由到某个 CPU" |
| GICv3 Redistributor（GICR，每 CPU 一个） | **LAPIC**（每 CPU 一个） | 逐个对应，含 per-CPU 私有中断 |
| PPI（每 CPU 私有，如 timer） | LAPIC 本地中断源（LVT timer 等） | 逐个对应 |
| SPI（共享外设中断） | IOAPIC 引脚 / MSI | 逐个对应 |
| SGI（软件生成，核间） | **IPI**（Inter-Processor Interrupt，写 ICR） | 逐个对应；M9 的 SGI 虚拟化在 x86 = IPI 虚拟化 |
| **列表寄存器 `ICH_LR<n>_EL2`**（本仓库靠它注入） | **virtual-APIC page 的 VIRR 位图** | **模型不同**：ARM 是"最多 N 个待注入槽位"（本仓库固定用 LR0/LR1/LR2），x86 是"256 位的完整待决位图"——**x86 没有槽位耗尽问题** |
| HW 位 + pINTID（guest deactivate 释放物理 Active） | Posted Interrupt 可把中断直接投给运行中的 guest | 不能直接等同：当前 ARM timer 仍先陷入 EL2，HW 链接主要管理完成时机 |
| `vgicv3_mmio_init()` 陷入模拟 GICD/GICR | vLAPIC 陷入模拟（APICv 关时）/ APIC-access page（APICv 开时） | 同构：都是 trap-and-emulate 一组寄存器 |

> **HV-042/AMD 片 B1（2026-12-02）**：AMD 侧的 vLAPIC 寄存器模型在 `arch/x86/common/vlapic.c`（xAPIC 页，固定 `0xFEE00000`，NPF 经 HV-053
> 的解码分流过来）；注入只用 `EVENTINJ`，guest 不能接收时用 `V_IRQ` + VINTR 拦截当中断窗口（ADR-0033 B1 修订）。目前只有自 IPI；
> 片 C：LAPIC 定时器（一次性 / 周期 / TSC-deadline）挂在 vCPU 亲和 pCPU 的 `hv_timer` 队列上，虚拟时钟取 TSC 频率，到期回调置 IRR 并唤醒 HLT
> 中的 vCPU（ADR-0041 C 修订）。片 B2：x2APIC（`IA32_APIC_BASE` 的 EXTD、MSR 0x800–0x8FF 复用同一寄存器模型）、ICR 按物理 / 逻辑 /
> 简写目标给同一 VM 的 vCPU 发固定 IPI（XL-021 起是 `common/vintr.c` 的 `deliver_ipi`：BLOCKED 且可唤醒才唤醒、RUNNING 才 kick，2026-12-29 起 INIT 也一样；`common/vmexit.c` 的 `x86_exit_hlt` 在 BLOCK 后再查）。INIT / SIPI
> （AP 启动）由 HV-054 L2 实现（§6），跨 vCPU 投递从那时起在 SMP Linux 下运行。片 D：每 VM 一个 vIOAPIC（`arch/x86/common/vioapic.c`，
> 82093AA 版本 0x11、24 引脚，挂 VM 的 MMIO 总线 `0xFEC00000`）实现 ADR-0033 的 `vm_arch_virq_route` / `vcpu_arch_virq_raise`：RTE 变成
> 与 IPI 同一种消息走 `deliver_ipi`；电平线靠 vLAPIC 的 TMR 与 EOI 广播回 `virq_eoi`。vUART 的线 4 由此可认领。
>
> **当前接口**：`vgic_inject_sw/hw/spi/sgi` 都是 ARM 内部实现，LR0/1/2 分配不跨
> arch 边界。vuart 只请求 `vcpu_arch_inject_irq(target, irq)`；当前 arm64 只实现
> vuart SPI 用途。未来 x86 实现需要定义该请求如何交付，不能照搬 HW/pINTID 语义。

---

## 6. 电源与固件接口：PSCI vs ACPI + hypercall

guest 服务端在 `hypervisor/arch/arm64/vmexit/vpsci.c`；平台 SMC 客户端在
`arch/arm64/cpu/psci.c`。通用代码通过 `cpu_arch_power_on()` 启动物理核，不认识 PSCI。

| ARM64 | x86-64 | 说明 |
| --- | --- | --- |
| PSCI over `HVC`（`PSCI_VERSION`/`CPU_ON`/`CPU_OFF`/`SYSTEM_OFF`） | 无统一等价物：拆成 **ACPI**（S 状态、`_S5` 关机）+ **INIT-SIPI-SIPI**（启动 AP 核） | **x86 更零碎**：ARM 用一个 SMC/HVC 接口统一了"开核/关核/关机/重启" |
| `CPU_ON`（M9 用它拉起第二个 vCPU） | guest 发 **INIT-SIPI-SIPI** IPI 序列，hypervisor 陷入并模拟 | 同一目的，但 x86 要模拟一个三步握手时序。本仓库（HV-054 L2）：INIT 对 OFF 的 vCPU 是空操作，SIPI 按 `CPU_ON` 的形状启动它（实模式 `向量 << 12`），第二次 SIPI 被忽略。2026-12-21 起，发给运行中的非 vCPU0 的 INIT assert 会置 INIT_PEND，并 kick 或唤醒目标；目标在自己的 pCPU 上、进入 guest 之前（`x86_init_take`）转为 OFF。在那之前到达的 SIPI 先锁存，取走 INIT 时再启动。guest 因此可以让一个 CPU 下线再上线（[spec](../../superpowers/specs/2026-12-21-x86-init-reonline.md)） |
| `SYSTEM_OFF` / `SYSTEM_RESET` | guest 写 ACPI PM1a 控制端口（PIO 陷入）或三重故障 | x86 走 PIO 陷入路径 |
| HVC 作为 hypercall 载体（计划 M12 的 hypercall ABI） | **`VMCALL`** | 完全同构；ACRN 的 hypercall 就走 `VMCALL` |

**本仓库 x86 guest 的平台描述（HV-054 L1）**：没有固件，hypervisor 在 `vm_arch_create` 里替 Linux 的引导程序做事。
`arch/x86/guest/x86_boot.c` 读 QEMU 暂存在 guest RAM 的 bzImage，把内核放到 16 MB，写 `boot_params`（e820、命令行、
`tsc_early_khz=`），再写一组硬件精简（HW-reduced）ACPI 表：MADT 给出 LAPIC 与 vIOAPIC，DSDT 里有 COM1（`PNP0501`、IRQ 4；Service VM 另有 HSM0；`\_S5` 与 VM2 的 PCI0、RTC 见下），
FADT 的复位寄存器指向 0xCF9。精简模式让 Linux 不找 PIT / 8259；代价是没有预分配的 legacy IRQ，所以 COM1 的中断必须由
ACPI 设备给出（与 ARM 上 guest DTB 描述 PL011 的中断同一个角色）。设计与取舍：
[HV-054 spec](../../superpowers/specs/2026-12-02-hv054-x86-linux-design.md)，平台约定见 [ADR-0042](../../adr/0042-x86-guest-platform-description.md)。

guest 复位（L3）：命令行带 `reboot=acpi`，Linux 重启时写 0xCF9。`common/vm_x86.c` 的 `reset_port` 调用通用的 `vm_guest_stop`，整个 VM 停下并投递 lifeline 事件，与 arm64 的 PSCI SYSTEM_RESET 走同一个函数；不重建。

控制台输入：COM1 的中断没有路由，`uart_rx_irq_enable` 在 pCPU0 上武装一个 10 ms 的 `hv_timer` 轮询它，不论 pCPU0 当时有没有 vCPU 在跑。

两个 Linux VM：与 arm64 的 2x2-on-2 相同，VM1 与 VM0 共用 pCPU0/1，post-launched 的 VM2 在 pCPU2/3（`BOARD_DM_VM_VCPU_PCPU`，XL-020）；x86 板子有 4 个 pCPU，所有 x86 运行都用 `-smp 4`。共用 pCPU 在 stock QEMU 9.2 的多线程 TCG 上会让 host 三重故障，根因在 QEMU（`cpu_clear_ignne` 的竞争，见[调试记录](../../debug/x86-mttcg-ignne-race.md)）；gate 机 D 上的 QEMU 带着修复，x86 Linux 门禁只在它上面可靠，本机 stock QEMU 的回退路径不可靠（2026-12-16 起，此前 VM1 在 pCPU2/3、VM2 在 pCPU4/5、`-smp 6`，见[报告](../../reports/2026-12-16-x86-shared-pcpu.md)）。gate 是 `make test-x86-linux`。它还在两个 VM 里各装一次 `hcver.ko`：内核态 VMMCALL 查询 VM2，VM0（Service VM）得到 0，VM1 得到 `HC_EPERM`（[XL-020 spec](../../superpowers/specs/2026-12-02-xl020-x86-service-vm-design.md)）。

Service VM 的 HSM（HSM-007/AMD）：`guest/hsm` 的 hypercall 封装在 x86 上用 VMMCALL（ADR-0034 的寄存器），其余代码与 arm64 相同。upcall 线是 vIOAPIC 的 GSI 23（`BOARD_HSM_UPCALL_IRQ`）：`vm_arch_create` 把它交给 `x86_boot_build`，Service VM 的 DSDT 里就多一个 `HYPR0001` 设备（ADR-0042 修订），模块从 ACPI 为它创建的 platform 设备取 IRQ。gate 在 VM0 里装 `hsm.ko`，让 VM1 复位，看 `hsm-upcall` 的中断计数增加：`vm_lifeline_post → vm_service_upcall → GSI 23`。当时 x86 还没有 io_req 转发；DM-012/AMD 起，DM 拉起的 VM 的 CF8–CFF 会转发过来（见下文）（[HSM-007/AMD spec](../../superpowers/specs/2026-12-02-hsm007-amd-design.md)）。

io_req 共享页（DM-004/AMD）：`vm_arch_create` 把每个 VM 的 io_req 页映射进 Service VM 的 NPT，从 `BOARD_IO_REQ_IPA`（0xFE00_0000，VM0 的 RAM 之上、vIOAPIC 之下）起每 VM 一页，RW、NX，并设置 `io_req_base_ipa`，与 arm64 的 `stage2.c` 相同。DM 创建的 x86 guest 的 GPA 布局在 `devicemodel/arch/x86/guest_layout.h`：128 MB RAM 从 GPA 0 起，e820 与静态 VM 相同，镜像暂存在 64 MB / 96 MB，PCI MMIO 洞 [0xC000_0000, 0xFEC0_0000)。host 测试 `x86_guest_layout_test` 逐项对照 hypervisor 的值，并用这份布局跑 `x86_boot_build` 检查 e820（[DM-004/AMD spec](../../superpowers/specs/2026-12-02-dm004amd-x86-guest-layout-design.md)）。

DM 拉起 x86 guest（DM-002/AMD）：`make dm-x86` 用 `devicemodel/arch/x86/launch.c` 替换 arm64 的装载代码；它把 bzImage 和 initramfs 读进 DM 的 RAM，再调用 hypervisor 的 `x86_boot_build`（原文件编进 DM），写好 `boot_params`、命令行、ACPI 和 e820。VM2 从 `BOARD_DM_VM_ENTRY`（16 MB）进入，RSI 指向 `boot_params`；初始寄存器由 `vcpu_arch_reset` 按配置设置，不经过 hypercall。`launch_boot` 的循环（创建、装载、启动、复位后重新装载、销毁）与 arm64 共用（[DM-002/AMD spec](../../superpowers/specs/2026-12-02-dm002amd-x86-bzimage-load-design.md)）。

x86 guest 的 ACPI（DM-014/AMD）：`x86_boot_build` 给每个 Linux VM 的 DSDT 写 `\_S5`，给 FADT 写睡眠寄存器（端口 0x600 / 0x601）。`common/vm_x86.c` 的 `sleep_port` 把 `SLP_TYP` 5 的写变成 `vm_guest_stop(GUEST_OFF)`，与 0xCF9 变成 GUEST_RESET 对称。DM 的 VM2 另有 `\_SB.PCI0`，`_CRS` 写出 DM-004/AMD 的 PCI 洞（[DM-014/AMD spec](../../superpowers/specs/2026-12-02-dm014amd-x86-acpi-design.md)）。PCI0 的 `_PRT` 把每个插槽的 INTA–INTD 轮转到 GSI 16–19，也就是 vIOAPIC 的同号引脚；表由 `x86_boot_intx_gsi` 生成；DM-006/AMD 的设备按同一轮转拉线。DM 的 `pci_intx_gsi` 是它的副本，`x86_guest_layout_test` 逐个 slot、逐个 pin 对照两者（[DM-005/AMD spec](../../superpowers/specs/2026-12-02-dm005amd-x86-intx-routing-design.md)）。

端口 I/O 转发与 PCI 配置机制 #1（DM-012/AMD）：只有 DM 拉起的 VM（`VM_LOAD_POST_LAUNCHED`）才转发，而且只转发 hypervisor 不认领的 CF8–CFF（2026-12-16 起加上 CMOS RTC 的 0x70–0x71，见下）。转发由厂商中立的 `arch/x86/common/io_fwd.c` 完成：发布 `ACRN_IOREQ_TYPE_PORTIO` 的 io_req，vCPU 进入 `BLOCKED_IO`，再发 upcall。XL-021 之后，`svm.c` 只解码 EXITINFO、拒绝串操作并移动 RIP，然后调用 `common/vmexit.c` 的 `x86_exit_pio`；分发、转发和写 RAX 都在 common。VMX 后端改从 exit qualification 解码，调用同一个函数。HSM ABI 升到 1.3：`hv_hsm_io_req` 带上 `type`。DM 按 `type` 把请求分派给端口表（`inout.c`，ACRN 接口）或 MMIO 表；x86 的 `pci_conf1.c` 把 CF8/CFC 接到 PCI 核心，hostbridge 在 00:00.0。VM2 的默认命令行因此去掉了 `pci=off`。其余未认领端口（PIT 等）仍由 hypervisor 当空总线处理：VM2 开机时 Linux 会轮询 PIT 约 14 万次，全部转发会让开机慢 22 s（[DM-012/AMD spec](../../superpowers/specs/2026-12-02-dm012amd-x86-pci-conf1-design.md)）。DM-013 起，实时 VM（`rt`）不转发：`x86_io_forwards` 对它返回 false，端口与 MMIO 像静态 VM 一样留在 hypervisor；DM 也给它静态 VM 的表与命令行（没有 PCI0、`pci=off`），见 [DM-013 spec](../../superpowers/specs/2026-12-04-dm013-rtvm-dm-design.md)。svm.c 里其余厂商中立的逻辑已由 XL-021 下沉，见 §8.1。

DM 的 CMOS RTC（2026-12-16）：DM 拉起的非实时 VM 有一个 MC146818（`devicemodel/hw/vrtc.c`，经 `register_inout` 挂在 0x70–0x71），与 arm64 的 PL031 同一语义：时间 = Service VM 的 `time(NULL)` + 这个 DM 进程里的 offset，guest 写时间只改 offset，从不改 Service VM 的时钟。支持 B 寄存器的 SET 锁存、BCD / 二进制、12 / 24 小时制，世纪在 0x32；A 读 0x26（UIP 恒 0），C 读 0，D 读 0x80，NVRAM 照存；没有闹钟和 IRQ8。`io_fwd.c` 的 `dm_port()` 按范围转发 0x70–0x71，不限宽度；寄存器是字节，DM 对非字节访问读全 1、丢弃写。`x86_boot_cfg.rtc`（launch.c 设为 `!ctx->rtvm`）让 DSDT 末尾多一个 PNP0B00（IO 0x70–0x71，没有 IRQ），清掉 FADT IAPC_BOOT_ARCH 的“没有 CMOS RTC”，并写 CENTURY = 0x32；静态 VM 与实时 VM 的表与之前逐字节相同，仍然没有 RTC，Service VM 的时钟仍从 1970 开始（[报告](../../reports/2026-12-16-x86-vrtc.md)）。

主机 PCI 与直通设备表（XL-022）：直通给 VM 的是主机上真实的 PCI 设备，这和上面 DM 模拟的 PCI 无关。
- 启动时，`common/pci/pci.c`（HV-037/ARM 起与 arm64 共用）经 `arch/x86/common/pci.c` 扫描总线 0 及桥后的总线。0x100 以下的寄存器走配置机制一（0xCF8/0xCFC）；0x100 及以上只走 MCFG 给出的 ECAM（segment 0 的第一个合法条目，窗口须在 4 GB 恒等映射内，依赖固件 MTRR 把它设成 UC），没有 ECAM 或总线不在窗口内时读全 1、写丢弃，不回落到 CF8。启动日志打印 `x86: PCI ECAM at …` 或 `none (no MCFG)`（`pc`）。有了扩展空间，通用的 `scan_sriov` 与 `acs_on` 在 x86 上也运行：记下 SR-IOV PF（VF 保持关闭），打开下行端口的 ACS（2026-12-16，[ECAM 报告](../../reports/2026-12-16-x86-ecam.md)）。SeaBIOS 不放 VF BAR，所以扫描之后 `cpu.c` 调用通用的 `pci_place_vf_bars()`：对每个桥读固件设好的内存窗口，按扫描记录算出已用顶端（功能的内存 BAR、子桥的内存与可预取窗口、整段在窗口内的固件 VF 阵列，后者保留），再用既有的 `place_bus_bars` 把 VF 阵列放在顶端之上、窗口之内、4 GB 以下，每个阵列打印一行 `… used to …: placed|kept`。扫描表满时不放置；根总线上的 PF 与可预取窗口都不用（shortcut）（2026-12-20，[VF BAR 报告](../../reports/2026-12-20-x86-vf-bars.md)）。
- 访客 ECAM 与 PF 持有者（2026-12-20）：有 PCI0 的静态 Linux VM 得到一个访客 ECAM 窗口：0xBFF00000，1 MB，只含 bus 0，NPT 不映射。`x86_boot` 给它一张 MCFG（DSDT 之后，XSDT 第 3 项）和一项 e820 type 2 保留（Linux 要求，否则不用 ECAM）；窗口没对齐、低于 RAM 顶、伸进 PCI0 窗口或没有 PCI0 时拒绝。`ecam_mmio` 与 `cfg_port` 共用 `cfg_access`（Adapter，对应 arm64 的 `ecam_access`）：自己的功能 > watchdog 槽位（只回应 0x100 以下）> VF 桩（PF 的 VF Enable 置位时可见，只读，不映射 BAR）；ECAM 里没人回应的槽读全 1、写丢弃，0xCF8 上仍转交 DM。`pt_one` 只在静态表里对 VF 返回 `PCI_PT_EVF`。借出（2026-12-21）：`HC_DEV_ASSIGN` 把开着的 VF 从持有者借给 DM 拉起的 VM（通用的 `pci_vf_lend`，与 arm64 的借出路径相同）。目标 VM 持有其 PF 时返回 EPERM；VF 的 vBDF 是它的 root port 槽位的功能 0，~~同槽第二个 VF 被拒（shortcut）~~（2026-12-24 补：槽位被该 VM 占用时换到下一个空槽，跳过 slot 0 和看门狗槽，与 arm64 共用 `pci_pt_vbdf_free`，见[报告](../../reports/2026-12-24-x86-two-vfs.md)）；BAR 经 `bar_op` 按 GPA = HPA 映射；任何一步失败都把 VF 还回去。借出期间持有者关 VF Enable 被延后、写 NumVFs 被丢弃、看不到这个 VF 的桩。deassign，或 `vm_arch_destroy` 在 NPT 拆除后调用的 `x86_vm_pt_release`（quiesce、释放 IOMMU RID、归还），会把 VF 还给持有者，并补做延后的关闭。持有者仍能经 PF 的 BAR 干扰被借出的 VF，PF 驱动被信任（[VF 借出报告](../../reports/2026-12-21-x86-vf-lend.md)）。AMD 上的 SR-IOV VF 直通至此完整（2026-12-21）：`make test-x86-dm`（svm）用真实驱动跑一轮，VM1 的 igb 打开 2 个 VF，DM 以 `--pt 0x282` 把 VF 1 借给实时 VM2，VM2 的 igbvf 经 mailbox 拿到链路，3 个 MSI-X 经 AMD-Vi，ping 到 VM1 的 PF；VM2 销毁后归还，VM1 关 VF、卸载 igb（[SR-IOV 门禁报告](../../reports/2026-12-21-x86-sriov-gate.md)）。这一轮在 SVM / AMD-Vi 与 VMX / VT-d 上都跑：VT-d 下 DMA 经上下文表项、MSI-X 经按源 ID 校验的 IRTE，驱动轮期间两种 IOMMU 都不得报告拦截（[VT-d 驱动轮报告](../../reports/2026-12-21-vtd-sriov-drivers.md)）。构建开关 `X86_PF_HOLDER` 让 VM1 持有 igb PF 2:0.0（在 00:09.0），只给 `test-x86-dm` 用（[PF 持有者报告](../../reports/2026-12-20-x86-pf-holder.md)）。它记下每个设备的 BDF、ID、中断引脚和 BAR：写全 1 读回来算大小，读写期间关闭该设备的解码，host bridge 除外。扫描还关掉固件留下的 bus master（桥和 `pci_pt_hyp` 除外）和 MSI / MSI-X Enable（都不除外）；设备表（`PCI_PDEV_MAX`，32 项）满了之后的功能不记录，但同样关掉（2026-12-28，[spec](../../superpowers/specs/2026-12-28-spi-ack-owner.md)）。扫描也置 INTx Disable，除外的与 bus master 相同，表满之后的也置（2026-12-28，[spec](../../superpowers/specs/2026-12-28-msix-unfit-table.md)）。
- 静态 VM 在 `vm_config_arch.pt` 里列出要直通的设备（BDF 加给 guest 的 GSI）。`x86_vm_boot_prepare` 在建 VM 时检查：设备存在、只分给一个 VM、内存 BAR 已由固件放置、BAR 不与该 VM 的 RAM、设备窗口或 APIC 页重叠（BAR 将来按 GPA = HPA 映射）。检查不过，这个 VM 不启动。
- AMD-Vi 和 VT-d 都按这里的 BDF 建表（[XL-022 spec](../../superpowers/specs/2026-12-02-xl022-x86-host-pci-design.md)）。
- 建 VM 的最后一步把直通表里的设备交给 `iommu_assign`：设备的 DMA 只能到达这个 VM 的 RAM，没有 IOMMU 时这个 VM 不启动（[HV-028/AMD spec](../../superpowers/specs/2026-12-02-hv028-amd-vi-design.md)）。
- 之后把设备的内存 BAR 按 GPA = HPA 映射进这个 VM 的 NPT（UC），BAR 必须是整页。这个 VM 的 0xCF8–0xCFF 由 `cfg_port` 处理：自己设备的配置空间经 `common/pci/pci_vdev.c`（与 arm64 共用）过滤（BAR 不能移动但能被探测大小，命令寄存器只放行 Memory / Bus Master / INTx Disable，其余头部的写丢弃，能力区透传；2026-12-28 起，VM 写命令字之前读到 INTx Disable 为 0，扫描没有记录的 MSI / MSI-X 能力对它是写不进的 Null Capability，见 [spec](../../superpowers/specs/2026-12-28-msix-unfit-table.md)），其他 BDF 读全 1。没有直通设备的 VM 不注册这组端口（[HV-027/AMD spec](../../superpowers/specs/2026-12-02-hv027-amd-bar-design.md)）。
- 看门狗（DM-017/AMD）：有 `vwdt_base` 的 VM（VM1、VM2）也注册 `cfg_port`。00:1e.0 是 hypervisor 模拟的 i6300ESB（`dm/vwdt.c` 的 x86 前端：配置头、0x60/0x68、BAR0 在 `0xFEBFF000`，INTA 经 `_PRT` 到独立的 GSI 20），其他 BDF 返回失败：`x86_exit_pio` 先把它转发给 DM（VM2 的 PCI 总线），没有 DM 时读全 1；CF8 锁存记下后也照样转发。静态 VM1 因此有 PCI0 并去掉 `pci=off`。第二级超时走 `vm_guest_stop(GUEST_RESET)`：VM1 由 hypervisor 重启，VM2 由 DM 复位。实时 VM2 仍是 `pci=off`，没有看门狗（[DM-017/AMD spec](../../superpowers/specs/2026-12-04-dm017amd-i6300esb-design.md)）。
- 设备的 INTx（HV-019/AMD）：主机 I/O APIC 由 `common/ioapic.c` 驱动，启动时屏蔽全部引脚，向量 0x30–0x47 对应引脚 0–23。直通表的 `host_gsi` 经通用的 `ptdev_assign` 绑定到 guest 的 vIOAPIC 引脚 `gsi`：RTE 编成电平、低有效，绑定后先投给 VM 的 vCPU0 所在 pCPU。中断到达时 `lapic.c` 先屏蔽引脚再 EOI LAPIC，`ptdev_irq` 拉高 guest 的线；guest EOI 这条线时 `virq_eoi` 拉低它，`vm_arch_ptdev_eoi` 解除屏蔽，设备仍在请求就再来一次（ACRN 的做法），来到做 EOI 的 vCPU 所在的 pCPU（2026-12-29，[spec](../../superpowers/specs/2026-12-29-x86-device-storm.md)）：兄弟 vCPU 反复改写 RTE 只花自己的时间（[HV-019/AMD spec](../../superpowers/specs/2026-12-02-hv019-amd-ioapic-design.md)）。
- 运行期分配（HSM-009）：Service VM 用 `HC_DEV_ASSIGN(vm, BDF)` 把一个没有静态表点名的设备交给 CREATED 的静态 VM（它要有静态直通表，才有配置端口和以配置 RAM 为域的 IOMMU）。检查与静态相同（`pci_pt_dyn_check`，另拒 class 06xx 桥与 0806 IOMMU），然后 `iommu_assign`（requester 表就是归属记录）、BAR 进 NPT、占 `vdevs` 的空槽。reset 只静默（命令寄存器关解码与总线主控），destroy 静默后经 `iommu_vm_release` 收回；中断仍走 `HC_PTDEV_ASSIGN`（[HSM-009 spec](../../superpowers/specs/2026-12-04-hsm009-ptdev-mgmt-design.md)）。
- 实时 VM 的直通（HV-037）：`HC_DEV_ASSIGN` 也收 DM 拉起的 VM（每个 post-launched 槽位都注册 `cfg_port`）。功能在 VM 总线的主机 BDF 上，BAR 按 GPA = HPA 进 NPT，配置空间由 `pci_vdev` 应答，所以 DM 退出后照常可用；实时 VM 的其他 BDF 读全 1，非实时 VM 的照旧转发给 DM。`iommu_assign` 对这类 VM 在 attach 前按 Stage-2 把 RAM 窗口里已有的页映射进域，之后 `HC_VM_MEM_REGION` 的 MAP / UNMAP 在 hypercall 返回前镜像进域（跟不上时设备全部被挡住）；DM 按 q35 的固定连线（`BOARD_PCI_INTX_GSI`，只假设 INTA）把功能的 INTx 用 `SET_PTDEV_INTR` 绑到 VM2 `_PRT` 里的 GSI（[DMA 与 INTx spec](../../superpowers/specs/2026-12-05-hv037c-pt-dma-intx-design.md)）。DM 的 `--kernel --rtvm --pt BDF` 给实时 VM2 PCI0 与带 PCI 的命令行（2026-12-24 起 `--pt` 可以给两次，等于每个 VM 的直通上限；任何一个被拒就销毁 VM、全部退回，见[报告](../../reports/2026-12-24-x86-two-vfs.md)）；`make test-x86-dm` 因此跑在 q35 + AMD-Vi（VMX：`intel-iommu`）+ edu（0:6.0）上（[HV-037 spec](../../superpowers/specs/2026-12-04-hv037-rt-pci-cfg-design.md)）。
- 桥后直通（2026-12-16，AMD-Vi）：root port 后面的功能也能直通。`pt_one` 先查 `pci_pt_upstream_ok`，再要求功能自己单独成一个隔离组（`pci_pt_group` 的 lo == hi），否则 `ETOPO`；没有 ACS 的交换机下兄弟功能能点对点 DMA、绕过 AMD-Vi，所以这种交换机后面的功能拒绝，不像 arm64 那样按组分配。有 ECAM 之后 x86 也打开并记下 ACS：每个下行端口都有 ACS 的交换机后面的功能自己单独成组，可以直通（只有 host 测试，QEMU 9.2 的下行端口没有 ACS；[ECAM 报告](../../reports/2026-12-16-x86-ecam.md)）。VM 看到的 BDF 是通用的 `pci_pt_vbdf()`：功能放在正上方那个桥的槽位上（1:0.0 在 root port 0:8.0 后面就是 0:8.0），`cfg_port` 按 vBDF 匹配，冲突的 vBDF 与 vwdt 的槽位都拒绝；`vm_arch_msi_bind` 把 vBDF 换回主机 BDF 再写 IRTE（记在 `msi_host[k]`，unbind 按它清）。DMA 与 MSI 仍用主机 BDF。单独的非 0 号功能 Linux 扫不到；多功能 root port 下的功能都映射到 .0，每个 VM 只能拿一个。桥后功能只用 MSI：DM 的 `guest_pt_intx` 对 bus ≠ 0 回 -ENOENT，hypervisor 拒绝 INTx，INTx Disable 保持置位。root port 的 Bus Master 由固件设置（shortcut）。`make test-x86-dm` 加了 root port（0:8.0）+ edu（1:0.0）一轮（[报告](../../reports/2026-12-16-amd-bridge-pt.md)），svm 与 vmx 都跑：VT-d 一侧不用改代码，0:8.0 的 type-2 scope 经 `vtd_drhd_covers` 覆盖 bus 1，context、IRTE 的 SID 与 fault 都按主机 BDF（[VT-d 报告](../../reports/2026-12-16-vtd-bridge-pt.md)）。
- gate 用的 QEMU：9.2.4 加三个补丁，IGNNE（[调试记录](../../debug/x86-mttcg-ignne-race.md)）、EVENTINJ 重投（[调试记录](../../debug/2026-12-04-x86-vmrun-intr-redeliver.md)）和 amd-iommu 的过时总线号（2026-12-16，[调试记录](../../debug/2026-12-16-qemu-amdvi-stale-bus-num.md)，没有它 root port 后面设备的 DMA 按 DeviceID 0x0000 翻译）。补丁在 `hv-artifacts/qemu-ignne-fix/`，D 的 gate 容器由 `remote-gate/rootfs-setup.sh` 打上；本机 `/usr/local/bin` 的 stock QEMU 三个都没有。
  - 2026-12-23 补：现在是四个补丁。第四个是 `svm_helper.c` 里 VIRQ 位的原子读-改-写（`virqrace-svm-interrupt-request.patch`，[调试记录](../../debug/x86-mttcg-ignne-race.md) 的第二个竞争）。没有它，CPU 下线和上线时 pCPU 偶尔会停在 idle 的 `hlt` 里不醒。D 的二进制从 `aac74195` 换成了 `b0ac6e0e`。这个二进制是在 D 上的 build-virqrace 里手工编译的。`rootfs-setup.sh` 从 2026-12-17 起编译的是 11.1.4（上游已有这个修复），所以用它重建容器会把 gate 整个换成 11.1.4。这件事被 test-x86-dm 的 IOMMU 日志预算失败挡着，见 [报告](../../reports/2026-12-22-guest-test-layout.md)。
  - 2026-12-27 补：~~gate 用的 QEMU：9.2.4~~ 现在 D 上的门禁都是 QEMU 11.1.4，和 GitHub CI 同一个版本。x86_64 二进制（`20d535f8`）是 CI 的 x86 补丁再加 `remote-gate/amdvi-fault-bus.patch`：11.1.4 的 AMD-Vi 故障事件丢了总线号和地址，`X86=svm make test-x86-dm` 因此超出故障预算；测试没改，打了补丁就通过。主机 S（2.0 GHz Xeon）校准过：`host-test`、`X86=vmx make test-x86`、`test-qemu-throttle` 通过，`make test`、`test-linux`（复位后 RAM 约 21 s 才回来，上限 15 s）和 `test-x86-dm` 在时间窗口上失败，所以合入门禁留在 D。见[调试记录](../../debug/2026-12-27-qemu-11-gate-switch.md)。

virtio-pci（DM-006/AMD）：DM 拉起的 VM 访问一个不在本地总线上、也不属于 vLAPIC 的 GPA 时，`io_fwd.c` 的 `x86_mmio_forward` 把它作为 `ACRN_IOREQ_TYPE_MMIO` 的 io_req 转发给 DM。它和端口转发共用同一套阻塞与撤回逻辑。XL-021 之后，`svm.c` 只判断 NPF 的错误码；归属判断（`x86_mmio_claims`）、解码、store 对寄存器的副作用和完成都在 `common/vmexit.c`。

DM 侧分三部分：
- 后端（console、blk、net）通过传输接缝 `virtio_attach` 注册，每个架构只链接一个传输层：arm64 是 virtio-mmio，x86 是 `hw/virtio_pci.c`。
- 每个 modern 设备占一个 slot（从 1 起），有一个 64 位 BAR 4，四页依次是 common、ISR、device、notify。
- 中断是 INTA 电平：slot s 走 GSI 16 + s % 4，与 `_PRT` 一致；guest 读 ISR 时线拉低。

x86 gate 让 VM2 带 hvc0 和 vda 启动，检查回显、读写和两条中断线（[DM-006/AMD spec](../../superpowers/specs/2026-12-02-dm006amd-virtio-pci-design.md)）。

AMD-DM 出口门禁 `make test-x86-dm`（HV-056）：VM0 的 DM 拉起 VM2，带 virtio-pci 的 console 和 ext2 磁盘，检查以下各项：
- 两个 CPU；
- `/proc/iomem` 与 DM-004/AMD 的布局一致；
- `lspci`；
- INTx 计数增长；
- 重启后数据仍在；
- 重启时 DM 复位并重新装载 VM2，关机时 DM 销毁 VM2；
- 焦点切换。

门禁与 `make test-x86-linux` 共用镜像，不并入 `make test`（[HV-056 spec](../../superpowers/specs/2026-12-02-hv056-amd-dm-exit-design.md)）。

> **2026-12-03 修订（H-285）**：`make test-x86-linux` 跟上三张 ARM 票。x86 镜像重建：guest 内核内建 `HW_RANDOM_VIRTIO`，`hsm.ko` 由
> `hsm_main.c`、`hsm_trace.c`、`hsm_eventfd.c` 编成（ABI 报 1.6），initramfs 带 `/bin/hyper-trace` 和 `/resource_peek`（x86 分支每次访问一条 MOV，
> 是 `instr_emul.c` 能解码的形式）。VM2 的 DM 多两个设备：slot 3 的 virtio-rng（class 0xff0000，GSI 19）和 slot 4 的 ivshmem-plain
> （BAR2 陷入、由 DM 服务）。gate 检查 VM2 的 hwrng、VM2 与 Service VM 经 BAR2 的往返，以及 Service VM 在全部 pCPU 上收集 trace 与 log（当时 6 个，2026-12-16 起 4 个）。
> x86 只有两个 trace 探针：SVM 的退出分发（`TRACE_VM_EXIT`）和通用的 hypercall 入口；物理中断表现为退出码 0x60，没有 arm64 的
> `TRACE_VMEXIT_EXTERNAL_INTERRUPT`（[H-285 spec](../../superpowers/specs/2026-12-03-amd-x86-gate-catchup-design.md)）。
> 2026-12-22 补：gate 末尾增加卸载、重新加载 HSM 的检查：每个 pCPU 的 trace 和 hvlog 缓冲都注销，`/dev/acrn_*` 全部消失；重新 insmod 只加载一次，不替换旧注册，collector 能读到 pCPU0（[spec](../../superpowers/specs/2026-12-22-x86-hsm-reload.md)）。
>
> **2026-12-04 修订（H-287）**：x86 补上第三个探针 `TRACE_VMEXIT_EXTERNAL_INTERRUPT`（0x10001），位置与 arm64 的 `el2_irq_handler`
> 同义：物理中断分发处 `x86_irq`（`common/lapic.c`）的入口，`e` 是向量，`f` 是 0；SVM 的 INTR 退出与空闲 `hlt` 收到的中断都经过它。
> gate 的事件集合改为正好 `{0x10, 0x10001, 0x10012}`（[H-287 spec](../../superpowers/specs/2026-12-04-amd-svm-intr-trace-design.md)）。
>
> **2026-12-04 修订（H-286）**：virtio-pci 接上 HSM-010 的 ioeventfd 与 irqfd（只有 virtio-rnd 打开）。每个队列的 doorbell
> （BAR4 + 0x3000 + 4q，Linux `vp_notify` 的 2 字节写，DATAMATCH 队列号）登记一个 ioeventfd，经 PCI 核心的 `vdev_baraddr` 钩子跟着 BAR
> 走——VM2 的 Linux 探测时开关 MEMEN 六次，每次都先注销再登记。INTx 是电平线，hypervisor 拒绝在电平线上 PULSE，所以 irqfd 带新 flag
> `LEVEL`：signal 发 HIGH，拉低仍是 guest 读 ISR 时 DM 的 `SET_IRQLINE(LOW)`；DM 侧放在 `pci_vdev.lintr.irqfd`，`lintr_drive` 拉高时写它。
> gate 加了 `hsm_test iofd` 和 `rng notify io_req 0`、HSM 的 signalled / injected 计数（[H-286 spec](../../superpowers/specs/2026-12-04-amd-virtio-pci-eventfd-design.md)）。
>
> **2026-12-04 修订（H-290）**：virtio-input、virtio-i2c、virtio-gpio 在 x86 上进 gate。镜像重建：guest 内核内建 `INPUT_UINPUT`、
> `I2C_CHARDEV`、`I2C_VIRTIO`、`GPIOLIB`、`GPIO_CDEV`、`GPIO_VIRTIO`，`GPIO_MOCKUP` 是模块；initramfs 带 `/vinput`、`/vgpio`、
> `/lib/i2c_regchip.ko`、`/lib/gpio-mockup.ko`。三个设备挂在 gate 的第二个 VM2 上（slot 1–3，GSI 17–19），因为一条 GSI 只给一个 INTx
> 设备（`pci_lintr_request`），第一个 VM2 的 console、disk、rng 已占 GSI 17–19：x86 VM2 最多 4 个 INTx 设备，共享是已知缺口
> （[H-290 spec](../../superpowers/specs/2026-12-04-amd-vdev-gate-design.md)）。
>
> **2026-12-22 修订（INTx 共享）**：一条线可以挂多个 INTx 设备，上面“x86 VM2 最多 4 个 INTx 设备，共享是已知缺口”不再成立。
> - DM 的 `pci_core.c` 按线求电平：线上所有设备“`asserted` 且没有 Interrupt Disable”的逻辑或。只有结果改变时才发 `vm_set_gsi_irq`；由低变高时才写设备的 LEVEL irqfd。hypervisor 照旧只看线电平。
> - gate 的第二个 VM2 现在有 console、rng、input、I2C、GPIO 五个设备（slot 1–5），console 与 GPIO 共用 GSI 17。
> - 只用 INTA（`shortcut:`）（[spec](../../superpowers/specs/2026-12-22-dm-intx-sharing.md)）。
>
> **2026-12-16 修订（gate 内核带网络）**：x86 gate 内核原来是 `CONFIG_NET=n`。`tests/x86/linux/x86-linux.config` 打开 `NET`、`INET`、`UNIX`、
> `NETDEVICES`、`NET_CORE`、`TUN`、`VIRTIO_NET`，供 DM 的用户态 tap 后端与 VM2 的 virtio-net 使用（DM 侧见下一条修订）。`ETHERNET` 与 `E1000`、`E1000E`、`R8169`
> 显式关掉：内建的 E1000E 会抢在门禁的 `e1000e_msix.ko` 之前绑定直通给 VM2 的 e1000e；`x86_64_defconfig` 随 NET 打开的其余选项（IPv6、netfilter、
> 无线、NFS、9p、audit、SELinux……）也都关回去。`VHOST` / `VHOST_NET` 没开：x86 的 vhost-net 要两样：内核再开 `VHOST` / `VHOST_NET` 重建，以及给 virtio-pci 传输补 `kick_fd`（今天 `pci_transport` 的 `kick_fd` 是 NULL，`vhost_dev_kicks` 回 -ENOTSUP）。两样都已补上，见下面的 vhost-net 修订。
> 新树在 `hv-artifacts/archive/x86net/x86-img`（源码与 h292 相同），以后 x86 的树外模块都对着它编。重新 pin：bzImage `619cc90a` → `5418cbec`，
> initramfs `f9d6ac04` → `0952fae6`（备份 `*.pre-net`）。VM2 那层 initramfs 里的 `hsm.ko` 也会被加载（门禁里 VM2 自己发 `dev assign` 被拒），
> 换 `hsm.ko` 时两层都要换（[报告](../../reports/2026-12-16-x86-gate-kernel-net.md)）。
>
> **2026-12-16 修订（x86 virtio-net）**：DM 不再对 x86 拒绝 `--vnet`。VM2 的 virtio-net 走 virtio-pci：slot 3、GSI 19、class 0x020000、BAR
> `c0008000-c000bfff`；`w.eventfds = 1`，两个队列的 doorbell（`0xc000b000` / `0xc000b004`）各一个 ioeventfd，INTx 走 LEVEL irqfd，guest 读 ISR 时
> DM 拉低，与 x86 的 virtio-rng 同一条路。后端是 Service VM 的 tap（用户态），`,vhost` 在 x86 上干净地失败（`tap tap0,vhost: Invalid argument`，
> 退出 1；已由下面的 vhost-net 修订解决）。`make test-x86-dm` 加上 net：lspci `00:03.0`、iomem 窗口、GSI 19 的中断计数、双向 ping 3/3、nc 双向各 256 KiB 且 md5 一致、
> DM 的 `net tx/rx … dropped 0` 与 `net notify io_req/ioeventfd/irqfd` 行。这是 x86 DM 门禁里第一个走 eventfd 的设备（blk 的 `eventfds = 1`
> 在 `#ifdef GUEST_VIRTIO_BASE` 下，只在 arm64；门禁不带 `--vrnd`），所以 io_req 计数的检查改成与 arm64 相同的精确不变式
> `hsm == io_req + Σ signalled`：HSM 的 handled 也算它自己经 ioeventfd 完成的 doorbell。x86 gate initramfs 只换 `bin/hyper-dm`，
> `0952fae6` → `115881e5`（备份 `*.pre-vnetdm`）；bzImage 不变（[报告](../../reports/2026-12-16-x86-virtio-net.md)）。
>
> **2026-12-16 修订（x86 vhost-net）**：`--vnet tap0,vhost` 在 x86 上可用。virtio-pci 传输有了 `pci_kick_fd()`（照 `mmio_kick_fd`），
> `pci_transport = {pci_notify, pci_kick_fd}`：vhost 拿每个队列 doorbell 的 ioeventfd 当 kick，帧与 kick 都留在 Service VM 内核里。call fd 仍是
> DM 自己的 eventfd：`vhost_call` → `vq_interrupt` 置 ISR 的 QUEUE 位 → `pci_notify` → `lintr_assert` → LEVEL irqfd，guest 读 ISR 时
> DM 拉低线。不直连 HSM 的 irqfd：那样 ISR 一直是 0，guest 回 IRQ_NONE，也没有人拉低线。不需要 resample：call 和 ISR 读都由 DM 主循环串行处理
> （blk 的工作线程不碰网卡）。代价是每个中断经过一次 DM 用户态。内核加 `CONFIG_VHOST_NET=y`（展开只多 `VHOST`、`VHOST_IOTLB`、`VHOST_NET`、
> `VHOST_TASK`），新树 `hv-artifacts/archive/x86vhost/x86-img`，以后 x86 的树外模块对着它编；`/dev/vhost-net` 只有 root 能开，与 arm64
> 的 `VHOST_NET=m` 同一信任模型。`make test-x86-dm` 再用 `--vnet tap0,vhost` 启动一次 VM2：双向 ping 与 nc、`reboot -f` 之后再来一遍、
> `nic tap0 on vhost-net`、DM 用户态 `net tx 0 rx 0` 与 ioeventfd 0、`hsm == io_req + Σ signalled`、injected 不超过 irqfd。重新 pin：
> bzImage `5418cbec` → `cdf82f7a`，initramfs `115881e5` → `81055bc7`（备份 `*.pre-vhost`）（[报告](../../reports/2026-12-16-x86-vhost-net.md)）。
>
> **2026-12-22 修订（x86 virtio-vsock）**：`--vsock CID` 在 x86 上可用。
> - DM 复用 `virtio_vsock.c` 和 vhost 后端，走 virtio-pci；只加了 x86 侧的计数行（`main.c` 的 `#else`）。
> - gate 内核内建 `VSOCKETS`、`VIRTIO_VSOCKETS`、`VHOST_VSOCK`；两层 initramfs 都放了 `/vsock_echo`。
> - `make test-x86-dm` 里 vhost-net 那个 VM2 加上 `--vsock 3`（slot 4，GSI 16），与 Service VM 双向各传 64 KiB。
> - 重新 pin：bzImage `9372e9dd` → `e3b64320`，initramfs `d275c4ec` → `ed2ac3d9`（备份 `*.pre-xvsock`）（[spec](../../superpowers/specs/2026-12-22-x86-vsock.md)）。
>
> **2026-12-22 修订（DM 设备的 MSI-X）**：x86 DM 模拟的设备也提供 MSI-X 了。
> - x86 的 `pci_msix_supported()` 改为返回 true。ivshmem 成为 ivshmem-doorbell，BAR1 里有一个 MSI-X 向量；xhci 改用 BAR2 里的 MSI-X，不再申请 INTx。
> - `pci_generate_msix` 经 `vm_inject_msi` → HSM → `HC_VM_INJECT_MSI` → `vm_arch_inject_msi` → vLAPIC 送达。消息由 guest 原样写进表项，DM 不做解释；devid 在 x86 上被忽略。
> - hypervisor 拒绝地址不在 0xFEExxxxx 的消息，也拒绝 SMI 投递模式（DM 计为 refused）。目标 APIC ID 没有对应的 vCPU 时，消息被接受，但谁也收不到。
> - `make test-x86-linux` 里 slot 4 上的 ivshmem 加了门铃一轮：两层 initramfs 都带 `/lib/ivshmem_msix.ko`，initramfs `ed2ac3d9` → `307e0683`，备份 `*.pre-xdmmsix`。
> - virtio-pci 仍用 INTx；xhci 的 MSI-X 在 x86 上没有门禁（gate 内核没有 USB）（[spec](../../superpowers/specs/2026-12-22-x86-dm-msix.md)）。
> - 2026-12-22 补：DM 加上 `--virtio-msix`（只有 x86）后，没有 eventfd 的 virtio-pci 设备提供 MSI-X：nvq+1 个向量，表在 BAR1，由 DM 经 `pci_generate_msix` 发送。默认仍是 INTx，vhost-net 和 vsock 仍用 INTx（[spec](../../superpowers/specs/2026-12-22-x86-virtio-msix.md)）。
> - 2026-12-23 补：eventfd 设备现在也包括在内。vhost 每个 vring 一个 call eventfd，DM 按队列经 `pci_notify` 发它自己的向量，所以 vhost-net 和 vhost-vsock 在 `--virtio-msix` 下也走 MSI-X；默认仍是 INTx。共用的 vhost 代码让 arm64 的 DM 也变了（`DM_FD_SOURCES` 19）（[spec](../../superpowers/specs/2026-12-23-x86-vhost-vring-call.md)）。
> - 2026-12-23 补：从这一片起，x86 virtio-pci 默认走 MSI-X。DM 的 `--virtio-intx`（只有 x86）可以关掉它，让设备只走 INTx；`--virtio-msix` 已经删掉。上面两行里的「默认仍是 INTx」不再成立。x86 Linux gate 的两个 DM 显式加了 `--virtio-intx`，以保留 INTx 的覆盖（[spec](../../superpowers/specs/2026-12-23-x86-virtio-msix-default.md)）。
>
> **2026-12-21 修订（SR-IOV 驱动）**：gate 内核再打开 `PCI_IOV`、`ETHERNET`、`NET_VENDOR_INTEL`，`IGB=m`、`IGBVF=m`；`x86_64_defconfig` 默认开启的
> 网卡驱动全部 `=n`（内建 E1000E 的理由仍在）。igb、igbvf、i2c-algo-bit 放在两层 initramfs 的 `/lib`，不会自动加载。新树
> `hv-artifacts/archive/x86sriov/x86-img`。重新 pin：bzImage `cdf82f7a` → `9372e9dd`，initramfs `ee7be213` → `b1aac552`（备份 `*.pre-sriov`）
> （[报告](../../reports/2026-12-21-x86-sriov-gate.md)）。

```mermaid
sequenceDiagram
    participant Q as QEMU loader
    participant HV as vm_arch_create
    participant B as x86_boot_build
    participant L as guest Linux
    Q->>Q: bzImage 放 GPA 64 MB，initramfs 放 128 MB
    HV->>B: VM 的 RAM、TSC 频率
    B->>B: 校验 setup header，内核拷到 16 MB
    B->>B: boot_params、e820、命令行、ACPI 表
    B-->>HV: 0，或负值则 VM 留 EMPTY
    HV->>L: vCPU0 从 16 MB 进 32 位入口，RSI 指向 boot_params
    L->>L: 解析 MADT 与 DSDT，ttyS0 拿到 GSI 4
```

> **已知缺陷的对照**：`CLAUDE.md` 记录的 `CPU_OFF` 缺陷（`PSCI_CPU_OFF` 误用
> `psci_power_down()` 把整个 VM 拉下线，应只停调用者 vCPU）在 x86 上是**同一个 bug 类**——
> "per-vCPU 关断状态 vs per-VM 关断状态"是体系结构无关的状态建模问题。M11 重写状态管理时
> 该按 per-vCPU 建模，这个结论两边通用。

---

## 7. 控制台与 I/O：一处 x86 独有的复杂度

本仓库 M10 的决策（ADR-0014）是：**EL2 独占物理 PL011，每个 VM 看到一个
trap-and-emulate vuart；`Ctrl-T` 进入 EL2 shell，用 `vm_console` 选择 RX 焦点**。这套设计在 x86 上**整体成立**，但有一个必须加的分支：

```mermaid
flowchart TD
    G["Guest 访问串口"] --> Q{"x86 走哪条路"}
    Q -->|"MMIO 映射的 UART"| M["EPT violation → VM exit<br/>与 ARM 完全同构"]
    Q -->|"传统 PIO 0x3F8 COM1"| P["IN OUT 指令 → I/O bitmap 陷入<br/>ARM 没有这条路"]
    M --> V["vuart 模拟层"]
    P --> V
    V -->|"TX，与焦点无关"| TX["写物理 UART"]
    RX["物理 UART RX"] --> F["console 仲裁：shell 或焦点 VM"]
    F -->|"guest 输入"| BUF["焦点 VM 的 RX FIFO"]
    BUF --> V
```

**PIO 是 x86 的第二 I/O 空间**：guest 用 `IN`/`OUT` 访问 `0x3F8`（COM1）这类端口，
不经过 EPT，靠 VMCS 的 **I/O bitmap** 按端口号决定是否陷入。ARM 侧没有任何对应物——
所有设备寄存器都是 MMIO，因此 Stage-2 一条路管完。

> **设备与架构分开**：`dm/vuart.c` 模拟 PL011 的 DR/FR/IMSC 等寄存器，焦点属于
> `dm/console.c`。若 x86 guest 仍看 PL011，可复用其设备语义；若改成 16550，就要
> 实现另一套寄存器模型。HV-053 片 A（2026-12-02）：x86 选了 16550（`CONFIG_VUART_NS16550`），与 PL011 共用
> 后端；guest 的端口 I/O 经 SVM IOIO 退出分发到每个 VM 的 PIO 总线（`common/io/mmio.c`，ADR-0006 HV-053 修订）。
> HV-053 片 B：设备 GPA 上的 NPF 经取指（`arch/x86/common/guest_fetch.c`，guest 四级页表）与解码
> （`arch/x86/common/instr_emul.c`，移植 ACRN，只留 MOV / MOVZX / MOVSX / STOS）后分发到 MMIO 总线。
> HV-024/x86：补上 ACRN 的 SUB、CMP、AND、OR、TEST、Group 1、BT、XCHG 与 MOVS，含 RFLAGS；读-改-写先读后写，
> MOVS 的另一侧是 guest RAM（[spec](../../superpowers/specs/2026-12-05-hv024-x86-instr-emul-design.md)）。

---

## 8. 模块关系：以已落地的 ADR-0015 为准

```mermaid
flowchart TD
    subgraph CORE["当前 arch 外代码"]
        VM["common/vm<br/>VM 对象与静态启动"]
        BUS["common/io<br/>MMIO 注册与分发"]
        DM["dm<br/>PL011 vuart / console / hv_shell"]
        HOOK["通用头文件<br/>cpu_/vm_/vcpu_arch_* + arch 类型入口"]
    end
    subgraph ARM["当前 arm64 实现"]
        CTX["vcpu_arch_run 汇编<br/>arch_regs / vcpu_arch"]
        MEM["Stage-2"]
        EXIT["handle_exit / data_abort / vpsci"]
        IRQ["GIC / vGIC"]
    end
    VM --> HOOK
    DM --> HOOK
    HOOK -. "实现" .-> CTX
    HOOK -. "实现" .-> MEM
    HOOK -. "实现" .-> IRQ
    EXIT --> BUS
    BUS --> DM
    BUS --> IRQ
    X86["未来 x86 需实现钩子与私有状态<br/>VMCS / EPT / APIC / exit 解码<br/>当前尚无实现"] -. "实现同一契约，仍需验证" .-> HOOK
```

`handle_exit` 与 PSCI 没有搬到 common；中性电源状态机属于 M11 后续工作。
（这张图画的是 arm64 落地时的状态；x86 的后端分层见 §8.1。）
调度器（M11）和用户态 virtio 后端（M14）也不是当前已有模块。检查脚本能阻止源码 /
头文件越界，不能证明不同架构的语义契约完全一致。

### 8.1 x86 厂商接缝（XL-021）

ADR-0032 规定在编译期用 `X86=svm|vmx` 选一个后端，不设运行期 ops 表。这个分层与 Xen（`hvm/` + `hvm/svm`、`hvm/vmx`）和 KVM（`kvm/` + `kvm/svm`、`kvm/vmx`）相同，差别只在它们运行期选后端；对照表和放置规则见 [ADR-0032 的 2026-12-03 修订](../../adr/0032-multi-arch-targets-and-selection.md#2026-12-03-修订x86-厂商分层对照-xen-与-kvm)。`arch/x86/common` 是厂商中立层：一次 exit 对 guest 意味着什么，都在这里处理，guest 状态只经 `common/vendor.h` 的访问函数读写。后端只负责以下几样：
- 控制块（VMCB / VMCS）；
- 二级页表（NPT / EPT）；
- 标签（ASID / VPID）；
- 进入 guest（VMRUN / VMLAUNCH）；
- 退出码解码；
- 进入前的中断注入窗口。

`make check-arch-boundary` 检查 `arch/x86/common` 不 include `svm/`、`vmx/` 的头文件，也不出现 `VMCB_*` / `VMCS_*`。`x86_vmexit_test` 把 `vmexit.c` 链接到一个用普通变量实现的假后端上，说明 `vmexit.c` 不依赖 SVM；`vintr.c` 和 `vm_x86.c` 只靠上面的检查规则把关。

```mermaid
classDiagram
    direction LR
    class vendor_h["common/vendor.h（接缝）"] {
        后端提供：x86_guest_rip / set_rip / skip
        x86_guest_rax / rsp / rflags / cpl
        x86_guest_ctl / set_efer / pat / set_pat
        x86_guest_inject / x86_guest_sipi
        x86_virt_name
        common 提供：x86_exit_* / x86_mmio_claims
        x86_vlapic / x86_irq_wakeable
        x86_vcpu_reset / x86_vcpu_destroy / x86_vm_boot_prepare
    }
    class vmexit_c["common/vmexit.c"] {
        CPUID、MSR、hypercall（含 #UD 里的 VMMCALL）、HLT
        端口 I/O、MMIO 解码与完成
        vcpu_arch_io_complete
    }
    class vintr_c["common/vintr.c"] {
        vLAPIC、vIOAPIC 实例与锁
        LAPIC timer、IPI、SIPI
        vm_arch_virq_route / vcpu_arch_virq_raise
    }
    class vm_x86_c["common/vm_x86.c"] {
        静态 Linux VM 的启动布局、直通表检查
        直通设备的 BAR 映射、配置端口
        0xCF9 复位端口、S5 睡眠端口
        vm_arch_devices_init
    }
    class svm_c["svm/svm.c（AMD）"] {
        VMCB、NPT、ASID、VMRUN
        EXITCODE / EXITINFO 解码
        EVENTINJ、V_IRQ 窗口、V_TPR
    }
    class pci_c["common/pci.c"] {
        主机 PCI 扫描：BDF、BAR、引脚
        pci_pt_check：直通表检查
        pci_vdev：直通设备的配置空间视图
    }
    class vmx_c["vmx/（Intel，HV-058 基座）"] {
        VMCS、VMLAUNCH / VMRESUME
        EPT：svm/npt.c 的 walker + ept.c 的叶子格式，编辑后 INVEPT
        exit reason / qualification 解码
        vmx_regs：寄存器缓存（退出全读、记脏写回）
        vmx_irq：VM-entry 注入、中断窗口退出、TPR shadow
        VPID：每 vCPU 一个；VMCS 按（vCPU，pCPU）分页
    }
    vmexit_c ..> vendor_h : 只经访问函数
    vintr_c ..> vendor_h
    vm_x86_c ..> vendor_h
    vm_x86_c --> pci_c : 建 VM 时检查直通表；转发配置访问
    svm_c ..|> vendor_h : 实现后端一半
    vmx_c ..|> vendor_h : 实现后端一半
    svm_c --> vmexit_c : 解码后调用 x86_exit_*
    vmx_c --> vmexit_c
```

**接缝表：后端要提供的符号**（Intel 列写的是移植时对照的 ACRN 文件，都在 `hypervisor/arch/x86/` 下）

| 符号 | 作用 | AMD（`svm/svm.c`） | Intel（移植 ACRN） |
|---|---|---|---|
| `x86_virt_name` | 日志前缀，gate 按它匹配 | `"SVM"` | `"VMX"` |
| `x86_guest_rip` / `x86_guest_set_rip` | 读写 RIP；设新 RIP 时结束 STI / MOV SS 阴影 | VMCB RIP，清 INT_STATE bit 0 | `guest/vcpu.c` `vcpu_get_rip` / `vcpu_set_rip`；阴影在 VMCS 的 guest interruptibility state |
| `x86_guest_skip` | 跳过刚退出的指令 | NRIPS 时取 NRIP，否则加 `len` | `guest/vcpu.c` 从 `VMX_EXIT_INSTR_LEN` 取长度，忽略 `len` |
| `x86_guest_rax` / `set_rax`、`x86_guest_rsp` / `set_rsp` | RAX、RSP 不在 `v->regs` 里 | VMCB RAX / RSP | RAX 在 GPR 帧里（`guest/vcpu.c` `vcpu_get_gpreg`）；RSP 是 VMCS `GUEST_RSP`（`vcpu_get_rsp`） |
| `x86_guest_rflags` | IF 判断、指令模拟；未复位的 vCPU 返回 0 | VMCB RFLAGS | `guest/vcpu.c` `vcpu_get_rflags` |
| `x86_guest_set_rflags` | 模拟指令（CMP、TEST、BT 等）写回状态标志 | VMCB RFLAGS | `guest/vcpu.c` `vcpu_set_rflags`（VMCS `GUEST_RFLAGS`） |
| `x86_gpa2hpa` | 第二阶段转换，写只经可写叶子（MOVS 的 RAM 侧） | `npt_lock` 下 `npt_lookup_access(&npt_fmt_svm, ...)` | `ept_lock` 下 `npt_lookup_access(&ept_fmt, ...)`；ACRN 的 `gpa2hpa` 不查权限，MOVS 目的只查 guest 页表 |
| `x86_guest_cpl` | hypercall 只允许 CPL 0 | VMCB CPL | VMCS SS 访问权限的 DPL（`guest/guest_memory.c` 的取法；ACRN 的 hypercall 检查 `common/hypercall.c` `is_hypercall_from_ring0` 用 CS 选择子的 RPL） |
| `x86_guest_ctl` | CR0/3/4、guest 视角的 EFER、CS base、CS.L/D | VMCB 各字段；EFER 去掉 SVME；CS 属性是压缩格式 | `guest/virtual_cr.c` `vcpu_get_cr0/4`，`guest/vcpu.c` `vcpu_get_efer`；CS 取 VMCS 的 base 与访问权限 |
| `x86_guest_set_efer` | 写入已检查过的 EFER | 保留 CPU 的 LMA，强制 SVME | `guest/vcpu.c` `vcpu_set_efer`；LMA 跟随 VM-entry 的 IA-32e 控制位（`guest/virtual_cr.c`） |
| `x86_guest_pat` / `set_pat` | guest PAT | VMCB G_PAT | VMCS `GUEST_IA32_PAT`（`guest/vmsr.c` `write_pat_msr`） |
| `x86_guest_inject` | 下次进入时注入硬件异常 | EVENTINJ | VM-entry interruption info（`guest/virq.c` `vcpu_inject_gp` 一族） |
| `x86_guest_sipi` | AP 收到 SIPI：实模式，CS = vector << 8 | 写 VMCB 段寄存器、CR0、RIP | `guest/vcpu.c` `set_vcpu_startup_entry` |

后端还提供 IOMMU（HV-028/AMD，ADR-0043）：
- `x86_iommu_init`：`cpu.c` 在 `pci_scan` 之后调用一次。AMD 是 `svm/amd_iommu.c`（AMD-Vi），Intel 是 `vmx/vtd.c`（VT-d，legacy 模式，二级页表用 `svm/npt.c` 的 walker 加 `vtd_fmt`，队列失效，见 [HV-028/Intel spec](../../superpowers/specs/2026-12-04-hv028-intel-design.md)；中断重映射开启、兼容格式中断被挡，见 [HV-028/Intel-IR spec](../../superpowers/specs/2026-12-04-hv028-intel-ir-design.md)）。DMAR 的 device scope 按 VT-d 8.3.1 解析多跳路径：`vtd_dmar_parse` 经 `cfg_read_fn` 逐跳读桥的 secondary bus（每跳须是已编号的 PCI-to-PCI 桥）；解析不了的功能或桥 scope 跳过并打印 `left out`（覆盖检查仍会拒绝缺了在场功能的单元），解析不了的 I/O APIC scope 与长度畸形的路径让整张表被拒（2026-12-16，[VT-d 报告](../../reports/2026-12-16-vtd-bridge-pt.md)）；
- `x86_iommu_rte(pin, rte)`：`ioapic.c` 路由一个引脚时调用，返回引脚该写入的 RTE。AMD 原样返回（I/O APIC 的中断不经重映射）；
  VT-d 用这个 RTE 写引脚的 IRTE（handle = 引脚号，只接受 I/O APIC 的源 ID），返回可重映射格式的 RTE；
- `x86_iommu_msi(bdf, idx, k, apic_id, vector, *addr, *data)` / `x86_iommu_msi_clear(bdf, idx, k)`（HV-061，ADR-0044）：`vm_x86.c` 的
  `vm_arch_msi_bind / unbind` 调用，在 `ptdev_lock` 下。AMD 写设备自己 IRT 的第 idx 项（主机向量 `X86_VEC_MSI + k`、目标 pCPU 的 APIC ID），
  设备的消息是 0xFEE00000 / idx，见 [/AMD spec](../../superpowers/specs/2026-12-05-hv061-amd-design.md)；VT-d 写全局 IRT 的第 24 + k 项
  （`SVT` = 01、`SID` = bdf，只给上下文项已存在的设备），设备的消息是可重映射格式 `0xFEE00010 | (24 + k) << 5`、数据 0，
  见 [/Intel spec](../../superpowers/specs/2026-12-05-hv061-intel-design.md)；
- 5 个 `iommu_arch_*` 钩子；
- `vm_arch_create` 最后调用 common 的 `x86_vm_pt_assign`，按直通表逐个 `iommu_assign`，失败就销毁这个 VM。

后端还要实现 `vm_arch_*` / `vcpu_arch_*` 钩子里与硬件有关的那些：
- `vm_arch_create` / `destroy` / `mem_region` / `gpa2hpa`：NPT ↔ `guest/ept.c`；
- `vcpu_arch_reset` / `destroy` / `load` / `run`：VMCB ↔ `guest/vmcs.c` `init_vmcs`、`guest/vmexit.c`、`guest/vmx_asm.S`；
- `x86_virt_cpu_init`：EFER.SVME ↔ `vmx.c` 的 VMXON。

**调用约定**：访问函数也会对**不在本 pCPU 上运行**的 vCPU 调用，而且可能在别的 pCPU 上：
- `vcpu_arch_io_complete` 在 Service VM 的 pCPU 上执行；
- SIPI 由发送方执行；
- IPI 和定时器唤醒前会读 `x86_guest_rflags`。

SVM 的 VMCB 就是普通内存，所以没有问题。VMX 不能直接用 VMREAD / VMWRITE，因为它们只能访问本 pCPU 当前加载的 VMCS。VMX 后端要像 ACRN `guest/vcpu.c` 的 `run_context` 加 `reg_cached` / `reg_updated` 那样，把这些字段放在内存里，进入 guest 前再写进 VMCS。RFLAGS 要在 put / block 时写回，因为 `x86_irq_wakeable` 依赖它在 BLOCKED 期间保持稳定。

> **2026-12-04 修订（H-276）**：VMX 后端落地（`hypervisor/arch/x86/vmx/`，`X86=vmx`）。`vmx_regs.c` 是上面说的内存副本：14 个字段
> 在每次退出后全部读入（ACRN 是按需读；这里的读者可能在别的 pCPU 上，面对的又可能是从不 put 的 BLOCKED_IO vCPU，无法判断能否
> VMREAD），setter 记脏，下次进入前写回，所以 RFLAGS 在 put / block 时已经在内存里。VMCS 由 `vcpu_arch_load` 在 vCPU 绑定的 pCPU 上
> 建；EPT 暂由 `svm/npt.c` 建（表项读成 EPT 是 RWX、UC，shortcut 到 H-278）。`make test-x86 X86=vmx` 在嵌套 KVM 上跑 basic、uart、
> mmio 三个场景（[HV-058 spec](../../superpowers/specs/2026-12-04-hv058-vmx-base-design.md)）。
>
> **2026-12-04 修订（H-278）**：上面的 shortcut 已去掉。`svm/npt.c` 的 walker 按 `struct npt_fmt`（表项格式，数据形式的 Strategy）
> 参数化，NPT 用 `npt_fmt_svm`，EPT 用 `vmx/ept.c` 的 `ept_fmt`（R 恒置；RAM WB、设备 UC + IPAT、WC）。`vm_arch_mem_region`
> 与 svm.c 同构；改表后给目标每个 vCPU 记 `ept_stale`，vCPU 下次进入前在绑定的 pCPU 上 INVEPT（单上下文）。`make test-x86 X86=vmx`
> 加跑 `npt` 场景（[HV-046/Intel spec](../../superpowers/specs/2026-12-04-hv046-intel-design.md)）。
>
> **2026-12-04 修订（H-279）**：VMX 的中断注入落地。`vmx/vmx_irq.c` 用同一个 `vlapic_flush` 把中断写进 VM-entry interruption
> info，guest 不能接收时打开中断窗口退出；有 TPR shadow 时 CR8 落在 virtual-APIC 页的 VTPR，进入前写入 `l->tpr` 与 TPR 阈值
> （`vlapic_tpr_threshold`），退出后读回；没有就拦 CR8 并模拟。外部中断退出仍是 `sti; nop; cli`。接缝表不变
> （[HV-042/Intel spec](../../superpowers/specs/2026-12-04-hv042-intel-design.md)）。
>
> **2026-12-21 修订（VMX APIC 寄存器虚拟化）**：CPU 允许 APIC-access 与 APIC-register virtualization 且有 TPR shadow 时，VMX 打开这两项（`VMX on:` 行
> 加 `APIC-register virtualization`）。一张全局的 APIC-access 页由所有 VMCS 共用，每个 VM 的 EPT 把 `VLAPIC_GPA` 映射到它；`x86_gpa2hpa` 拒绝这个 GPA。
> 每 vCPU 的 virtual-APIC 页是 `vlapic` 模型的镜像（Adapter：`vapic_mirror` 在进入前写入，`vapic_sync` 在退出后把 TPR 与 ICR 高位写回），
> 可虚拟化的读不再退出；写走 APIC-write 退出（56）进 `vlapic_write`；读 CCR 这类访问走 APIC-access 退出（44）与 `x86_exit_mmio`。
> 缺这项能力，或 UNMAP 删掉了映射时，退回原来的 EPT violation 路径（[报告](../../reports/2026-12-21-vmx-apic-regs.md)）。
> CPU 还允许 virtual-interrupt delivery 时一并打开（行尾再加 `virtual-interrupt delivery`）：进入前写 guest interrupt status（RVI = IRR 最高位，
> SVI = ISR 最高位）与取自模型 TMR 的 EOI-exit 位图，vlapic 的向量不再用 EVENTINJ 或中断窗口，边沿 EOI 由 CPU 完成；电平向量的 EOI 产生
> EOI-induced 退出（45），进 vIOAPIC 的 EOI 广播。没有 VID 时保持 EVENTINJ 加窗口的路径（[报告](../../reports/2026-12-21-vmx-virq-delivery.md)）。
> 3a（2026-12-21）起，IRR 只由 vCPU 所属的 pCPU 写：任意 pCPU 上的 `accept()` 先置 TMR、再原子 or 进 `pir[8]`；所属 pCPU 用 `vlapic_drain`
> 读 `pir`、or 进 IRR、只清读到的位。远端的读（唤醒判断、IRR 寄存器）看 `irr | pir`，先读 `pir` 再读 IRR；`vlapic_flush` 先 drain，
> 注入只从 IRR 选。开 VID 时，进入前 drain，再把 IRR 镜像进 VIRR；退出时 IRR = VIRR、ISR = VISR，再 drain，不丢也不重复。
> SVM 与不开 VID 的 VMX 同样走 `vlapic_flush`（[报告](../../reports/2026-12-21-vlapic-post-drain.md)）。
> 3b（2026-12-21）起，CPU 同时允许 process posted interrupts（pin bit 7）与 ack interrupt on exit（exit bit 15）时，VID 之上再开 posted
> interrupt（`VMX on:` 行末加 `posted interrupts`）。边沿向量的 `pir[8]` 就是 vlapic 内 64 字节对齐的 PI 描述符（`struct x86_pi_desc`：
> PIR 0–31，ON/SN 32，NV 34，NDST 36 = APIC ID << 8；VMCS 0x0002 = 通知向量 `X86_VEC_PI` 0xF1，0x2016 = 描述符物理地址）。
> 发送方在 `deliver_ipi` 里对 RUNNING 的远端 vCPU 调 `vlapic_note`：ON 由 0 变 1 时才经 `x86_pi_notify` 发 0xF1，否则什么也不发；
> guest 中 CPU 把 PIR 并入 VIRR 并投递，不退出。电平向量进软件字 `lpir[8]`（不在描述符里），照旧 kick：它只能在进入时进 VIRR，
> 那时 EOI-exit 位图已按 TMR 写好。进入时 `vlapic_pi_drain` 先清 ON 再 drain，IF 关到 VM entry；外部中断退出时向量取自
> exit interruption info，直接调 `x86_irq`（0xF1 在 host 里只计数并 EOI）。每次 S5 关机打印每 pCPU 的 kick / tick / 通知计数
> （[报告](../../reports/2026-12-21-vmx-posted-interrupts.md)）。
> **2026-12-29 补**（[x86-kick-window](../../superpowers/specs/2026-12-29-x86-kick-window.md)）：物理向量从高到低是定时器 0xF2、posted interrupt 通知 0xF1、直通的 MSI（0x48–0x87）和 GSI（0x30–0x47）、kick 0x20（`cpu.c` 的静态断言）。
> LAPIC 先交出待决向量中最大的。定时器结束时间片，要在 guest 能让它一直待决的那些前面；kick 在设备后面，否则兄弟 vCPU 互相 kick 会拖住别的 VM 的设备中断。
> kick 不带数据，它等得起：定时器和设备的中断同样让目标退出，进 guest 前的检查不看是谁引起的退出。只有通知 0xF1 在开 PI 时由 CPU 在 guest 里处理、不退出，但它由 ON 合并，kick 随后就走。
> 中断窗口（`sti; nop; cli`、`sti; hlt; cli`）一次只接一个：处理函数返回时 IF = 0。开窗口后要等某个中断的代码，每圈都要重新 `sti`（`lapic_timer_selftest`、AP 的 kick 握手）。
> INIT 只 kick RUNNING 的目标：发送方先写 `init_sipi` 再读状态，目标先变成 RUNNING 再在 `x86_init_take` 里读它，两边都是 locked 操作，至少一方看见对方。
> 降级路径（切片 4）：`make X86=vmx test-x86-linux X86_VMX_OFF=posted-intr|apicv-vid|apicv-register|flexpriority` 给 QEMU 的 `-cpu` 关掉对应能力，门禁按关掉的层精确核对 `VMX on:` 行、退出码与 IPI 行（2026-12-29 起 `test-x86-dm` 也认这个开关，以前忽略）；按需运行，不在关卡② 固定集合里。
>
> **2026-12-22 修订（NMI IPI）**：ICR 投递模式 4 不再丢弃。
> - `deliver_ipi` 给命中的、不是 OFF 的 vCPU 置一个 NMI 待处理位（多个合并成一个），然后按状态唤醒或 kick；`x86_irq_wakeable` 在有 NMI 待处理时为真。
> - 进入 guest 之前，`vlapic_nmi_act(pending, blocked, shadow, busy)` 决定注入、等待还是什么都不做。NMI 先于可屏蔽中断注入向量 2。
> - **VMX**：用 virtual NMIs 与 NMI-window exiting；处在 STI shadow 里时改等中断窗口。没有 virtual NMIs 时丢弃 NMI（`shortcut:`）。
> - **SVM**：按 KVM 用软件跟踪 NMI 屏蔽（`struct svm_nmi`）：注入时置位，IRET 截获之后清除；HLT 退出也清除，这是 QEMU TCG 上唯一会出现的路径。
> - I/O APIC、LINT、MSI 的 NMI 照旧丢弃（[spec](../../superpowers/specs/2026-12-22-x86-nmi-ipi.md)）。
>
> **2026-12-04 修订（H-280）**：VMX 上两个静态 Linux VM 到 shell（`make test-x86-linux X86=vmx`，嵌套 KVM，只跑静态部分）。
> common 多一个出口 `x86_exit_ud`：VMX 拦 #UD，guest 的 VMMCALL（镜像里的 hypercall 指令）按 hypercall 处理，其他 #UD 注回；
> 故障类退出没有指令长度，后端给 VMMCALL 的 3 字节。MOV 到 CR0 / CR4 的固定位改为模拟（`vmx_regs.c` 的 `vmx_mov_cr`，含
> EFER.LMA 与 IA-32e 控制位）。`x86_exit_cpuid` / `x86_exit_msr` 补上 Intel Linux 不加保护碰的 MSR：藏推测执行控制、PMU、
> TSC_ADJUST、WAITPKG，模拟 `UCODE_REV` 与 `MISC_ENABLE` 读；VMX 自动切换 `TSC_AUX`
> （[HV-059 spec](../../superpowers/specs/2026-12-04-hv059-design.md)）。

> **2026-12-04 修订（H-318）**：VMX 上跑完整的 x86 Linux 流程（Service VM 的 HSM、DM 拉起的 VM2、trace / log 缓冲、看门狗与重启），
> hypervisor 不改。`make test-x86-linux X86=vmx` 不再只跑静态部分；`make test-x86-dm X86=vmx` 在 pc 上跑到 VM2 关机（HV-037 直通
> 等 VT-d）。trace 断言的退出码按后端各一张表（SVM 的 EXITCODE、VMX 的基本退出原因）
> （[HV-060 spec](../../superpowers/specs/2026-12-04-hv060-design.md)）。

> **2026-12-04 修订（HV-028/Intel）**：VMX 有了 VT-d 后端（`vmx/vtd.c`）。`make test-x86 X86=vmx` 加跑 `vmx-pt` / `vmx-pt-absent`；
> `make test-x86-dm X86=vmx` 改在 q35 + `intel-iommu` 上跑，包括 HV-037 的实时 VM2 直通
> （[HV-028/Intel spec](../../superpowers/specs/2026-12-04-hv028-intel-design.md)）。

> **2026-12-04 修订（HV-028/Intel-IR）**：VT-d 开启中断重映射，接缝加 `x86_iommu_rte`（上面 IOMMU 一节）。直通设备的 MSI 一律被挡并记 fault；
> `vmx-pt` 与 `make test-x86-dm X86=vmx` 的 QEMU 改用 `intremap=on` 加 `kernel-irqchip=split`
> （[HV-028/Intel-IR spec](../../superpowers/specs/2026-12-04-hv028-intel-ir-design.md)）。

> **2026-12-05 修订（MSI 直通/AMD，ADR-0044）**：直通设备的 MSI 经 hypervisor 填的重映射项送进 guest。接缝加 `x86_iommu_msi` /
> `x86_iommu_msi_clear`（上面 IOMMU 一节）；`vm_arch_inject_msi` 从两个后端的 `ENOSYS` 桩搬到厂商中立的 `vintr.c`（MSI 解码成
> `vlapic_ipi` 交给 `deliver_ipi`，`HC_VM_INJECT_MSI` 在 x86 上可用，ABI 1.11）；IDT 加 0x48–0x87 共 64 个 MSI 门，`x86_irq` 分派到
> `ptdev_msi_irq`。AMD-Vi 每个接上的设备一张 2048 项的 IRT（DTE `IntCtl` = 10b）。`pt` 场景与 `test-x86-dm` 的 QEMU 加 `intremap=on`
> （[spec](../../superpowers/specs/2026-12-05-hv061-amd-design.md)）。

> **2026-12-05 修订（MSI 直通/Intel，ADR-0044）**：VT-d 的 `x86_iommu_msi` 不再拒绝：MSI 槽 k 用 IRTE 24 + k（0–23 仍是 I/O APIC 引脚），
> 按设备的 BDF 做源校验，只在绑定期间存在；清除先写 P = 0 再全局 IEC。`vmx-pt` 与 `make test-x86-dm X86=vmx` 加跑 edu 的 MSI 正例
> （[spec](../../superpowers/specs/2026-12-05-hv061-intel-design.md)）。
>
> **2026-12-22 修订（直通中断跟随 guest 的亲和性）**：
> - guest 改 smp_affinity，或者让 CPU 下线时，会重写 MSI。MSI 打开时，每次重写都经 `ptdev_msi_set` → `vm_arch_msi_bind` 重新绑定：IRTE 指到新目标 vCPU 所在的 pCPU 上。设备里的消息不变。
> - INTx 的物理线~~固定在 vCPU0 的 pCPU 上~~（2026-12-29 起跟随上一次 EOI 的 pCPU，绑定和 reset 后回到 vCPU0 的），由 vIOAPIC 的 RTE 决定送到哪个 vCPU。
> - **已知缺口（2026-12-29）**：直通设备的 MSI 没有这样的限制。设备不停发 MSI 时，共用 pCPU 的别的 VM 应得约 50 % 的时间，SVM 上只剩 0.4–0.9 %，VMX 上剩 20–22 %（QEMU）。持有直通设备的不可信 VM 不要与别的 VM 共用 pCPU（[spec](../../superpowers/specs/2026-12-29-x86-device-storm.md)）。
> - 这一点代码不用改，现在有了门禁：`make test-x86-dm` 的实时 VM2 在 svm 和 vmx 上把 edu 的 MSI 和 INTx 在两个 vCPU 之间迁移，并且在 CPU1 下线、上线时检查；每次迁移都用 hypervisor 对 pCPU2–3 的 trace 计数。
> - MSI-X 的每个向量各占一个 slot 和一个 IRTE。表的写入走 `msix_mmio` → `msix_dword` → `msix_sync`：屏蔽状态下只更新影子副本，到取消屏蔽时才用完整的新消息调 `ptdev_msi_set(idx = 表索引)` 重新绑定。Linux 总是先屏蔽再改写，所以每次迁移只绑定一次。这一点同样有了门禁：e1000e 的向量 1 和 3 分别迁到两个 vCPU 上，再交换，每次迁移都用 trace 计数（[spec](../../superpowers/specs/2026-12-22-x86-pt-msix-move.md)）。
> - 已知缺口：失效顺序在 QEMU 上测不出来；VT-d 的 posted 模式没有覆盖（[spec](../../superpowers/specs/2026-12-22-x86-pt-msi-move.md)）；不屏蔽直接改写 MSI-X 表项、64 位的表写入也没有覆盖。
> - 2026-12-22 补：对 MSI-X 表项的 8 字节写，现在整个写完后只绑定一次，用的是完整的新消息（`msix_mmio` 在所有 dword 写完后调一次 `msix_sync`；只有 host 测试覆盖）。对未屏蔽表项的 4 字节改写，仍然每次写都绑定一次，和 ACRN 一样（[spec](../../superpowers/specs/2026-12-22-msix-qword-bind.md)）。

`vcpu_arch_reset` 和 `vcpu_arch_destroy` 末尾要调用 `x86_vcpu_reset` / `x86_vcpu_destroy`。`vm_arch_create` 要在配置检查（vmid、APIC 页重叠、ASID 唯一）之后、建二级页表之前调用 `x86_vm_boot_prepare`。`vcpu_arch_resume` / `put` / `block` 用 `x86_fx_load` / `x86_fx_save`。退出之后，用解码出来的信息调用 `x86_exit_*`。进入 guest 之前，用 `x86_vlapic` 和 `vlapic_flush` 决定注入哪个中断、是否打开中断窗口。

留在后端、VMX 会写一份对应实现的部分：
- vCPU 的初始寄存器状态（32 位平坦保护模式的段、CR0、DR6/DR7、RFLAGS、默认 PAT）：只是常量，写成 VMCS 的形式时对照 ACRN `init_vcpu_protect_mode_regs`；
- 拒绝把 RAM 映射到 APIC 页上；
- io_req 页在 Service VM 里的映射；
- ASID 唯一性检查。

后三项与 NPT / EPT 的接口绑在一起。VMX 落地时，如果两份实现确实相同，再抽出一个二级页表接缝（[XL-021 spec](../../superpowers/specs/2026-12-02-xl021-x86-vendor-seam-design.md)）。

> **2026-12-04 修订（H-277）**：不再另抽二级页表接缝。真正相同的部分——表的遍历、拆分、回收——H-278 已经合成一个按 `struct npt_fmt`
> 参数化的 walker（`svm/npt.c`）；`vm_arch_create` 里剩下的三项各留在后端：APIC 页检查两边相同但只有两行；io_req 页的映射形状相同，
> 差的是格式、页池和属性（NPT `RW | NX`，EPT `W | WB`）；标签检查形状相同、上界与含义不同（ASID 每 VM 一个、`< n_asids`；
> VPID 每 vCPU 一个、由 vmid 派生、`vmid < 0x10000 / VCPUS_PER_VM`）。挪进 common 要么让 common 引 `svm/npt.h`（违反 x86-vendor 规则），
> 要么在 `vendor.h` 加回调，换几行重复不值得。VMX 的 VPID 在每次 `vcpu_arch_load` 时 INVVPID（只作用于本 pCPU）；VMCS 每个（vCPU，pCPU）一页，
> VM 换绑核重建时不需要到旧 pCPU 上 VMCLEAR（[HV-045/Intel spec](../../superpowers/specs/2026-12-04-hv045-intel-design.md)）。
>
> **2026-12-22 修订（同一 VM 的 vCPU 共用 pCPU）**：
> - `start_ap` 不再拒绝与兄弟 vCPU 绑在同一 pCPU 上的 vCPU。DM 的 MADT 按 `nr_vcpus` 列出 CPU，所以 `--cpu_affinity 2,3,2,3` 的 VM2 有 4 个 CPU。
> - SVM 仍是每个 VM 一个 ASID。为此每个 pCPU 按 VM 记住上一个进入 guest 的 vCPU（`last_entered[NR_CPUS][NR_VMS]`）；换成同一 VM 的另一个 vCPU 时，若 `TLB_CONTROL` 为 0，就在进入前按 ASID 刷新。
> - VMX 的 VPID 本来就按 vCPU 分配，不需要改。
> - 这次刷新在 QEMU 上无法证伪（[spec](../../superpowers/specs/2026-12-22-x86-shared-pcpu.md)）。
>
> **2026-12-22 修订（guest 调试寄存器）**：
> - DR0–3 和 DR6 按 vCPU 保存在 `vcpu_arch.dr[5]`，就在 FXSAVE 映像旁边，因为 VMCS 和 VMCB 都不存 DR0–3，VMCS 也不存 DR6。
>   两个后端都在 `vcpu_arch_put` / `block` 里调 `x86_dr_save`，在 `load` / `resume` 里调 `x86_dr_load`。复位时 DR0–3 清零，DR6 置为 0xFFFF0FF0。
> - VMX 的 exit / entry 控制加上 save / load debug controls（bit 2），`VMCS_GUEST_DR7` 和 `IA32_DEBUGCTL` 这才真正随 vCPU 切换；在此之前，每次 exit 留下的 DR7=0x400 会一直留在 guest 里。
>   SVM 的 DR6 和 DR7 在 VMCB 里。
> - VMX 上被 exit 截下的 #DB 不会更新 DR6（SDM 27.1）。`db_status` 把 exit qualification 的 B0–B3、BD、BS 合进 DR6，遇到 BD 时清掉 DR7.GD，然后再注入。
>   ICEBP 不走这一步，它在 VMX 上被当成硬件异常重新注入，会活锁（`ponytail:`，下一片处理）。
> - 2026-12-22 补：ICEBP 的 #DB（exit 类型 5）现在按类型 5 重新投递，entry 的指令长度填这次 exit 的长度，所以返回到 ICEBP 之后的那条指令。上面那条 `ponytail:` 已解决（[spec](../../superpowers/specs/2026-12-22-x86-vmx-icebp.md)）。
> - hypervisor 自己不用 DR，exit 后 DR7 是 0x400。block 时的保存没有门禁覆盖（[spec](../../superpowers/specs/2026-12-22-x86-debug-regs.md)）。
> - 2026-12-22 补：block 时的保存在 stub 门禁里结构上到达不了。HLT 在运行队列非空时 yield 并 put，只有队列空时才 block；而 stub 场景里，一个 vCPU block 期间没有别的 vCPU 会回到同一 pCPU 的队列，所以从来不会从一个 BLOCKED 的 vCPU 切走。只有 Linux gate 走这条路径，但它不检查 DR（[spec](../../superpowers/specs/2026-12-22-x86-dr-block-save.md)）。
> - 2026-12-23 补：上一条里「HLT 在运行队列非空时 yield」现在只对 IF=0 的 HLT 成立。IF=1 的 HLT（Linux 的 `sti; hlt`）一律 block，靠 `sched_wake` 唤醒；IF=0 而且队列不空时仍然 yield，这是桩 guest 交出 pCPU 的方式（[spec](../../superpowers/specs/2026-12-23-idle-yield-pingpong.md)）。
> - 2026-12-22 补：GD/BD 现在有测试覆盖：guest 置上 DR7.GD 后访问 DR，会在这条 MOV 上产生 #DB，DR6.BD 置位，handler 里 GD 已清。SVM 的 #DB 拦截现在在重新注入前自己清掉 VMCB 里 DR7 的 GD，不再依赖 CPU 模型替它清（[spec](../../superpowers/specs/2026-12-22-x86-dr7-gd.md)）。
> - 2026-12-22 补：VMX 现在对每一个重新投递的 #DB 都清 GD，不论是硬件类型还是 ICEBP 的类型 5，和 SVM 一样；`db_status` 只合并 DR6，上面「遇到 BD 时清掉 DR7.GD」已不再是它做的事（[spec](../../superpowers/specs/2026-12-22-vmx-db-gd-clear.md)）。

---

## 9. 里程碑对照：本仓库路线图在 x86 上的等价物

| 本仓库里程碑 | ARM 侧做的事 | x86 侧等价物 | 难度变化 |
| --- | --- | --- | --- |
| M0 Hello EL2 | `_start` 检查 `CurrentEL==0b1000`，进 EL2 | 检查 `CPUID` VMX 位 → 设 `CR4.VMXE` → `VMXON` | **x86 更繁琐**（要分配 VMXON region、对齐、revision id） |
| M1 裸机 guest | Stage-2 + 最小 vCPU | EPT + VMCS 初始化（约 100 个字段） | **x86 明显更繁琐**：VMCS 字段多且校验严，配错直接 VM-entry failure |
| M2 PSCI | HVC 陷入模拟 PSCI | `VMCALL` 陷入 + ACPI PIO 模拟 | 相当 |
| M3 vGIC 软件注入 | 写 `ICH_LR0_EL2` | 置 virtual-APIC page 的 VIRR 位 | **x86 略简单**（无槽位管理） |
| M4 物理 timer + HW 转发 | timer PPI → EL2 → HW 位转发 | LAPIC timer 陷入 / preemption timer | 相当 |
| M5–M8 Linux 启动 | arm64 boot protocol + DTB | x86 boot protocol（`boot_params`）或直接 ELF | 相当 |
| M9 SMP | PSCI `CPU_ON` + SGI 虚拟化 | INIT-SIPI-SIPI 模拟 + IPI 虚拟化 | **x86 略难**（三步握手时序） |
| M10 多 VM | per-VM Stage-2 / VMID / vGIC / vuart | per-VM EPT / VPID / vLAPIC / vuart(MMIO+PIO) | 相当，x86 多一条 PIO 路 |
| M11 调度器 | 上下文切换含 FP/SIMD | 上下文切换含 `XSAVE` 状态区 | 相当（都要处理"扩展状态不保存"这个假设） |
| M12–M14 hypercall/HSM/DM | HVC ABI + io_req ring + 用户态 DM | `VMCALL` ABI + io_req ring + 用户态 DM | **几乎一字不差**——这正是 ACRN 的原型 |
| M15 硬件移植 | RK3588（要运行时 FDT 解析） | 任一 Intel 平台（要 ACPI 解析） | 相当 |

> **值得注意的一点**：M12–M14（ACRN 模型的核心链路）在两个体系结构上**近乎完全相同**。
> 这不是巧合——`CLAUDE.md` 的 ACRN-model 策略之所以能从 x86 的 ACRN 借鉴到 ARM，
> 正是因为那一层已经在硬件差异之上了。反过来说，M0–M9 那些**最像"学 EL2 核心技术"
> 的部分，恰恰是最不可移植的部分**——这与本仓库把"学习 EL2 核心技术"列为首要目标是
> 自洽的。

---

## 10. 小结：三条可带走的结论

1. **同构的部分比想象中多**。顶层系统图、Service VM + DM 模型、MMIO 总线、VM 对象、
   退出分发骨架、电源状态机——这些在两个体系结构上逐行对应。ACRN 的结构能直接借鉴到
   ARM，原因就在这里。
2. **分歧集中在三处**：①上下文的软硬件分工（手动 save/restore vs VMCS 自动切换）；
   ②中断注入模型（LR 槽位 vs VIRR 位图）；③I/O 空间数量（只有 MMIO vs MMIO + PIO）。
   本仓库任何跨 arch 抽象，接口都不该泄漏这三处的细节。
3. **边界重构已落地，移植证明尚未完成**。vGIC 已被通用注入钩子隔离，MMIO 总线已
   与 ARM 解码分离；M11 新增状态和钩子仍需检查其它架构能否实现，不能把通过 grep /
   预处理检查当成 x86 支持。

---

## 参考

- Intel® 64 and IA-32 Architectures Software Developer's Manual, **Volume 3C**
  （VMX 全部内容：VMCS 布局、VM exit reason 表、EPT、APICv）
- Intel® Virtualization Technology for Directed I/O（VT-d，DMA 隔离）
- `../acrn-hypervisor` — 本文所有 x86 侧结论的对照实现；重点看
  `hypervisor/arch/x86/guest/`（vCPU/VMCS/vLAPIC）与 `hypervisor/dm/`（设备模型）
- ARM 侧对照见 [当前架构](../arm/current-architecture.md) 与 [目标架构](../arm/target-architecture.md)

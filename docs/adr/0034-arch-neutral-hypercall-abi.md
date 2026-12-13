# 公共 hypercall ABI 去架构语义：调用号、中断线、内存属性

> **Status:** Accepted（架构师，2026-12-01）。**归属:** XL-010（[H-207](https://linear.app/jamestam/issue/H-207)），
> 批次 HSM-Core。**前提:** [[0032-multi-arch-targets-and-selection]]、[[0033-generic-virq-core]]。
> 阻塞 XL-005（ABI v1 冻结）。
> **修订（2026-12-03，H-244）**：下文的 arm64 线上值 `0x87000000 | nr` 已改为 `0x86000000 | nr`（SMCCC 厂商 hypervisor 段），见文末。

HV↔HSM↔DM 的 ABI 在 v1 冻结（XL-005）之前还带着 ARM 语义：通用头 `include/hypercall.h` 写死了
SMCCC 的 vendor 基址 `0x87000000`；`HC_VM_INJECT_IRQ` 的参数是“GIC SPI INTID”、只有边沿脉冲；
`HC_VM_MEM_REGION` 只有一个只读位；物理中断所有权表叫 `intid_owner`、取值范围是 GIC 的。冻结之后
再改，三层都要返工，AMD（VMMCALL、vIOAPIC/GSI、NPT 内存类型）也接不进来。

**Decision:** 通用层只认“调用号”和架构无关的语义；每个架构负责把自己的陷入编码翻成调用号、把
virq 号映射到本架构的中断线、把内存类型映射到本架构的页表属性。

1. **调用号**：`HC_NR(module, index) = module << 8 | index`（16 位），通用的分发表、角色检查、
   错误码只用它。陷入编码在 `arch/*/include/arch/hypercall.h`：arm64 = SMCCC vendor 号
   `0x87000000 | nr`（**线上值不变**）；AMD = `VMMCALL`、Intel = `VMCALL`，调用号放 RAX（各自批次实现；参数寄存器见文末 HV-048 修订）。
2. **中断**（对齐 ACRN HSM 的 `set_irqline` / `inject_msi`）：
   - 新增 `HC_VM_IRQLINE`（nr `0x0402`）：a1 = vmid，a2 = virq（该 VM 的 virq 号；arm64 上就是
     SPI 号 32..1019，映射由 `vm_arch_virq_route` 决定），a3 = op：0 拉低、1 拉高、2 脉冲。
     电平操作走 `virq_set_level`，脉冲走 `virq_pulse`；未认领的线由第一个使用者按它的用法
     （电平/边沿）认领。
   - `HC_VM_INJECT_IRQ`（`0x0400`）**退役**：从分发表删除（返回 `HC_ENOSYS`），号码永不复用。
   - `HC_VM_INJECT_MSI`（`0x0403`，a1 = vmid，a2 = addr，a3 = data）**只保留号码**：没有架构实现
     之前不进分发表（`HC_ENOSYS`）。ARM 的 MSI 要 ITS，不在本 ADR 范围。
   - `HC_INTID_QUERY`（`0x0401`）改名 `HC_IRQ_OWNER_QUERY`，号码与语义不变，参数是“物理中断号”。
3. **内存属性**：`HC_VM_MEM_REGION` 的 a2 = `op[1:0] | R(bit2) | W(bit3) | X(bit4) | memtype[6:5]`，
   memtype：0 = WB，1 = DEVICE（UC），2 = WC。MAP 与 PROTECT 必须带 R；UNMAP 的属性位必须为 0。
   旧的“只读位”就是 bit2，所以 PROTECT 只读的写法不变；MAP 不再默认 RW。arm64 映射：
   R/W → S2AP，缺 X → XN，WB / DEVICE / WC → Normal-WB / Device-nGnRE / Normal-NC。
   **缓存维护归调用方**：hypervisor 不做 `DC CIVAC`。把 Service VM 以 WB 用过的页按 DEVICE / WC 映射给
   目标、或把已有页 PROTECT 成不可缓存之前，调用方须经自己的 WB 别名 clean+invalidate，否则属性
   不一致（DDI0487 B2.12）会丢写。编码以 `HCR_EL2.FWB = 0` 为前提。
4. **物理中断所有权表**改名 `irq_owner`（`IRQ_OWNER_*`），号段上限仍是 1024，属于“物理中断号”
   而非 GIC INTID；`check-arch-boundary.sh` 里为 XL-010 留的 gic-terms 豁免全部删除，并把
   `SMCCC` 加进该规则，通用代码不再出现 `SMCCC`、`SPI`、`INTID`。
5. **版本**：`HC_VERSION` 0.4 → **0.5**。v1 冻结仍是 XL-005 的事；本 ADR 的两片都在 0.5 内。

```mermaid
flowchart LR
    subgraph arm64["arm64 陷入"]
        H["HVC fid = 0x87000000 | nr"] --> N
    end
    subgraph x86["AMD / Intel（以后）"]
        V["VMMCALL / VMCALL，RAX = nr"] --> N
    end
    N["调用号 nr"] --> D["hypercall_dispatch（通用）"]
    D --> L["HC_VM_IRQLINE：virq_set_level / virq_pulse"]
    D --> M["HC_VM_MEM_REGION：R/W/X + memtype"]
    L --> R["vm_arch_virq_route：virq → SPI / vIOAPIC 引脚"]
    M --> S["vm_arch_mem_region：S2AP/XN/MemAttr 或 NPT/EPT"]
```

### 新旧对照

| 调用 | 旧（0.4） | 新（0.5） |
|---|---|---|
| 号码空间 | 通用头里 `0x87000000 + (module << 8) + index` | 通用头 `HC_NR(module, index)`；arm64 线上值 `0x87000000 | nr` 不变 |
| `0x0400` | `HC_VM_INJECT_IRQ(vmid, SPI INTID)`，脉冲 | 退役（`HC_ENOSYS`），不复用 |
| `0x0401` | `HC_INTID_QUERY(INTID)` | `HC_IRQ_OWNER_QUERY(物理中断号)`，值不变 |
| `0x0402` | — | `HC_VM_IRQLINE(vmid, virq, op)` |
| `0x0403` | — | `HC_VM_INJECT_MSI(vmid, addr, data)`，保留 |
| `0x0404` / `0x0405` | — | `HC_PTDEV_ASSIGN(vmid, phys, virq, flags)` / `HC_PTDEV_RELEASE(vmid, phys)`（HSM-006，0.6 追加） |
| `0x0406` | — | `HC_VM_IRQ_THROTTLE(vmid, 间隔 µs)`（HV-036，ABI 1.4 追加） |
| `0x0300` a2 | `op | RO(bit2，仅 PROTECT)`，MAP 隐含 RW | `op | R | W | X | memtype`，MAP/PROTECT 必须带 R |
| HSM uapi | `INJECT_IRQ {vmid, intid}`、`INTID_QUERY {intid,…}`、hypercall 号写在 uapi 里 | `SET_IRQLINE {vmid, virq, op}`、`IRQ_OWNER {irq,…}`；hypercall 号移进 HSM 内部头 |

## Considered Options

- **通用层只认调用号，编码归 arch（选中）**：ACRN 的 hypercall 号同样与陷入指令无关；arm64 线上值
  不变，HSM 与测试无需改号。
- **保留 SMCCC 号段作为跨架构号码**：否决。x86 上没有 SMCCC，通用头仍带 ARM 概念。
- **原地改 `HC_VM_INJECT_IRQ` 的参数语义**：否决。违反“号码只追加，已发布号码不改义”的规则；退役
  加新号让旧 HSM 得到明确的 `HC_ENOSYS` 而不是被误解。
- **MSI 现在就实现（ARM 上转成 SPI）**：否决。没有使用者，且 ARM 的正确做法是 ITS；只占号。

## Consequences

- 分两片实现：A = 1、2、4、5（含 HSM 与 Linux gate 镜像重建）；B = 3（内存属性）。两片都已落地（2026-12-01）：
  中性属性字定义在 `include/vm_mem.h`（= a2 >> 2），arm64 由 `s2_attr_from_prot` 映射，并新增 Normal-NC 选择子。
- `vm_arch_mem_region` 钩子的 `read_only` 参数改成属性字 `prot`（片 B），契约表同步。HSM 的 MAP 现在显式传
  R/W/X + WB（旧语义“MAP 隐含 RW、可执行”），行为不变。
- `HC_VM_IRQLINE` 的电平语义使 DM 可以驱动电平线（ADR-0033 的重采样第一次有了软件来源）。
  **已知缺口（片 A 关卡②，major，记录不修；已由 [arm64 电平线重采样一片](../superpowers/specs/2026-12-03-hv042-arm-b-level-resample-design.md) 补上，2026-12-03：guest EOI 软件电平线后经 `virq_eoi` 重采样）**：arm64 的 vGIC 还没有在 guest EOI 软件（HW=0）电平线时
  调 `virq_eoi`，所以 DM 一直拉高的线在 EOI 后不会再次投递，HIGH 在 arm64 上暂时等于“上升沿”。
  ABI 语义不受影响（修复全在 arm64 内部），代码处有 `ponytail:` 注释，后续票跟踪；触发条件是第一个
  使用电平线的 DM 设备（arm64 的 virtio-mmio 是边沿，不触发）。
- arm64 陷入解码收窄到 `0x8700xxxx`：`0x8701xxxx`–`0x87FFxxxx` 以前进分发表得到 `HC_ENOSYS`，
  现在作为未知 HVC 得到 `SMCCC_NOT_SUPPORTED`。没有已发布的号码受影响。
- AMD/Intel 的陷入入口只需实现“取调用号 → `hypercall_dispatch`”；GSI→vIOAPIC 引脚的映射在
  `vm_arch_virq_route` 里完成。

## HV-048 修订（2026-12-02）

原文只定了 x86 的调用号寄存器，没定参数寄存器；AMD SVM spike（[报告](../reports/2026-12-02-hv048-svm-spike.md)）实现 VMMCALL 退出时
需要这个选择（VMRUN 只把 RAX / RSP / RIP 放进 VMCB，参数从 hypervisor 保存的寄存器块取）。在这里定下：**调用号 RAX，参数 a1..a5 = RDI、RSI、RDX、R10、R8，返回值 RAX**
（与 Linux x86-64 系统调用、Xen x86 hypercall 的寄存器一致；AMD 的 VMMCALL 与 Intel 的 VMCALL 相同）。hypercall 入口从保存的寄存器块取参数。

否决：**沿用 ACRN 的 x86 ABI**（R8 = 调用号，RDI / RSI = 参数）。Intel 后端虽主要移植 ACRN，但 ACRN 只有两个参数寄存器，
而本工程的通用分发按 a1..a5 传参（arm64 的 SMCCC x1..x5）；调用号放 RAX 已在上文定下，移植时改入口取寄存器的几行即可。

## HV-052 修订（2026-12-02）

上一节只写了“返回值 RAX”，但通用分发有两个返回：状态码与值字（arm64 是 x0 / x1）。定下：**RAX = 状态码，RDI = 值字**，
值字回到 a1 的寄存器，与 arm64 的 x1 对称。`HC_GUEST_DONE` 的载荷同样取 RDI（a1）。

否决：**RDX 作值字**（System V 的 RDX:RAX 返回对）。RDX 是 a3，选它并不比 RDI 更省事，而 a1 对称让两个架构的 guest 库形状相同。

**特权级**：x86 的 VMMCALL 在任何 CPL 都能执行（arm64 的 HVC 在 EL0 是未定义指令），hypercall 入口只在 CPL 0 时分发，
否则回 `HC_EPERM`，不打印、不执行（HV-052 关卡②）。

## HV-046/AMD 修订（2026-12-02）

上文“决定”里的内存属性只写了 arm64 的类型映射。x86（NPT）：R/W → 叶子 RW 位，缺 X → NX（第 63 位，host `EFER.NXE` 置 1），
memtype 经叶子的 PWT / PCD 选 host PAT 的项：**WB → 0，DEVICE → 3（UC，恒 NX），WC → 1**。每个 pCPU 的 SVM 初始化
整体写入 host PAT：复位值，只把第 1 项由 WT 改成 WC（整写，不依赖加载器留下的值；host 自己的页表只用第 0 项）。叶子的 PAT 位（PTE 第 7 位、2 MB 叶子第 12 位）
不用。NPT 项选的是 host PAT，guest 的 PAT（VMCB 的 `G_PAT`）只管 guest 自己的页表，两者按 APM 的规则合成（host UC 优先）。

## H-244 修订（2026-12-03）

上文的 arm64 线上值 `0x87000000 | nr` 改为 **`0x86000000 | nr`**（SMCCC 厂商 hypervisor 段，owner 6），陷入解码相应收窄到
`0x8600xxxx`，`0x87xxxxxx` 回 `SMCCC_NOT_SUPPORTED`。调用号、参数寄存器与返回约定都不变。原因与 Call UID 见
[ADR-0022 的 H-244 修订](0022-hypercall-abi-vendor-range-table-dispatch.md)。

## 已知偏离：SMC32 功能号带 64 位参数（2026-12-12 记录）

arm64 的厂商 hypercall `0x86000000 | nr` 第 30 位为 0，按 SMCCC 是 **SMC32** 调用：参数是 W1..W5，高 32 位应被忽略，
返回值也只有低 32 位。本 ABI 却把 x1..x5 当 64 位参数读（GPA、长度、属性字），x1 返回 64 位值字，偏离了 SMCCC。

今天不会出问题：两端都是本工程的代码（hypervisor 的分发，HSM 与测试 guest 经 `arm_smccc_1_1_hvc` 调用，不截断），
AArch64 guest 的高位也照样传过来。会出问题的情形是：AArch32 调用方（只有 32 位寄存器），或者一个按规范截断 SMC32
参数的中间层（例如 PSCI 分发已经这样截断，见 [psci-smc32-args](../superpowers/specs/2026-12-12-arm-psci-smc32-args.md)；
厂商段不经过它，所以不受影响）。

决定：记录不修。真正的修法是改用 SMC64 功能号（`0xC6000000 | nr`，KVM 的 pKVM 厂商调用就是这样），这是 ABI 变更，
要同时改 hypervisor 解码、HSM、DM 与测试 guest，并决定旧号码是否保留一段过渡。触发条件：出现 AArch32 guest，
或者引入任何按 SMCCC 截断 SMC32 参数的转发层。

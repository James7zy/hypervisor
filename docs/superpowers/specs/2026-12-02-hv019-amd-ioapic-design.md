# HV-019/AMD：物理 I/O APIC 线直通

**状态**：完成，评审结果见下文。
**Linear**：H-274（父票 HV-019 / H-142）。**批次**：AMD-Passthrough 第五张。前置票：XL-022（主机 PCI，H-271）。同批的 HV-027/AMD 给出了设备，这张票接上它的中断。
**架构覆盖**：代码都在 `arch/x86/common`，Intel 直接共用（I/O APIC 和 LAPIC 与 SVM、VMX 无关）。**ARM 对应**：HV-019/ARM（H-236，物理 SPI，HW=1）。

## 范围

| 做了 | 没做（理由） |
|---|---|
| `common/ioapic.c`：MADT 里第一个 I/O APIC（地址和 GSI 起点），启动时屏蔽全部引脚；每个引脚的 RTE 在内存里留一份，屏蔽和解除屏蔽都从这份重写，不读回硬件 | 第二个 I/O APIC、24 号以后的引脚：不屏蔽也没有 IDT 入口，GSI 不在第一个 I/O APIC 上就绑定失败（`shortcut:` 注释） |
| 向量 0x30–0x47 对应引脚 0–23，每个向量有自己的 IDT 入口 | MSI / MSI-X 直通、中断重映射（Linear 票的“不做”） |
| `vm_arch_ptdev_bind`：只收 GSI 16 起的电平线（PCI INTx），RTE 为固定投递、物理目的、电平、低有效，目的为 VM 的 vCPU0 所在 pCPU；`unbind` 屏蔽；`eoi` 解除屏蔽，在 `ptdev_lock` 内调用 | 边沿线和 ISA 的 GSI 0–15（边沿、高有效，其中有 COM1）：`bind` 返回 -1 |
| `lapic.c`：GSI 向量先屏蔽引脚，再调 `ptdev_irq`，最后 EOI LAPIC。没有绑定的引脚到达后一直保持屏蔽 | COM1 走 IOAPIC：仍按 10 ms 轮询，`shortcut:` 注释写明触发条件 |
| 直通表 `x86_pt_dev` 加 `host_gsi`（主机侧的 INTx 线，由板子的布线决定，0 表示不直通中断）；`x86_vm_pt_assign` 在 BAR 和配置空间之后调用 `ptdev_assign`；`vm_arch_destroy` 先调用 `x86_vm_pt_release` 解除绑定 | 从 ACPI `_PRT` 算出 `host_gsi`：hypervisor 没有 AML 解释器。和 ACRN 一样，主机 GSI 写在配置里（ACRN 的 `pt_intx`） |
| `stub/hooks.c` 最后三个钩子搬走以后文件为空，按它自己的规则删除；ADR-0015、钩子契约表、ARM 架构文档里的说法随之更新 | Service VM 经 `HC_PTDEV_ASSIGN` 做的绑定在 `vm_destroy` 时不会释放（`x86_vm_pt_release` 只管配置表；ARM 也一样）：这是通用层的已有缺口，记在这里 |

**电平线的协议**（ACRN `ptirq_intx_ack` 的做法；x86 没有 GIC 那样的 HW=1 链接）：

```mermaid
sequenceDiagram
    participant D as edu（主机 GSI 20）
    participant IO as 主机 I/O APIC
    participant L as lapic.c x86_irq
    participant P as ptdev / virq（通用）
    participant G as VM1 guest（vIOAPIC 引脚 16）
    D->>IO: INTx 拉高
    IO->>L: 向量 0x44
    L->>IO: 屏蔽引脚 20
    L->>P: ptdev_irq(20)：active，线 16 拉高
    L->>L: EOI LAPIC（引脚已屏蔽，不会马上再来）
    P->>G: vIOAPIC 投递 0x50
    G->>D: 读状态、写 ack：INTx 拉低
    G->>P: EOI → virq_eoi：线 16 拉低，ptdev_eoi
    P->>IO: vm_arch_ptdev_eoi：解除屏蔽（设备仍在请求就再来一次）
```

通用层（`ptdev.c`、`virq.c`）不用改：`virq_eoi` 本来就会拉低直通电平线并调用 `ptdev_eoi`。`vintr.c` 里说“x86 没有物理源”的 `ponytail:` 注释随之改写。

**模式**：
- 复用通用的 ptdev 表和 `vm_arch_ptdev_*` 钩子（Bridge，编译期选择），没有为 x86 另做中断直通表。
- `ioapic.c` 是普通驱动，没有加 ops 表：只有一种 I/O APIC。
- 放弃的方案：在中断到达时直接把线状态交给 vIOAPIC（不走 ptdev / virq）。那样会绕过 `irq_owner` 的归属检查，也绕过 HC_PTDEV_* 的同一套绑定。

**目标 pCPU**：取 vCPU0 所在的 pCPU。中断在那里到达后，`virq` 的投递会把它送到 guest 的 vIOAPIC 选中的 vCPU（可以在别的 pCPU 上）。多 vCPU 的 VM 因此会多一次跨 pCPU 投递；需要更低时延时，可以改成跟随 vIOAPIC RTE 的目的。

## 测试

- `tests/host/x86_ioapic_test.c`，17 条断言，用一个假的寄存器窗口，覆盖：
  - 没有 I/O APIC 时不能绑定；
  - RTE 的编码；
  - 初始化后全部屏蔽；
  - 绑定后解除屏蔽，低半字最后写；
  - 到达时屏蔽、EOI 时解除屏蔽，路由不变，邻近引脚不受影响；
  - 向量和 GSI 的换算，超出范围的情况；
  - GSI 起点不为 0 的 I/O APIC。
- `acpi_test` 加一条：MADT 的 I/O APIC GSI 起点。
- `make test-x86` 的 `pt.txt`：
  - hypervisor 自检：`GSI 20 -> VM1 pin 16 unmasked; released: masked; bound again: ok; arrival: masked`，即绑定后引脚解除屏蔽、释放后屏蔽、再绑定成功；然后直接走一遍到达路径（`x86_irq`），引脚必须被屏蔽。这之后 guest 的线是高电平、处于 active，`pt1` 设置自己的 RTE 时经 `virq_eoi` 解除屏蔽，所以 `pt1` 收到两次中断也证明了这条路径；
  - VM1 的 `pt1` 把自己的 vIOAPIC 引脚 16 设成电平、低有效、向量 0x50，经 BAR 让 edu 拉两次中断，必须恰好收到两次。处理函数先 ack 再 EOI；第二次能到，是因为 guest 的 EOI 解除了主机引脚的屏蔽。失败位 0x200。
- 变异检查：
  - `vm_arch_ptdev_eoi` 不解除屏蔽时，第二次中断收不到，x1 带上 0x200，gate 失败；
  - 到达路径不屏蔽时，自检打印 `arrival: UNMASKED`，gate 失败。而 `pt1` 这时仍然报 `x1=0x10000ed`：guest 先 ack 再 EOI，QEMU 的 I/O APIC 又会自己节流，所以只靠 guest 是看不出来的。

## 独立评审（关卡②，R3）

结论：approve with changes，没有 major。评审逐条核对了电平线协议、死锁（IF = 1 只出现在 idle、调度循环和 `SVM_EXIT_INTR` 的 `sti; nop; cli`，这些地方都不持锁）、锁序（bind / unbind 是 ptdev → ioapic；到达路径先取 ioapic 锁再释放，然后才是 ptdev → virq → vioapic）、销毁与失败路径，以及 q35 的布线（slot 4 INTA → PIRQE → GSI 20），都没有问题。

| 发现 | 处理 |
|---|---|
| 1 EOI 在 `ptdev_lock` 之外解除屏蔽：如果和 `HC_PTDEV_RELEASE` 并发，刚被屏蔽的引脚又会被打开 | `ptdev_eoi` 在锁内调用 `vm_arch_ptdev_eoi`（ARM 的实现是空的）；契约表随之改 |
| 2 Service VM 能把 ISA 的 GSI 0–15 按电平、低有效绑定（COM1 会一直处在请求状态；q35 上 PIRQ 还会别名到 ISA 线） | `bind` 只收 GSI ≥ 16；hypercall 注释改为同时说明 x86 的情况 |
| 3 到达路径忘了屏蔽时，没有测试能发现 | 自检直接走一遍到达路径并检查屏蔽；做了变异检查 |
| n 引脚数小于 24 时，0x30–0x47 里多出来的向量会被当成 kick 处理 | 这一段向量全部提前返回 |
| n 24 号以后的引脚和第二个 I/O APIC 没有处理 | `shortcut:` 注释 |
| n `uart_16550.c` 的注释过时了 | 改写：COM1 需要边沿、高有效的路由 |
| n `HC_PTDEV_ASSIGN` 的绑定在销毁时不释放 | 通用层的已有缺口，写进范围表 |

## 门禁

见 Linear H-274 的收口评论。

# DM-005/AMD：x86 guest 的 PCI INTx 路由（`_PRT`）

**状态**：实现完成，送独立评审（gate ① 与 gate ② 合并）。
**Linear**：H-266（父票 DM-005）。**时间盒**：半天；超出部分记为已知缺口，转出口票 HV-056（H-269）。

## 目标

DM 将来给 VM2 的 PCI 设备拉的中断线，在 guest 里要能对上：
- 每个插槽的 INTA–INTD 经 PCI0 的 `_PRT` 落到固定的 GSI；
- GSI 就是 vIOAPIC 的同号引脚。

## 现状（不用改的部分）

- **GSI → vIOAPIC 引脚是 1:1**：`svm.c` 的 `vm_arch_virq_route` 接受小于 24 的线，`vcpu_arch_virq_raise` 按 RTE 投递（HV-042/AMD D）。
- **电平线的 EOI**：vLAPIC 的 EOI 广播回到 `vioapic_eoi`，再在锁外调用 `virq_eoi`，线仍拉高就再投一次。这部分已有测试：
  - `vioapic_test` 的 `level_case`：remote IRR、按向量 EOI、Linux 的解卡写法；
  - `virq_test`：核心在 EOI 时再投。
  - 设计见 [HV-042/AMD D spec](2026-12-02-hv042amd-d-vioapic-design.md)。本票只核对，不改。
- **DM 拉线**：`HC_VM_IRQLINE` 的 HIGH / LOW 在 x86 上是真正的电平。“拉高 = 有效”，与 RTE 的极性无关（hypercall.c 的注释），所以 Linux 把 PCI 线编程成低有效不影响语义。

## 改动

| 位置 | 内容 |
|---|---|
| `hypervisor/arch/x86/guest/x86_boot.h` | `X86_BOOT_PCI_GSI` = 16、`X86_BOOT_PCI_GSIS` = 4、`X86_BOOT_PCI_SLOTS` = 32；`x86_boot_intx_gsi(slot, pin)` = 16 + (slot + pin) % 4 |
| `hypervisor/arch/x86/guest/x86_boot.c` | `prt()` 生成 `Name (_PRT, Package (0x80) {…})`，接在 `pci_aml` 末尾，也就是 `Device (PCI0)` 里面；Scope 和 Device 的两字节 PkgLength 各加 `PRT_LEN`（1673 字节） |
| `tests/host/x86_boot_test.c` | PCI0 的新 PkgLength；`_PRT` 表头与全部 128 项逐字节比较；几个 `x86_boot_intx_gsi` 的值 |
| `tests/host/x86_guest_layout_test.c` | INTx 的 4 条线在 vIOAPIC 引脚范围内，不碰 COM1（4），也不碰 HSM upcall（`BOARD_HSM_UPCALL_IRQ`） |
| `tests/x86-linux-gate.sha256` | 重钉 initramfs（DM 编进了 `x86_boot.c`，二进制变了） |

```mermaid
flowchart LR
    D["DM 的 PCI 设备<br/>插槽 s，引脚 INTx"] -->|"x86_boot_intx_gsi(s, pin)"| G["GSI 16–19"]
    G -->|"HC_VM_IRQLINE HIGH / LOW"| V["VM2 的 vIOAPIC 引脚<br/>（1:1）"]
    V --> L["vLAPIC → vCPU"]
    T["PCI0 的 _PRT<br/>（同一个函数生成）"] -.->|"Linux 查表"| G
```

## 决定

### D1 直接写 GSI 的 `_PRT`，不用 link 设备

- `_PRT` 项的 Source 写 0，第四项直接是 GSI，这是 ACPI 规范的“硬连线”形式。
- VM 是 HW-reduced 的，没有 8259，也就没有 PIRQ 路由器可以编程。`LNKA`–`LNKD` 这类 link 设备只服务于“可重路由”，这里用不上。
- Linux 对这种项按 PCI 惯例注册：电平、低有效（`acpi_pci_irq_enable`）。
- ACRN 的 DM 按 `\_PIC` 在两张表之间选：APIC 模式用 `APRT`（Source 为 0，直接写 GSI），PIC 模式用 `PPRT`（link 设备）。两张表都只写有设备的插槽，GSI 由 `ioapic_pci_alloc_irq` 按设备分配。我们取它的 APIC 模式形式。固定轮转、所有插槽全写，是我们自己的选择（D2）。

### D2 4 条线、标准轮转、32 个插槽全写

- 映射是 GSI = 16 + (slot + pin) % 4，即 PCI 桥标准的 (slot + pin) % 4 轮转。相邻插槽的 INTA 落在不同的线上。
- 选 16–19 的理由：
  - 0–15 留给 ISA，COM1 是 4；
  - 23 是 Service VM 的 HSM upcall，VM2 没有 HSM，但避开它，同一张表也能用在任何 VM 上；
  - 由 `x86_guest_layout_test` 断言不冲突。
- 32 个插槽全写，1.7 KB：插槽号由 DM-006/AMD 和 DM-012/AMD 决定，表不必跟着改。ACPI 区在 1 MB 以下还有约 120 KB。
- 一条线被多个设备共用，所以 DM 必须把同一条线上所有设备的电平“或”起来再拉线。这是 DM-006/AMD 的事（ACRN 的 `pci_irq` 也这样），本票不写。

### D3 映射只有一份：`x86_boot_intx_gsi`

- 表由这个函数生成。DM-006/AMD 的设备将来也调用它拉线，两边不会漂移。
- 它放在 `x86_boot.h` 里，因为 DM 已经原样编译 `x86_boot.c`（DM-002/AMD）。
- DM 的 `dm_irq_table` 不用于 INTx：线由插槽决定且共用，不是独占分配（`irq.h` 写明“without INTx sharing”）。x86 上目前没有需要独占线的 DM 设备，所以表不初始化。

### D4 `_PRT` 生成，而不是 iasl 模板

- 128 项是规则的，一个两重循环比 1.7 KB 的字节数组短，也更好核对。
- 用长写法（0 和 1 也带 BytePrefix）让每项固定 13 字节，偏移可以算出来。iasl 反汇编后再编译会把它们缩成 Zero / One，语义相同。
- PCI0 模板的 Device 在末尾，所以把 `_PRT` 接在模板后面就在 Device 里面。两个 PkgLength 本来就是两字节编码，加长后仍在 4095 以内，模板不用改。
- GoF 对照：没有新结构，与 DM-014/AMD 的“模板 + 定点修补”是同一做法，多一个生成循环。

## 验证

- host 测试：
  - `x86_boot_test` 146 项：PCI0 的 PkgLength，`_PRT` 表头和 128 项逐字节比较，期望值在测试里按公式独立算出；
  - `x86_guest_layout_test` 21 项：线不冲突。
- **iasl**：把 VM2 的 DSDT（1872 字节）导出来反汇编：
  - 没有错误，`_PRT` 在 `Device (PCI0)` 里面，128 项，最后一项是插槽 31 INTD → 0x12；
  - 反汇编结果再编译：0 Errors、0 Warnings。
  - 这是一次性检查，不进 gate。
- **gate**：VM2 仍运行 `pci=off`，Linux 不会查 `_PRT`。但 DSDT 在启动时整表加载，`Name (_PRT, …)` 在那时求值，有错就会出 `ACPI Error`，gate 的 `FORBIDDEN` 会拦下。
- `vioapic_test` 加一项：Linux 那样编程的电平、低有效的 PCI 线，拉高就投递，EOI 按向量清除。这样“拉高 = 有效，与极性无关”有了测试。
- 回归：`test-x86-linux` ×3、host-test、`test-x86` 7/7、`check-arch-boundary`、`test-x86-stub`、`make test`、`make test-linux` 全绿。

## 不在本票

- MSI / MSI-X（单独开票）；
- 一条线上多个设备的电平合并（DM-006/AMD）；
- 运行时验收“virtio-pci 的中断在 VM2 的 `/proc/interrupts` 里增长”：需要配置空间访问（DM-012/AMD）和 virtio-pci 设备（DM-006/AMD），票面写明随出口 gate。这一项已写进出口票 HV-056（H-269）的检查清单：
  - VM2 去掉 `pci=off`；
  - virtio-pci 设备的中断在 `/proc/interrupts` 里一条 IO-APIC 16–19 的线上增长；
  - 如果那时设备已有 MSI-X，就加 `pci=nomsi` 再跑一次，确保 INTx、低有效语义和 EOI 再采样在运行时真的走过一遍。

## 已知限制

- 只有 PCI 总线 0。桥后面的设备要按桥的规则再轮转，这里没有桥。

## 评审（独立子代理，gate ① 与 gate ② 合并，2026-12-02）

- gate ①：pass with conditions（条件是第 1 项）。
- gate ②：pass。

评审者自己用 `acpiexec` 跑了 `\_SB.PCI0._PRT` 的求值和 `AcpiGetIrqRoutingTable`（Linux 用的同一个转换）：128 项的 Source 都是 NULL，GSI 都对。它还做了 4 个变异（轮转、Package 长度、Device 长度、Source），都被测试抓到。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 主要 | 推迟的运行时验收没有落到出口票上 | 已写进 H-269 的检查清单（见“不在本票”） |
| 2 | 次要 | 文档措辞：ACRN 的做法、QEMU 的轮转、现在时的“DM 也用它”、缺评审一节 | 已改 |
| 3 | 次要 | `launch.c` 的注释读起来像没做完 | 改成“INTx 按插槽、共用，所以线表为空” |
| 4 | 次要 | 没有低有效 RTE 的测试 | `vioapic_test` 加一项 |
| 5 | 次要 | 只重钉镜像的测试提交单独检出时 gate 前置校验失败 | 重钉并入代码提交 |
| 6 | nit | `> 4U` 改为 `>= 16U`；PkgLength 和 NumElements 的编译期上限 | 都已改 |
| 6 | nit | `upcall_gsi` 落在 16–19 且有 PCI 窗口时触发方式冲突 | 不改：没有 VM 两者都有，布局测试钉住 23 |

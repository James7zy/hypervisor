# XL-019：x86 平台层（ACPI MADT、物理 LAPIC、次核启动）—— 设计

> 日期：2026-12-02。Linear [H-251](https://linear.app/jamestam/issue/H-251)（AMD-Core 第二张）。前置：XL-018（x86 启动基座）。

## 目标

x86 上实现平台相关的 `cpu_arch_*` 钩子，让通用调度器能在 4 个 pCPU 上跑：次核启动、核间 kick、idle、中断开关、调度 tick。

## 设计

```mermaid
sequenceDiagram
    participant B as BSP（pCPU0）
    participant A as AP（pCPU n）
    B->>B: cpu_arch_init：屏蔽 8259，IDT 256 项，GS 指向 percpu[0]
    B->>B: ACPI：在 EBDA / 0xE0000–0xFFFFF 找 RSDP → RSDT/XSDT → MADT（LAPIC ID 列表、IOAPIC 地址）
    B->>B: LAPIC 使能（SVR），用 PIT 通道 2 校准 LAPIC 定时器；一次性 1 ms 自检：sti; hlt 等到 tick
    B->>B: vm_init / vm_run → cpu_arch_power_on(n)
    B->>A: 拷 16 位跳板到 0x8000；INIT，10 ms，SIPI ×2
    A->>A: 实模式直接进长模式（PAE、CR3 = 启动页表、EFER.LME、CR0.PE|PG、ljmp 64 位 CS）
    A->>A: x86_secondary_main(n)：GS、IDT、LAPIC 使能、发布 online、sched_loop(n)
    B->>A: kick IPI（向量 0xF0）
    A-->>B: kick 计数 +1（证明它能收 IPI）→ cpu_arch_power_on 返回 0
```

```mermaid
flowchart LR
    CPU["common/cpu.c<br/>IDT、分发、GS"] --> LAPIC["common/lapic.c<br/>EOI、定时器、IPI、PIT 延时<br/>idle / irq / kick / tick 钩子"]
    SMP["common/smp.c<br/>power_on、x86_secondary_main"] --> LAPIC
    SMP --> ACPI["common/acpi.c<br/>RSDP / MADT 解析（host-test）"]
    HEAD["common/head.S<br/>16 位跳板、x86_ap_entry64"] --> SMP
    ENTRY["common/entry.S<br/>+ 向量 0x20 / 0xF0 / 0xFF"] --> CPU
```

1. **ACPI**（`acpi.c`）：`acpi_find_rsdp()` 扫 EBDA 首 1 KB 与 0xE0000–0xFFFFF（16 字节对齐，校验和）；
   `acpi_madt_parse(madt, len, out)` 是纯函数：取已使能的 LAPIC（类型 0）ID 与第一个 IOAPIC（类型 1）地址。
   pCPU 编号 = MADT 顺序，但 **BSP 固定为 pCPU0**（按自己的 LAPIC ID 调整）。多于 `NR_CPUS` 的忽略。
   不读 Multiboot 信息，所以 XL-018 记下的“检查 Multiboot 魔数”仍不需要。
2. **LAPIC**（`lapic.c`）：xAPIC MMIO（0xFEE00000；TCG 的 qemu64 没有 x2APIC）。向量：0x20 定时器、0xF0 kick、0xFF 伪中断。
   定时器用一次性模式、除数 16，频率在 BSP 上用 PIT 通道 2 量 10 ms 得到（各核共用一个值）。
   - `cpu_arch_timer_tick_arm`：一次性 `SCHED_QUANTUM_MS`。
   - `cpu_arch_kick(p)`：等 ICR 空闲，再写 ICR 固定向量 0xF0、目标 `apic_id[p]`。x86 是 TSO，store 之间不重排，所以只加编译器屏障。
   - `cpu_arch_idle`：`sti; hlt; cli`。HLT 在 IF = 0 时不会被普通中断唤醒，所以 ARM 的“屏蔽着 WFI”在 x86 上不成立。
     `sti` 的一条指令影子保证中断不会在 `hlt` 之前进来，没有丢唤醒；中断在 idle 里处理，效果与 ARM 在随后的
     `irq_enable` 里处理相同。**修订 `cpu.h` 里 `cpu_arch_idle` 注释中“x86 remains a link-only stub”一句。**
   - `cpu_arch_irq_enable/disable`：`sti; nop` / `cli`。
   - 中断处理：定时器（计数 +1，EOI）、kick（本核计数 +1，EOI）、伪中断（不 EOI）。抢占当前 vCPU 由 HV-052 接
     （那时 guest 在跑，物理中断是 #VMEXIT INTR）。
3. **次核**（`smp.c` + `head.S`）：16 位跳板放在 0x8000，用绝对表达式（`TRAMP_BASE + 标签 − 起点`），不需要重定位。
   从实模式**直接**进长模式（同时置 CR0.PE | PG，然后 ljmp 到 64 位 CS 0x08），用 BSP 的启动页表与 GDT。
   一次只起一个 AP：`x86_ap_id`、`x86_ap_stack` 两个共享变量，AP 发布 online 后才起下一个。
   `cpu_arch_power_on` 的返回值：0 成功；−1 MADT 里没有这个 pCPU；−2 100 ms 内没上线；−3 上线了但 10 ms 内没收到 kick。
4. **每核指针**（`arch/percpu.h`）：真实构建（`CONFIG_ARCH_X86`）里 GS base 指向本核的一个槽，槽里存 `&percpu[id]`，
   `cpu_arch_this_percpu` 就是一条 `mov %gs:0`。host 构建（没有 `CONFIG_ARCH_X86`）保留原来的一个全局槽，
   因为 host 测试定义并直接写 `x86_this_percpu`。**HV-052 的约束**：VMRUN / VMLOAD 会换掉 GS，host 的 GS 要靠 VMSAVE / VMLOAD 恢复。
5. **从 `stub/hooks.c` 移走**：`power_on`、`idle`、`irq_enable/disable`、`kick`、`timer_tick_arm`。
6. **ADR-0041 的三个原语**（`cpu_arch_now/timer_freq/timer_program`）**移到 HV-050**：它们由 HV-050 在通用头里声明，
   x86 的实现（TSC / LAPIC）随它加。这是对票面“做”第 4 条的范围调整，原因是本票不引入还没有声明的钩子。

## 关卡①修订（2026-12-02，approve with changes，0 blocker / 2 major / 8 minor；以本节为准）

1. （major）原来的变异预测是错的：每个 AP 有自己的 LAPIC，只收一次 kick 时，漏掉 EOI 不会挡住任何东西。
   改为**两次 kick 握手**：AP 在进调度循环前等到收满 2 次，BSP 逐次发、逐次等。漏 EOI 时第二次同向量的 kick
   一直挂着，`power_on` 返回 −3（已实测抓到）。
2. （major）TCG 下的墙钟预算：上线等 **1 s**、kick 等 **100 ms**（只在失败时花时间）。出现过一次 −2 后，
   `bringup_stopped` 拒绝再起别的 AP：迟到的 AP 会读到下一个 AP 的 `x86_ap_id` / `x86_ap_stack`，两个核共用一个栈。
3. （minor）跳板：GDTR 副本放在 0x8000 的拷贝里，`lgdtl` 前置 DS = 0；出口用 `ljmpl $0x08, $x86_ap_entry64`
   （绝对地址）；CR0 设 `PG | NE | PE`。从实模式直接进长模式在 TCG 上可行，但 APM / SDM 写的是从保护模式进入，
   代码里加了 `ponytail:` 注记：真机重测，不行就先加一步只开 PE。
4. （minor）钩子契约表第 34–39 行的 AMD 列标注实现位置；`timer_tick_arm` 一行写明 TCG 上用 LAPIC 一次性模式。
5. （minor）ACPI：表的校验和、条目长度小于 2 或越界都判坏表（已有）；BSP 排第 0 抽成纯函数 `acpi_pcpu_map`
   并加 host 测试（BSP 不在 MADT 首位、没有其他 CPU）。
6. （minor）`lapic_ipi` 的 ICR 两次写在关中断下完成（`pushfq; cli … popfq`），等投递状态的循环有上限。
7. （minor）`x86_secondary_main` 照 arm64 的顺序：先绑 GS，再设 `cpu_id`、`cur_vcpu`，最后 release 发布 `online`；
   上线字符串与 arm64 逐字相同。`movw %ax, %gs` 在 GS_BASE MSR 之前（装选择子会清掉基址）。
8. （minor）PIT 校准加范围检查（每毫秒 1000 到 1000000 个计数，超出就打印 `calibration FAILED`，测试把它列为“不得出现”）；
   定时器自检的 `hlt` 循环有上限。
9. （minor）runner 新增 `-smp 4` 与 `!` 行；`boot.txt` 去掉 `pCPU3 power-on failed`；`stub/hooks.c` 去掉 `x86_this_percpu`。
10. （minor）范围调整已写进 Linear 的 H-251 和 H-256：ADR-0041 的三个原语和它们的 x86 实现归 HV-050；只做 xAPIC。

## 设计模式检查（GoF）

- 中断分发：一个 `switch (vector)`，不建处理表。只有三个向量，表是多余的间接层；HV-042/AMD 加 vLAPIC 投递时
  再按 ACRN 的 `dispatch_interrupt` 改成表。
- 每核指针：沿用现有的 `cpu_arch_this_percpu` 钩子（Bridge），只换 x86 的实现。
- 放弃：抽象“定时器设备”接口。ADR-0041 已经定了原语，本票不重复定义。

## 已知限制

- `ponytail:` 只支持 xAPIC MMIO，不支持 x2APIC。超过 255 个 CPU 或用到 AVIC 时再加 x2APIC。
- LAPIC 页的内存类型靠 BIOS 的 MTRR 设成 UC（页表是 WB）。TCG 下不影响。
- 定时器频率在启动时测一次，没有 TSC-deadline（ADR-0041 / HV-048：要真机）。
- 物理 IOAPIC 只记地址，不编程（AMD-Passthrough）。
- 需要 PIT（校准与等待都靠它）；跳板页 0x8000 默认空闲，不查 E820；ACPI 表须在 4 GB 以下；MADT 只认 LAPIC 条目，
  LAPIC 基址固定 0xFEE00000（均有 `ponytail:` 注记）。
- AP 还没有 SVM 的每核状态（`EFER.SVME`、`VM_HSAVE_PA`），由 HV-052 加在 `x86_secondary_main`。

## 关卡②（2026-12-02，approve with changes，R2；0 blocker / 0 major / 6 minor / 6 nit，全部处理）

1. （minor）跳板的 CR0 改为直接装 `0x80000031`（PG | NE | ET | PE），清掉固件可能留下的 CD / NW。
2. （minor）PIT 轮询没有上限 → `ponytail:` 注明需要 PIT；定时器自检改为开中断、用 PIT 轮询最多 100 ms，
   不再在 `hlt` 里等一个可能永远不来的中断。
3. （minor）`bringup_stopped` 之后返回 −2 而不是 −1（−1 只表示“不在 MADT”）。
4. （minor）`x86_secondary_main` 注明 HV-052 在这里加 AP 的 SVM 每核状态。
5. （minor）补 `ponytail:` 注记（跳板页、4 GB 以下的 ACPI 表、只认 LAPIC 条目）；去掉解析了却没人用的 `lapic_addr`。
6. （minor）钩子契约表的“钩子全集”说明改为 `common/*.c` + `stub/hooks.c`。
7. （nit）旧注释：Multiboot 魔数、IOAPIC、entry.S 与 Makefile 的文件头；`current-architecture.md` 的 x86 说法。
   `CLAUDE.md`（“`arch/x86/` is a link-check stub”）与 `REVIEW.md` 是规则文档，不在本票改，报告里提给用户。
8. （nit）中断分发不再有走不到的 `default` 分支，删去 `!stray vector`。
9. （nit）expect 补正向的 `kHz (divide 16)` 行。
10. （nit）host 测试补“只有表头”与“结尾 1 字节”两种坏表（共 19 项）。
11. （nit）AP 栈只分配 `NR_CPUS - 1` 个；`x86_secondary_main` 在 `x86.h` 里有原型。
12. （nit）runner 注释折行。

## 验收

- `make test-x86`（`-smp 4`）：
  - 必须出现：`x86: ACPI MADT: 4 CPUs`；`x86: LAPIC timer ... kHz`；`x86: LAPIC timer self-test ok`；`[hv] pCPU1/2/3 online`。
  - 不得出现：`power-on failed`、`EXCEPTION`（runner 支持以 `!` 开头的“不得出现”行）。
- host-test：MADT 解析（正常表、禁用的 LAPIC、超过 `NR_CPUS`、截断的表）。
- 变异：跳板里不置 LME → AP 不上线（−2），测试失败；kick 处理不 EOI → 第二次 kick 挂起（−3），测试失败（关卡①修订 1；
  关卡②修订后重跑，两项都判失败）。
- `make test`（ARM）、`check-arch-boundary` 不变。

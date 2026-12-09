# HV-042/AMD 片 D：vIOAPIC 与 virq 钩子 —— 设计

> 日期：2026-12-02。Linear [H-257](https://linear.app/jamestam/issue/H-257)（HV-042/AMD 片 D，批次 AMD-Core）。分片与时间盒见
> [片 A spec](2026-12-02-hv042amd-a-x86-timer-design.md)：D ≤ 1 天。前置：B1（注入）、C（定时器）、B2（`aeec2a7`，IPI 投递）。
> 模型：[ADR-0033](../../adr/0033-generic-virq-core.md)（线 + 控制器分层；AMD 列：raise 收线号，向量来自 RTE，所以在 D）。
> 风险等级 **R2**：设备线（vUART、DM 的 `HC_VM_IRQLINE`）跨 pCPU 置 vLAPIC 的 IRR；电平线的 EOI 回调通用核心。

## 目标与范围

通用 virq 核心在 AMD 上能投递：`vm_arch_virq_route` / `vcpu_arch_virq_raise` 从 x86 桩搬进 `svm.c`，经 vIOAPIC 的 RTE 变成 vLAPIC 的
中断；电平线在 guest EOI 时经 EOI 广播回到 `virq_eoi`（仍拉高就再投）。x86 上 vUART 的线 4 因此可认领（今天启动打印
`BUG: vuart: VMn line 4 not claimable`）。

**做**

1. **vIOAPIC 模型**（`arch/x86/common/vioapic.{c,h}`，纯函数，host-test；参考 ACRN `vioapic.c`）：每 VM 一个，24 个引脚，82093AA
   版本 0x11（没有 EOI 寄存器：EOI 靠 LAPIC 的 EOI 广播，ACRN 同）。寄存器：IOREGSEL（+0x00）、IOWIN（+0x10）；ID（0x00，位 27:24
   可写）、VER（0x01 = 0x00170011）、ARB（0x02 = ID）、RTE（0x10 + 2·pin 低 / 高 32 位）。RTE：向量 7:0、投递模式 10:8、目标模式 11、
   投递状态 12（只读，恒 0）、极性 13、remote IRR 14（只读）、触发模式 15、屏蔽 16、目标 63:56。复位：全部屏蔽。只接受 4 字节、对齐的
   IOREGSEL / IOWIN 访问（ACRN 同），其余读 0 / 忽略。
   - `vioapic_raise(io, pin, &ipi)`：屏蔽、电平且 remote IRR 已置、或投递模式不是固定 / 最低优先级 → 不投（后者在置 remote IRR **之前**
     丢弃，不留下没有 EOI 能清的 remote IRR，`ponytail:`）；否则电平置 remote IRR，按 RTE 填一个 `struct vlapic_ipi`（向量、模式、
     目标、逻辑、`level`）。
   - `vioapic_eoi(io, vec)`：所有电平、remote IRR 置位、向量相同的引脚清 remote IRR，返回这些引脚的位图。
   - RTE 写：只读位保持，但**写成边沿时清 remote IRR**——Linux 在版本 0x11 的 IOAPIC 上靠“写成屏蔽的边沿再写回电平”解开卡住的
     remote IRR（`__eoi_ioapic_pin`，启动时的 `clear_IO_APIC_pin` 与 `ioapic_ack_level` 都用；ACRN、KVM 同，关卡①发现 1）。写完后 RTE
     是电平、不屏蔽、remote IRR 为 0 时返回引脚号，调用方重采样（见 4；ACRN 同样在任何写之后采样，不只在“解除屏蔽”时）。
2. **vLAPIC 的 TMR 与 EOI 广播**（`vlapic.c`）：加 `tmr[8]`（原子）。`vlapic_accept_level(l, vec)`：先置 TMR 位再置 IRR；`vlapic_accept`
   （边沿）先清 TMR 位（SDM 10.8.4：收下时按触发方式设 TMR）。EOI（MMIO 0xB0 / MSR 0x80B）结束的向量 TMR 置位时，`vlapic_write`
   返回 `VLAPIC_EOI_LEVEL | vec`（B2 的 ICR 发送改名 `VLAPIC_SENT`），`svm.c` 据此做 EOI 广播；EOI 不清 TMR（Linux 的
   `ioapic_ack_level` 读它）。TMR（0x180–0x1F0 / MSR 0x818–0x81F）可读。版本寄存器位 24（Directed EOI）保持 0。
3. **钩子**（`svm.c`，从 `arch/x86/stub/hooks.c` 搬出两个）：
   - `vm_arch_virq_route(m, virq)`：`virq < 24` → `&m->vcpu[0]`，否则 NULL。它只回答“这条线能不能路由”并给通用核心一个 VM 的句柄；
     目标由 raise 按 RTE 定（逻辑目标可以多个）。AMD-Passthrough 的 bind 要按 RTE 选目标时再加（关卡①发现 5）。
   - `vcpu_arch_virq_raise(v, virq, 0)`：在 VM 的 vIOAPIC 锁里 `vioapic_raise`，锁外按 `ipi` 投递——和 B2 的 IPI 共用一个投递函数
     `deliver_ipi(m, src, &ipi)`（`send_ipi` 改成调它）。对每个命中的非 OFF vCPU 收下（电平用 `vlapic_accept_level`），再在 IRR 的
     `lock or` 之后读目标状态：**BLOCKED 且 `irq_wakeable` → 总是 `sched_wake`**；**RUNNING 且不是 `current_vcpu()` → kick**；其余不动。
     `current_vcpu()` 在空闲（仍指着上一个 vCPU，可能正是 BLOCKED 的目标）、host 中断上下文、别的 VM 的退出里都可能是任何值，所以
     只用在 RUNNING 分支：本 pCPU 上 RUNNING 的 vCPU 此刻在 host 代码里（它的退出，或 `SVM_EXIT_INTR` 的 `sti; nop; cli`），重进前必经
     `irq_flush`（关卡①发现 2）。`v` 只用来取 VM。
4. **EOI 广播与重采样**：`svm.c` 收到 `VLAPIC_EOI_LEVEL | vec` → vIOAPIC 锁里 `vioapic_eoi`，锁外对位图里每个引脚 `virq_eoi(m, pin)`
   （通用核心：线仍拉高就再 `deliver` → raise）。RTE 写返回的引脚同样锁外 `virq_eoi(m, pin)`——它对仍拉高的非直通电平线正好“再投
   一次”，线低时什么也不做。`ponytail:` 借用 `virq_eoi` 的语义：直通线的 `virq_eoi` 会释放物理源，x86 没有直通线
   （`vm_arch_ptdev_bind` 返回 -1），AMD-Passthrough 落地时给通用核心加一个专门的重采样入口。并发的 raise 与重采样由 remote IRR 在
   锁内串行：一个 remote IRR 周期至多投一次。
5. **锁**：每 VM 一把 vIOAPIC 锁，只在 host 关中断时拿（退出处理、中断上下文；x86 host 只在空闲和 `SVM_EXIT_INTR` 的 `sti; nop; cli`
   开中断，那时不持锁），所以控制台在中断上下文里的 raise 不会自锁；锁内不调通用核心、不唤醒 / kick（ADR-0033：virq → arch → 不回 virq）。
6. **MMIO 入口**：vIOAPIC 是每 VM 一个的设备，挂在 VM 的 MMIO 总线上（`vm_arch_devices_init` 里 `mmio_bus_register(&vm[i],
   0xFEC00000, 0x1000, ioapic_mmio, &vm[i])`，合约的 `vm_arch_devices_init` 行早就这么写；关卡①发现 6）——NPF 谓词与 `do_mmio` 不加特例
   （vLAPIC 页是每 vCPU 的，所以仍是特例）。`vm_arch_mem_region` / `vm_arch_create` 拒绝 RAM 覆盖它（`vioapic_overlaps`）。
7. **复位**：vIOAPIC 随 VM 的启动 vCPU 复位——`vcpu_arch_reset` 对 vCPU0 在锁里 `vioapic_reset`（`vm_create` 与 `vm_reset` 都复位 vCPU0，
   而 `vm_reset` 不调 `vm_arch_create`）。virq 线的状态跨复位保留（`virq_init` 只在启动时跑）：DM 一直拉高的线，新 guest 解除屏蔽时投递。
8. **vUART 线 4**：不改 `vuart.c`；route 不再返回 NULL 后认领成功（边沿），启动不再打印 `BUG:`。16550 只在 IER.ERBFI 置位时脉冲，
   RTE 复位即屏蔽，所以现有场景不会多出注入。

**不做**：IOAPIC 的 EOI 寄存器（版本 0x20）与 Directed EOI；极性（低有效）的翻转——线的电平由通用核心给，按“拉高 = 有效”算，
`HC_VM_IRQLINE` 的 HIGH 在 x86 上因此是“有效”而不是电平（ACRN 的 DM 传电平、由 vIOAPIC 按极性翻转，这是将来 PCI INTx 的 ABI 问题）；
投递模式 NMI / SMI / INIT / ExtINT（丢弃）；x2APIC 下 32 位目标（要中断重映射）；直通线的重采样（AMD-Passthrough）；8259 PIC 与 PIT。

## 设计

```mermaid
sequenceDiagram
    participant D as 线源（vUART / DM）
    participant C as virq.c
    participant S as svm.c
    participant IO as vioapic.c
    participant L as vlapic.c
    D->>C: virq_set_level(HIGH) / virq_pulse
    C->>S: vm_arch_virq_route → vCPU0；vcpu_arch_virq_raise(v, pin)
    S->>IO: 锁内 vioapic_raise：屏蔽？remote IRR？模式？→ ipi（电平置 remote IRR）
    S->>L: 锁外 deliver_ipi：vlapic_accept(_level)；BLOCKED 唤醒 / RUNNING 且非本 pCPU 当前 kick
    Note over L: guest 处理，写 EOI
    L-->>S: VLAPIC_EOI_LEVEL | vec
    S->>IO: 锁内 vioapic_eoi(vec) → 引脚位图（清 remote IRR）
    S->>C: 锁外 virq_eoi(m, pin)：仍拉高 → 再 raise
```

```mermaid
classDiagram
    class vioapic { id; sel; rte[24]; vioapic_raise(); vioapic_eoi(); vioapic_read/write() }
    class x86_vlapic { irr[8]; isr[8]; tmr[8]; vlapic_accept(); vlapic_accept_level() }
    class svm_c { vm_arch_virq_route(); vcpu_arch_virq_raise(); deliver_ipi(); ioapic_mmio(); apic_result() }
    class mmio_bus { mmio_bus_register(); mmio_bus_dispatch() }
    class virq_core { virq_pulse(); virq_set_level(); virq_eoi() }
    virq_core --> svm_c : 钩子
    mmio_bus --> svm_c : ioapic_mmio
    svm_c --> vioapic : 锁内
    svm_c --> x86_vlapic : deliver_ipi
```

## 设计模式检查（GoF）

- 复用：投递沿用 B2 的“目的地址判定 + 收下 + 唤醒 / kick”（`struct vlapic_ipi` 当作 Command 对象：RTE 与 ICR 都先变成它，再走同一个
  `deliver_ipi`）；寄存器访问挂已有的每 VM MMIO 总线（ADR-0006 的设备注册），不在 NPF 路径另开特例。
- 不新增：vIOAPIC 是一张寄存器表 + 几个纯函数，没有 ops 层；通用核心与 arch 之间沿用 ADR-0033 的钩子（Template Method 的“钩子”形态）。
- 放弃：给 vIOAPIC 与 vLAPIC 之间加 Observer（EOI 订阅）——只有一个订阅者，返回值 `VLAPIC_EOI_LEVEL | vec` 足够。

## 测试

- **host-test `vioapic_test`**（新）：复位全屏蔽；IOREGSEL / IOWIN；ID 可写位、VER、ARB；RTE 读写保留只读位（投递状态、remote IRR）；
  边沿 raise：屏蔽不投、解除后投、ipi 字段对；电平：置 remote IRR、再 raise 不投、写成屏蔽的边沿清 remote IRR 再写回电平返回引脚、
  `vioapic_eoi` 按向量清位并返回位图（两个引脚同向量）；采样的返回值（任何写之后）；NMI / ExtINT 模式不投也不留 remote IRR；
  非 4 字节 / 不对齐访问；`vioapic_overlaps`。
- **host-test `vlapic_test`**：`vlapic_accept_level` 置 TMR、边沿收下清 TMR；EOI 对电平向量返回 `VLAPIC_EOI_LEVEL | vec`、边沿返回 0；TMR 读
  （MMIO 与 MSR）。
- **场景 `irq` 位 0x200**（VM0 是 Service VM，用 `HC_VM_IRQLINE` 驱动自己的线；vIOAPIC 经 PD3[502] 映射，R14 作基址）：读 VER = 0x00170011；
  RTE6 复位读 0x10000（屏蔽）；边沿：RTE6 = 0x62，`PULSE` 投一次；屏蔽后 `PULSE` 不投、解除屏蔽也不补；电平：RTE5 = 屏蔽的电平
  0x63，`HIGH` 不投，解除屏蔽投（采样），handler 第一次不拉低 → EOI 后再投，第二次先 `LOW` 再 EOI → 0x63 恰好两次，之后 RTE5 读回
  remote IRR = 0。`vlog` 用到下标 14（0x40 段多收一拍时 15）；关卡②后日志表扩到 32 项（handler 掩 31），主代码的 `vlog(, %r13, 4)`
  不掩码，余量 17 项。
- 期望文件：`irq.txt`、`uart.txt` 加 `!BUG:`（vUART 线 4 可认领、I/O APIC 注册成功）。

## 变异测试

20 个变异（在关卡①修改之后的代码上），在树的副本上逐个跑 `vlapic_test`、`vioapic_test` 与 `irq` 场景（✗ = 抓到）：

| 变异 | host-test | `irq` |
|---|---|---|
| 电平不置 remote IRR | ✗ | ✗ |
| raise 不看 remote IRR | ✗ | — |
| raise 不看屏蔽 | ✗ | ✗ |
| 不丢弃 NMI / ExtINT 等模式 | ✗ | — |
| 只读位可写 | ✗ | — |
| 写成边沿不清 remote IRR | ✗ | — |
| EOI 不比向量 | ✗ | — |
| EOI 不清 remote IRR | ✗ | ✗ |
| RTE 写后不返回采样引脚 | ✗ | ✗ |
| VER 的最大引脚号错 | ✗ | ✗ |
| 复位不屏蔽 | ✗ | ✗ |
| 电平消息按边沿收下 | — | ✗ |
| 电平收下不置 TMR | ✗ | ✗ |
| 边沿收下不清 TMR | ✗ | — |
| 不做 EOI 广播 | — | ✗ |
| RTE 写后不调 `virq_eoi` 采样 | — | ✗ |
| route 拒绝引脚 0–23 | — | ✗ |
| raise 不投递 | — | ✗ |
| vIOAPIC 不挂总线 | — | ✗ |
| 本 pCPU 当前的 RUNNING 目标也 kick | — | **活** |

活下来的一个在预期内：多 kick 自己只多一次 INTR 退出，结果不变，测不出来——它是性能规则不是正确性规则。

## 已知限制

- 极性不翻转、x2APIC 32 位目标、NMI / SMI / INIT / ExtINT 投递模式不支持；最低优先级沿用 B2 的“第一个收下的”。
- 没人收下（目标 OFF、APIC 软件禁用、向量 < 16、目标不存在）的电平消息仍置 remote IRR，没有 EOI 来清（ACRN 同；KVM 与硬件只在有人
  收下时置）——Linux 靠发现 1 的“写成边沿”能解开。
- 边沿收下同一向量会清 TMR：电平向量在服务中时同向量的自 IPI / LVT / IPI 会让它的 EOI 不广播。只有共用向量的 guest 会遇到，Linux 的
  TMR 检查加发现 1 能恢复。
- 解除屏蔽 / RTE 写后的重采样借用 `virq_eoi`，只对非直通线对（范围决定 4）。
- 跨 vCPU 的投递（RTE 目标是 vCPU1）与 B2 一样不可达，直到 HV-054 的 AP 启动。
- `vm_reset` 与并发 raise 的窄窗口：读到旧的未屏蔽 RTE、过了收下的 SVR 检查的 raise，可能把 IRR 位置进刚复位的 vLAPIC（`vcpus_off` 先
  把 vCPU 置 OFF、`deliver_ipi` 查 OFF，只剩几条指令；B2 的 IPI 同样）。
- vUART 的接收中断经 vIOAPIC 投给 guest 没有 QEMU 场景（`irq` 用 DM 线）。
- HV-054 的前方风险（关卡①按记忆给出，未读源码核对）：有 IOAPIC 时 Linux 的 `check_timer` 要 PIT 经 IOAPIC 引脚 2 / 0 或 8259 的 ExtINT——
  这里没有 vPIT、vPIC，ExtINT 丢弃，会 panic（"IO-APIC + timer doesn't really work"），除非 MADT / FADT 声明没有传统 PIC 或命令行跳过；
  16550 模型只在接收时脉冲、不投 THRE 中断，Linux 8250 的中断式发送要靠它的 THRE 缺陷检测与后备定时器。

## 文档影响

- ADR-0033：片 D 补充——AMD 列的 route / raise 与电平 EOI 落地，route 只判可路由。
- `arch-hook-contract.md`：`vm_arch_virq_route`（可路由判定，目标由 raise 按 RTE 定）、`vcpu_arch_virq_raise`（B2 的状态规则，`flags`
  忽略）、`vm_arch_devices_init`（已实现）、`vcpu_arch_reset`（vCPU0 复位 vIOAPIC）、`vm_arch_create` / `vm_arch_mem_region`（拒绝覆盖
  I/O APIC 页）、`vcpu_arch_block`（设备线也是唤醒源）的 AMD 列；证据段补 D；`arch/x86/stub/hooks.c` 少两个。
- `hypercall.c` 的 `hc_vm_irqline` 注释：x86 上电平线是真的（EOI 时重采样），HIGH 表示“有效”。
- `architecture-x86.md` §5；片 A spec 分片表 D 行。

## H-257 关票

D 合入后 H-257 的验收全部满足：host-test 有 vLAPIC 优先级 / EOI（B1）、vIOAPIC 路由（D）、flush 的 IF / 影子判定（B1）；`make test-x86`
有定时器中断（C）、vIOAPIC 线中断（D）、IF = 0 不注入开中断后注入一次（B1）。“做”列表与 HV-052 追加的验收项逐条去向：

| 项 | 去向 |
|---|---|
| vLAPIC xAPIC / x2APIC、IRR / ISR / TPR / PPR、EOI、ICR | B1、B2 |
| vIOAPIC、`vm_arch_virq_route`、电平 EOI → `virq_eoi` | D |
| `vcpu_arch_virq_raise` 置 IRR + kick | D（B2 的状态规则） |
| flush：`V_IRQ` / `V_INTR_*` 可投时设、sync 读回 `V_IRQ` | 改：只用 `EVENTINJ`，`V_IRQ` 只当窗口请求，不读回（ADR-0033 B1 修订） |
| sync：`EXITINTINFO` 重投 | B1 实现，未测（guest 造不出投递中退出）——HV-054 的 Linux 或真机 |
| vLAPIC timer 挂 hv_timer | C |
| `TSC_OFFSET` 处理回绕 | 砍掉：guest TSC = host TSC（片 C 范围决定），VM 保存 / 恢复需要时再加 |
| 跨 vCPU IPI、远端唤醒顺序、HLT 被 IPI 唤醒、INIT / SIPI | 不可达，移入 H-258 的 AP 启动与 SMP 验收（B2 范围决定 7） |
| vUART 接收中断经 vIOAPIC 进 guest | H-258（Linux 串口） |

## 关卡①评审（独立子代理，2026-12-02）

结论：approve with changes；0 blocker / 1 major / 9 minor / 4 nit。处理：

1. [major] 写成边沿时必须清 remote IRR（Linux 解开卡住引脚的唯一办法；ACRN、KVM 同）→ 范围决定 1 改；host-test 的“边沿时保留”断言反过来，
   加“屏蔽的边沿 → 电平返回引脚”一例。
2. [minor] spec 把唤醒 / kick 规则写成“目标是当前 vCPU 就都不做”，空闲时 `cur_vcpu` 仍指着 BLOCKED 的目标会丢唤醒（代码是对的）→ 范围
   决定 3 写成精确规则。
3. [minor] 没写何时复位 vIOAPIC → 范围决定 7；合约 `vcpu_arch_reset` 行。
4. [minor] remote IRR 可能置了却没有 EOI：(a) 不支持的投递模式 → 在置 remote IRR 前丢弃；(b) 没人收下 → 写进已知限制（ACRN 同）。
5. [minor] route 算的目标没人用（raise 只取 VM）→ route 改成只判可路由，删 `vioapic_target` 与它的测试。
6. [minor] 每 VM 的 vIOAPIC 该挂 MMIO 总线（合约 `vm_arch_devices_init` 行早这么写）→ 改用总线，NPF 谓词与 `do_mmio` 不加特例。
7. [minor] 重采样条件比 ACRN / KVM 窄（只在“解除屏蔽”）→ 改为任何写之后 RTE 是电平、不屏蔽、remote IRR 为 0。
8. [minor] 文档影响漏项 → 补齐合约各行、`hc_vm_irqline` 注释。
9. [minor] 关 H-257 要逐条交代 → 加“H-257 关票”表。
10. [minor] HV-054 的前方风险（`check_timer`、THRE）→ 写进已知限制。
11. [nit] `vlog` 余量 → 测试节写明。
12. [nit] 边沿收下清 TMR → 已知限制。
13. [nit] 借用 `virq_eoi` 的注释缺 `ponytail:` 与升级条件 → 补。
14. [nit] 锁的上下文 → 范围决定 5 与代码注释。

## 关卡②评审（独立子代理，2026-12-02）

结论：approve with changes；0 blocker / 0 major / 2 minor / 4 nit。处理：

1. [minor] 根 Makefile 若进 feat 提交，feat 单独跑 host-test 会因缺 `tests/host/vioapic_test.c` 停下 → 根 Makefile 的规则与 host-test 列表
   随 `vioapic_test.c` 进 test 提交；`hypervisor/arch/x86/Makefile`（`vioapic.o`）留在 feat；`tmr_case` 也进 test（develop 的
   `vlapic_test.c` 对新 `vlapic.c` 仍 177 条全过）。
2. [minor] `vm.h` 与合约“语义”列对两个钩子的描述与 AMD 行为不符（route 只是 VM 的句柄，raise 按 RTE 可投多个）→ 两处改写。
3. [nit] `vlog` 余量比 spec 写的少（0x40 段多收一拍时用到 15）→ 日志表扩到 32 项、handler 掩 31，spec 改。
4. [nit] 过时注释（`vlapic.c` 的 `default:` 仍写 TMR、`svm.c` 的“APIC page must keep faulting”）→ 改。
5. [nit] `vioapic_test` 规则多链了 `vlapic.c` → 去掉，只依赖 `vlapic.h`。
6. [nit] `vm_reset` 与并发 raise 的窄窗口 → 写进已知限制。

## 验收

host-test 绿；`make test-x86` 七次运行全绿（`irq` 含 vIOAPIC，`uart` / `irq` 不再有 `BUG:`）；`make test` rc = 0（只有已知的 pause-fault
FAIL 行）、`make test-linux` ×3、`check-arch-boundary`、`test-x86-stub` 绿。H-257 随本片关票（见上表）。

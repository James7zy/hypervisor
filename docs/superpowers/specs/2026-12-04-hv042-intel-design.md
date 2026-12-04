# HV-042/Intel：VMX 中断注入（VM-entry interruption info、中断窗口、TPR shadow）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**Linear**：H-279（HV-042/Intel，AMD 对应 H-257）。
**时间盒**：6 小时（2026-12-04 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：Intel（`hypervisor/arch/x86/vmx/`）。`common/vlapic.c` 增加一个只读查询（AMD 不调用）；
`tests/x86/guest/irq.S` 增加 CR8 检查（AMD 也跑）。arm64 不改。
**ABI**：不变。
**风险**：R2（中断注入、异常、guest 可中断状态）。

## 目标

`X86=vmx` 下 guest 能收到 vLAPIC / vIOAPIC 的中断，`make test-x86 X86=vmx` 跑现有的 `irq` 场景（LAPIC timer、自 IPI、
x2APIC、vIOAPIC）全绿；svm 不回退。移植 ACRN `guest/virq.c`（`acrn_inject_pending_intr`、`interrupt_window_vmexit_handler`）
与 `guest/vlapic.c` 的 TPR shadow 部分（`vlapic_update_tpr_threshold`、`tpr_below_threshold_vmexit_handler`）。

不在范围：NMI 注入、APICv（APIC-access 页、虚拟中断投递、posted interrupt）、VM 复位 / 销毁（H-277）、EPT 编辑（H-278）、
Linux guest（H-280）。

## 现状（读代码核实，base develop 2a6fa43）

- `x86_guest_inject` 已经写 VM-entry interruption info（硬件异常，带错误码），IDT-vectoring 事件已在退出后重投（H-276）。
- 没有 `vlapic_flush` 调用、没有中断窗口、没有 TPR shadow；`PROC_CR8_LOAD / STORE` 打开，CR8 访问退出后落到 `default` 停 vCPU。
- 外部中断退出已经和 SVM 的 `SVM_EXIT_INTR` 一样：不在退出时应答，退出后 `sti; nop; cli` 让 host 的 IDT 取走（定时器、
  IOAPIC、kick IPI 都这样到达）。本票保持不变。
- SVM 侧 `irq_flush`（svm.c）：`vlapic_flush` 决定注入哪个向量或打开窗口（V_IRQ + VINTR 拦截），V_TPR 与 `l->tpr` 双向同步；
  CR8 降低 TPR 不退出，被放行的中断等到下一次退出（ponytail 注释）。
- 嵌套 KVM 给 L1 的 TPR shadow = 1（HV-058 spec 的能力表）。

## 决定

### D1 注入：复用 `vlapic_flush`，新逻辑在 `vmx/vmx_irq.c`

`vmx_irq_flush(r, l, &thr)` 是纯 C（host-test 同源编译）：

- `vlapic_flush(l, RFLAGS.IF, 可中断状态 bit 0/1（STI / MOV SS 阻塞）, ENTRY_INTR 有效位, &window)`；
- 有向量就 `vmx_reg_set(VMX_ENTRY_INTR, vec | VALID)`（类型 0：外部中断），由 `vmx_regs_flush` 在进入前写入；
- 返回 `window`，`*thr` = TPR 阈值（D3）。

`inj_busy` 读的是 `vmx_regs` 里的 `VMX_ENTRY_INTR`：每次 VM exit CPU 会清掉它的有效位，所以缓存里有效 = 本次退出处理时
注入的异常或 IDT-vectoring 重投。阻塞时打开窗口，等它们投递完再注入（ACRN 的“先异常、后中断”顺序）。

`vmx.c` 的 `irq_flush` 只写 VMCS：`proc_ctl | (window ? 中断窗口退出 : 0)`，与当前 VMCS 的值（`vmx_vcpu.proc`）不同才 VMWRITE；
它在 `vmx_regs_flush` 之前调用。

### D2 中断窗口

primary 控制 bit 2（interrupt-window exiting）。退出码 7 不做任何事：下一次进入的 `irq_flush` 注入并按需关掉窗口
（ACRN `interrupt_window_vmexit_handler` 先清控制位，这里由 `irq_flush` 每次重算）。

### D3 TPR shadow（有就用）

- `caps_init`：`PROCBASED` 能力的 allowed-1 有 bit 21 就打开 “use TPR shadow”，不再要求 CR8 load / store 退出；
  否则照旧要求 CR8 退出。启动日志 `x86: VMX on: EPT, unrestricted guest, TPR shadow`（或 `CR8 exits`）。
- 每个 vCPU 一页 virtual-APIC 页（`vapic_page`），只用 VTPR（偏移 0x80）。`vcpu_arch_load` 写地址并把阈值置 0。
- 进入前：VTPR = `l->tpr`；TPR 阈值 = `vlapic_tpr_threshold(l)`（变了才 VMWRITE）。
- 退出后、分发之前：`l->tpr` = VTPR（guest 的 MOV to CR8 只改 VTPR）。之后 xAPIC MMIO / x2APIC MSR 写 TPR 的处理照常改 `l->tpr`。
- 阈值规则取 ACRN `vlapic_update_tpr_threshold`：最高 IRR 向量的优先级类 ≤ TPR 类时取该类，否则 0。新查询
  `vlapic_tpr_threshold` 放在 `common/vlapic.c`（复用它的 `highest`）。阈值不会超过 VTPR[7:4]，满足 VM-entry 检查
  （SDM 26.3.1.1：TPR shadow 且无虚拟中断投递时，阈值 bits 3:0 不得大于 VTPR bits 7:4）。
- guest 把 CR8 降到阈值以下时产生 TPR-below-threshold 退出（码 43，trap 类，RIP 已在下一条），处理同中断窗口。
  所以 VMX 下降低 TPR 会立刻放行，比 SVM 的 V_TPR（等下一次退出）更准。

### D4 没有 TPR shadow：CR8 退出

`vmx_cr8(qual, gpr, r, l)`（纯 C）：qualification 3:0 是 CR 号（不是 8 → `VMX_CR8_NOT`，调用方停 vCPU，CR0 / CR4 仍归 H-280），
5:4 访问类型（0 写、1 读），11:8 GPR（硬件顺序，与 `struct arch_regs` 相同；4 = RSP 在 `vmx_regs`）。读：GPR = TPR[7:4]；
写：bits 63:4 非 0 → `#GP(0)`，否则 `l->tpr = val << 4`。成功后跳过指令。

### D5 外部中断退出

不改。与 SVM 一致：不在退出时应答，`sti; nop; cli` 让 host 自己的 IDT 处理定时器、IOAPIC、kick。

## 设计模式（GoF）检查

- 复用：**Template Method** 式的厂商接缝（XL-021）——注入策略是 common 的 `vlapic_flush`，后端只把结果写进自己的控制块；
  `svm.c irq_flush` 与 `vmx.c irq_flush` 是同一流程的两个实现，没有新接口。
- 复用：寄存器缓存的 **Proxy**（HV-058）——注入写 `VMX_ENTRY_INTR` 走 `vmx_reg_set`，与异常注入、重投同一条写回路径。
- 放弃：给 `vendor.h` 加 “注入外部中断 / 打开窗口” 的钩子并把 `irq_flush` 搬进 common（**Strategy**）——两家的窗口机制
  （V_IRQ + VINTR 拦截 / 中断窗口退出）与 TPR 镜像（V_TPR / VTPR + 阈值）差别正好就是后端的职责，搬上去只多一层间接。
- 放弃：ACRN 的 `pending_req` 请求位图（**Command** 队列）——本项目每次进入都由 `irq_flush` 从 vLAPIC 状态重算，不需要请求位。

## 与参照的差异

- ACRN：`acrn_handle_pending_request` 用请求位（`ACRN_REQUEST_EVENT`）触发注入，IDT-vectoring 在注入前重投；这里每次进入都重算，
  重投在退出时已写入 `VMX_ENTRY_INTR`。ACRN 退出时应答中断（`ACK_IRQ`）并自己分发；这里不应答（D5）。ACRN 有 APICv 高级模式；
  这里只有 TPR shadow（ACRN 的 “apicv basic” 路径）。ACRN 不处理 CR8 退出（它总有 TPR shadow）；这里没有 TPR shadow 时模拟 CR8。
- KVM：`vmx_update_cr8_intercept` 同样按最高 IRR 设阈值；`enable_irq_window` 同样用中断窗口退出；KVM 没有 TPR shadow 时同样拦 CR8。
- Xen：`vmx_intr_assist`（`hvm/vmx/intr.c`）用 `vmx_enable_intr_window` 开窗口，并在同一处写 `TPR_THRESHOLD`；结构相同。

## 时序

```mermaid
sequenceDiagram
    participant S as sched_loop（vCPU 的 pCPU）
    participant B as vmx.c
    participant I as vmx_irq.c
    participant L as common/vlapic.c
    participant R as vmx_regs
    participant G as guest
    S->>B: vcpu_arch_run
    B->>I: vmx_irq_flush(r, l, &thr)
    I->>L: vlapic_flush(IF, STI/MOV SS, ENTRY_INTR 有效)
    L-->>I: 向量（已 ack）或 window
    I->>R: vmx_reg_set(ENTRY_INTR, vec | VALID)
    I->>L: vlapic_tpr_threshold
    I-->>B: window, thr
    B->>B: PROC_CTLS（中断窗口）、VTPR = l->tpr、TPR_THRESHOLD（变了才写）
    B->>R: vmx_regs_flush
    B->>G: VMRESUME
    G-->>B: 退出：中断窗口 / TPR 低于阈值 / MOV CR8 / 外部中断 ...
    B->>R: vmx_regs_load
    B->>B: l->tpr = VTPR（TPR shadow）
    alt MOV CR8（无 TPR shadow）
        B->>I: vmx_cr8 → l->tpr 或 GPR
    else 外部中断
        B->>B: sti; nop; cli（host IDT）
    end
```

```mermaid
classDiagram
    direction LR
    class vmx_c["vmx/vmx.c"] {
        caps_init：TPR shadow 或 CR8 退出
        vcpu_arch_load：virtual-APIC 页、阈值 0
        irq_flush：PROC_CTLS、VTPR、TPR_THRESHOLD
        退出码 7 / 43 / 28
    }
    class vmx_irq_c["vmx/vmx_irq.c（纯 C）"] {
        vmx_irq_flush(r, l, thr) bool
        vmx_cr8(qual, gpr, r, l) int
    }
    class vlapic_c["common/vlapic.c"] {
        vlapic_flush
        vlapic_tpr_threshold（新增）
    }
    class vmx_regs_c["vmx/vmx_regs.c"] {
        VMX_ENTRY_INTR / RFLAGS / INTR_STATE
    }
    class svm_c["svm/svm.c"] {
        irq_flush：EVENTINJ、V_IRQ、V_TPR
    }
    vmx_c --> vmx_irq_c
    vmx_irq_c --> vlapic_c
    vmx_irq_c --> vmx_regs_c
    svm_c --> vlapic_c : 同一个 vlapic_flush
```

## 测试

- host-test `x86_vmx_test`（同源编译 `vmx_irq.c`、`vlapic.c`）：无挂起不注入；IF = 1 注入并 ack；槽被占、IF = 0、STI 阻塞、
  MOV SS 阻塞都开窗口不注入；TPR 0x50 / 0x40 挡住 0x41 时阈值 4、不开窗口；TPR 0x30 注入、阈值回 0；在服务中的中断挡住时阈值 0，
  TPR 同时挡住时阈值 4。CR8：写 RAX、读到 R9、读写 RSP（记脏）、保留位 #GP 且 TPR 不变、CR0 / CR4 / CLTS / LMSW 不是 CR8。
- QEMU：`make test-x86 X86=vmx` 增加 `irq` 场景（`vmx-irq.txt`），要求启动行带 `TPR shadow`、VM0 `x1=0x0`、VM1 被 EPT 停下。
- `irq.S` 增加 0x400：CR8 = 5 挡住 SELF_IPI 0x45（IF = 1），读回 5、x2APIC TPR 读出 0x50；CR8 = 0 后，VMX 在下一条指令前送达
  （TPR-below-threshold 退出，或无 TPR shadow 时的 CR8 退出），SVM 再做一次退出（读 TPR MSR）后送达（V_TPR 的已知行为）。
  VMX 构建定义了 `vmmcall` 宏，guest 用 `#ifndef vmmcall` 区分。

## 结果

所有 QEMU gate 都在 flock 下跑，日志在 `hv-artifacts/h279/logs/`。先在 base 2a6fa43 上跑全量（`g-*.log`），
H-278 合入 develop 后 rebase 到 a868c9e，再跑冲突涉及的 gate（`r-*.log`）。

| gate | rc | 证据 |
|---|---|---|
| `make host-test`（rebase 后） | 0 | 77 个 PASS 行，含 `x86_vmx PASS (70 assertions)`、`vlapic PASS (200 assertions)` |
| `make` / `make dm` / `make -s dm-x86`（rebase 后） | 0 / 0 / 0 | |
| `sg kvm -c 'make test-x86 X86=vmx'` ×3 连续（rebase 后） | 0 / 0 / 0 | 每次 6 个 PASS：boot、vmx、vmx-uart、vmx-mmio、vmx-npt、vmx-irq；启动行 `TPR shadow`，irq 的 VM0 `x1=0x0` |
| `make test-x86`（svm，rebase 后） | 0 | 9 个 PASS，irq（含新的 0x400）`x1=0x0` |
| `make test`（base 2a6fa43） | 0 | `ALL PASS`；唯一的 `service reported quiescence FAIL` 是预期的反例 |
| `make test-linux`（base） | 0 | `Linux XVM PASS` |
| `make test-x86-linux` / `make test-x86-dm`（base） | 0 / 0 | |

变异（各做一次，确认失败后还原，`git diff` 干净）：

| 变异 | 结果 |
|---|---|
| `vlapic_tpr_threshold` 用 `>=`（同类时阈值 0） | `x86_vmx` FAIL |
| `vmx_irq_flush` 只看 STI 阻塞（漏 MOV SS） | FAIL |
| `vmx_irq_flush` 忽略已占用的注入槽 | FAIL |
| `vmx_cr8` 保留位检查放宽到 0xFF | FAIL |
| `vmx_cr8` 不把 GPR 4 映射到 `VMX_RSP` | FAIL |
| `vmx_irq_flush` 阈值恒 0 | FAIL |
| QEMU：不写 TPR_THRESHOLD | vmx-irq FAIL，VM0 `x1=0x40000`（0x400：CR8 降低后不立刻送达） |
| QEMU：退出后不读回 VTPR | vmx-irq FAIL，`x1=0x40000` |
| QEMU：不开中断窗口 | vmx-irq FAIL，`x1=0x31a00`（0x02、0x08、0x10、0x100、0x200） |
| QEMU 实验：强制无 TPR shadow（CR8 退出路径） | VM0 `x1=0x0`，启动行 `CR8 exits`；只因 expect 要求 `TPR shadow` 而 FAIL |

`vmx_cr8` 读写位曾用 `qual & 0x30`，变异成 `0x10` 仍 PASS：CR 号为 8 时访问类型只可能是 0 / 1，二者等价，代码改用 `0x10`。

## 已知缺口

- NMI 注入、APICv（虚拟中断投递、posted interrupt、APIC-access 页）：未做。
- 无 TPR shadow 的 CR8 退出路径只在一次临时去掉 TPR shadow 的手工运行中验证过（见“结果”），常驻 gate 只跑嵌套 KVM 的 TPR shadow 路径。
- 只在嵌套 KVM 上验证，真机 VMX 未验证。

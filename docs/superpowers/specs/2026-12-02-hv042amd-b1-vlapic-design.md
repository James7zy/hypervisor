# HV-042/AMD 片 B1：vLAPIC 寄存器模型、xAPIC MMIO 与中断注入 —— 设计

> 日期：2026-12-02。Linear [H-257](https://linear.app/jamestam/issue/H-257)（HV-042/AMD 片 B1，批次 AMD-Core）。分片与时间盒见
> [片 A spec](2026-12-02-hv042amd-a-x86-timer-design.md)：B1 ≤ 1 天。前置：片 A（`3b6800f`）、HV-053（MMIO 解码）、ADR-0033（AMD 列）。
> 风险等级 **R2**：guest 可控的 MMIO 写进入中断状态；注入错了 guest 会挂死或丢中断，但不越出自己的 VM（向量只投给本 vCPU）。

## 目标与范围

guest 能启用自己的 LAPIC、给自己发中断、按优先级收到、EOI；hypervisor 只在 guest 可以接收时注入，不能接收时开中断窗口。

**做**

1. **寄存器模型**（`arch/x86/common/vlapic.c`，纯 C，host-test 直接编；按 ACRN `vlapic.c` / SDM 10.8）：
   - 寄存器：ID（`vcpu_idx << 24`）、VER（`0x00050014`：版本 0x14、6 个 LVT）、TPR、PPR（只读，算出来）、EOI（只写）、LDR、DFR、SVR、
     ISR / TMR / IRR（各 256 位，只读）、ESR（读 0、写忽略）、ICR 低 / 高、6 个 LVT、定时器的初值 / 当前值 / 分频（本片只存，当前值读 0；
     计时随片 C）。复位值按 SDM：LVT 全屏蔽、SVR = 0xFF（软件禁用）、DFR 全 1。TMR 读 0（只有电平线置它，片 D）。
   - 写掩码：TPR 0xFF、LDR 位 31:24、DFR 位 31:28（其余恒 1）、SVR 0x3FF、各 LVT 按 SDM 图 10-8 的可写位；软件禁用时 LVT 的屏蔽位
     恒置，禁用那一刻全部置上（SDM 10.4.7.2）。
   - 访问：只认 4 字节、16 字节对齐的寄存器访问（SDM 10.4.1）；其余读 0、写丢弃。未定义偏移读 0、写丢弃。
   - PPR：`TPR[7:4] ≥ ISRV[7:4]` 时为 TPR，否则 `ISRV & 0xF0`（ISRV = ISR 最高位向量）。
   - 可投向量：IRR 最高位向量 `v`，且 `v[7:4] > PPR[7:4]`。软件禁用时已收下的照投（SDM 10.4.7.2 “held”，ACRN、KVM 同）。
   - **收下**（`vlapic_accept`）：向量 < 16 或软件禁用时丢弃（ACRN `vlapic_accept_intr`）；否则原子置 IRR 位。B1 只在本 vCPU 自己的
     pCPU 上调用（自 IPI）；远端调用与唤醒见范围决定 8。
   - **应答**（`vlapic_ack`）：IRR → ISR（原子清 IRR）。**EOI**：清 ISR 最高位；TMR 置位（电平线）时的 EOI 广播随片 D。
   - **ICR**：写低 32 位即发送；本片只处理固定投递模式（000）且目标是自己（简写 01，或简写 00 + 物理目标等于自己的 ID）——返回要
     收下的向量。其余（别的 vCPU、广播、NMI / INIT / SIPI、逻辑目标）是片 B2：本片丢弃，`ponytail:` 注记。投递状态位恒为 0。**片 B2 落地后**：别的 vCPU、广播、逻辑目标由 B2 做；INIT / SIPI 移给
     HV-054（[片 B2 spec](2026-12-02-hv042amd-b2-x2apic-ipi-design.md) 范围决定 7）。
2. **xAPIC MMIO 入口**（`svm.c`）：GPA `0xFEE00000` 起的 4 KB（固定基址；`IA32_APIC_BASE` 的读写与重定位是 B2）不映射，NPF 谓词加上
   “落在 APIC 页”，`do_mmio` 解码后在分发处按 GPA 分流：APIC 页 → `vlapic_read / write`（带着 vCPU），其余 → MMIO 总线。ICR 写返回的
   自 IPI 向量当场 `vlapic_accept`。
3. **注入（flush，`vcpu_arch_run` 里 `svm_run` 之前，每次进入都跑）**——始终用 `EVENTINJ`，`V_IRQ` 只当“中断窗口”请求（KVM 无 AVIC 时的做法）。
   判定是纯函数 `vlapic_flush(l, IF, shadow, inj_busy, &window)`（`vlapic.c`，host-test 直接测），`svm.c` 只读写 VMCB：
   - 没有可投向量 → 不注入，不开窗口（VINTR 拦截撤掉）。
   - 有，且 `RFLAGS.IF = 1`、`INT_SHADOW`（VMCB 0x068 位 0）= 0、`EVENTINJ.V` = 0 → `vlapic_ack`，`EVENTINJ = 向量 | V`（类型 0 = INTR）。
     HV-048：EVENTINJ 不看 IF 与影子，所以必须先查。注入后 PPR 就是该向量的类，其余都要等它的 EOI（一次退出），不需要窗口。
   - 有但不能注入（IF = 0、影子、或 `EVENTINJ.V` 已被 EXITINTINFO 重投 / 刚注入的异常占着）→ 开窗口：`V_IRQ = 1`、`V_IGN_TPR = 1`、
     `V_INTR_PRIO = 0xF`、拦截 VINTR（INTERCEPT3 位 4）。guest 一能接收就 VINTR 退出（`SVM_EXIT_VINTR` 0x64，空处理——默认分支会停 vCPU），
     下一次 flush 注入。虚拟中断本身从不投递，所以 IRR → ISR 只在 EVENTINJ 时发生一次。
   - guest 的 GIF 恒为 1（CLGI / STGI 拦截成 #UD），不用查。
   - 这与 ADR-0033 AMD 列“可投时设 `V_IRQ / V_INTR_VECTOR / V_INTR_PRIO`”不同：那样 IRR → ISR 要在 sync 里看 V_IRQ 是否被收下，而
     `V_IRQ` 的优先级与 `V_TPR` 比较又是一套规则；用 EVENTINJ，优先级只在 vLAPIC 里算一次。记入 ADR-0033 修订。
4. **sync（退出后）**：窗口请求不单独清，下一次 flush 整体重写；`EXITINTINFO` 重投沿用现有代码（类型 0 已在内：ISR 已置，重投不改 vLAPIC）；
   **TPR**：`V_INTR_MASKING = 1` 时 guest 写 CR8 落在 `V_TPR`（VMCB 0x060 位 7:0，不退出）——退出后若 `V_TPR` 变了，`TPR = V_TPR << 4`；
   flush 前写回 `V_TPR = TPR >> 4`（MMIO 写 TPR 也就同步了）。`ponytail:` guest 用 CR8 降低 TPR、放出一个被挡住的中断时不退出，要等下一次
   退出（时间片 ≤ 10 ms）才注入；Linux 不用 TPR 挡中断。升级路径：只被 TPR 挡住时开 `V_IGN_TPR = 0`、`V_INTR_PRIO` = 该类的窗口（ADR-0033
   原写法，硬件在 CR8 降下时 VINTR 退出），或拦截 CR8 写（KVM `update_cr8_intercept`）。CR8 写入与当前同类时 TPR[3:0] 保留（硬件会清），可忽略。
5. **HLT**：有可投向量且 `RFLAGS.IF = 1` 时不阻塞（跳过 HLT 继续跑，flush 注入）；否则照旧让给同 pCPU 的兄弟或阻塞。B1 没有唤醒源（只有
   自 IPI），被阻塞的 vCPU 不会再醒——`do_hlt` 上的 `ponytail:` 写明。
6. **RIP 前进清中断影子**：被模拟的指令执行完，影子就结束（`sti; hlt` 的 HLT 在影子里）。三处前进各算各的 RIP、都经 `rip_to()` 清影子：
   `skip()`（有 NRIPS 用 NRIP）、IOIO（EXITINFO2）、MMIO（RIP + 指令长度——NPF 退出的 NRIP 无效，不能走 `skip()`）；REP STOS 未完时两样都不动。
   HV-053 留下的已知限制（“不清中断影子”）一并去掉。
7. **存储**：`svm.c` 里 `static struct x86_vlapic vlapic[NR_VMS][VCPUS_PER_VM]`（同 `vmcb[][]`）；`vcpu_arch_reset` 复位，`vcpu_arch_destroy`
   清零。`vm_arch_mem_region` 拒绝（`VM_MEM_EINVAL`）任何与 APIC 页重叠的 MAP / PROTECT：映射上了它就成了 RAM，NPF 不再来（ACRN 也把它从 EPT
   里拿掉）；静态配置的 RAM 盖住它时 `vm_arch_create` 失败（关卡②发现 4）。重叠判定 `vlapic_overlaps` 是 `vlapic.h` 里的内联函数，host-test 测边界，
   NPF 谓词与 MMIO 分流也用它（`len = 1`）。
8. **远端“收下”与唤醒的顺序（定给片 C / B2，B1 不实现）**：`sched_wake` 只对已经 BLOCKED 的 vCPU 起作用。目标正在 `do_hlt` 里、刚查过“无可投”
   还没变 BLOCKED 时，远端置 IRR + `sched_wake` 会落空，kick 又在目标 host IF = 0 时到达——vCPU 带着 IRR 永久阻塞。规则：`do_hlt` 在
   `VCPU_EV_BLOCK` 成功之后再查一次 IRR，有就自己 `sched_wake(v)`（CAS 与 accept 的 locked OR 在 x86 上都是全屏障）；远端来源置 IRR 后
   无条件 kick 目标的亲和 pCPU（运行中的 vCPU 也要靠它退出）。第一个非自身来源（片 C 的 LAPIC 定时器或片 B2 的 IPI）带上这条规则与它的测试。**片 C 落地后**：LAPIC 定时器是本地来源（回调只在亲和 pCPU 上跑，`do_hlt` 关中断完成），用不上这条规则；由 B2 负责（[片 C spec](2026-12-02-hv042amd-c-lapic-timer-design.md) 范围决定 3）。**片 B2 落地**：再查照做；“无条件 kick”改为按目标状态
   （BLOCKED 且可唤醒才唤醒、RUNNING 才 kick），避免打扰共享 pCPU 上的别的 VM（[片 B2 spec](2026-12-02-hv042amd-b2-x2apic-ipi-design.md) 范围决定 5、6）。

**不做**：x2APIC、`IA32_APIC_BASE`、别的 vCPU 的 IPI、远端收下与唤醒（B2 / C，范围决定 8）；LAPIC 定时器计时（C）；vIOAPIC、
`vcpu_arch_virq_raise`、电平 EOI 广播、TMR（D）；NMI / SMI / INIT / ExtINT 投递；ESR 的错误位；AVIC。CPUID.1 EBX[31:24] 仍是 host 的 APIC ID
（vLAPIC ID = `vcpu_idx`），读 `IA32_APIC_BASE` 仍 #GP——B2 / HV-054 处理。

## 设计

```mermaid
sequenceDiagram
    participant G as guest
    participant S as svm.c
    participant L as common/vlapic.c
    G->>S: mov %eax, ICR（NPF，APIC 页）
    S->>L: vlapic_write(ICR) → 自 IPI 向量
    S->>L: vlapic_accept(vec)：IRR
    Note over S: 下一次进入前 flush
    S->>L: vlapic_pending → vec（> PPR）
    alt IF = 1 且无影子
        S->>L: vlapic_ack：IRR → ISR
        S->>G: EVENTINJ = vec
    else 不能接收
        S->>G: V_IRQ + V_IGN_TPR + 拦截 VINTR
        G->>S: VINTR 退出（能接收了）→ 下一次 flush 注入
    end
    G->>S: mov $0, EOI（NPF）
    S->>L: vlapic_write(EOI)：清 ISR 最高位
```

```mermaid
classDiagram
    class x86_vlapic {
        u32 id tpr svr ldr dfr icr_lo icr_hi
        u32 lvt[6] timer_init timer_div
        u32 irr[8] isr[8]
    }
    class vlapic_c["arch/x86/common/vlapic.c"] {
        vlapic_reset(l, id)
        vlapic_read(l, off, size) u32
        vlapic_write(l, off, size, val) → 自 IPI 向量或 -1
        vlapic_accept(l, vec) bool
        vlapic_pending(l) int
        vlapic_ack(l, vec)
        vlapic_flush(l, IF, shadow, busy, &window) int
        vlapic_overlaps(gpa, len) bool（vlapic.h 内联）
    }
    class svm_c["arch/x86/svm/svm.c"] {
        vlapic[NR_VMS][VCPUS_PER_VM]
        flush / sync（EVENTINJ、VINTR 窗口、V_TPR）
        NPF → APIC 页分流
        do_hlt
    }
    svm_c --> vlapic_c
    vlapic_c --> x86_vlapic
```

## 设计模式检查（GoF）

- 没有引入新模式：vLAPIC 是 ACRN `vlapic` 的寄存器表 + switch（表驱动），与 HV-053 解码器同一取舍。
- **Bridge**（ADR-0033）：本片只建 AMD 侧的控制器模型；通用 virq 核心的钩子（`vcpu_arch_virq_raise`）在片 D 接。
- 放弃：给 vLAPIC 再包一层 ops 表来同时服务 xAPIC / x2APIC（B2 的 MSR 入口直接调同一组 `vlapic_read / write`，偏移换算一行）。

## 测试

- **host-test `vlapic_test`**：复位值与软件禁用（LVT 屏蔽位清不掉、不收新向量、已收下的照投）；只认 4 字节对齐访问；只读寄存器写不进；
  LVT 可写位；PPR（TPR 高于 / 低于 ISR、相等类）；可投判定（同类不投、TPR 挡住）；多个 IRR 取最高；ack 后 ISR 置位、PPR 升高；EOI 清最高
  ISR、嵌套两层；向量 < 16 丢弃；ICR 自 IPI（简写 01、物理目标等于自己）返回向量，别的目标 / 逻辑 / 广播 / NMI / INIT 返回 -1；
  **flush 判定**（无可投、IF = 0、影子、`EVENTINJ` 占用各自开窗口不注入；能注入时 ack 且不开窗口；最高的先投、其余等 EOI；TPR 以下不开窗口）；
  **APIC 页重叠**的边界。
- **场景 `irq`**（`make test-x86` 第七次运行）：VM0 装 `irq`，VM1 装 `irq1`——两个 VM 的 vCPU0 都在 pCPU0 上，VM1 只要还在队列里，VM0 的
  HLT 就走“让给兄弟”而不是阻塞，HLT 的变异测不到（评审发现 2）。`irq1` 读未映射的 GPA 0x3FE00000，NPF 把它的 vCPU 停掉（`cli; hlt` 不行：
  VM0 在队列里时它也只是让出，两边来回让）；`irq` 先在 TSC 上空转 4×10⁸ 周期（TCG 透传 host TSC，约 100–200 ms，跨过多个 10 ms 量子；量子只在 VM1 排着队时才切换；校准失败、量子没武装时场景照样绿，只是 HLT 变异抓不到），保证 VM1
  已经跑过并停掉，之后 VM0 独占 pCPU0。guest 经 PDPT[3] 映射 APIC 页、装 IDT、启用 SVR，然后（失败位进 R12）：
  1. 0x01：IF = 0 时自 IPI 0x40，再一次 APIC 读退出后没有投递，IRR 里有它；
  2. 0x02：`sti; nop` 之后紧接着就已投递一次（窗口退出），处理函数里 PPR = 0x40，EOI 后 ISR、IRR、PPR 都空；
  3. 0x04：TPR = 0x50 时自 IPI 0x45 不投（IF = 1），TPR 写回 0 后投递；
  4. 0x08：IF = 0 时发 0x41 与 0x61，`sti` 后先 0x61 再 0x41；
  5. 0x10：`sti; hlt` 时已有 0x42 待投：HLT 不阻塞，中断在 HLT 后那条指令之前到达（影子随 HLT 结束）。
  期望 `done VM0 (x1=0x0)` 与 `SVM NPF: VM1 gpa=0x3fe00000`；禁止 `SVM exit 0x`、`SVM NPF: VM0`、`SVM MMIO`。
- **变异**：结果见文末“变异结果”。EOI 清最低位只有 host-test 能抓（场景里 ISR 从不同时有两位）；不查影子只有 host-test 能抓（每个被模拟的
  退出都清影子，guest 造不出带影子的进入）；V_TPR 不同步靠评审（场景里不用 CR8）。

## 已知限制

- 固定 APIC 基址 0xFEE00000，没有 x2APIC，自 IPI 以外的 ICR 丢弃（B2）；被阻塞的 vCPU 没有唤醒源（范围决定 5、8）。
- CR8 降 TPR 不立即放出被挡住的中断（范围决定 4）。
- `inject()` 覆盖 `EVENTINJ`：投递某事件途中被拦截的 #DB / #AC 会丢掉 EXITINTINFO 重投的事件（`ponytail:` 注记在 `inject` 上）。
- 只在 TCG 上验证。

## 验收

host-test 绿（含 `vlapic_test`）；`make test-x86` 七次运行全绿（含 `irq`）；`make test` rc = 0（只有已知的 pause-fault FAIL 行）、
`make test-linux` ×3、`check-arch-boundary`、`test-x86-stub` 绿。

## 文档影响

- ADR-0033：修订一节——AMD 列 flush / sync 改为“只用 EVENTINJ，`V_IRQ` + VINTR 只当窗口，不读回 `V_IRQ`”；HV-048 证据补“V_IRQ / VINTR 窗口
  在 TCG 上跑过”。
- 片 A spec 分片表 B1 行：加一句指向本 spec（不读回 `V_IRQ`，远端唤醒移给 C / B2）。
- `arch-hook-contract.md`：证据段补 B1；`vm_arch_devices_init`（vLAPIC 不注册到总线，APIC 页在 NPF 谓词里直接分流）、`vcpu_arch_resume`
  （flush 在 `vcpu_arch_run` 里每次进入都跑，不在 resume）、`vcpu_arch_block`（HLT 有可投时不阻塞）、`vm_arch_mem_region`（拒绝 APIC 页）。
- `architecture-x86.md` §5：实现说明一段。
- HV-053 片 B spec 已知限制（“不清中断影子”）：指向本片已去掉。

## 关卡① 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 4 major / 6 minor / 5 nit，全部处理：

1. flush 判定没有能失败的测试（内联在 `svm.c` 读 VMCB；“不查影子”的变异在 guest 里造不出来）→ 判定抽成纯函数 `vlapic_flush`，host-test 覆盖
   IF / 影子 / EVENTINJ 占用 / 无可投；变异改记在它上面。实现时发现“注入后再查一次开窗口”是死代码（注入后 PPR 就是该类），删掉，测试写成断言。
2. 两个 VM 的 vCPU0 都在 pCPU0 上，HLT 变异会走“让给兄弟”而存活（初版变异实测确实存活）→ VM1 换成 `irq1`。第一版 `irq1` 用 `cli; hlt`，
   变异仍存活：VM0 先跑完时 VM1 还在队列里，且 VM1 的 HLT 自己也会让出。改为 NPF 停掉 VM1 的 vCPU，VM0 先空转跨过一个量子。
3. 远端收下会丢唤醒（`do_hlt` 查完“无可投”、还没 BLOCKED 时）→ B1 只做本地收下，顺序规则写成范围决定 8，交给第一个远端来源（C / B2）。
4. “`EVENTINJ.V` 已置 → 不动”会让窗口关着（量子没武装时可能永远不投）→ 改为照样开窗口（代码本来如此，spec 文字改正）。
5. “MMIO 的 RIP 前进走 `skip()`”是错的（NPF 的 NRIP 无效），且漏了 IOIO → 改为三处各算 RIP、都经 `rip_to()` 清影子；写明 VINTR 退出必须有分支。
6. 软件禁用时不投已收下的向量，偏离 SDM / ACRN / KVM → `vlapic_pending` 不再看 SVR，只有 accept 看；host-test 随之改。
7. 测试 1、4 宣称能抓的变异抓不到（窗口不开只是推迟到下一次退出；测试 4 不嵌套）→ `sti; nop` 后立即检查；EOI 清最低位记给 host-test。
   影子测试并进 `sti; hlt`（HLT 后那条指令之前就要投递），抓 “`rip_to` 不清影子”。
8. 缺“文档影响” → 补上（见上节）。
9. `vm_arch_mem_region` 能把 APIC 页映射成 RAM → 拒绝重叠，`vlapic_overlaps` 带边界测试。
10. CR8 的 ponytail 写出升级路径（`V_IGN_TPR = 0` + `V_INTR_PRIO` 的窗口）。
- nit：TMR 读 0 写进 spec 与类图；写掩码一行；CR8 同类写保留 TPR[3:0] 一句；GIF 一句；`inject()` 覆盖 EVENTINJ ——原想注释“不会同时发生”，复查发现
  投递途中被拦截的 #AC 可以同时发生，改为 `ponytail:` 注记与已知限制；CPUID 的 APIC ID 与 `IA32_APIC_BASE` 记入“不做”。

## 变异结果（2026-12-02，独立副本，host-test `vlapic_test` + `irq` 场景）

| 变异 | host-test | `irq` 场景 |
|---|---|---|
| flush 不查 IF | 抓到 | 抓到（0x01 等） |
| flush 不查影子 | 抓到 | 存活（预期：guest 造不出带影子的进入） |
| flush 不查 EVENTINJ 占用 | 抓到 | 存活（预期：场景里没有重投） |
| 不开窗口 | 抓到 | 抓到 |
| `rip_to` 不清影子 | — | 抓到（0x10） |
| HLT 有可投也阻塞 | — | 抓到（done 不出现）；第一版 `irq1` 下存活 |
| 不比 PPR | 抓到 | 抓到（0x04） |
| ack 不置 ISR | 抓到 | 抓到（0x02） |
| EOI 清最低位 | 抓到 | 存活（预期：ISR 从不同时两位） |
| `vlapic_overlaps` 差一 | 抓到 | 存活（预期：场景不改映射） |

每个变异至少有一处抓到。基线两边都绿。

## 关卡② 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 0 major / 4 minor / 6 nit，全部处理：

1. host-test 没测同类 PPR 与写掩码（`>=` 改 `>`、DFR / SVR / LDR / ICR 掩码去掉都存活）→ 补断言：TPR 0x65 对 ISR 0x61 时 PPR = 0x65；DFR、LDR、SVR、ICR 全 1 / 全 0 写后的读回值。
2. ADR-0033 修订说场景跑过“影子判定”，其实影子只有 host-test 覆盖 → 改正。
3. 契约表 `vcpu_arch_run` 行没写 APIC 页分流、每次进入的 flush、V_TPR 回写、VINTR 退出 → 补一句。
4. 静态配置的 RAM 不经 `vm_arch_mem_region`，盖住 APIC 页时会静默变成 RAM → `vm_arch_create` 直接失败。
- nit：`apic_page` 与 `vlapic_overlaps(gpa, 1)` 重复 → 删掉前者；`vlapic_accept` 的 `vec > 255` 与 `vm_arch_mem_region` 的 `len != 0` 永不触发 → 删掉；
  类图签名改正；TSC 速率说法改为“TCG 透传 host TSC”；`do_hlt` 两处注释重复 → 删行内那句；契约表多余空格。

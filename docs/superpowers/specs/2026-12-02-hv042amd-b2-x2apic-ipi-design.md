# HV-042/AMD 片 B2：x2APIC、`IA32_APIC_BASE` 与 vCPU 间 IPI —— 设计

> 日期：2026-12-02。Linear [H-257](https://linear.app/jamestam/issue/H-257)（HV-042/AMD 片 B2，批次 AMD-Core）。分片与时间盒见
> [片 A spec](2026-12-02-hv042amd-a-x86-timer-design.md)：B2 ≤ 0.5 天。前置：片 B1（vLAPIC、注入）、片 C（`08af663`，定时器）。
> B1 [范围决定 8](2026-12-02-hv042amd-b1-vlapic-design.md)（远端收下与唤醒的顺序）在这里落地。风险等级 **R2**：guest 的 ICR 写会改同一 VM
> 别的 vCPU 的 IRR 并 kick 它的 pCPU；目标只在本 VM 之内。

## 目标与范围

guest 能切到 x2APIC（MSR 接口），用 ICR（MMIO 或 MSR）按物理 / 逻辑 / 简写目标给同一 VM 的 vCPU 发固定 IPI；收方在 HLT 里也会被唤醒。

**做**

1. **`IA32_APIC_BASE`（MSR 0x1B）**：读 = `0xFEE00000 | EN | (x2APIC ? EXTD : 0) | (vCPU0 ? BSP : 0)`。写：基址必须是 0xFEE00000、保留位为 0、
   BSP 位忽略；EN = 1 时 EXTD 0 → 1（进 x2APIC）允许，1 → 0 #GP（SDM 10.12.5 非法转换）；EN = 0（全局禁用）#GP——`ponytail:` Linux 不
   关 APIC，要支持时按 SDM 复位到上电状态。基址重定位不支持（#GP）。
2. **x2APIC MSR（0x800–0x8FF）**，只在 EXTD = 1 时可用，否则 #GP；偏移 = `(msr & 0xFF) << 4`，复用 xAPIC 的寄存器模型（SDM 10.12.1.2）：
   - ID（0x802）读 `vcpu_idx`（32 位）；LDR（0x80D）只读，进 x2APIC 时设为 `(id >> 4) << 16 | 1 << (id & 0xF)`；DFR（0x80E）、ICR 高（0x831）
     不存在 → #GP。
   - ICR（0x830）是一个 64 位寄存器：目标在位 63:32。SELF_IPI（0x83F）只写，等同固定自 IPI，不改 ICR。
   - 只读寄存器写 → #GP；只写寄存器（EOI、SELF_IPI）读 → #GP；EOI 写非 0 → #GP；ESR 写非 0 → #GP；SELF_IPI 位 31:8 非 0 → #GP；
     没定义的 MSR（含 CMCI 0x82F）→ #GP。
   - 切到 x2APIC 后 MMIO 页仍然能访问（SDM 说此时 MMIO 接口失效）——`ponytail:` 守规矩的 guest 不会两边混用。
3. **CPUID**：leaf 1 ECX[21]（x2APIC）对 guest 置位；leaf 1 EBX[31:24] 与 leaf 0xB EDX 给 vLAPIC 的 ID（`vcpu_idx`），去掉 HV-052 留下的
   “还是 host 的 APIC ID”的那一半 ponytail（leaf 0xB 的拓扑层级仍是 host 的，HV-054）。
4. **ICR 的目标模型**（`vlapic.c` 纯函数，host-test）：`vlapic_icr(l)` 解码最后写入的 ICR（向量、投递模式、目标模式、简写、目标），
   `vlapic_ipi_hits(ipi, src, dst)` 判断 `dst` 是否命中（SDM 10.6.2）：
   - 简写：01 自己、10 全部、11 除自己外全部；
   - 物理：xAPIC 比 `ID[31:24]` 与目标 8 位，0xFF 广播；x2APIC 比 32 位 ID，0xFFFFFFFF 广播；
   - 逻辑：xAPIC 平坦模型（DFR[31:28] = 1111）`LDR[31:24] & 目标 ≠ 0`，簇模型（0000）高 4 位相等且低 4 位相与非 0，0xFF 广播；
     x2APIC 簇：`目标[31:16] == LDR[31:16]` 且低 16 位相与非 0，0xFFFFFFFF 广播。
5. **投递**（`svm.c`）：ICR 低位的写（xAPIC MMIO 0x300 或 x2APIC MSR 0x830）就是“发送”；对本 VM 每个 vCPU 判断命中：
   - 固定（000）：命中且不是 OFF 的 vCPU（OFF 的在等 SIPI，忽略固定 IPI）`vlapic_accept`；**最低优先级（001）**按固定、只投第一个命中者
     （`ponytail:` SDM 要按仲裁优先级选；ACRN 选优先级最低的）；
   - NMI、SMI、INIT、SIPI、ExtINT 丢弃（`ponytail:`，见范围决定 7）。
   - 收下之后，目标不是自己时，在 IRR 的 `lock or` **之后**读目标状态：BLOCKED 且“可唤醒”（`irq_wakeable`：有可投向量且 guest IF = 1，与
     片 C 定时器回调、`do_hlt` 两次检查同一个谓词；目标 BLOCKED 时 VMCB、ISR、TPR 都不变）→ `sched_wake`；RUNNING → `cpu_arch_kick`
     （它可能在 guest 里，退出后下一次 flush 注入）；其余状态（RUNNABLE、BLOCKED_IO、刚 LOAD）下一次进入前必经 flush，不 kick——那个
     pCPU 上可能在跑别的 VM，无条件 kick 会把发送方的 ICR 写频率变成对别的 VM 的强制退出（关卡①发现 1）。
   - 目标的目的地址按**发送方**的模式解码，再与目标自己的 ID / LDR / DFR 比较；一个 VM 里 xAPIC 与 x2APIC 混用只在 AP 启动时出现，
     `ponytail:`（HV-054）。投递扇出与厂商无关，VMX 后端共用 vLAPIC 存储时随它搬进 `vlapic.c`。
6. **远端唤醒的顺序**（B1 范围决定 8）：`do_hlt` 里“查可投 → BLOCK”之间，远端的 accept + `sched_wake` 会看到 RUNNING 而落空，kick 又在目标
   host 关中断时到达，被 idle 吃掉。所以 `do_hlt` 在 `VCPU_EV_BLOCK` 成功之后**再查一次**（IF = 1 且有可投），有就 `sched_wake(v)` 自己。
   两边都是 locked 指令（accept 的 `lock or`、状态的 CAS），x86 上是全屏障：要么发送方读到 BLOCKED（按同一谓词唤醒），要么本地的再查看到
   IRR；发送方读到 RUNNING 时它的 kick 可能被 idle 吃掉，正是再查兜底。这个论证依赖 x86 的 locked 指令（C11 模型里 release RMW 加 acquire
   读不排序），代码注释写明。
7. **INIT / SIPI（AP 启动）不在本片**，移给 H-258（HV-054）：SIPI 让 AP 从实模式 `向量 << 12`（1 MB 以下）开始，x86 测试 VM 的 RAM 只有 16 MB
   处的 2 MB，造不出能跑的 SIPI 目标；HV-054 有从 0 开始的 RAM 与 SMP Linux，是它的真正验收。片 C 关卡②发现 1（AP 的 `vlapic_reset` 带周期
   下限）随它走。这是收窄 B1 范围决定 1 的“INIT / SIPI 是片 B2”，同时**扩大 H-258**：在 H-258 描述里加“AP 启动”一节与验收项（guest
   至少两个 vCPU；跨 vCPU 固定 IPI 唤醒 HLT 中的 vCPU；INIT / SIPI 起 AP；AP 的 `vlapic_reset` 带 500 µs 下限；INIT 复位一个兄弟可能正在
   置 IRR 的 vLAPIC 要排除并发 accept），否则 HV-054 可以单处理器 Linux 关票而这段代码从没跑过。H-258 的时间盒相应重估。

**不做**：INIT / SIPI / NMI / SMI / ExtINT 投递（范围决定 7 与 5）；APIC 全局禁用与重定位；x2APIC 下关掉 MMIO 页（所以 x2APIC 下
MMIO 写 LDR 会盖掉推导出的 LDR——只伤 guest 自己）；最低优先级的仲裁（广播也只给第一个收下的）；x2APIC 写低 32 位里的保留位 #GP
（SDM 10.12.1.3；现在被屏蔽掉，同 ACRN；只有位 63:32 与 SELF_IPI 位 31:8 #GP）；leaf 0xB 的拓扑。

## 设计

```mermaid
sequenceDiagram
    participant A as vCPU0（pCPU0）
    participant S as svm.c
    participant L as vlapic.c
    participant B as vCPU1（pCPU1）
    A->>S: wrmsr 0x830（ICR，目标 ID 1）
    S->>L: vlapic_icr → ipi；对每个 vCPU vlapic_ipi_hits
    S->>L: vlapic_accept(vCPU1 的 vLAPIC, vec)：IRR（lock or）
    S->>S: 读 vCPU1 的状态（SEQ_CST）
    alt BLOCKED 且 irq_wakeable
        S->>B: sched_wake(vCPU1)
    else RUNNING
        S->>B: cpu_arch_kick(pCPU1) → INTR 退出 → 下一次 flush 注入
        opt vCPU1 正在 do_hlt、随后 BLOCK（kick 被 idle 吃掉）
            B->>B: BLOCK 之后再查 IRR → sched_wake(自己)
        end
    else 其余状态
        Note over B: 下一次进入前的 flush 看到 IRR
    end
```

## 设计模式检查（GoF）

- 不新增模式：目标判定是纯函数（`vlapic_ipi_hits`），x2APIC 是同一张寄存器表的第二个入口（B1 决定：不加 ops 层，偏移换算一行）。
- 放弃：把投递做成通用层的“消息总线”（Mediator）——IPI 只在一个 VM 的 vLAPIC 之间，ADR-0033 规则 3：LAPIC 的 IPI 是 vCPU 本地的控制器行为。

## 测试

- **host-test `vlapic_test`**：`IA32_APIC_BASE` 读值（BSP / EN / EXTD）与写的合法 / 非法转换；x2APIC MSR 在 xAPIC 模式下 #GP；ID、LDR、
  只读 / 只写 / 不存在寄存器的 #GP；EOI / ESR 写非 0 #GP；64 位 ICR；SELF_IPI；目标判定表（三种简写、物理单播与广播、xAPIC 平坦 / 簇、
  x2APIC 簇、x2APIC 物理广播）。
- **场景 `irq` 位 0x100**（VM0 独占 pCPU0）：CPUID.1 ECX[21] = 1 且 EBX[31:24] = 0；`rdmsr 0x1B` = 0xFEE00900，写 EXTD 后读回
  0xFEE00D00；`rdmsr 0x802` = 0、`0x80D` = 1；IF = 0 时经 ICR MSR（物理，ID 0）发 0x40、经 SELF_IPI 发 0x41，STI 后按 0x41、0x40 各投递
  一次；TPR 经 0x808 写 0x50 读回 0x50，SELF_IPI 0x45 被挡住，TPR 写 0 后投递；“除自己外全部”的 IPI 谁也没收到（vCPU1 是 OFF）。handler
  仍经 MMIO 的 EOI（x2APIC 下 MMIO 页仍可用，范围决定 2 的 ponytail），x2APIC 的 EOI MSR 由 host-test 覆盖。
- **远端投递与唤醒顺序**只有 host-test 判定表与评审——两个 vCPU 都跑起来要 AP 启动（范围决定 7）；HV-054 的 SMP Linux 是它的 QEMU 验收。

## 变异测试

17 个变异，在树的副本上逐个跑 `vlapic_test` 与 `irq` 场景（✗ = 抓到；在关卡①的修改之前跑，那些修改只动了不可达的远端路径与 SELF_IPI 保留位，后者有 host-test）：

| 变异 | host-test | `irq` |
|---|---|---|
| CPUID.1 不给 ECX[21] | — | ✗ |
| CPUID.1 EBX 留 host 的 APIC ID | — | **活** |
| EXTD 写了不生效 | ✗ | ✗ |
| 允许 x2APIC → xAPIC | ✗ | — |
| LDR 推导错（成员位不移位） | ✗ | ✗ |
| ICR MSR 写不发送 | ✗ | ✗ |
| SELF_IPI 丢弃 | ✗ | ✗ |
| “除自己外全部”也命中自己 | ✗ | ✗ |
| 物理目标不比 ID | ✗ | — |
| 不认广播 | ✗ | — |
| 平坦 / 簇模型判反 | ✗ | — |
| x2APIC 簇不比簇号 | ✗ | — |
| 只读寄存器可写 | ✗ | — |
| EOI 写非 0 不 #GP | ✗ | — |
| TPR MSR 写 #GP | ✗ | ✗ |
| OFF 的 vCPU 也收下 | — | **活** |
| `do_hlt` 不在 BLOCK 后再查 | — | **活** |

三个活下来的都在预期内：两个 VM 的 vCPU0 都在 pCPU0 上，host 的 APIC ID 正好也是 0，guest 分不出；后两个是远端路径，要第二个 vCPU
跑起来（范围决定 7），由 HV-054 的 SMP Linux 验收，本片只有评审。

## 已知限制

- x86 上没有任何路径让 vCPU1 离开 OFF（`vm_create` / `vm_reset` 只起 vCPU0，没有 SIPI），所以本片的远端路径——`send_ipi` 的跨 vCPU
  收下、唤醒与 kick 规则、`do_hlt` 为远端发送方的再查——**在任何配置下都不可达**，没有被执行过；证据只有 `vlapic_ipi_hits` 的 host-test
  与评审。HV-054 的 SMP 验收项是它第一次运行。
- Linux 不会真切到 x2APIC：没有中断重映射、也没有它认得的 hypervisor 签名（leaf 0x4000_0000 为 0）时，`try_to_enable_x2apic` 留在 xAPIC
  （关卡①按记忆给出，未读源码核对）。HV-054 的 Linux 每次 EOI 与 ICR 写都是 NPF + 指令解码，别指望 x2APIC MSR 的开销。B2 对 HV-054 有用的
  是 `IA32_APIC_BASE` 读、xAPIC 逻辑平坦 / 簇目标与 IPI 扇出。
- CPUID leaf 0xB 的层级、leaf 0x1F、0x8000001E（扩展 APIC ID）仍是 host 的（HV-054）。
- 最低优先级只投第一个收下的命中者（广播也是）；NMI IPI 丢弃（Linux 的 NMI backtrace / 停机用它）。
- x2APIC 下 MMIO 页仍可访问；APIC 不能全局禁用或重定位。

## 文档影响

- ADR-0033：B1 修订补一句 B2（IPI 留在 arch 内部，经 vLAPIC 的收下 + kick；远端顺序规则）。
- `arch-hook-contract.md`：证据段补 B2；`cpu_arch_kick` 的调用方加 `svm.c`（IPI）；`vcpu_arch_block` 的 AMD 列补“BLOCK 后再查”。
- B1 spec 范围决定 1（INIT / SIPI 原归 B2）与 8、片 A spec 分片表 B2 行、片 C spec 已知限制（AP 的 `vlapic_reset`）与关卡②发现 1：指向本
  spec，注明 INIT / SIPI 移给 HV-054。
- `architecture-x86.md` §5。
- Linear：H-257 记范围决定 7；H-258 描述加“AP 启动”一节与验收项（范围决定 7），注明是一次写下来的扩大范围。

## 关卡①评审（独立子代理，2026-12-02）

结论：approve with changes；0 blocker / 2 major / 4 minor / 4 nit。处理：

1. [major] 无条件 kick 会打到与别的 VM 共享的 pCPU（2x2-on-2 下发送方的 ICR 写频率变成对别的 VM 的强制退出）；BLOCKED 目标还会被 kick
   两次 → 范围决定 5 改为按目标状态：BLOCKED 且可唤醒才 `sched_wake`，RUNNING 才 kick，其余不 kick。
2. [major] INIT / SIPI 移出理由成立，但记账不全：远端路径是“不可达”而非“没在 QEMU 上跑”；H-258 没有 AP 启动项，只写“归它”会让 HV-054
   以单处理器关票 → 已知限制写明不可达；范围决定 7 写明在 H-258 加验收项、重估时间盒。不另开子票：AP 启动要 HV-054 的从 0 开始的 RAM，
   与它分不开。
3. [minor] 唤醒条件与片 C、`do_hlt` 的再查不一致（IF = 0 或被 TPR 挡住的 HLT 会因竞争的哪一边而醒或不醒）→ 抽出 `irq_wakeable`，三处共用。
4. [minor] 场景里 CPUID APIC ID 的检查失败不了（pCPU0 的 host APIC ID 也是 0）；leaf 0x1F、0x8000001E 仍是 host 的 → 变异表记“活”；
   ponytail 注记补上两个 leaf。
5. [minor] Linux 不会切到 x2APIC → 写进已知限制。
6. [minor] 文档影响漏了 B1 范围决定 1 与片 C 已知限制 → 补上。
7. [nit] C11 模型下 release RMW + acquire 读不排序 → 代码注释写明论证依赖 x86 的 locked 指令；发送方的状态读用 `SEQ_CST`。
8. [nit] 混合模式的语义 → 范围决定 5 与 `send_ipi` 注释写明。
9. [nit] SELF_IPI 位 31:8 非 0 应 #GP → 已加，host-test 一条。
10. [nit] 场景可断言 EXTD 前 `rdmsr 0x802` #GP；扇出与厂商无关 → 前者不做（guest 要装 #GP handler，host-test 已覆盖）；后者写进注释。

## 关卡②评审（独立子代理，2026-12-02）

结论：approve with changes；0 blocker / 0 major / 3 minor / 8 nit。处理：

1. [minor] feat 提交单独跑 host-test 会红（`vlapic_write` 返回值从 -1 / 向量改为 0 / 1，旧的 `access_case` 三行与旧 `icr_case` 失败）→
   feat 提交带上 `vlapic_test.c` 里跟着返回值变的部分（`access_case` 三行与改写后的 `icr_case`），test 提交加 `x2apic_case` 与 `irq` 位
   0x100；提交正文写明。
2. [minor] 时序图与关卡①发现 1 的修改矛盾（画成同时 wake + kick）→ 改为按目标状态的 `alt`。
3. [minor] host-test 没钉住逻辑广播、x2APIC 物理 0xFF 不是广播、ESR 的 MSR 读写 → 加三组断言（vlapic 177 条）。
4. [nit] x2APIC 低 32 位保留位只屏蔽不 #GP → 写进“不做”（同 ACRN）。
5. [nit] 最低优先级在 `vlapic_accept` 失败时也 break，会丢掉别的能收的 → 只在收下之后 break；广播的限制写进注释与已知限制。
6. [nit] `irq_wakeable` 注释“BLOCKED 时稳定”说过头 → 补一句远端读与唤醒竞争的两种结果都无害。
7. [nit] 过时注释（`vlapic.h` 文件头、`VLAPIC_GPA`、`do_hlt` 头）与两处 ponytail 缺升级条件 → 改。
8. [nit] `irq.S` 的 CPUID 检查用 `adcl` 拼两个条件会掩盖双重失败；`cpuid` 到 `popq %rbx` 之间 IF = 1 → 拆成两个 `CHECK`，前后 `cli` / `sti`。
9. [nit] TPR 那一段只查计数 → 加查向量 0x45。
10. [nit] `vlog(, %r13, 4)` 没 `& 15`，现在最大下标 11 → 不改；下一个往 `irq` 里加日志的片要掩码或核对余量。
11. [nit] x2APIC 下 MMIO 写 LDR 会盖掉推导值 → 写进“不做”。

## 验收

host-test 绿；`make test-x86` 七次运行全绿（`irq` 含 x2APIC）；`make test` rc = 0（只有已知的 pause-fault FAIL 行）、`make test-linux` ×3、
`check-arch-boundary`、`test-x86-stub` 绿。

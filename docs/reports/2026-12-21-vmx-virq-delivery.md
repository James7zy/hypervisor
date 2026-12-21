# x86：VMX 的虚拟中断投递（APICv 切片 2）：切片报告

> 日期：2026-12-21。关联：HV-063（Jira HV-16），x86 APIC 虚拟化的 Intel 列，3 个切片中的第 2 个；切片 1 见 [APIC 寄存器虚拟化报告](2026-12-21-vmx-apic-regs.md)。设计见 [spec](../superpowers/specs/2026-12-21-vmx-apicv.md) 的“切片 2”。

## 为什么要做

- 切片 1 之后，读 APIC 寄存器已经不退出，但 vlapic 的中断仍走 EVENTINJ：
    - guest 关着中断时，只能打开中断窗口，等它退出（7）后再注入；
    - 边沿中断的 EOI 也要经一次 APIC-write 退出（56）。
- 打开 virtual-interrupt delivery（VID，proc2 bit 9）之后：
    - 投递交给 CPU；
    - 边沿 EOI 由 CPU 完成，不退出；
    - 只有 EOI-exit 位图里的电平向量产生 EOI-induced 退出（45，0x2d）。

## 改了什么

| commit | 内容 |
|---|---|
| `500e1ab9` | feat，6 个文件，+143/-8：<br>- `vlapic.c/.h`：模型加原子位图 `arrived[8]`，`accept()` 先置它再置 IRR；<br>- `vmx_irq.c/.h`：纯函数 `vapic_snap`、`vapic_sync_vid`，RVI/SVI 计算；<br>- `vmx.c`：能力探测，进入前写 guest interrupt status 与 EOI-exit 位图，退出后合并，退出 45；<br>- `vmcs.h`：字段与退出码。 |
| `3f1688b8` | test，5 个文件，+251/-14：<br>- `vlapic_test`、`x86_vmx_test`：合并的各种情形，包括审查后补的不丢失与同一字里两个向量；<br>- `test-x86-linux`：VMX 处理集合加 45，trace 必须出现 0x2d、不再出现 0x7，trace 窗口里 VM2 跑一个 rng 负载；<br>- `test-x86-dm` 与 `vmx-lifecycle` 的 expect 断言新的 `VMX on:` 行。 |

### 设计

- **继续 Adapter**：vlapic 模型仍是唯一真相，SVM、HLT 唤醒判断、MSR 路径都只看模型。镜像在进入前写进虚拟 APIC 页；新增的回读在退出后把 CPU 改过的 VIRR / VISR 合回模型。
- **到达记录 `arrived`**（Observer 式）：
    - **为什么需要它**：退出时，“进入时 IRR 有、现在 VIRR 没有”的位说明 CPU 已经投递了。可这期间若别的 pCPU 又送来同一个向量（按硬件语义它应当重新挂进 IRR），单看 IRR 分不出来，那一次就丢了。`arrived` 记的是“镜像之后到达过”。
    - **进入前**：
        1. 逐字 `xchg(arrived, 0)`；
        2. 取 IRR 快照，然后 `vapic_mirror`；
        3. guest interrupt status = SVI（ISR 最高位）<< 8 | RVI（IRR 最高位）；
        4. EOI-exit 位图 0..3 = 模型 TMR，变化时才写；
        5. 不再为 vlapic 向量用 EVENTINJ，也不开中断窗口，TPR 阈值写 0。
    - **退出后**（`vapic_sync_vid`，在 TPR / ICR 高位回读之后），RED 首跑发现原来的顺序会丢中断，改为：
        1. 先原子清 `delivered = snap & ~VIRR`；
        2. 再 `again = xchg(arrived, 0)`；
        3. 最后原子置 `(delivered & again) | (VIRR & ~snap)`。
       - `accept` 先置 `arrived` 再置 IRR。所以 xchg 没看到的那次 accept，它置 IRR 一定发生在清除之后，不会被清掉。
       - `VIRR & ~snap` 并入 CPU 自己置的位（xAPIC 自 IPI 虚拟化）。
       - 模型 ISR = VISR。
    - **代价**：同一边沿向量在投递之前已到过一次时，会多送一次伪中断，每个向量每次退出至多一次。电平向量有 vIOAPIC 的 remote IRR 挡着，不会这样。切片 3 的硬件 posted interrupt 会让合并变得精确。
- **EOI-induced 退出（45）**：VISR 已由 CPU 清掉，回读已同步。交给 `x86_apic_result(v, VLAPIC_EOI_LEVEL | vec)`，走 vIOAPIC 的 EOI 广播。
- **fallback**：CPU 不允许 VID 时，保持切片 1 的路径（EVENTINJ 加窗口），`VMX on:` 行不加 `virtual-interrupt delivery`。
- **GREEN 修掉原型里的两个问题**：
    - 镜像改用快照，不用活的 IRR（加了 host 用例）；
    - 一个回归：apicv 开、VID 关时，原始 VTPR 覆盖了掩码过的 TPR。

```mermaid
sequenceDiagram
    participant R as 远端 pCPU
    participant L as vlapic 模型
    participant HV as vmx.c
    participant CPU as VMX (VID)
    participant G as guest
    HV->>L: xchg(arrived)，快照 IRR
    HV->>CPU: mirror + RVI/SVI + EOI-exit 位图，VMRESUME
    CPU->>G: IF=1：VIRR→VISR，投递向量 V
    R->>L: accept(V)：arrived |= V，IRR |= V
    R->>CPU: kick（物理 IPI）
    CPU->>HV: 外部中断退出
    HV->>L: 清 delivered；again = xchg(arrived)；置 delivered & again
    Note over L: V 仍挂起：第二次到达没丢
    G->>CPU: EOI（边沿）：CPU 完成，无退出
    G->>CPU: EOI（电平向量）
    CPU->>HV: EOI-induced 退出 (45)
    HV->>HV: x86_apic_result → vIOAPIC EOI
```

```mermaid
flowchart TD
    A["进入前：xchg(arrived, 0)<br/>snap = IRR，mirror，RVI/SVI"] --> B["guest 运行：CPU 投递 VIRR→VISR<br/>远端 accept：先 arrived，后 IRR"]
    B --> C["退出：delivered = snap & ~VIRR<br/>原子清 IRR 的 delivered"]
    C --> D["again = xchg(arrived, 0)"]
    D --> E["原子置 IRR：(delivered & again) | (VIRR & ~snap)<br/>ISR = VISR"]
    E --> A
```

### 设计模式

- **Adapter**（延续切片 1）：模型不变，VMX 侧的纯函数负责镜像与合并。
- **Observer 式到达记录**：`accept()` 顺带置 `arrived`，退出时合并逻辑据此分辨“投递之后又到达”。
- 放弃“把模型存储换成这一页”，理由同切片 1。

## 验证

- **host 测试**：`vlapic` 223 → 229 条断言，`x86_vmx` 131 → 166（第 1 轮是 163，折入审查用例后是 166）。覆盖：
    - `accept` 置 `arrived`；
    - 已投递且期间没再到达的位被清掉，又到达的位保留；
    - CPU 置的 VIRR 并入；
    - ISR = VISR；
    - 快照之外的远端位不动；
    - RVI / SVI；
    - EOI-exit 位图 = TMR；
    - 审查后补的不丢失与同一字里两个向量（杀掉 `done = ~virr` 与取最低位的 `top()` 变异）。
- **RED**：`25c97323`。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/vid/`：第 1 轮在顶层，第 2、3 轮在 `r2/`、`r3/`。

- **第 1 轮**（`4c5d4dcd`，feat `89b2c469` 加 test）：验收 8 项加关卡② 8 项，共 16 项，全部 rc=0。

```
head 4c5d4dcd make X86=vmx test-x86 (acc) rc=0 time=106s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86-linux #1 rc=0 time=280s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86-linux #2 rc=0 time=242s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86-linux #3 rc=0 time=121s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86-dm #1 rc=0 time=307s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86-dm #2 rc=0 time=184s [D-ok on-D-s0]
head 4c5d4dcd make test-x86-dm (svm) rc=0 time=288s [D-ok on-D-s0]
head 4c5d4dcd make test-x86-linux (svm) rc=0 time=283s [D-ok on-D-s0]
head 4c5d4dcd make test-linux rc=0 time=338s [D-ok on-D-s0]
head 4c5d4dcd make host-test rc=0 time=9s [local NOT-ON-D]
head 4c5d4dcd make test rc=0 time=836s [D-ok on-D-s0]
head 4c5d4dcd make test-x86 (svm) rc=0 time=111s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86 rc=0 time=104s [D-ok on-D-s0]
head 4c5d4dcd rk3588 build rc=0 time=5s [local NOT-ON-D]
head 4c5d4dcd make test-x86-dm (svm) rc=0 time=285s [D-ok on-D-s0]
head 4c5d4dcd make X86=vmx test-x86-dm rc=0 time=225s [D-ok on-D-s0]
```

  - vmx xlin 3 次的退出码都是 `0x0 0x1 0xa 0xc 0x1c 0x1e 0x1f 0x20 0x2d 0x30 0x38`：`0x7` 没有了，`0x2d` 出现了。
- **第 1 轮之后折入审查修改**：
    - host 用例：不丢失、同一字里两个向量；
    - `posted` 改名 `arrived`；
    - 注释写明多送的上限；
    - trace 窗口里 VM2 跑一个 rng 负载，让 `0x2d` / `0x38` 不靠运气出现。审查方没找到确定会触发它们的来源；不加负载时 `0x2d` 也 4/4 出现了。
  - 据协调者核对，折叠不改 vmx 镜像：sha `cf97f20d…`，与从 `4c5d4dcd` 构建的相同。
- **第 2 轮**（`ca9cc79a`）：rng 负载一直跑到关机，把计数淹没了。两次 vmx 的 `hsm` 差了约 3.4 倍（`375570` 对 `112270`），跟着 D 的速度变。之后把负载限定在 trace 窗口里。

```
head ca9cc79a make host-test rc=0 time=8s [local NOT-ON-D]
head ca9cc79a make X86=vmx test-x86-linux #1 rc=0 time=283s [D-ok on-D-s0]
head ca9cc79a make X86=vmx test-x86-linux #2 rc=0 time=139s [D-ok on-D-s0]
head ca9cc79a make test-x86-linux (svm) rc=0 time=284s [D-ok on-D-s0]
```

- **第 3 轮**（`3f1688b8`）：退出码与第 1 轮相同，门禁断言负载已经停下（`rng-load-stopped`）。

```
head 3f1688b8 make host-test rc=0 time=7s [local NOT-ON-D]
head 3f1688b8 make X86=vmx test-x86-linux #1 rc=0 time=204s [D-ok on-D-s0]
head 3f1688b8 make X86=vmx test-x86-linux #2 rc=0 time=289s [D-ok on-D-s0]
head 3f1688b8 make test-x86-linux (svm) rc=0 time=279s [D-ok on-D-s0]
```

- **能力行**：每次 VMX 启动都打印下面这一行。SMP 正常：所有 Linux VM 都是 `Brought up 1 node, 2 CPUs`。

```
x86: VMX on: EPT, unrestricted guest, TPR shadow, VPID, APIC-register virtualization, virtual-interrupt delivery
```

- **trace 条目数**（每 pCPU，2 s）：

| | pCPU0 / 1 | pCPU2 / 3 |
|---|---|---|
| vtdsriov（APICv 之前） | 约 280k | 约 10k |
| apicreg（切片 1） | 约 372k | 约 12.5k |
| vid 第 1 轮，无负载 | 208–221k | 约 7.8k |
| vid 第 3 轮，有负载 | 211–256k | 38–54k |

  无负载时 pCPU0/1 比切片 1 少约 43%，比 APICv 之前少约 23%。有负载时 trace 窗口更忙。
- **`test-x86-linux` 的计数**（第 3 轮，有负载；unhandled 都是 1）。这些取代原来的基线（vmx `2309 / 2450`、upcalls `2446`；svm `2323 / 2462`、`2458`）：

| | vm2 io_req | hsm | rng ioeventfd | upcalls |
|---|---|---|---|---|
| vmx #1 / #2 | 29893 / 28869 | 57618 / 55570 | 27725 / 26701 | 13490 / 12792 |
| svm | 4179 | 6174 | 1995 | 3109 |

  vmx 的 upcalls 涨得比 rng 流量能解释的多。记为观察，不算回归，原因没有分析。
- **`test-x86-dm` 的计数**（第 1 轮，unhandled 都是 0）：
    - vmx 3 次：用户态 io_req 6214–6228，raised 53–67，vhost 那次 io_req 3959–3973；切片 1 是 6212–6217、51–60、3957–3966，判为噪声。
    - svm：6276 / 6272。
- **`make test`** 结尾 `ALL PASS`；`test-x86` 两个后端各 11 项全部通过。
- **`0x30` 回来了**：vmx 的采样集合在第 1–3 轮都有它。切片 1 那一次运行里没有，更早的基线里有。本片不碰 APIC 的映射，所以它来自别的 MMIO，或者是窗口的运气。没有分析。

### gate 镜像

不变：两个 sha256 pin 都没有改。

## 独立审查

- **PASS**。并发证明覆盖了所有交错：不会丢失，多送的上限正确。
- **minor（已修）**：
    - 补了两个 host 用例，杀掉 `done = ~virr` 与取最低位的 `top()` 变异；
    - 门禁负载。
- **nit（已修）**：改名与注释措辞。
- **接受**：多出来的一次 `top(irr)` 扫描。

## 墙钟

- 2026-12-21：
    - 05:22 开始（上一片的文档提交 `23cc9fa3` 之后）；
    - 05:34 RED（`25c97323`）；
    - 05:37–05:38 第 1 轮候选 `89b2c469` / `4c5d4dcd`，06:43 第 1 轮的 `sum` 写完；
    - 06:44 折入审查修改，得到 `500e1ab9` / `ca9cc79a`，06:58 第 2 轮写完；
    - 07:00 amend 成 `3f1688b8`，07:13 第 3 轮写完。
- 之后是本文档。

## 已知缺口

- ~~**边沿向量可能多送一次**（每个向量每次退出至多一次）：切片 3 的 posted interrupt 解决。~~ 已解决，见[vLAPIC 投递与 drain 报告](2026-12-21-vlapic-post-drain.md)。
- **每次进入仍镜像整页**：等 profile 显示占比明显再改成脏标记。
- **x2APIC 在 VID 下只做了推理**，没有门禁覆盖。
- ~~**fallback 路径没有门禁覆盖**：VID 关、apicv 关两条都没有。~~ 已解决，见 [spec 的“切片 4 结果”](../superpowers/specs/2026-12-21-vmx-apicv.md)（按需运行，不在关卡② 固定集合里）。
- **负载下 vmx 的 upcalls 上涨**，原因没有分析。
- **`0x30` 回来了**，原因没有分析。
- **没有按退出码统计的直方图**。
- **AMD AVIC 与 VT-d PI** 不在 QEMU 的范围内。

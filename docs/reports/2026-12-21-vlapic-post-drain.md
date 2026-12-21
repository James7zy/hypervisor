# x86：vLAPIC 中断先投进 PIR、由所属 pCPU 并入 IRR（APICv 切片 3a）：切片报告

> 日期：2026-12-21。关联：HV-063（Jira HV-16），x86 APIC 虚拟化的 Intel 列，切片 3 的第一步（3a）；切片 2 见 [虚拟中断投递报告](2026-12-21-vmx-virq-delivery.md)。设计见 [spec](../superpowers/specs/2026-12-21-vmx-apicv.md) 的“切片 3”。3b（硬件 posted interrupt）是下一步。

## 为什么要做

- 切片 2 的 `arrived` 加快照，建立在“远端 pCPU 也直接写模型的 IRR”这个前提上。退出时分不清一个已投递的向量是否又到达过一次，所以只能允许边沿向量多送一次。
- 硬件 posted interrupt 本来就要求另一种分工：远端只写 PIR，由本 pCPU 把 PIR 并进 IRR。
- 所以先把软件模型改成这个形状（3a），3b 再把硬件接上。改完之后，多送一次的问题就不存在了。

## 改了什么

| commit | 内容 |
|---|---|
| `5ed6a9fe` | feat，9 个文件，+102/-228：<br>- `vlapic.c/.h`：`arrived` 改为 `pir`；`accept` 只写 TMR 与 `pir`；新增 `vlapic_drain`；远端读走 `requested()`（`pir \| irr`）；`vlapic_flush` 先 drain，再调用只看 IRR 的 `vlapic_inject`；<br>- `vmx.c`、`vmx_irq.c/.h`：VID 进入前 drain，退出时 IRR = VIRR 再 drain；删掉 `vapic_snap`、快照与 `vapic_virr`；镜像的 VIRR 只取 IRR；<br>- `vintr.c`、`vmexit.c`：注释改成 PIR；<br>- 两个 host 测试随删掉的快照路径一起删减。 |
| `387e3d50` | test，3 个文件，+340/-3：`vlapic_test` 的并发与接缝用例（spray、round、seam），`x86_vmx_test` 的镜像与 VID 退出用例，`Makefile`。 |

### 设计

- **IRR 只有一个所有者**（Producer–Consumer 信箱，与 ACRN 的 `pid`、KVM 的 `pi_desc` 同样分工）：
    - **生产者**：任意 pCPU 上的 `accept`。先置 TMR，再原子 or 进 `pir[8]`，不碰 IRR。
    - **消费者**：vCPU 自己的 pCPU，执行 `vlapic_drain`。
    - IRR 从此只由本 pCPU 写。
- **drain**：对每个字：
    1. 读 `w = pir`；
    2. `irr |= w`；
    3. 只清掉读到的那些位：`pir &= ~w`。
  - drain 期间新投来的位留在 `pir` 里，等下一次。
  - 顺序是 RED 定的：先置 IRR 再清 PIR，所以在整个过程中，向量总在两者之一里。
- **远端读看 `irr | pir`**：唤醒判断（`vlapic_pending`）和 IRR 寄存器的读（MMIO 与 MSR）都走 `requested()`。
    - 它先读 `pir` 再读 `irr`，与 drain 的顺序相配，远端不会在 drain 进行到一半时看到一个两边都不在的向量。
- **flush 只从 IRR 选**（审查 Major 1 的修复）：`vlapic_flush` 先 drain，再调用 `vlapic_inject`，后者只在 IRR 里挑向量。
    - 若像远端那样看 `irr | pir`，drain 之后才到的向量 V 只在 `pir` 里：flush 选中它，ack 却只清 IRR。`pir` 里的 V 留下来，下一次 drain 后又注入一次，一次到达变成两次投递。
    - SVM 和不开 VID 的 VMX 都会这样。
- **VMX VID**：
    - 进入：drain → `vapic_mirror`（VIRR 只取 `l->irr`，不经返回 `irr | pir` 的 `vlapic_read`；这一点是 RED 发现的）→ RVI = VIRR 最高位。
    - 退出：`vapic_sync_vid` 让 IRR = VIRR、ISR = VISR（本 pCPU 直接赋值），然后 drain。
    - 镜像之后到达的向量都在 `pir` 里，发送方会 kick，下一次退出就会 drain。所以既不丢失，也不重复。
- **合法的再送一次**：向量已在 VIRR 中挂起时又被投递一次。CPU 在退出前把挂起的那次投递掉，drain 之后第二次到达再送一次。
    - 把第二次到达算作发生在 drain 时刻、晚于那次投递，符合 APIC 消息有延迟的语义，不算重复。
    - 3b 会缩小这个窗口。
- **删掉的快照路径**：切片 2 的 `vapic_snap`、每 vCPU 的 `snap[8]`、`vapic_virr` 与多送一次的 `shortcut:` 都去掉了，相关 host 用例一起删掉。feat 因此是净删减（-228 / +102）。
- **不变**：
    - kick 的时机：`deliver_ipi` 置位后，目标 RUNNING 就 kick，BLOCKED 且可唤醒就 wake；
    - SVM 的进入路径（`vlapic_flush` 本来就在进入前调用）。

```mermaid
sequenceDiagram
    participant R as 任意 pCPU（accept）
    participant P as pir[8]
    participant O as 所属 pCPU
    participant I as irr[8]
    participant CPU as 注入
    R->>P: TMR 置位，再 pir |= V（原子），kick / wake
    O->>P: drain：w = pir
    O->>I: irr |= w
    O->>P: pir &= ~w（只清读到的位）
    alt SVM 或不开 VID 的 VMX
        O->>I: vlapic_inject：只从 IRR 选，ack 清 IRR
        O->>CPU: EVENTINJ（或开中断窗口）
    else VMX VID
        O->>CPU: vapic_mirror：VIRR = irr，RVI = 最高位
        CPU->>CPU: guest IF=1 时 VIRR→VISR
        CPU->>O: 退出：IRR = VIRR，ISR = VISR，再 drain
    end
```

```mermaid
classDiagram
    class x86_vlapic {
        irr[8]：只有所属 pCPU 写
        pir[8]：任意 pCPU 原子 or
        tmr[8]：在 pir 之前置位
        isr[8]
    }
    class accept {
        <<生产者，任意 pCPU>>
        写 TMR，再写 PIR
    }
    class vlapic_drain {
        <<消费者，所属 pCPU>>
        读 PIR，or 进 IRR，清读到的位
    }
    class requested {
        <<远端读者>>
        先读 PIR，再读 IRR
    }
    class vlapic_inject {
        <<所属 pCPU>>
        只从 IRR 选
    }
    accept --> x86_vlapic : pir
    vlapic_drain --> x86_vlapic : pir → irr
    requested ..> x86_vlapic : irr | pir
    vlapic_inject ..> x86_vlapic : irr
```

### 设计模式

- **Producer–Consumer 信箱**：取代切片 2 的 Observer 式到达记录。
- **放弃**：继续修补 `arrived`。精确合并做不到，只能以多送一次为代价。

## 验证

- **host 测试**：`vlapic` 229 → 248 条断言。`x86_vmx` 166 → 159，因为删掉了快照路径的用例。
- **变异**，各跑 20 次：

| 变异 | 抓到 | 用例 |
|---|---|---|
| Major 1（flush 看 `irr \| pir`） | 20/20 | seam |
| drain 用 `store(pir, 0)` | 20/20 | spray |
| drain 顺序对调 | 20/20 | round |
| 远端读的顺序对调 | 10/20 | 接受为存活变异 |

  远端读顺序的变异只在真正并行时才抓得到：16 核上约一半，2 核上从来抓不到。
- **RED**：`c7aaef2b`。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/pir/`：第 1 轮在顶层，之后是 `r2/`、`ab/`、`r3/`。

- **第 1 轮**（`87601428`，修 Major 1 之前）：跑过 3 项后停下（STOP file）。审查第一次 FAIL，就是 Major 1。

```
head 87601428 make X86=vmx test-x86 (acc) rc=0 time=111s [D-ok on-D-s0]
head 87601428 make test-x86 (svm, acc) rc=0 time=111s [D-ok on-D-s0]
head 87601428 make X86=vmx test-x86-linux #1 rc=0 time=250s [D-ok on-D-s0]
```

- **第 2 轮**（`e67f7cde`，与最终的 `387e3d50` 二进制相同）：验收 10 项、关卡② 8 项，全部 rc=0。

```
head e67f7cde make X86=vmx test-x86 (acc) rc=0 time=105s [D-ok on-D-s0]
head e67f7cde make test-x86 (svm, acc) rc=0 time=103s [D-ok on-D-s0]
head e67f7cde make X86=vmx test-x86-linux #1 rc=0 time=267s [D-ok on-D-s0]
head e67f7cde make X86=vmx test-x86-linux #2 rc=0 time=211s [D-ok on-D-s0]
head e67f7cde make test-x86-linux (svm) #1 rc=0 time=281s [D-ok on-D-s0]
head e67f7cde make test-x86-linux (svm) #2 rc=0 time=282s [D-ok on-D-s0]
head e67f7cde make X86=vmx test-x86-dm #1 rc=0 time=294s [D-ok on-D-s0]
head e67f7cde make X86=vmx test-x86-dm #2 rc=0 time=260s [D-ok on-D-s0]
head e67f7cde make test-x86-dm (svm) #1 rc=0 time=293s [D-ok on-D-s0]
head e67f7cde make test-x86-dm (svm) #2 rc=0 time=291s [D-ok on-D-s0]
head e67f7cde make test-linux rc=0 time=333s [D-ok on-D-s0]
head e67f7cde make host-test rc=0 time=10s [local NOT-ON-D]
head e67f7cde make test rc=0 time=840s [D-ok on-D-s0]
head e67f7cde make test-x86 (svm) rc=0 time=107s [D-ok on-D-s0]
head e67f7cde make X86=vmx test-x86 rc=0 time=105s [D-ok on-D-s0]
head e67f7cde rk3588 build rc=0 time=5s [local NOT-ON-D]
head e67f7cde make test-x86-dm (svm) rc=0 time=294s [D-ok on-D-s0]
head e67f7cde make X86=vmx test-x86-dm rc=0 time=231s [D-ok on-D-s0]
```

  - **结果**：
      - `test-x86` 两个后端各 11 项通过；
      - `make test` 结尾 `ALL PASS`；
      - `test-linux` 报 `Linux XVM PASS`；
      - `pins.log` 64 项 OK；
      - 所有 Linux VM 都是 `Brought up 1 node, 2 CPUs`。
  - **退出码**：
      - vmx 是 `0x0 0x1 0xa 0xc 0x1c 0x1e 0x1f 0x20 0x2d 0x30 0x38`：`0x2d`、`0x38` 在，`0x7` 不在；
      - svm 是 `0x60 0x64 0x72 0x78 0x7b 0x7c 0x81 0x400`。
  - **`test-x86-dm` 的计数**（unhandled 都是 0）：vmx 用户态 io_req 6212–6222、raised 54–63、vhost 3960–3969；svm 6272–6303、raised 63–71、vhost 4002–4033。
  - **`test-x86-linux`**（有 rng 负载）：
      - svm io_req 4371 / 4179，hsm 6558 / 6174，ioeventfd 2187 / 1995；
      - vmx io_req 20165 / 9283，ioeventfd 17997 / 7115，upcalls 12484 / 3925。
    - vmx 两次相差很大，是 D 的噪声，见下面的 A/B。
- **A/B**（`ab/`）：9 次 vmx xlin 交错运行，全部通过。

| | 提交 | rng ioeventfd 均值（范围） | upcalls 均值 |
|---|---|---|---|
| B | `e67f7cde`（本片） | 23224（19085–27533） | 12951 |
| A | `87601428`（修 Major 1 之前） | 16887（10252–29517） | 8199 |
| C | develop `5f1d55fb` | 22007（17932–28365） | 12940 |

  - 判断：没有回归。三组的范围重叠，差别是 D 的噪声。
- **第 3 轮**（`387e3d50`，日志在 `r3/`）：
    - host-test rc 0，`vlapic` 248 条；
    - 单独运行 5 次、`taskset -c 0` 下 3 次，都通过；
    - stub 镜像 sha：vmx `e4721629fcdee850…`、svm `6390fb306b4ed957…`，与 `e67f7cde` 相同；
    - 相对 `e67f7cde` 只改了 `vlapic.h`（注释）和 `vlapic_test.c`。

### gate 镜像

不变：两个 sha256 pin 都没有改。

## 独立审查

- **第一次 FAIL**，Major 1：SVM 与不开 VID 的 VMX 上，一次 accept 被注入两次（flush 看了 `irr | pir`）。
    - 修法：flush 只从 IRR 选（`vlapic_inject`）。
    - 加了 seam 用例，Major 1 的变异 20/20 被抓到。
- **delta 审查 PASS**，有几个测试上的 minor，已折入 `387e3d50`。

## 墙钟

- 2026-12-21：
    - 07:19 开始（上一片的文档提交 `5f1d55fb` 之后）；
    - 07:25 RED（`c7aaef2b`）；
    - 07:43 第 1 轮候选 `d328c2a6` / `87601428`；
    - 07:58 修 Major 1 之后的 `7a538c2f`，再到 `e67f7cde`；
    - 09:12 折入测试 minor，得到 `5ed6a9fe` / `387e3d50`。
- 之后是本文档。

## 已知缺口

- **每次进入都镜像整页**。
- **Linux 下没有出现过 `0x2c`**（APIC-access 退出）。
- ~~**fallback 路径没有门禁覆盖**。~~ 已解决，见 [spec 的“切片 4 结果”](../superpowers/specs/2026-12-21-vmx-apicv.md)（按需运行，不在关卡② 固定集合里）。
- **不支持 x2APIC 虚拟化**。
- **CMCI 的 LVT 没有建模**。
- **远端读顺序的变异只在真正并行时抓得到**：16 核约一半，2 核从来抓不到。
- **AMD AVIC 与 VT-d PI 不在范围内**：TCG 没有 AVIC，QEMU intel-iommu 没有 PI。
- **D 上 vmx / svm 的 rng 负载计数噪声很大**。
- ~~下一步：3b，硬件 posted interrupt。~~ 已完成，见[VMX posted interrupt 报告](2026-12-21-vmx-posted-interrupts.md)。

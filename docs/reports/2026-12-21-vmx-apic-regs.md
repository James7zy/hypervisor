# x86：VMX 的 APIC 寄存器虚拟化（APICv 切片 1）：切片报告

> 日期：2026-12-21。关联：HV-063（Jira HV-16），x86 APIC 虚拟化的 Intel 列，3 个切片中的第 1 个。设计见 [spec](../superpowers/specs/2026-12-21-vmx-apicv.md) 的“切片 1”与“4b”。

## 为什么要做

- 门禁的 Linux 内核没有 x2APIC，走 xAPIC MMIO。改动前 guest 对 0xFEE00000 的每次访问都是一次 EPT violation（退出码 48，0x30）：取指、解码，再经 `x86_apic_access` 进 `vlapic_read/write`。
- D 上的嵌套 KVM 把 APIC-access、APIC-register virtualization 等能力交给我们的 VMX 后端。打开它们之后：
    - 可虚拟化的寄存器读不再退出；
    - 写走 trap 型的 APIC-write 退出（56，0x38），不需要解码指令。
- AMD AVIC 做不了（SVM 门禁跑在 TCG 上，TCG 不实现 AVIC），VT-d posted interrupt 也做不了（QEMU intel-iommu 不报告 PI），见 spec 的“范围与取舍”。

## 改了什么

| commit | 内容 |
|---|---|
| `b1a4ce0f` | `vmx.c`：能力探测，全局 APIC-access 页（VMCS 0x2014），每个 VM 的 EPT 映射，退出 44 / 56，回读，`x86_gpa2hpa` 拒绝 APIC GPA；`vmx_irq.c/.h`：纯函数 `vapic_mirror` 与 `vapic_sync`；`vmcs.h`：字段与退出码。4 个文件，+131/-10。 |
| `a7e3b02a` | `x86_vmx_test` 加镜像布局、回读、访问类型解码、不对齐的退出限定；`test-x86-linux` 的 VMX 处理集合加上 44、56 并要求 trace 出现 56；`test-x86-dm` 与 `vmx-lifecycle` 的 expect 断言新的 `VMX on:` 行；`Makefile`。5 个文件，+195/-6。 |

### 设计

- **能力**：proc2 同时允许 APIC-access 与 APIC-register virtualization，且已有 TPR shadow 时，`caps_init` 打开这两项，`VMX on:` 行加上 `, APIC-register virtualization`。缺任何一项就保持原来的路径（fallback），行也不变。
- **APIC-access 页**：全局一页，所有 VMCS 共用。它本身从不被读写：被虚拟化的访问落到各 vCPU 的虚拟 APIC 页，其余访问退出。
    - 每个 VM 的 EPT 在 `vm_arch_create` 里把 `VLAPIC_GPA` 映射到它，只在能力打开时映射。
    - DM 的 UNMAP 若删掉这个映射，访问退回 EPT violation 的旧路径，仍然正确。
    - `vm_arch_gpa2hpa` / `x86_gpa2hpa` 拒绝 APIC 的 GPA：否则共享页会被当成 guest RAM，成为多个 VM 都能读写的 hypercall 缓冲区。
- **镜像（Adapter）**：`vlapic`（SVM 共用、有 host 测试的寄存器模型）仍是唯一真相。
    - `vapic_mirror(page, l)` 在每次进入前把可虚拟化读的寄存器按偏移写进虚拟 APIC 页：ID、VER、TPR、PPR、LDR、DFR、SVR、ISR、TMR、IRR、ICR、LVT、TMICT、TMDCR；APR、EOI、ESR 读 0；不碰 CCR 的位置。
    - `vapic_sync(page, l)` 在每次退出后经 `vlapic_write` 把页里的 TPR 与 ICR 高位写回模型（4b）。原因：写 ICR 高位只进虚拟 APIC 页，不产生 APIC-write 退出；首版原型因此用旧的目的地发 SIPI，次核起不来。据协调者说，这是在嵌套 KVM 下观察到的；回写是幂等的。
- **APIC-write 退出（56）**：退出限定的低位是偏移，值已经在虚拟 APIC 页里。按 `0xFFC` 掩码取寄存器槽，交给与 MMIO 路径相同的 `vlapic_write` 加 `x86_apic_result`，并同步定时器。
    - 审查后决定保留 `0xFFC`，不用 KVM 的 `0xFF0`：寄存器槽第 4–15 字节的写被丢弃，而不是把整个寄存器重新应用一遍。
- **APIC-access 退出（44）**：访问类型 0（线性读）与 1（线性写），比如读 CCR，按 `VLAPIC_GPA + 偏移` 走现有的 `x86_exit_mmio` 解码路径；其他类型停 vCPU 并打印。
- **不动**：SVM；x2APIC 的 MSR 路径；中断注入（仍是 EVENTINJ 加窗口退出，切片 2 再改）。

```mermaid
sequenceDiagram
    participant G as guest (xAPIC)
    participant CPU as VMX (APICv)
    participant HV as vmx.c
    participant L as vlapic 模型
    HV->>L: irq_flush: vapic_mirror(page, l)
    HV->>CPU: VMRESUME
    G->>CPU: 读 0x0F0 SVR
    CPU-->>G: 从虚拟 APIC 页返回，无退出
    G->>CPU: 写 0x310 ICR 高位
    CPU->>CPU: 只写进虚拟 APIC 页，不退出
    G->>CPU: 写 0x300 ICR
    CPU->>HV: APIC-write 退出 (56)，偏移 0x300
    HV->>L: vapic_sync：TPR、ICR 高位写回模型
    HV->>L: vlapic_write(0x300, page[0x300])
    HV->>HV: x86_apic_result: send_ipi
    G->>CPU: 读 0x390 CCR
    CPU->>HV: APIC-access 退出 (44)，类型 0
    HV->>L: x86_exit_mmio 解码，vlapic_read
```

```mermaid
classDiagram
    class x86_vlapic {
        <<模型，SVM 与 VMX 共用>>
        id tpr ldr svr isr irr tmr icr lvt
        vlapic_read()
        vlapic_write()
    }
    class vmx_irq_adapter {
        <<Adapter，纯函数>>
        vapic_mirror(page, l)
        vapic_sync(page, l)
    }
    class virtual_apic_page {
        <<每 vCPU 一页，CPU 直接读>>
        0x080 VTPR
        0x300 / 0x310 ICR
    }
    class apic_access_page {
        <<全局一页，EPT 映射到 VLAPIC_GPA>>
    }
    x86_vlapic <.. vmx_irq_adapter : 读模型 / 写回
    vmx_irq_adapter ..> virtual_apic_page : 镜像
    apic_access_page --> virtual_apic_page : 被虚拟化的访问落到这里
```

### 设计模式

- **Adapter**：`vlapic` 模型不变，VMX 侧加一层纯函数适配层，把它映射成虚拟 APIC 页的布局。
- 放弃了“把 vlapic 存储改成这一页”（ACRN、KVM 的做法）：那要改 SVM 和全部 host 测试。切片 2 的虚拟中断投递需要硬件写回 IRR/ISR，到时再评估，见 spec。

## 验证

- **host 测试**：`x86_vmx` 136 条断言（门禁时的 a0d679fd 是 131，审查补的未对齐用例加了 5 条；单独 feat 时是 93）。覆盖：
    - 镜像布局；
    - PPR 随 ISR / TPR 变化；
    - APR / EOI / ESR 为 0、不碰 CCR；
    - `vapic_sync` 回读；
    - 访问类型解码；
    - 审查后补的 3 个不对齐退出限定用例，杀掉 `0xFFF` / `0xFF0` 掩码的变异。
- **RED**：`3796399d`，amend 成 `63817568`。

### 关卡② 证据

- **门禁跑在哪个提交上**：`a0d679fd`（feat `87364899` 加 test）。之后把审查的修改折进去：
    - feat 只改注释；
    - host 测试加了 3 个不对齐退出限定的用例。
- 最终提交是 `b1a4ce0f` / `a7e3b02a`。据协调者核对，test-x86-stub 的 vmx 镜像（`objcopy -O binary`）在折叠前后的 sha 都是 `e1369f4e…`，所以门禁结果沿用。
- 日志在 gate 日志目录 `hv-artifacts/rk3588-gates/apicreg/`。验收 7 项加关卡② 8 项，共 15 项，全部 rc=0：

```
head a0d679fd make X86=vmx test-x86 (acc) rc=0 time=103s [D-ok on-D-s0]
head a0d679fd make X86=vmx test-x86-dm #1 rc=0 time=316s [D-ok on-D-s0]
head a0d679fd make X86=vmx test-x86-dm #2 rc=0 time=324s [D-ok on-D-s0]
head a0d679fd make X86=vmx test-x86-dm #3 rc=0 time=253s [D-ok on-D-s0]
head a0d679fd make test-x86-dm (svm) rc=0 time=291s [D-ok on-D-s0]
head a0d679fd make test-x86-linux (svm) rc=0 time=279s [D-ok on-D-s0]
head a0d679fd make X86=vmx test-x86-linux rc=0 time=201s [D-ok on-D-s0]
head a0d679fd make test-linux rc=0 time=341s [D-ok on-D-s0]
head a0d679fd make host-test rc=0 time=8s [local NOT-ON-D]
head a0d679fd make test rc=0 time=839s [D-ok on-D-s0]
head a0d679fd make test-x86 (svm) rc=0 time=114s [D-ok on-D-s0]
head a0d679fd make X86=vmx test-x86 rc=0 time=107s [D-ok on-D-s0]
head a0d679fd rk3588 build rc=0 time=5s [local NOT-ON-D]
head a0d679fd make test-x86-dm (svm) rc=0 time=294s [D-ok on-D-s0]
head a0d679fd make X86=vmx test-x86-dm rc=0 time=228s [D-ok on-D-s0]
```

- **能力行**：每次 VMX 启动都打印下面这一行；SVM 的 `x86: SVM on: NPT, 16 ASIDs, NRIPS 0` 与上一片相同。

```
x86: VMX on: EPT, unrestricted guest, TPR shadow, VPID, APIC-register virtualization
```

- **退出码**：vmx xlin 里 HSM trace 采到的集合是 `0x0 0x1 0x7 0xa 0xc 0x1c 0x1e 0x1f 0x20 0x38`。上一片（VT-d 驱动轮）同一位置是 `0x30` 而不是 `0x38`。
    - 采样集合里的 EPT violation 没有了，APIC-write 退出出现了。
    - `0x2c`（APIC-access 退出）没有出现。
- **SMP**：所有 vmx 的 Linux VM 都起来 2 个 CPU（`Brought up 1 node, 2 CPUs`），没有 `CPU1 failed to report alive state`。
- **`test-x86-dm` 的计数**（unhandled 都是 0）：

| | 用户态 io_req | raised | vhost 那次 io_req |
|---|---|---|---|
| vmx（4 次） | 6212–6217 | 51–60 | 3957–3966 |
| svm（2 次） | 6270 / 6272 | 72 / 62 | 4010 / 4000 |

- **`test-x86-linux`**：与上一片相同。
    - svm：`io_req 2323 / hsm 2462`，unhandled 1，upcalls `2 -> 2458`；
    - vmx：`2309 / 2450`，unhandled 1，upcalls `2 -> 2446`。
- **耗时**：vmx xlin 201 s，上一片是 243 s。这在 D 的波动范围内，不据此说变快了。

### gate 镜像

不变：两个 sha256 pin 都没有改。

## 独立审查

- **PASS**，2 个 minor 和 4 个 nit。
- **已修**：
    - 不对齐退出限定的测试（杀掉 `0xFFF` / `0xFF0` 掩码变异）；
    - 过时的注释；
    - 写明 `vapic_sync` 的原因（嵌套 KVM 下观察到，幂等）；
    - 给“UNMAP 后退回旧路径”加注释。
- **决定**：保留 `0xFFC` 掩码，不用 KVM 的 `0xFF0`（见“设计”）。
- **接受，不改**：
    - APIC-access 页的内存类型是 WB：访问要么被虚拟化，要么退出，没有影响；
    - fallback 路径没有任何门禁覆盖。

## 墙钟

- 2026-12-21：
    - 03:50 开始（上一片的文档提交 `fab57286` 之后）；
    - 03:57 RED（`3796399d`），04:10 amend 成 `63817568`；
    - 04:12 实现与门禁候选 `87364899` / `a0d679fd`；
    - 05:17–05:18 折入审查修改，得到 `b1a4ce0f` / `a7e3b02a`。
- 之后是本文档。

## 已知缺口

- **每次进入都镜像整页**（`ponytail:`，约 50 个 dword）：切片 2 有了回写之后改成只在模型变化时复制。
- **Linux 下没有出现 `0x2c`**（APIC-access 退出）：读 CCR 等路径只有 host 测试。
- ~~**fallback 路径没有门禁覆盖**。~~ 已解决，见 [spec 的“切片 4 结果”](../superpowers/specs/2026-12-21-vmx-apicv.md)（按需运行，不在关卡② 固定集合里）。
- **不支持 x2APIC 虚拟化**：门禁 guest 不用 x2APIC。
- **CMCI 的 LVT（0x2F0）没有建模**：审查方不确定它是否可读虚拟化。
- **SDM 关于 ICR 高位写的描述没有对照原文核实**。
- **AMD AVIC**：TCG 没有，留给真机（Jira HV-275）。
- **VT-d posted interrupt**：QEMU 不支持 PI。
- **没有按退出码统计的直方图**：只有 HSM trace 采样到的集合。

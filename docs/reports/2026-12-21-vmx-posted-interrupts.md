# x86：VMX 硬件 posted interrupt（APICv 切片 3b）：切片报告

> 日期：2026-12-21。关联：HV-063（Jira HV-16），x86 APIC 虚拟化的 Intel 列，切片 3 的第二步（3b）；3a 见 [vLAPIC 投递与 drain 报告](2026-12-21-vlapic-post-drain.md)。设计见 [spec](../superpowers/specs/2026-12-21-vmx-apicv.md) 的“3b pi”。按 spec 的切片表，3b 是 Intel 列的最后一片。

## 为什么要做

- 3a 之后，远端 pCPU 只写 PIR，由所属 pCPU 并入 IRR。可是向一个正在运行的 vCPU 投递，仍然要 kick 它，让它退出一次再进入。
- 硬件 posted interrupt 让 CPU 在 guest 里直接把 PIR 并进 VIRR 并投递，不退出。3a 的 `pir[8]` 就是为这一步准备的。

## 改了什么

| commit | 内容 |
|---|---|
| `e3bb7326` | feat，17 个文件，+219/-46：<br>- `vlapic.c/.h`：`struct x86_pi_desc`，边沿向量的 PIR 移进描述符；电平向量的 `lpir[8]`；`vlapic_pi_drain`、`vlapic_note`；<br>- `vmx.c`、`vmx_irq.c/.h`、`vmcs.h`：`vmx_pi_ctls`（pin bit 7 与 exit bit 15）、`vmx_pi_vmcs`（VMCS 0x0002 / 0x2016，描述符里的 NV / NDST）、`vmx_ext_intr_vector`；进入前 `vlapic_pi_drain`；ack-on-exit 的外部中断退出直接调 `x86_irq`；<br>- `lapic.c`、`x86.h`、`cpu.c`、`entry.S`：IDT 门 0xF1，`x86_pi_notify`，每 pCPU 的 `x86_pi_sent` / `x86_pi_host` 计数和 `x86_ipi_print`；<br>- `vintr.c`：`deliver_ipi` 对 RUNNING 的远端 vCPU 按 `vlapic_note` 选择 kick、通知或什么都不做；<br>- `vendor.h`、`svm.c`、`vm_x86.c`：`x86_pi` 开关（SVM 恒为关）和关机时的计数打印；<br>- 三个 host 测试文件随接口改动一起改，保证 feat 单独能编过。 |
| `9ac873f6` | test，7 个文件，+372/-14：<br>- `vlapic_test`：描述符布局、`lpir`、`vlapic_note`、并发 race 与 `pi_order_case`、`cpu_pi_process`（模拟 CPU 的处理）；<br>- `x86_vmx_test`：`vmx_pi_ctls`、`vmx_pi_vmcs`、`vmx_ext_intr_vector`；<br>- `run_x86_linux_test.py`、`run_x86_dm_test.py`：`VMX on:` 行要带 `posted interrupts`；关机时解析每 pCPU 的计数（`ipi_counts`、`pi_mostly_in_guest`）；<br>- `run_linux_xvm_test.py`、`run_x86_linux_test.py`：GATE_130 / GATE_138 的 `kill` 之后加 1 s sleep；<br>- `vmx-lifecycle` 的 expect 改成新的 `VMX on:` 行。 |

### 设计

- **开关**：VID 开，并且 pin 控制允许 bit 7（process posted interrupts）、exit 控制允许 bit 15（ack interrupt on exit），才打开 posted interrupt（`x86_pi`）。关的时候，外部中断退出照旧走 `sti; nop; cli`，与 3a 相同。SVM 不变。
- **描述符**（SDM 29.6）：`struct x86_pi_desc`，64 字节对齐，放在 vlapic 里，用 `_Static_assert` 固定偏移和大小。

| 偏移 | 内容 |
|---|---|
| 0–31 | PIR，也就是 3a 的 `pir[8]`，仍是 32 位的 `lock or` / `lock and` |
| 32 | `ctl`：ON 是 bit 0，SN 是 bit 1，原子操作 |
| 34 | NV = `X86_VEC_PI` = 0xF1：与 kick（0xF0）同在 0xF 优先级类，不与 GSI / MSI 的门重叠，有 `_Static_assert` |
| 36 | NDST = `x86_apic_id[pcpu] << 8`（host 是 xAPIC） |

  - VMCS 里写通知向量（0x0002 = 0xF1）和描述符的物理地址（0x2016）。CPU 用的是 VMCS 里的 NV，描述符里的 NV / NDST 留给软件发送方和 VT-d。
- **发送方**：`deliver_ipi` 置好 PIR 后，若目标 RUNNING 且不是本 pCPU 的当前 vCPU，就调 `vlapic_note(l, x86_pi, level)`：
    - posted interrupt 关，或者是电平向量：返回 kick；
    - 否则原子置 ON：原来是 0 时返回通知，由 `x86_pi_notify` 计数并发 0xF1（fixed、physical、edge）；原来是 1 时什么都不做，因为已经有一个通知在路上，或者下次进入时会 drain。
    - BLOCKED 的唤醒和其他状态不变。
- **guest 运行时**：CPU 收到 0xF1，清 ON，把 PIR 并入 VIRR，再按 RVI 投递，不退出。
- **进入**：`vlapic_pi_drain` 先原子清 ON，再做 3a 的 drain、镜像、RVI。从清 ON 到 VM entry，host 一直关着 IF。这期间若有 post，它会重新置 ON 并发 0xF1；0xF1 挂在 LAPIC 里，VM entry 之后由 CPU 当作通知处理。如果先 drain 再清 ON，drain 之后到的 post 看到 ON=1 就不会通知，向量会滞留在 PIR 里（`pi_order_case` 抓的就是这个）。
- **退出**：开 posted interrupt 时，外部中断退出已经由 CPU 应答，向量取自 exit interruption info（valid 位为 1 才算），直接调 `x86_irq(vmx_ext_intr_vector(...))`，不经 IDT。在 host 里收到的 0xF1 只计数（`x86_pi_host`）并 EOI，PIR 留给下一次进入时 drain。
- **电平向量不进描述符**（审查 Major 1 的修复）：电平 accept 先置 TMR，再置软件字 `lpir[8]`。它不在描述符里，CPU 看不到。
    - `vlapic_drain` 用与 PIR 相同的“读、or、只清读到的位”，把 `pi.pir` 和 `lpir` 都并入 IRR；远端的读看 `irr | pir | lpir`。
    - 电平向量照旧 kick。这样它只会在进入时进 VIRR，而那时 EOI-exit 位图已按 TMR 写好。
- **远端视图滞后**：对运行中的 vCPU，`irr | pir | lpir` 看不到 CPU 已经并入 VIRR 的向量。远端只在目标 BLOCKED 时用它做唤醒判断，而退出时 VIRR 会同步回 IRR，所以无害。
- **可观测**：每次 S5 关机，每个 pCPU 打印一行：`[hv] <B>: pCPU<n> kicks K ticks T[ posted sent S host H]`。方括号里的字段只有开 posted interrupt 时才有。

```mermaid
sequenceDiagram
    participant S as 发送方 pCPU（deliver_ipi）
    participant D as PI 描述符（pir、ON）
    participant L as lpir[8]
    participant T as 目标 pCPU
    participant G as guest（VMX non-root）
    alt 边沿向量
        S->>D: TMR，再 pir |= V
        S->>D: vlapic_note：fetch_or(ON)
        alt ON 原来是 0
            S->>T: x86_pi_notify：IPI 0xF1
            alt 目标在 guest 里
                T->>G: CPU：清 ON，PIR→VIRR，按 RVI 投递（不退出）
            else 目标在 host 里（IF=0，或 idle）
                T->>T: IF=0：0xF1 挂到 VM entry 后再处理<br/>idle：x86_irq 计数 x86_pi_host 并 EOI
            end
        else ON 原来是 1
            S->>S: 什么也不发
        end
    else 电平向量
        S->>L: TMR，再 lpir |= V
        S->>T: kick
    end
    T->>D: 进入：vlapic_pi_drain 先清 ON
    T->>T: drain pir 与 lpir 进 IRR，镜像 VIRR，写 EOI-exit 位图（取自 TMR）
    G->>T: 外部中断退出（ack on exit）：x86_irq(info 里的向量)
```

```mermaid
classDiagram
    class x86_vlapic {
        pi：x86_pi_desc
        lpir[8]：电平向量，只有软件看
        irr[8]：只有所属 pCPU 写
        tmr[8]：在 pir / lpir 之前置位
    }
    class x86_pi_desc {
        pir[8]：偏移 0
        ctl：ON / SN，偏移 32
        nv = 0xF1：偏移 34
        ndst = APIC ID << 8：偏移 36
    }
    class vlapic_note {
        <<发送方，纯函数>>
        kick / 通知 / 什么也不做
    }
    class x86_pi_notify {
        <<lapic.c>>
        计数 x86_pi_sent，发 IPI 0xF1
    }
    class vlapic_pi_drain {
        <<所属 pCPU，进入前>>
        先清 ON，再 vlapic_drain
    }
    class CPU {
        <<硬件>>
        0xF1：清 ON，PIR→VIRR
    }
    x86_vlapic *-- x86_pi_desc
    vlapic_note --> x86_pi_desc : ON
    vlapic_note ..> x86_pi_notify : ON 0→1
    vlapic_pi_drain --> x86_pi_desc
    vlapic_pi_drain --> x86_vlapic : pir、lpir → irr
    CPU --> x86_pi_desc : 只看描述符，看不到 lpir
```

### 设计模式

- **沿用 3a 的 Producer–Consumer 信箱**，换成硬件也认的格式：描述符的 PIR 就是信箱，ON 是“已经有通知在路上”的标记。
- **钩子**：在 `deliver_ipi` 原来 kick 的地方加一个分支，在 VMX 进入 / 退出的 Adapter 里加清 ON 和 ack 的分支。`vlapic_note` 是一个纯函数，可以在 host 上测。
- **放弃**：为 posted interrupt 单独建一张 Strategy 表。分支只有一处，表是多余的间接层。

## 验证

- **host 测试**：`vlapic` 从 248 条断言增至 519，`x86_vmx` 从 159 增至 171（第 2 轮的 `host.log`）。
- **gate 侧的断言**：
    - vmx 的 `VMX on:` 行要带 `posted interrupts`；
    - vmx 的 xlin 和 x86-dm 关机时，每行都要带通知计数，发出的总数要大于 0，且 host 收到的要少于发出的（`pi_mostly_in_guest`）；
    - svm 的行不能带通知计数；
    - 退出码集合仍不能有 `0x7`。
    - kick 计数只记录，不断言。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/pi/`：`r1/`、`r2/`、`r3/`。

- **第 1 轮**（`eeec5a1b`，只跑验收）：第 4 项失败，停下。原因见下面的“GATE_130 超时”。

```
head eeec5a1b make X86=vmx test-x86 (acc) rc=0 time=137s [D-ok on-D-s0]
head eeec5a1b make test-x86 (svm, acc) rc=0 time=112s [D-ok on-D-s0]
head eeec5a1b make X86=vmx test-x86-linux #1 rc=0 time=235s [D-ok on-D-s0]
head eeec5a1b make X86=vmx test-x86-linux #2 rc=2 time=285s [D-ok on-D-s0]
head eeec5a1b stopped: make X86=vmx test-x86-linux #2 failed
```

- **第 2 轮**（`91305bb1`）：验收 12 项、关卡② 8 项，全部 rc=0。

```
head 91305bb1 make X86=vmx test-x86 (acc) rc=0 time=105s [D-ok on-D-s0]
head 91305bb1 make test-x86 (svm, acc) rc=0 time=103s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-linux #1 rc=0 time=243s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-linux #2 rc=0 time=291s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-linux #3 rc=0 time=232s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-linux #4 rc=0 time=226s [D-ok on-D-s0]
head 91305bb1 make test-x86-linux (svm) #1 rc=0 time=283s [D-ok on-D-s0]
head 91305bb1 make test-x86-linux (svm) #2 rc=0 time=291s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-dm #1 rc=0 time=301s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-dm #2 rc=0 time=321s [D-ok on-D-s0]
head 91305bb1 make test-x86-dm (svm) #1 rc=0 time=292s [D-ok on-D-s0]
head 91305bb1 make test-x86-dm (svm) #2 rc=0 time=294s [D-ok on-D-s0]
head 91305bb1 make test-linux rc=0 time=339s [D-ok on-D-s0]
head 91305bb1 make host-test rc=0 time=9s [local NOT-ON-D]
head 91305bb1 make test rc=0 time=836s [D-ok on-D-s0]
head 91305bb1 make test-x86 (svm) rc=0 time=102s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86 rc=0 time=104s [D-ok on-D-s0]
head 91305bb1 rk3588 build rc=0 time=5s [local NOT-ON-D]
head 91305bb1 make test-x86-dm (svm) rc=0 time=294s [D-ok on-D-s0]
head 91305bb1 make X86=vmx test-x86-dm rc=0 time=235s [D-ok on-D-s0]
```

  - **结果**：
      - `test-x86` 两个后端各 11 项通过；
      - `make test` 结尾 `ALL PASS`；
      - `test-linux` 报 `Linux XVM PASS`；
      - `pins.log` 72 行全是 OK；
      - 所有 Linux VM 都是 `Brought up 1 node, 2 CPUs`；
      - 9 处 `VMX on:` 行都以 `virtual-interrupt delivery, posted interrupts` 结尾。
  - **退出码与 3a 相同**：vmx `0x0 0x1 0xa 0xc 0x1c 0x1e 0x1f 0x20 0x2d 0x30 0x38`（没有 `0x7`），svm `0x60 0x64 0x72 0x78 0x7b 0x7c 0x81 0x400`。
  - **通知**：按 pCPU 合计，host 收到的 / 发出的：

| 日志 | 发出 | host 收到 | 比例 |
|---|---|---|---|
| r1 xlin-vmx1 / vmx2 | 124329 / 111371 | 344 / 285 | 0.28% / 0.26% |
| r2 xlin-vmx1 … vmx4 | 77041 / 141268 / 143424 / 56879 | 272 / 393 / 346 / 87 | 0.35% / 0.28% / 0.24% / 0.15% |
| r2 x86-dm vmx（adm-vmx1、adm-vmx2、vmxdm） | 14697 / 18684 / 15696 | 10 / 12 / 15 | 0.07% / 0.06% / 0.10% |
| r2 svm 全部 | 0 | 0 | — |

    - 99.6% 以上的通知都落在运行中的 guest 里，没有引起退出。
    - x86-dm 里 VM0 所在的 pCPU0/1：vmx 的 kick 只有 0–11 次，svm 是 6650–7492 次。pCPU2/3 的 kick 两边都在 1–1.7 万次左右，没有分析。
  - **rng 吞吐**（vmx xlin，rng ioeventfd / upcalls）：

| 来源 | ioeventfd | upcalls |
|---|---|---|
| 本片 r2 #1–#4 | 35532 / 35917 / 37005 / 8844 | 16664 / 14850 / 16102 / 5140 |
| 本片 r1 #1、#2 | 33805 / 33101 | 16243 / — |
| 3a 的 A/B，本片之前的提交 `e67f7cde` | 均值 23224（19085–27533） | 均值 12951 |
| 3a 的 A/B，develop `5f1d55fb`（切片 2） | 均值 22007（17932–28365） | 均值 12940 |

    - 6 次里有 5 次在 3.3–3.7 万，比 3a 的均值高约 1.5 倍。`#4` 的 8844 与 3a 第 2 轮的 7115 一样，是 D 上的低值。
    - 这不是交错的 A/B，D 的噪声大，只能算观察，不当作性能结论。
    - svm 的 xlin 是 1867 / 1931，3a 是 2187 / 1995；svm 不受本片影响，差别是噪声。
    - x86-dm 的计数：vmx 用户态 io_req 6214–6239、vhost 3956–3985，svm 6272–6275、4001–4026，unhandled 都是 0，与 3a 相当。
- **第 3 轮**（`9ac873f6`，日志在 `r3/`）：4 项全部 rc=0。这是第一次在有 sleep 的情况下运行。

```
head 9ac873f6 make X86=vmx test-x86-linux rc=0 time=301s [D-ok on-D-s0]
head 9ac873f6 make test-x86-linux (svm) rc=0 time=292s [D-ok on-D-s0]
head 9ac873f6 make test-linux rc=0 time=336s [D-ok on-D-s0]
head 9ac873f6 make host-test rc=0 time=8s [local NOT-ON-D]
```

  - **stub 镜像**：在 `91305bb1` 和 `9ac873f6` 上各重新构建一次，两次逐字节相同（`stub-sha.txt`）：svm `46506c0ee52e3210…`，vmx `1eb521ce2f1e35cf…`。`hypervisor/` 下的差别只有换行（`hv-diff.txt`）。所以第 2 轮的 hypervisor 结果沿用。
  - **vmx xlin**：
      - 串口 transcript 里有 `kill -STOP $(cat /tmp/dm3.pid) && busybox sleep 1`，随后是 `GATE_130_END:0`、`GATE_138_END:0`；
      - 通知发出 130406，host 收到 388（0.30%），`pi_mostly_in_guest` 成立；
      - 退出码不变：`0x0 0x1 0xa 0xc 0x1c 0x1e 0x1f 0x20 0x2d 0x30 0x38`；
      - rng ioeventfd 33933，upcalls 16553。
  - **svm xlin**：`GATE_130_END:0`、`GATE_138_END:0`。
  - **arm64 `test-linux`**：`Linux XVM PASS`。STOP / CONT 两步通过，因为 `q.command` 要等到每一步的 END 才返回。这次的 transcript 写在 hv-enter 的 tmpfs 上，运行结束就没了，没有留下来。
  - **host-test**：rc 0，`vlapic` 519 条断言，`x86_vmx` 171 条。
  - `pins.log` 12 行全是 OK。
  - **结论**：有 sleep 的运行，vmx 1/1、svm 1/1、arm64 1/1 都通过。这说明这个修法没有弄坏什么，但不能证明 race 已经消失，因为在第 2 轮它就已经很少出现了。

### gate 镜像

不变：两个 sha256 pin 都没有改。

## 独立审查

审查第一次 FAIL，有 1 个 Major、2 个 Minor，修完后进入第 2 轮。变异结果在 `hv-artifacts/pi/mutants.txt`（`mutants/`）和 `pi/mutants2/`，每个变异跑 20 次。

- **Major 1：电平向量放进描述符的 PIR，会让这条线死掉。**
    - 电平向量的 EOI 要产生 EOI-induced 退出（45），vIOAPIC 才能清 remote IRR。EOI-exit 位图是在进入时按 TMR 写的。
    - 电平向量若放进描述符的 PIR，任何一次 0xF1 处理（哪怕是别的边沿向量引起的）都会把它并进 VIRR，在它的 EOI-exit 位置上之前就投递了。guest 的 EOI 不退出，remote IRR 一直是 1，这根引脚再也不来中断。
    - 修法：电平向量进 `lpir`，不在描述符里，照旧 kick，只在进入时进 VIRR。

| 变异 | 抓到 |
|---|---|
| 无变异（基线） | 0/20（`mutants/`、`mutants2/` 各一次） |
| `level_into_pir`：电平向量写进 `pi.pir` | 20/20 |
| `lpir_not_drained`：drain 不并 `lpir` | 20/20 |
| `lpir_not_read`：远端读不看 `lpir` | 20/20 |
| `level_notifies`：电平向量也发通知 | 20/20（新旧两版测试都抓到） |

- **Minor 2：gate 要证明通知多数落在 guest 里。** 加了 `pi_mostly_in_guest`：host 收到的必须少于发出的，self-test 覆盖了 host 等于发出的反例。这个断言很宽松，见已知缺口。
- **Minor 3：清 ON 与 drain 的顺序没有测试。** 加了 `pi_order_case`：一个线程不停 post，另一个线程模拟“收到通知就进入”。变异 `drain_before_on`（先 drain 再清 ON）20/20 被抓到，日志里的形式是 `pi order: 89 rounds, lost at 90`。
- 第 2 轮之后又折入一处：host 用例里模拟 CPU 处理通知的那一段，从调用 `vlapic_pi_drain` 改成单独的 `cpu_pi_process`。它只清 ON、只并描述符的 PIR，看不到 `lpir`，与硬件一致。

## GATE_130 超时（第 1 轮）

- **现象**：r1 的 xlin-vmx2 在 GATE_130 等 `GATE_130_END` 超时，transcript 结尾是 `GATE_130_BEGIN\n~ # `。同一二进制的 xlin-vmx1 正常。
- **结论**：几乎可以肯定不是中断丢失，是 VM0 里的 busybox ash（PID 1）丢掉了 END 那一行。这个机制是推断出来的，没有抓到现场。
    1. `kill -STOP dm3` 立刻返回。dm3 的 group stop 稍后才完成，内核这时给 PID 1 发 SIGCHLD。ash 装 SIGCHLD 时 `sa_flags = 0`，没有 SA_RESTART。
    2. 若 SIGCHLD 正好落在 END 那一行 `printf` 的 `write()` 上，n_tty 返回 -ERESTARTSYS，没有 SA_RESTART 就变成 EINTR。
    3. 静态 glibc 的 stdio 写失败后会清掉缓冲区，ash 和 `printf` 都不检查这个错误，于是 END 就没了。下一次写出 PS1 成功，正好是 `BEGIN\n~ # `。
- **为什么不是中断**：
    - 提示符 `~ # ` 本身就要靠 VM0 的串口 TX 中断（GSI4，边沿）才能写出来，所以 END 之后中断路径是通的。
    - 控制台从 vuart 到 host 串口没有会丢字节的路径。
    - GSI4 和 HSM upcall 都是边沿，`lpir` 的修复与它们无关。
    - 扫过 208 份 Linux gate 日志，只有这一次是 BEGIN 后直接出现提示符、没有 END。
    - posted interrupt 只是改变了时序：VM0 两个 vCPU 之间的唤醒 IPI 现在不退出，可能把 SIGCHLD 推进了 ash 的写窗口。这个统计很弱：2 次 PI 运行里 1 次，13 次 PIR 运行里 0 次。
- **修法**：GATE_130 的 `kill -STOP` 和 GATE_138 的 `kill -CONT` 之后加 `sleep 1`（Linux gate 和 xvm gate 都加了）。fork 出来的 applet 让 ash 停在 `waitpid` 里吸收 SIGCHLD，而 `waitpid` 会重试 EINTR。
- **证据**：
    - r2 的 4 次 vmx xlin 都干净，但 r2 的 `91305bb1` 还没有这个 sleep。也就是说，这 4 次只说明那个 race 不常出现，不能证明 sleep 有效。
    - sleep 在 `9ac873f6` 里。第 3 轮是第一次带 sleep 运行，vmx、svm、arm64 各 1 次，都通过，GATE_130 / GATE_138 的 END 都在。这说明修法没有弄坏什么，但不能证明 race 已经消失。
- 诊断全文：`hv-artifacts/pi/hang-diag.md`。

## 墙钟

- 2026-12-21：
    - 10:00 开始（3a 的文档提交 `f7583f94` 之后）；
    - 10:12 RED `f2c16c23`，10:17 amend 成 `4427fb5f`；
    - 10:23 第 1 轮候选 `916ad328` / `eeec5a1b`，10:25–10:38 第 1 轮；
    - 10:49–10:51 修审查问题，经 `fd0ef4bd`、`395af5a2` 到 `91305bb1`；
    - 10:52–12:13 第 2 轮；
    - 12:15 最终 `e3bb7326` / `9ac873f6`；
    - 之后是第 3 轮（4 项通过）和本文档。

## 已知缺口

- **每次进入都镜像整页**。
- **Linux 下没有出现过 `0x2c`**（APIC-access 退出）。
- ~~**fallback 路径没有门禁覆盖**：posted interrupt 关、VID 关、apicv 关这几条都没有。~~ 已解决，见 [spec 的“切片 4 结果”](../superpowers/specs/2026-12-21-vmx-apicv.md)（按需运行，不在关卡② 固定集合里）。
- **不支持 x2APIC 虚拟化**。
- **CMCI 的 LVT 没有建模**。
- **PIR 用 32 位原子操作**（`ponytail:`）：SDM 8.1.2.2 要求一个信号量只用一种宽度访问，而 CPU 自己访问 PIR 的宽度没有写明。若真机上丢向量，改成 `u64 pir[4]`。
- **`x86_irq` 的 0xF1 分支和不经 `sti` 的退出路径没有 host 测试**，只有 gate 覆盖。
- **`pi_host` 只断言了 host < sent**：比例本身（实测 0.06–0.35%）没有上限断言。
- **AMD AVIC**：TCG 没有，留给真机（XL-023，Jira HV-275）。
- **VT-d posted interrupt**：QEMU intel-iommu 不支持 PI，不在范围内。
- **单看 feat 提交，`vmx-lifecycle` 的 expect 对不上**：新的 `VMX on:` 行要到 test 提交才改。
- **rng 吞吐的提升没有交错 A/B**，只能算观察。
- **x86-dm 里 pCPU2/3 的 kick 没有分析**。

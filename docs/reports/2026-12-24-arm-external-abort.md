# ARM：guest 访问没有设备的地址时，注入同步外部 abort

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化与 VM 管理）。设计与审查后修订见 [spec](../superpowers/specs/2026-12-24-arm-inject-external-abort.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/sea/red/scope.md`（路径表在第 3 节）。fix `cb0ffb14`，test `11985c51`，基于 develop `a506098f`。

## 问题（D 上复现）

guest 访问一个既没有 Stage-2 映射、也没有模拟设备的 IPA 时，hypervisor 打印一行 `[hv] s2 fault: ...`，然后永久停掉这个 vCPU。
真实硬件上总线返回外部 abort，Linux 只杀掉出错的进程或打印 oops；KVM 也注入 abort。

develop `a506098f` 上的探针（`red/probe-today.log`）：在 VM 的 Linux 内核里，从 vCPU1 读 IPA `0x2000000000`（`taskset 2 insmod mmio_peek.ko addr=0x2000000000`）。

- **VM0（Service VM）**：
  - hypervisor 打印 `[hv] s2 fault: vCPU1 ipa=0x2000000000 fsc=0x5 ec=0x24 class=translation ... esr=0x93810005`，然后停掉 vCPU1；
  - insmod 挂住，CPU1 上的任务不再运行，30 s 内出现 RCU stall；
  - CPU0、shell 和 VM1 都继续工作，`vm_list` 里 VM0 仍是 `on`。
- **静态 VM1**（有 io_req 页，但没有 DM 或 HSM 消费者）：请求发布后 vCPU 进入 BLOCKED_IO，没有人应答，hypervisor **一行都没打印**；之后出现 `rcu_sched detected stalls on CPUs/tasks: 1-...0`，CPU1 也不回应 NMI。
- **DM 启动的 VM2**（ISV=1）：转发给 DM，DM 读回全 1、写丢弃，不会停掉。本片不改。
- **SVM 场景**（`red/red-undef.log`）：VM0 读 `0x80000000` 后 guest 再没有输出，`SVM HVC: done` 缺失。
- RK3588 上 develop 也一样（`board/board-linux-20261224-010736-sea-develop.log`）：读 `0x2000000000` 之后 vCPU1 丢失，RCU stall 反复出现。

## 现在每一类 fault 怎么处理

只有 `mmio_handle_data_abort` 没能处理的 abort（EC 0x24），以及所有指令 abort（EC 0x20），才走到下面这张表。访问本身仍然不执行，Stage-2 也不变；对其他 VM 和 hypervisor 的隔离与以前相同。

| Stage-2 fault 状态（DFSC/IFSC） | 例子 | 现在 | 日志计数 |
|---|---|---|---|
| translation fault（0x04–0x07） | 未映射、也没有 region 的 IPA；直通窗口之外；别的 VM 的窗口；S1PTW 落在未映射 IPA；超出 39 位 IPA 输入范围（level 0，0x04） | 注入同步外部 abort | `fault_reports` |
| permission fault（0x0C–0x0F） | 写只读页；取指 XN 页（Device 类型一律 XN） | 注入同步外部 abort | `fault_reports` |
| address size fault（0x00–0x03） | Stage-2 报告的 address size fault | 注入同步外部 abort（FSC 0x10，不是 KVM 的 address size fault） | `fault_reports` |
| translation 或 permission，但 CM=1（缓存维护指令） | 对未映射 IPA（不含超出输入范围的）或只读页做 DC 操作 | **跳过这条指令**，算作已处理，同 KVM；S1PTW 和指令 abort 不跳过 | 不打印 |
| 其他所有状态码 | Stage-2 报告的外部 abort（任何层级）、access flag、对齐、TLB conflict、原子或独占访问不支持、IMPDEF | **仍停掉 vCPU** | `fault_parks` |
| 指令 abort，FAR 落在 guest 自己的向量表 [VBAR_EL1, +0x800) 里（含去那里的 S1PTW） | 启动早期 VBAR=0 的桩 guest | **仍停掉 vCPU** | `fault_reports`（状态码是注入那一类） |

另外：

- ISV=0 的访问（LDP/STP、前后变址等）在解码路径上任一环节失败时，也属于上面第一、二行，注入 abort；对确有设备的窗口，这和硬件不同（硬件会完成这次访问），但比停掉好。
- 已注册 region 的处理函数失败（例如 vGIC、vUART 拒绝某个宽度），或者用户 VM 转发失败（没有 io_req 页、slot 忙），同样注入 abort。
- **停止竞争**：转发给 Service VM 时，如果这个 vCPU 已被别的 pCPU 停掉，就像 `handle_wfx` 那样直接退回，不打印、不注入。
- address size fault 也可能来自 EL2 自己写的、超出 PA 大小的 Stage-2 描述符（代码注释写明了这一点）；这里一并注入。

### level 0 的漏洞：文档对照代码时发现

- 第一版 fix `4855f19b` 只把 0x05–0x07 当 translation、0x0D–0x0F 当 permission，依据是 Stage-2 从 level 1 开始（`VTCR_EL2` T0SZ=25、SL0=1）。
- 但 IPA 超出输入范围（T0SZ）时，不管起始层级是多少，都报 level 0 的 translation fault。D 上读 `0x8000000000`（2^39）报 `fsc=0x4 ... class=unknown ipa_valid=0`，`4855f19b` 把它当作“不是 guest 造成的”停掉了 vCPU1（`green3/probe-l0-4855f19b.log`：`insmod not killed by an abort (vCPU1 lost?)`）。
- **两轮审查和测试都没有发现这个问题**，是写文档时拿规则对照代码的取值范围才发现的。
- 现在 translation 是 0x04–0x07、permission 是 0x0C–0x0F；level 0 的 translation 不走 MMIO，CM=1 时也不跳过。`test-qemu-undef` 加了一步读 `0x8000000000`，host 测试也覆盖了。

### 还会停掉的情况，以及为什么

- **guest 自己的向量表取不到**（`guest_sea_loops`）：注入的 abort 要从向量表取第一条指令，取指又 fault，于是每次注入都回到同一个 fault，guest 自己永远出不来，只剩 exit 风暴。
- **其他状态码**：外部 abort、TLB conflict、access flag 说明硬件或 hypervisor 自己有问题；对齐、Device 页上不支持的独占或原子访问虽然是 guest 造成的，但注入一个外部 abort 并不能告诉它更多。
- 本片不动的：lower-EL SError、AArch32 的异常类别、未知 EC 仍按 [ADR-0007](../adr/0007-exception-dispatch-fail-stop.md) 停掉。

## 注入的编码（`guest_sea_esr`，`arch/vm.h`）

照 KVM 的 `inject_abt64`：

- **EC**：数据 abort 0x24/0x25，指令 abort 0x20/0x21。来源是 EL1（EL1t 或 EL1h）时用 current-EL 的那个（0x25/0x21），来源是 EL0（含 AArch32 EL0）时用 lower-EL 的那个。
- **IL**：照陷入时的 ESR_EL2.IL。
- **DFSC/IFSC**：0x10，即不在页表遍历上的同步外部 abort。S1PTW 时也用 0x10，因为 EL2 只知道 Stage-2 的层级，不知道 Stage-1 的（与 KVM 相同）。
- **WnR**：数据 abort 保留陷入时的值，S1PTW 时清零；指令 abort 没有这一位。KVM 一律清零，这里更贴近架构。
  **“SEA 上 WnR 有效、页表遍历上 UNKNOWN”这条凭记忆，没有查 ARM ARM 原文。**
- **其余 ISS 位**（ISV、SAS、SRT、SF、AR、CM、S1PTW、EA、FnV、SET）都是 0。FnV=0 表示 FAR 有效。
- **FAR_EL1** = FAR_EL2，即 guest 的 VA；取指时它等于 ELR，S1PTW 时是正在翻译的那个 VA。
- **向量与 PSTATE**：和 UNDEF 注入共用 `inject_sync`（原来的 `inject_undef` 主体），复用 `guest_exc_vector` / `guest_exc_pstate`。ELR_EL1 指向出错的指令，SPSR_EL1 是出错前的 PSTATE。

例如 EL1h 的一次读：ESR_EL1 `0x96000010`（EC 0x25、IL=1、DFSC 0x10）；写是 `0x96000050`；取指是 `0x86000010`。

Linux 收到后走 `do_sea`：EL0 来源给进程发 `SIGBUS`（shell 看到 `Bus error`，返回码 135）；EL1 来源打印
`Internal error: synchronous external abort: 0000000096000010 [#1]` 并杀掉当前任务（返回码 139），不会因此 panic。

## 日志限流

- 仍然打印原来那行 `[hv] s2 fault: ...`，不静默。
- 每个 VM 两个计数（`struct vm` 的 `fault_reports` 和 `fault_parks`，几个 vCPU 可以同时原子地加），规则相同：前 8 条打印，之后每 1024 条打印一条。
  - 状态码属于注入那一类的计入 `fault_reports`，向量表取不到而停掉的也算在这里；其他状态码（停掉 vCPU）计入 `fault_parks`。两类互不占用额度。
  - 停掉的一类也要限流：对齐、不支持的原子访问 guest 可以用 Device 映射造出来，再配合 CPU_ON 反复拉起 vCPU 就能刷屏。
  - 按 VM 计数，一个 VM 刷不掉另一个 VM 的报告。
- 两个计数在 guest 自己重启（`vm_restart`、`vm_reset`）和 destroy 时都保留，所以反复重启也刷不了屏；槽位给新建的 VM（`vm_create`）时清零，新 VM 的第一批 fault 一定打印。

```mermaid
sequenceDiagram
    participant G as guest（EL0/EL1）
    participant X as handle_exit（EL2）
    participant M as mmio_handle_data_abort
    participant R as data_abort_report
    G->>X: 访问没有设备的 IPA（Stage-2 abort，EC 0x24/0x20）
    X->>M: 数据 abort 先给 MMIO
    alt 有 region / 转发成功 / CM=1 跳过
        M-->>X: 已处理
        X-->>G: 回到 guest
    else 没人处理
        M-->>X: 失败
        X->>R: 打印 s2 fault（按 VM、按类别限流）
        alt 其他状态码，或向量表本身取不到
            X->>X: park_current_vcpu()
        else translation / permission / address size
            X->>X: FAR_EL1 = FAR_EL2，ESR_EL1 = guest_sea_esr()
            X-->>G: inject_sync：进 EL1 的同步异常向量
            G->>G: Linux do_sea：EL0 → SIGBUS；EL1 → oops，杀掉当前任务
        end
    end
```

## 测试（`11985c51`）

- **host 测试**（`tests/host/data_abort_test.c`、`vm_lifecycle_test.c`）：
  - `guest_sea_esr` 的编码：EC、IL、FSC、WnR（含 S1PTW）、其余位清零；
  - 只有 translation、permission、address size（含 level 0）注入，数据和取指都一样；外部 abort（任何层级）、access flag、对齐、TLB conflict、原子和 IMPDEF 状态码都停掉；超出输入范围的 IPA 是 level 0 translation fault：注入、不走 MMIO、CM=1 也不跳过；
  - 向量表取指（含 S1PTW）停掉，VBAR_EL1 低位被忽略，地址不会回绕进向量表；
  - CM=1 在未映射 IPA 或只读页上被跳过，并清掉单步的 pending 位；S1PTW、access flag、外部 abort、指令 abort 上不跳过；
  - 限流：两个计数各自前 8 条打印、之后每 1024 条一条，互不影响；
  - 转发时 vCPU 已被停掉：退回并释放 slot；
  - 生命周期：两个计数在 guest 重启、复位、destroy 后保留，只在新建 VM 时清零。
- **QEMU 场景 `test-qemu-undef`**（`tests/svm/cases/undef.c`、`expect/undef.txt`）：在 UNDEF 三步之后：
  - 读 `0x80000000`：进 SPx 同步向量，ESR_EL1 EC 0x25、IL=1、DFSC 0x10、WnR=0，FAR_EL1 是该地址，ELR_EL1 指向 ldr，handler 里 DAIF 全屏蔽；
  - 写 `0x80000008`：WnR=1；
  - 读 `0x8000000000`：超出 39 位 IPA、但在 cortex-a72 的 44 位 PARange 之内，得到同样的 abort；
  - 跳到 `0x80000000`：EC 0x21、IFSC 0x10，FAR_EL1 = ELR_EL1 = 该地址；
  - 同时要求 hypervisor 仍打印每一次的 `[hv] s2 fault`。
- **Linux 门禁**（`run_linux_xvm_test.py` 最后一步，在 `Linux XVM PASS` 之前）：VM0 从 `/vm2/initrd.cpio.gz` 取出 `mmio_peek.ko`，在 vCPU1 上读 `0x2000000000`。
  要求 insmod 返回 139、dmesg 有 `Internal error: synchronous external abort: 0000000096000010 [#1]`、随后 `taskset 2` 的任务确实在 CPU 1 上运行。
  放在最后，因为 oops 会给内核打 taint，而门禁前面断言整个 transcript 里没有 `Internal error:`。
- **跟着改的检查**：`check_s2perm_output.py` 现在要求 **恰好两行**：探针的 fault，加上紧跟的向量取指那一行（`ec=0x20 ... far=0x200 elr=0x200`）。这个 guest 没有向量表（VBAR_EL1 = 0），注入的 abort 在 `0x200` 取指 fault，然后被停掉；只有一行（探针本身被停掉、没有注入）判为失败。
  s2fault、mmio_pt、resource_peek 的注释不再说访问本身会停掉 vCPU。
- x86 `svm.c`、`vmx.c` 的注释原来写着“as an unhandled abort does on arm64”，改成了“arm64 改为给 guest 注入外部 abort”。

## 门禁

### D 上的 QEMU

fix `cb0ffb14`、test `11985c51`（`rk3588-gates/sea/gate/sum`；host 测试与静态检查在 `green3/`）：

| 项目 | 次数 | 结果 |
|---|---|---|
| `make host-test` | 1 | 98 条 PASS，0 条 FAIL |
| 静态检查（arch boundary、结构体偏移、交叉编译偏移） | 1 | 通过 |
| `make test` | 1 | rc=0（703 s），ALL PASS |
| `make test-linux` | 2 | 都是 rc=0（435 s、342 s），`Linux XVM PASS`，都有 `synchronous external abort, the kernel killed insmod, vCPU1 runs on` |
| `make test-soak` | 1 | rc=0，`SOAK PASS seconds=1801` |
| `make test-x86`（svm / vmx） | 各 1 | 都是 rc=0 |
| `make test-x86-dm` svm | 1 | rc=0，`x86 DM PASS` |
| OP-TEE `dm_tee` | 1 | rc=0，`dm_tee: PASS` |

- **只有 fix 一个提交时 host-test 不过**（`green3/fix-alone-host-test.log`：`data_abort_test` 在 ASan 下 SEGV）；fix 加 test 一起才通过。test 提交说明里写着，原来让转发在 vCPU 不在运行时失败的用例，现在改为预期退回；崩溃很可能就是旧用例碰上了这条新路径（推断，没有逐行核对）。
- 在旧 test `01491278` 上开始的一轮门禁中途停掉，没有结果（`gate/aborted-01491278`）。

**临时探针**（`gate/probe-sea.log`，不是固定的门禁步骤；`make test-linux SEA=1` 第 4 次运行 rc=0，前 3 次是探针自己的问题：输出分块、模块对错了内核树、放在 VM1 关机之后）：

- VM0 用户态经 `/dev/mem`（探针模块 `seamem.ko`）各读一次 `0x2000000000` 和 `0x8000000000`：都是 `Bus error`、返回码 135，hypervisor 分别报 `fsc=0x5 ipa_valid=1` 和 `fsc=0x4 ipa_valid=0`；之后 vCPU1 照样运行任务。这补上了 EL0 来源（SIGBUS）的实测。
- **循环**：30 s 内读了 2855 次，VM0 一共 2857 个 fault，只打印了 10 行 `s2 fault`（正好是 min(F, 8) + F/1024），循环期间 8 行。
  这期间 VM1 的 `sleep 5` 用了 5.29–5.33 s，两颗 CPU 的 arch_timer 计数都在涨；VM0 0.1 s 内应答；VM0 dmesg 里 oops 数为 0。
- **静态 VM1 读 `0x2000000000`**：没有 `[hv]` fault 行，也没有注入；vCPU 1.1 在 4 次采样（约 20 s）里都是 BLOCKED_IO；VM1 的 shell 仍在 0.12 s 内应答，窗口内没有 RCU stall 行。
- guest 看到的 PARange：QEMU 上 VM1 `ID_AA64MMFR0_EL1` 0x1124，即 44 位。

### RK3588

ROC-RK3588-RT，2 次上电（`rk3588-gates/sea/board/sum`）。上电前核对过：VM0 的 Stage-2 不映射 `0x2000000000`，`0x8000000000` = 2^39 在 Stage-2 输入范围之外。

| 项目 | 次数 | 结果 |
|---|---|---|
| fix（`11985c51` 构建的 hypervisor `522bb04d`，linux_smmu） | 1 | `hv-boot-linux.py` rc=0，`both VMs answered` |
| develop（`a506098f` 构建的 `09deef80`） | 1 | rc=1，预期之中：vCPU1 丢失 |

- **fix**（`board-linux-20261224-010430-sea.log`）：
  - 用户态读 `0x2000000000`、`0x8000000000` 都是 `Bus error`（返回码 135），hypervisor 报的 `fsc=0x5` / `fsc=0x4` 与 QEMU 相同；
  - 内核读打印 `Internal error: synchronous external abort: 0000000096000010 [#1] SMP`，insmod 返回 139；
  - 之后 vCPU1 照样运行任务；VM1 直通的 RTL8125B `Link is Up - 1Gbps/Full`；
  - guest 看到的 PARange 是 40 位（`ID_AA64MMFR0_EL1` 0x101122）。
- **develop**（`board-linux-20261224-010736-sea-develop.log`）：读 `0x2000000000` 打印 `s2 fault ... fsc=0x5` 之后 vCPU1 丢失，`rcu_sched detected stalls` 反复出现。
- 板上用的 initramfs 是 sdma 那片的板上镜像加上 `seamem.ko`；跑完后板子已恢复正常启动。

## 已知缺口

- ~~**没有消费者的静态 VM1 停在 BLOCKED_IO**：VM1 有 io_req 页、却没有 DM 或 HSM 消费者时，对没有设备的 IPA 的访问让那个 vCPU 一直停在 BLOCKED_IO，而且不打印（探针实测：4 次采样、约 20 s）。这是 ADR-0038 的语义：DM 可以以后再附着，hypervisor 不知道有没有消费者。要修就得有消费者登记，另开一项。~~ 2026-12-24 补：已修。arm64 的静态 VM 只在配置声明的窗口内转发，窗口外和 Service VM 一样注入外部 abort；DM 启动的实时 VM 也不再转发。窗口内仍然等 DM（[静态 VM 转发窗口报告](2026-12-24-static-vm-forward-window.md)）。
- **向量能取到、但第一条指令就 fault 的 guest 会一直循环**：每次注入都在 handler 的第一条指令上再 abort，与真实硬件相同。它可以被 10 ms 的调度 tick 抢占，只消耗自己的时间片；循环探针期间 VM1 的 `sleep 5` 用了 5.29–5.33 s。
- ~~**32 位用户程序**：`guest_skip_insn` 总是跳过 4 字节；AArch32 的异常类别仍停掉 vCPU。都是本片之前的代码，留给下一片。~~ 2026-12-24 补：已由下一片修复：跳过按 IL 走 2 或 4 字节并推进 ITSTATE，CP14/CP15/CP10 的陷入注入 UNDEF（条件不成立时跳过），AArch32 的 ISV=0 访问不再按 A64 解码。EC 0x07 和 AArch32 EL1 仍不支持（[报告](2026-12-24-arm-aarch32-el0-exits.md)）。
- **x86 不同**：SVM NPF、VMX EPT 违例、MMIO 解码失败仍停掉 vCPU。x86 硬件对没有设备的 MMIO 读返回全 1，不产生异常，所以 x86 的对应修法是 RAZ/WI，不是注入异常；本片只记录现状。
- **不注入 SError**：lower-EL SError 仍停掉；SError 和未知 EC 的停掉打印不限流。
- **guest 重启后的第一条 fault 可能不打印**：计数在重启后不清零，是为了防止重启循环刷屏的有意取舍。
- **只有 fix 提交本身不能通过 host-test**，fix 加 test 一起才通过。
- EL0 来源（SIGBUS）由探针和板上实测覆盖，但没有固定的门禁步骤：门禁镜像里没有 `/dev/mem`。

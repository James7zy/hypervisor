# ARM：换 vCPU 时少存一个寄存器，测试要能发现

- 状态：已实现（测试 `9d626d2d`，叠片后是 `857ae29e`，补丁内容相同），审查和合入门禁通过；结果见文末
- 基线：develop 10b07f23
- 切片名：`el1-switch-test`。只改测试，产品代码 0 行
- 证据：`rk3588-gates/el1switch/arch/`

证据等级：**H**＝host 上跑出来；**R**＝读源码；**I**＝推断。实现时另补了两项：**O**＝QEMU 上看到（去掉两行恢复的对照），**B**＝板子上看到（AMAIR、AFSR0、AFSR1 的探针）。

## 问题

**没有发现产品缺陷。** 今天的保存和恢复是对的。问题是：以后有人删错、写错一行，多数情况下没有测试会报。

两个 VM 共享一个 pCPU 时，`guest/vm.c` 的 `el1_save` / `el1_restore` 逐个保存、恢复 19 个 EL1 寄存器，有 RAS 时再加 VDISR_EL2。
少一行，下一个 VM 就读到上一个 VM 的值，也可能用它继续跑。没有告警，也不会停机。

`lifecycle_model_test` 编译的就是真实的 `vm.c`，也随机切换 VM，但只核对 TPIDR_EL1 和一个 FP 寄存器。

| 事实 | 等级 |
|---|---|
| 在切换代码里一次去掉一条语句，共 87 个变异：现有 `lifecycle_model_test` 杀掉 30 个，放过 57 个 | H |
| 放过的 57 个里，38 个在 `el1_save` / `el1_restore`：除 TPIDR_EL1 外每个寄存器的存和取，含 VDISR_EL2 | H |
| 把 `el1_save` 里相邻两行的寄存器对调，18 个变异：杀掉 2 个 | H |
| QEMU 的 `ctxsw`、`xvm` 切换后核对 TPIDR_EL1、TPIDRRO_EL0、CONTEXTIDR、TTBR0、MAIR、CPACR、SP_EL0、TPIDR_EL0、CSSELR、DISR | R |
| 切换后没有定向用例核对的有 10 个：SCTLR、TTBR1、TCR、VBAR、ESR、FAR、ELR、SPSR、**PAR、CNTKCTL** | R |
| SCTLR、TTBR1、TCR、VBAR 丢了，`test-linux` 多半会崩。ESR、FAR、ELR、SPSR 要正好在异常处理中途切换才出错。PAR、CNTKCTL 丢了，Linux 门禁多半照样通过：各个 Linux 写的 CNTKCTL 相同，PAR 很少读 | I |

同一个模型还放过了别的行：恢复 CNTV_CVAL、恢复 CNTP、fresh load 时设置 CNTV 和 MDCR_EL2（决定 PMU 陷不陷入）。

## 做法

只改 `tests/host/lifecycle_model_test.c`，沿用现有的 `mark()`（guest 改寄存器）、`leave()`、`enter()` 和编号 15 的检查：

1. 测试里自己列一份寄存器名，不从产品代码生成。`mark()` 给每个寄存器写互不相同的值；`enter()` 逐个核对，报错时写出寄存器名。fresh load 之后应当全是 0。
2. 给每个 pCPU 的 `ID_AA64PFR0_EL1` 置 RAS，否则 VDISR_EL2 那两行不执行。
3. `leave()` 记下 CNTV_CVAL、CNTP_CVAL、CNTP_CTL，`enter()` 核对。fresh load 的 CNTV_CTL 应为 IMASK。
4. `enter()` 核对 `MDCR_EL2.TPM`：只有直通 PMU 的 VM 为 0。
5. 加一个定向用例：vCPU 的 CNTP 开着时被换下，再换上，CPU_OFF，再由另一个 vCPU CPU_ON，进入时 CNTP 应为 0。随机运行到不了这里，跑 300 个种子也没到（H）。

```mermaid
sequenceDiagram
    participant A as VM2 的 vCPU
    participant P as pCPU（测试里的寄存器表）
    participant V as vm.c（真实代码）
    participant B as VM3 的 vCPU
    A->>P: leave()/mark()：每个寄存器写不同的值
    V->>P: vcpu_arch_put：逐个保存
    V->>P: vcpu_arch_load / resume(B)：逐个恢复
    P->>B: enter()：逐个核对，应是 B 自己的值或 0
    Note over P,B: 少存、少取、写错一个，这里报出寄存器名
```

第 1 到 4 条已在草稿目录做过原型（`arch/proto.diff`，新增 39 行）。它只证明可行，实现者不必照抄。

**没选的做法：**

- 给 `ctxsw.c` 补 10 个寄存器：要自带向量表和 stage-1 页表才能碰 SCTLR、VBAR，更长，也更慢。寄存器名是否编码正确由汇编器保证；按编码写的 VDISR 已有 `ctxsw` 核对。
- 把保存和恢复改成由一张表生成：改动产品代码，而今天没有缺陷。
- 补 AMAIR、AFSR0、AFSR1 的切换：这是已记录的缺口，不属于本片。

## 不变的东西

产品代码、ABI、锁和调用顺序都不动。`vm.c` 的调用方不变，仍是调度器的 load、resume、put、block。
和 `sgi-lock-per-vcpu` 没有共同文件：它改 `vgic_sgi.c` 和 `vgic_race_test.c`。

## 限值

| # | 限值 | 今天 | 原型（H） |
|---|---|---|---|
| L1 | `arch/mut.py` 的 87 个变异，最多放过下表的 7 个 | 放过 57 | 放过 10，第 5 条未做 |
| L2 | `arch/swap.py` 的 18 个对调全部杀掉 | 2 | 18 |
| L3 | 没改过的产品代码：默认 28 个种子通过，另跑种子 1000–1299 也通过 | — | 两项都通过 |
| L4 | 默认运行时间不超过原来的 1.5 倍，同一台机器、同一个核、交替各跑 5 次 | 1.559–1.561 s | 1.946–1.951 s，1.25 倍 |

L4 有余量，也能重复：5 次之间相差不到 0.4 %。没有时延类限值，因为产品代码不变，A55 和 A76 不必分开测。

允许放过的 7 个：

| 变异 | 为什么 |
|---|---|
| resume 写 CNTVOFF_EL2 | 今天每个 vCPU 的偏移都是 0，load 已经写过，看不出差别 |
| load 写 HCR_EL2 | 防的是推测性地址转换，host 上没有；进入 guest 时汇编会再写一次 |
| resume 写 MDCR_EL2 | 直通 PMU 的 VM 必须是实时 VM，它独占 pCPU，不会和别的 VM 轮换 |
| load 的 `vdebug_reset`，load、resume 的 `vdebug_restore`（3 个） | 由 QEMU 的 `debug` 用例管（R，没有用变异确认） |
| put 后屏蔽 CNTV | 只多一次中断，见表下 |

load 写 CNTVOFF_EL2 不在表里，漏了它是真缺陷：每个 pCPU 上只有这一处初始化它，而它复位后是 UNKNOWN。模型里它从非 0 值开始，进入 guest 时必须是 0。

put 后不屏蔽 CNTV 为什么无害（R）：调度循环从 put 到下一次 load / resume 都屏蔽 IRQ，只在空闲窗口打开。

- 换给另一个 vCPU：load / resume 在打开中断之前就重写了 CNTV_CTL。
- 暂停时放手：`cur_vcpu` 是 NULL。`irq_handler.c` 只降优先级，让 PPI 27 留在 Active，所以电平线不会反复触发；下一次 `vgic_restore` 按换入的 vCPU 重写它的 pending 和 active。

代价是最多多一次中断。

`mut.py` 的匹配式漏掉 7 条语句，另用 `green/skipped.py` 逐条去掉：load、resume 的 `stage2_activate` 和 `msi_unhold`，block 的 `vtimer_wake_arm`，resume 里打开 PMU 的 PPI，这 6 条都被杀掉。**放过 1 条：load 的 `pmu_reset`**，由 QEMU 的 `pmu` 用例管：它核对 vCPU 重新启动后 PMU 是复位状态（R，没有用变异确认）。

## 先证明现在会漏（RED）

先不改测试，在基线上跑 `mut.py`，应得到 57 个放过。再加测试，应降到 7 个以内。
两份输出都留档。产品代码没有红色提交。

建议在 D 上补一次对照，不作为门槛：同时去掉 PAR 和 CNTKCTL 的恢复，跑 `test-qemu-ctxsw`、`test-qemu-xvm`、`test-linux`。预期全绿，用来核实上面那条推断。

## 预算与验收

- 产品代码 0 行；测试约 55 行；一个 test 提交、一个 docs 提交。
- 验收：`make host-test`、L1 到 L4、独立审查。`make test` 随共用门禁跑一次。产品二进制不变，上板没有新信息，只随下一片一起回归。
- 时间盒半天，到期即止。第 5 条做不完就记为已知缺口，L1 放宽到 10 个。

**停止条件：**

- 加了检查后，没改过的产品代码失败，并且确认不是测试写错：这是真缺陷。停下报告，另开切片。
- L4 超过 1.5 倍：先去掉重复核对，仍超就停。

## 已知缺口

- AMAIR_EL1、AFSR0_EL1、AFSR1_EL1 不切换。RK3588 的 A55 r2p0、A76 r4p0 上三者恒为 0，没有泄漏（B）；其他核没有测。
- 模型不核对 AP0R、AP1R 的内容，`MDCR_EL2.TPMCR`、resume 之后的 `MDCR_EL2.TDA`，SP_EL1；load 的 `pmu_reset` 和调试寄存器的 3 行靠 QEMU 场景，没有用变异确认。
- 两边都漏的寄存器查不出来：测试的名单和产品的名单都要人来加。
- host 上没有 ISB、TLB 和推测执行，`el1_restore` 的先后顺序（页表寄存器在前，SCTLR 在后）测不到。
- FP 仍只核对一个寄存器；`fp_save` / `fp_restore` 在这个测试里是替身，由 `ctxsw`、`xvm` 核对。
- **迟到的 SError 会停掉下一个 VM 的 vCPU**（`vmexit.c` 的 `handle_lower_park`）：仍然没有能测的办法。QEMU 11.1.4 的 TCG 没有物理 SError 来源（R），host 测试只会验证我们自己的假设。第一次在板子上直通设备之前要先处理它。

## 实现结果（2026-12-30）

证据在 `rk3588-gates/el1switch/green/`。测试新增 63 行、去掉 8 行，产品代码 0 行，`hypervisor.bin` 和 `hypervisor.elf` 与基线逐字节相同（H）。

| # | 结果 |
|---|---|
| L1 | 87 个变异：基线放过 57，现在放过 7，正是上表的 7 个 |
| L2 | 18 个对调：基线杀掉 2，现在 18 |
| L3 | 默认 28 个种子、种子 1000–1299 都通过 |
| L4 | 1.56–1.61 s → 1.96–2.00 s，1.26 倍 |

与做法的出入：

- 名单有 20 个，含 TPIDR_EL1；一条静态断言要求名单与 `struct el1_state` 加 VDISR 一样长，产品加了寄存器而名单没加，编译就失败。
- 定向用例是 `case_rt_cntp_cpu_on`：先断言换下时存下的 CNTP 是开着的，再 CPU_OFF、CPU_ON。它杀掉 load 清 `cntp_ctl`、`cntp_cval` 的两个变异，原型放过它们。

另加 13 个变异（`green/extra.py`），杀掉 12 个：保存或恢复用了另一个 VM 的结构、恢复用了这个 pCPU 上一次恢复的 vCPU、用了 vCPU 0 的结构、整组错位一格、put 和 resume 里保存与恢复对调、RAS 条件写反、CNTP 取自上一个 vCPU、LR2 取自 `ich_lr[1]`。
放过 1 个：`vgic_restore` 从 `ich_ap1r[1]` 恢复 AP1R0。模型不核对 AP0R、AP1R 的内容，不在本片范围。

### guest 能写而不切换的寄存器

方法：从 QEMU 11.1.4 的寄存器表取出 EL1、EL0 可写的全部 AArch64 寄存器（`green/qregs.py`），逐个对照 `sysreg.h`、`cpu.c`、`secondary.c`、`vtimer.c` 的陷入设置（R）。QEMU 没有建模的 SPE、TRBE、BRBE、MPAM 另用 Linux 6.12 的 `tools/sysreg` 和 KVM 的保存清单补查。

| 寄存器 | 靠什么 |
|---|---|
| 名单里的 20 个，SP_EL1，FP，CNTV、CNTP | 切换：`el1_save`、`el1_restore`；`vmexit_asm.S`、`irq_handler_asm.S`；`fp.S`；`vm.c` |
| `ICC_*`（FMO、IMO 下即 `ICV_*`） | 切换 VMCR、AP0R、AP1R、LR；SGI、DIR 由 `ICH_HCR_EL2.TC` 陷入 |
| ACTLR、IMPDEF、LOR*、ERX* | 陷入：`HCR_EL2` 的 TACR、TIDCP、TLOR、TERR |
| PAC 密钥，MTE 的 GCR、RGSR、TFSR*，SCXTNUM | 陷入：`HCR_EL2` 的 APK、ATA、EnSCXT 为 0 |
| 调试、PMU、SPE、TRBE、TRFCR | 陷入：`MDCR_EL2` 的 TDA、TDOSA、TPM、TPMS、TTRF，E2PB、E2TB 为 0；直通 PMU 的 VM 在 load 时由 `pmu_reset` 清零 |
| SVE、SME、trace、AMU | 陷入：`CPTR_EL2` = 0x401033FF |
| TCR2、SCTLR2、FPMR、PIR*、POR*、GCS*、TPIDR2、BRB* | 陷入：`HCRX_EL2` 只开 MSCEn，细粒度陷入的 nXXX 位为 0 |
| CNTFRQ、RMR_EL1 | EL1 不是最高特权级，写不了（按记忆） |
| **AMAIR_EL1、AFSR0_EL1、AFSR1_EL1** | **不陷入（只有 TVM 置位时陷入写），也不切换** |
| **MPAM0_EL1、MPAM1_EL1** | **代码从不写 `MPAM2_EL2`；有 FEAT_MPAM 的核上陷不陷入取决于固件或复位值（按记忆）** |

没有发现新的泄漏，加粗的两行都是已记录的缺口：

- AMAIR、AFSR0、AFSR1 见 [ADR-0019](../../adr/0019-two-layer-state-division.md)。QEMU 里三者是常量（`ARM_CP_CONST`，R），所以 QEMU 上不泄漏。RK3588 上也不泄漏（B，见下节），[CSSELR 切换](2026-12-13-arm-switch-csselr.md)说这两种核上是 RES0，与实测相符。
- MPAM 见 [HV-038](2026-12-05-hv038-arm-reg-trap-design.md)。QEMU 没有 MPAM（R），A55、A76 的手册里也没有。第一次支持带 MPAM 的核之前要先置 `MPAM2_EL2` 的陷入位。
- ICC_SRE_EL1：`ICC_SRE_EL2.Enable` 为 1，不陷入也不切换。QEMU 里是常量（R）；A55、A76 只有系统寄存器接口，SRE 位是 RAO/WI（按记忆）。

### QEMU 场景看不看得见

去掉 PAR_EL1 和 CNTKCTL_EL1 的恢复（同一个镜像，不提交），在 D 上各跑一次：`test-qemu-ctxsw`、`test-qemu-xvm`、`test-linux` 都是 rc 0，日志里没有失败，也没有重试（O）。所以上面那条推断成立：这两个寄存器丢了，只有本片的 host 测试会报。

### RK3588 上的实测

两个 VM 共用 pCPU0（A55）和 pCPU4（A76），在 EL1 对三个寄存器写全 1、全 0 和两种互补的花样再读回，然后轮流运行，看能不能读到对方写的值。产品代码不变，只改了 VM 的 pCPU 分配。

| 核 | MIDR_EL1 | 结果（B） |
|---|---|---|
| A55 r2p0 | 0x412fd050 | 每次写后都读回 0；1 s 内切换 53 次，没有读到别的值 |
| A76 r4p0 | 0x414fd0b0 | 同上，切换 40 次 |

第一次上板没有结论（HOLD）：探针自己有一条非对齐读取，MMU 关着时在真机上出错，与三个寄存器无关（[教训](../../debug/2026-12-26-el2-stale-guest-insn.md)）。改用 `-mstrict-align` 编译后第二次得到上表。证据在 `green/board-run/`、`green/board2-run/`。

### 没有做

- 调试寄存器的 3 个放过的变异由 `debug` 场景管，这一点仍只是读源码，没有用变异确认。
- 模型不核对 `MDCR_EL2.TPMCR`、resume 之后的 `MDCR_EL2.TDA`，也不核对 SP_EL1：它由入口汇编保存，put 不碰。
- 本片的测试改动没有上板：产品镜像不变。上板的只有上面的探针。

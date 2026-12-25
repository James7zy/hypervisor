# ARM：拦截 Guest 访问 IMPLEMENTATION DEFINED 系统寄存器

日期：2026-12-25　状态：完成（fix `8e2fab9a`、test `83148703`）　Jira：HV-8

## 问题

`HCR_EL2_GUEST_BASE` 没有 TIDCP（bit 20）和 TACR（bit 21），EL2 也从不写 `ACTLR_EL2`、`HACR_EL2`。
Guest 在 EL1 能否访问 CPUACTLR / CPUECTLR / CPUPWRCTLR、DSU 的 CLUSTER* 等寄存器，取决于固件留下的
`ACTLR_EL2` / `ACTLR_EL3`。这些寄存器作用于整个物理核或集群，不随 vCPU 切换：一个 VM 的改动会留给同核的
下一个 VM，DSU 寄存器还会影响同簇的其它核。`2026-12-13-arm-sysreg-undef.md` 按"固件没有放开"叙述，未实测。

KVM 与 Xvisor 都置 TIDCP 与 TACR。

## 范围

1. 实测：QEMU 与 RK3588 上，EL2 入口处 `ACTLR_EL2`、`HACR_EL2` 的值；EL1 Guest 对代表性寄存器的读写结果。
2. Guest 运行时拦截 IMPDEF 系统寄存器与 `ACTLR_EL1`。默认注入 UNDEF；`ACTLR_EL1` 是架构定义的寄存器，不能 UNDEF，
   处理方式参考 KVM，由 RED 给出建议。
3. 两个寄存器在每个 pCPU 上写成确定值，不再依赖固件。
4. 确认 Linux（gate 内核与板上内核）不访问被拦截的寄存器，或访问时有正确的结果。

不做：L3 分区等把这些能力开放给 VM 的功能；FEAT_TIDCP1（EL0 侧陷入）；其它已知缺口。

## 决定

D1. `HCR_EL2_GUEST_BASE` 加 TIDCP（bit 20）与 TACR（bit 21），静态断言改为 `0x807c2039`。IMPDEF 访问
    （Op0=1/3、CRn=11/15）不加新分支，走 `handle_sysreg_trap` 现有的 default：注入 UNDEF，打一行受
    `VM_LOG_UNDEF` 限流的日志。
D2. `ACTLR_EL1`：读返回物理值，写忽略，不打日志。核对过本地源码：KVM（linux-6.12.103
    `arch/arm64/kvm/sys_regs.c`：`access_actlr` 写走 `ignore_write`、读返回 `reset_actlr` 记下的宿主
    `read_sysreg(actlr_el1)`；`HCR_GUEST_FLAGS` 含 `HCR_TACR | HCR_TIDCP`，`kvm_arm.h`）；Xen
    （`xen/arch/arm/arm64/vsysreg.c` 的 `HSR_SYSREG_ACTLR_EL1` 只处理读，返回 `domain.c` 里建 vCPU 时记下的
    `READ_SYSREG(ACTLR_EL1)`；`traps.c` 置 `HCR_TAC|HCR_TIDCP`）。EL2 从不写 `ACTLR_EL1`，所以直接读物理值
    等于 KVM 的 reset 值，不需要每个 vCPU 一份。
D3. `ACTLR_EL2`、`HACR_EL2` 在每个 pCPU 启动时写 0：`sysreg.h` 的 `IMPDEF_EL2_INIT()`，由 `cpu_arch_init`
    与 `secondary_main` 调用（与 MDCR/HSTR/HCRX 同一组）。pCPU 上线的其它途径已核对，都不存在：
    - EL2 自己只调 PSCI 的 CPU_ON（`psci_cpu_on`，启动时拉起 secondary，入口 `secondary_entry` →
      `secondary_main`）与 SYSTEM_OFF（`psci_system_off`），从不让物理核 CPU_OFF 或 CPU_SUSPEND；
    - guest 的 CPU_ON / CPU_OFF / CPU_SUSPEND 都在 EL2 虚拟化（`vpsci.c`：vCPU 状态机与调度器 block 路径），
      不下发给固件；`smc_forward` 只转发 OP-TEE 等可信服务调用，不含 PSCI 电源管理；
    - 没有掉电恢复路径，HCRX / MDCR / FGT 也只在这两处初始化，同一模型。

不包含：FEAT_TIDCP1（EL0 侧陷入到 EL1）。

### 核对结果

- 每个构造或改写 guest HCR_EL2 的地方：`vm.c` 由 `HCR_EL2_GUEST_BASE` 起（再按特性加 TERR/TLOR/FWB），
  `vpsci.c` 的 CPU_ON 复制 vCPU0 的值（去 TVM），TWI 的切换（`vm.c`、`irq_handler.c`）与 TVM 的切换
  （`vmexit.c`）都只改各自一位，host 的 `HCR_EL2_HOST_BASE` 不变；offsets / 静态断言只有 sysreg.h 一处
  基线断言。新的两位因此在所有 vCPU 上一致，不会被清掉。
- 板上探针（gate agent 在 develop 上跑的 `rk3588-gates/impdef/board/board-impdef-20261225-061151.log`）：
  A55 与 A76 各 pCPU 进 EL2 时 `ACTLR_EL2=0`、`HACR_EL2=0`。所以 RK3588 上 guest 对这些寄存器的写今天已经
  陷入并 UNDEF，泄漏的是读（CPUACTLR/CPUECTLR/CLUSTERCFR/CLUSTERPMCR/CLUSTERIDR 都读到了值）；D1 收掉读，
  D3 在这块板上是纵深防御，只防其它固件。
- AArch32 EL0：TIDCP 下，EL0 对 CP15 CRn 9-11 IMPDEF 空间的访问是否陷到 EL2 由实现定义；QEMU 只在
  FEAT_TIDCP1 下把它们陷到 EL1（`translate.c` `aa32_cpreg_encoding_in_impdef_space`），cortex-a72 上
  由 CPU 直接 UNDEF。陷到 EL2 时是 EC 0x03，与 CP14 的 EC 0x05 同一分支：条件通过注入 UNDEF（保留 IL），
  条件不通过跳过（`guest_cond_pass`，含 T32 的 IT）。undef 场景补了 A32、A32 条件失败、T32 IT 内条件
  失败与通过四例，检查 guest 看到的结果；EL2 这条路径本身由已有的 CP14 MRC 一例覆盖。
- EL0 AArch64：同理由实现定义；陷到 EL2 时是 EC 0x18，走 default 注入 UNDEF，`guest_exc_vector` 按
  SPSR 选 Lower EL AArch64 向量，与 CPU 自己报的一致。TACR 只拦 EL1，EL0 的 ACTLR_EL1 访问由 CPU 在 EL1
  报 UNDEF，不会进入 ACTLR 分支。

## 验证

QEMU：make test、test-linux、soak、dm_tee；RK3588：同一探测场景与 Linux 回归，至多 2 次上电。x86 不受影响。

2026-12-25 补（例外）：上限是 2 次上电。第 2 次上电里探测场景跑完了，但驱动脚本等串口时把标记行一起读走了（done 与 reset 两行在同一次读里到达），没等到 reset 行就按设计停下，Linux 回归没有跑。当天另批了第 3 次上电，只用于 Linux 回归。

## 最终做法

fix `8e2fab9a`，test `83148703`，基于 develop `3444fd47`。门禁和第 2 次上电跑在评审前的一对（fix `ec2ed0e7` / test `014b7138`）上；
评审之后的折叠只改了提交信息，以及场景里只在 QEMU 板上才写寄存器的保护（别的板只读），hypervisor 字节相同。分析与 RED 在 `rk3588-gates/impdef/red/scope.md`（其中 [记] 标的是
凭记忆、没有对照手册原文的内容），GREEN 在 `impdef/green/`，上板在 `impdef/board/sum`。

**严重程度**：这块板上固件留下 `ACTLR_EL2 = 0`，guest 对 CPU* / CLUSTER* 的写今天已经陷入 EL2 并 UNDEF，泄漏的只有读
（例如 CPUECTLR、CLUSTERPMCR 的值，以及同簇其它核留下的计数）。实测的写只有 CPUACTLR 的写回一项；其余寄存器的写会陷入，
是按 ACTLR_EL2 各位为 0 推断的 [记]。这不是能被利用的写漏洞。本片做两件事：不再依赖固件
（D3，`ACTLR_EL2` / `HACR_EL2` 自己写 0），并把读也收掉（D1，TIDCP 下读同样 UNDEF）。

### 修复（`8e2fab9a`）

- `sysreg.h`：`HCR_EL2_TIDCP`、`HCR_EL2_TACR` 并入 `HCR_EL2_GUEST_BASE`，静态断言 `0x807c2039`；`IMPDEF_EL2_INIT()` 把
  `ACTLR_EL2`、`HACR_EL2` 写 0，`cpu_arch_init` 与 `secondary_main` 各调一次。
- `vmexit.c` `handle_sysreg_trap`：`ACTLR_EL1`（Op0=3、Op1=0、CRn=1、CRm=0、Op2=1）读返回物理值、写忽略、不打日志；
  IMPDEF 访问走原有的 default（UNDEF 加一行受限流的日志），没有新分支。
- `vm.c`：HCR 的注释写明两位的用途。

### RED（QEMU，develop）

`test-qemu-impdef` 在 cortex-a72 上跑：17 项 FAIL、23 项 PASS（`red/develop-scene.log`）。两个 vCPU 都能直接读 L2CTLR_EL1
（`0x3000000`）和 A72 的 CPUACTLR_EL1（0），写 A72 的 CPUACTLR_EL1 和 L2ECTLR_EL1 不报 UNDEF，EL2 一行日志都没有。
A55 / A76 / DSU 的编码在 cortex-a72 上不存在，develop 下也由 CPU 自己 UNDEF，只有 EL2 日志能区分（QEMU 的 cortex-a55/a76
模型没有 IMPDEF 寄存器，任何模型都没有 DSU）。

### 板上探针（develop，`board-impdef-20261225-061151.log`）

develop 的 hypervisor 只加了在 EL2 入口**只读** `ACTLR_EL2` / `HACR_EL2` 的打印，guest 跑 RED 场景的板上版本（删掉三处写；
A72 CPUACTLR 编码的写回也去掉，因为在 A55 / A76 上不知道它是什么寄存器）。vCPU0 在 pCPU0（A55），vCPU1 在 pCPU4（A76），一次上电。

- EL2 入口，8 个 pCPU 都是 `ACTLR_EL2 = 0x0`、`HACR_EL2 = 0x0`；MIDR 4 个 `0x412fd050`（Cortex-A55 r2p0，pCPU0–3），
  4 个 `0x414fd0b0`（Cortex-A76 r4p0，pCPU4–7）。
- guest 的访问：

| 寄存器 | 编码 | A55（vCPU0） | A76（vCPU1） |
|---|---|---|---|
| ACTLR_EL1 | S3_0_C1_C0_1 | 读、写回、再读都正常，`0x0` | 同左，`0x0` |
| L2CTLR_EL1（A72 的编码） | S3_1_C11_C0_2 | 读 UNDEF（CPU 自己报，EL2 无日志） | 同左 |
| CPUACTLR_EL1（A72 的编码） | S3_1_C15_C2_0 | 读 UNDEF（CPU 自己报） | 同左 |
| CPUACTLR_EL1 | S3_0_C15_C1_0 | 读到 `0x0020000000040000`；**写回陷入 EL2**并 UNDEF | 读到 `0x0`；**写回陷入 EL2**并 UNDEF |
| CPUPWRCTLR_EL1 | S3_0_C15_C2_7 | 读到 `0x0` | 读到 `0x0` |
| CLUSTERCFR_EL1 | S3_0_C15_C3_0 | 读到 `0x07bfda77` | 读到 `0x07bfda77` |
| CLUSTERPMCR_EL1 | S3_0_C15_C5_0 | 读到 `0x41413040` | 读到 `0x41413040` |
| CPUECTLR_EL1 | S3_0_C15_C1_4 | 读到 `0x2808bc00` | 读到 `0x0000080961563000` |
| CLUSTERIDR_EL1 | S3_0_C15_C3_1 | 读到 `0x41` | 读到 `0x41` |

  写回陷入的两行是 `[hv] EC=0x18 unhandled sysreg cpu0|cpu4 S3_0_C15_C1_0 wr -> UNDEF vm=0`，场景里 EL2 只有这两行。
  探针只写了 ACTLR_EL1 和 CPUACTLR_EL1，写的都是刚读到的值；CPUPWRCTLR 和 CLUSTER* 只读。
- 寄存器名与编码的对应：A55 / A76 的 CPU* 来自 gunyah 源码 [读]，DSU 的 C3 一组（CLUSTERCFR / CLUSTERIDR）[记]，CLUSTERPM* 来自
  Linux `arm_dsu_pmu.h` [读]。「ACTLR_EL2 为 0 时 EL1 写 CPU* / CLUSTER* 陷入 EL2」有 gunyah 注释和 QEMU 源码两处印证 [读]，
  每一位管哪些寄存器 [记]；「EL1 的读不受 ACTLR_EL2 控制」[记]，板上读都成功、写回陷入，与之一致；HACR_EL2 在 A55 / A76
  上没有起作用的位 [记]；A55 / A76 的 ACTLR_EL1 全部 RES0 [记]，板上读到 0 与之一致。

### 测试（`83148703`）

- `test-qemu-impdef`（新场景，进 `make test`）：每个 vCPU 先读、写回、再读 ACTLR_EL1，期望不报异常、两次读相同；再做一串
  IMPDEF 访问，每次期望 UNDEF（EC 0、IL=1、ELR 指向该指令、目的寄存器不变），并要求前 8 条 EL2 日志。
- `test-qemu-undef`：补 AArch32 EL0 的 CP15 IMPDEF 四例（A32、A32 条件失败、T32 IT 内条件失败与通过）。develop 上同样通过，不是 RED 用例。
- 场景里的写（`WR()` 与 CPUACTLR 的写回）只在 QEMU 板上编译进去；别的板上只读，并打出 `wr skipped, not QEMU`。

### 变异（`green/mutants/`，变异树已删，按目录名）

| 变异 | 去掉了什么 | 结果 |
|---|---|---|
| mTIDCP | HCR 的 TIDCP | FAIL：A72 寄存器的读写不再 UNDEF，EL2 日志缺失 |
| mACTLR | ACTLR_EL1 的处理分支 | FAIL：ACTLR_EL1 落进 default 被 UNDEF |
| mTACR | HCR 的 TACR | **存活** |
| mW | ACTLR_EL1 的「写忽略」：写真正落到寄存器 | **存活** |

两个存活的原因都在 QEMU：它的 ACTLR_EL1 是常量（读 0、写忽略），没有 TACR 时 guest 直接访问的结果和陷入后由 EL2 处理一样；
写有没有落到寄存器也看不出来。板上同样区分不了：A55 / A76 的 ACTLR_EL1 读 0 [记，板上读到 0]。TACR 由 HCR 基线的静态断言守住，
「写忽略」只靠代码审查。`IMPDEF_EL2_INIT()` 没有做变异：QEMU 的 ACTLR_EL2、HACR_EL2 是常量 0，板上固件也留 0，去掉它在两边都看不出来。

评审：PASS，带几处小意见；提交信息和写保护已折叠进两个提交，两个存活的变异接受。

### 门禁

fix `ec2ed0e7` / test `014b7138`（`gate/sum`），全部通过：

| 项目 | 平台 | 结果 |
|---|---|---|
| `make host-test`、5 个 self-test、4 个 check 测试、vmx_controller、check-arch-boundary、check-offsets | 本机 | 通过，host-test 98 行 PASS |
| RED | QEMU（D） | develop 的 hypervisor 配本片场景：`test-qemu-impdef` rc=2，A72 的 L2CTLR / CPUACTLR 读写都不 UNDEF，没有 EL2 日志 |
| `make test` ×2 | QEMU（D） | 都通过，各 59 行 `ALL PASS`（develop 58 行），多出的是新场景 |
| `make test-linux` ×2 | QEMU（D） | 都通过，6 处中止步骤都干净；两次的日志与 transcript 里 `unhandled sysreg` 0 行 |
| `make test-soak` | QEMU（D） | `SOAK PASS seconds=1801 samples=30`，控制台里 `unhandled sysreg` 0 行 |
| `optee-check dm_tee`、`tee_clients` | QEMU（D） | 通过 |
| x86 | 本机构建 | 与 develop 相同：所有 .bin 和去掉调试信息的 ELF 一致 |

### RK3588（第 2 次上电，fix）

`board/sum`、`board-impdef2-20261225-070225-probe.log`：

- EL2 入口 8 个 pCPU 仍是 `ACTLR_EL2 = 0x0`、`HACR_EL2 = 0x0`（fix 自己写 0，与固件留下的相同）。
- A55（vCPU0）和 A76（vCPU1）上 8 个 IMPDEF 读全部 UNDEF；vCPU0 的每一个都有 `[hv] EC=0x18 unhandled sysreg cpu0 <编码> rd -> UNDEF vm=0`，
  vCPU1 的 EL2 行被每个 VM 8 条的日志上限挡住。两个核上 ACTLR_EL1 读、写回、再读都正常，读到 `0x0`。读都 UNDEF，所以写回一次也没执行。
- 没有挂起，没有 SError；之后 PSCI SYSTEM_RESET 回到 U-Boot。
- Linux 回归（第 3 次上电）：PASS（`hv-boot-linux.py`，`HV_SEA=1`，hypervisor 0737af13）。VM0、VM1、VM2 都应答，VM2 内存回收与 PMU 采样正常，外部 abort 检查通过；整份日志没有 `unhandled sysreg`、Oops 或 lower-EL exception。5 行 `synchronous external abort` 来自脚本故意触发的步骤，与上一片的真机日志数量相同。

### 已知缺口

1. **FEAT_TIDCP1** 不在本片：EL0 对 IMPDEF 空间的访问是否陷入由实现定义（见上「核对结果」）。
2. 上面标 [记] 的寄存器含义没有对照 A55 / A76 / DSU 的 TRM 原文。
3. 厂商内核如果访问这些寄存器，现在会收到 UNDEF；门禁内核与板上内核实测 0 次陷入（`red/scope.md` 第 4 节）。
4. **兼容性**：guest 内核打开 `ARM_DSU_PMU` 并且设备树里有 DSU PMU 节点时，驱动 probe 读 CLUSTERPM* 会收到 UNDEF；
   在 EL1 自己置 CPUECTLR.SMPEN 的 guest 也一样。门禁内核与板上内核都没打开 `ARM_DSU_PMU`，静态检查里也没有在 EL1 写 CPUECTLR 的代码（`red/scope.md` 第 4 节）。

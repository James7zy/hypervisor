# ARM：调试、采样与 trace 的六个小缺口

- 日期：2026-12-28。基线 develop `1091095b`，行号都是基线的；`A/` = `hypervisor/arch/arm64/`
- 来源：[ID 寄存器只报告 guest 用得了的特性](2026-12-28-id-hidden-features.md)、[vmexit 模型 fuzz](2026-12-28-trap-fuzz.md)、[group 1 关着时到来的时钟](2026-12-28-vtimer-group-off.md) 的已知缺口
- 风险：R2（`MDCR_EL2` 每次装载 vCPU 都写）。时间盒：1 天
- 状态：完成，关卡② MERGE（质量架构师，2026-12-28）。独立审查 PASS，独立测试 PASS，共用门禁与 RK3588 通过
- 提交：`571891dd`（陷入 SPE 与 trace filter）、`ad7ed604`（断点值）、`9b8d62c9`（测试）。变基前依次是 `e4bbebe0`、`7160ed8e`、`91edbcad`，补丁内容相同
- 范围锁定为下表六项，新发现的只记缺口

## 结论

改产品两处，都很小：`MDCR_EL2` 多置两位，断点值不再丢低两位。改测试三处。一项不改（条件不成立的 WFI），因为架构规定它不会陷入。
今天的目标核（A72、A76、A55）上，第 1 项碰不到，第 2 项只影响用上下文断点的 guest 自己。没有一项破坏 VM 之间的内存隔离。

证据等级：**O** = 运行观察到；**H** = 用产品代码在 host 上跑过；**R** = 读源码或架构文档；**I** = 推断。

| # | 缺口与位置 | 谁能触发，代价 | 证据 | KVM / Xvisor | 裁定 |
|---|---|---|---|---|---|
| 1 | `MDCR_EL2` 没有置 TPMS（bit 14）、TTRF（bit 19）：`A/include/arch/sysreg.h:45-46`，用于 `:72` 和 `A/guest/vm.c:356-363` 的两个分支 | 有 SPE 或 TraceFilt 的核上，guest 的 EL1 能读写 PMS*、TRFCR_EL1，值留给同一 pCPU 上的下一个 VM。今天的核都没有这两个特性，代价为零 | 位的语义 R；这些寄存器一旦陷入就得 UNDEF，H：20 次访问全部如此（`proto-base.log` 的 P1） | KVM 6.12 `kvm/debug.c:102-108` 无条件置两位；Xvisor 不写 `MDCR_EL2` | **修**，两个常量 |
| 2 | vdebug 丢掉断点值的 [1:0]：`A/vmexit/vdebug.c:8,48` | guest 的 EL1 用上下文 ID 断点（链接或不链接）。ID 低两位不为 0 时断点不命中，反而对 ID & ~3 命中。只害 guest 自己；Linux 不用这种断点（I） | H：模型改成按架构算后，基线每 10 万步 69 处不符 | KVM `sys_regs.c:633,661` 原样保存；Xvisor 没有找到对应代码 | **修**，断点值不加掩码 |
| 3 | 条件不成立的 AArch32 WFI / WFE 若陷入，会被当成真的等待：`A/vmexit/vmexit.c:166-217`、`A/include/arch/vm.h:82` | 没有人。架构规定条件不成立就不陷入。万一发生：该 vCPU 多等到下一个中断，32 位程序本来就能自己执行 WFI | R：`HCR_EL2.TWI`、`TWE` 的说明 “trapped only if the instruction passes its condition code check”；ESR_EL2 的 WF* 一节 “do not cause an exception”。H：硬造一个，确实会 BLOCKED（P3） | 两者都先查条件再处理 | **接受，不改** |
| 4 | `gfuzz` 不接受 EC 0x18：`tests/svm/cases/gfuzz.c:670` | 测试的缺口。`-cpu max,sve=off,sme=off` 种子 1 第 65 步误报 | O：`stack9/gate/gfuzz-max-nosve.log` | 不适用 | **修测试** |
| 5 | 契约检查不含 `MDCR_EL2`：`tests/host/trap_fuzz_test.c:1534-1546` | 以后改 `MDCR_EL2` 或 ID 白名单时，两边不一致没人发现 | R | 不适用 | **补测试** |
| 6 | `wfi_own_wake` 的 VENG1 条件没有测试：`A/vmexit/vmexit.c:150-157,194` | 只决定让出还是阻塞，两种架构都允许；改坏了费 CPU，不出错 | O：去掉或写反，QEMU 场景全过（vtimer-group-off 缺口 5） | KVM 总是阻塞 | **补测试**，产品不改 |

架构文字取自 Arm 寄存器文档的镜像（arm.jonpalmisc.com，2026-12-28），副本和原型都在 `rk3588-gates/armcpu/arch/`。

## `MDCR_EL2` 逐位

HPMN 以外共 23 个位或字段（位置按 Linux master 的 `sysreg`）。改后的值：没有 PMU 的 VM 是 `0x84E60 | HPMN`，有 PMU 的 VM 是 `0x84E00 | N`，PMUv3p1 起再加 HPMD。

| 位 | 今天 | 裁定 |
|---|---|---|
| TPMCR 5、TPM 6 | 1；有 PMU 的 VM 为 0 | 对 |
| TDA 9、TDOSA 10、TDRA 11 | 1 | 对，vdebug 模拟 |
| **TPMS 14、TTRF 19** | **0** | **改为 1** |
| E2PB 13:12、E2TB 25:24 | 0 | 对：0 时 EL1 访问 PMB*、TRB* 陷入，缓冲区归 EL2 |
| EnSPM 15、EnSTEPOP 50、EBWE 43 | 0 | 对：0 就是陷入或关闭，ID 已隐藏 |
| PMSSE 31:30、PMEE 41:40、MTPME 28 | 0 | 对：0 是关闭，ID 已隐藏 |
| TDCC 27 | 0 | 不加：TDA 已陷入同一批 DCC 寄存器 |
| TDE 8 | 0 | 不加：会把 guest 自己的 BRK 带到 EL2 |
| HPME 7、HLP 26、HPMFZO 29、HPMFZS 36 | 0 | 对：只管 HPMN 以上的计数器。有 PMU 的 VM 拿到全部，别的 VM 碰不到 |
| HPMD 17、HCCD 23 | 有 PMU 的 VM 置 HPMD | 不改，限制已写在 `vm.c:350-355` 的 `shortcut:` |

没有对应特性的核上这两位是 RES0。KVM 不看特性就写，照做。

## 设计

1. **`sysreg.h`**：加 `MDCR_EL2_TPMS`、`MDCR_EL2_TTRF`，并入 `MDCR_EL2_DEBUG_TRAPS`，注释同步。启动、普通 VM、有 PMU 的 VM 三处都用这个常量，一处改动全部覆盖，`vm.c` 不动。陷入之后走现有默认分支，得 UNDEF，不加新代码。
2. **`vdebug.c`**：断点值整个 64 位可写；观察点值仍去掉 [1:0]（它们总是 RES0）。地址断点的 [1:0] 由硬件忽略（QEMU `hw_breakpoint_update` 也是），读回写入值符合“只在某些情况下 RES0”的规则。
3. **`gfuzz.c`**：启动时读一次 `ID_AA64MMFR2_EL1`。IDS（[39:36]）非 0，且指令是 ID 空间（op0=3，op1=0、1、3，CRn=0，CRm 0–7）的 MRS 时，异常的 ESR 必须**恰好等于** EC 0x18、IL=1 加该指令的 ISS，此时 EC 0 也判失败。其余情况不变。
4. **`trap_fuzz_test.c`**：
   - 模型：断点值不去低位。
   - 契约：加 `MDCR_EL2`，上表每个字段一行；会陷入的位先取反，与 `CPTR_EL2` 的写法一致。
   - 数值：`MDCR_EL2_INIT()` 在旧值为 `~0x1F` 和 `~0` 时分别得到 `0x84E60`、`0x84E7F`；`MDCR_EL2_DEBUG_TRAPS == 0x84E00`。数字直接写，不引用产品常量。**这一条不能省**：契约只查“陷入了却仍报告”，查不出“该陷入而没陷入”。
   - 新增定向用例：VENG1、CNTV_CTL 的 ENABLE 与 IMASK、PPI 屏蔽、有没有别的 vCPU 排队，共 32 种组合（实现时每种再跑两遍，两个寄存器的其他位先全 0 后全 1）。没有别人排队就阻塞；有人排队时，只有 VENG1=1、ENABLE=1、IMASK=0、PPI 未屏蔽才阻塞，否则让出。2026-12-28 补：规则后来改为只看 VENG1，64 次里 48 次阻塞、16 次让出（[wfx-exit-jump](2026-12-28-wfx-exit-jump.md)）。
   - 文件头“让出还是阻塞不检查”一句改掉。
5. **`vdebug_test.c:73`**：断点值的预期改为写入值。

没有合适的设计模式要用，都是常量和已有的表。

### 放弃的做法

| 做法 | 理由 |
|---|---|
| 按 ID 字段判断有没有 SPE / TraceFilt 再置位 | 多一个分支，KVM 也不判断 |
| 每个 VM 保存恢复 PMS*、TRFCR | 特性已隐藏，没有 guest 需要 |
| 断点值的掩码按 BCR.BT 选 | guest 先写 BVR 后写 BCR，写 BVR 时 BT 还没定 |
| `guest_cond_pass` 加上 EC 0x01 | 为架构排除的情况加代码。**重新看的条件**：某个目标核的勘误说它会陷入 |
| 删掉 VENG1 条件 | 会改变调度行为，不属于补测试；现在没有坏处 |
| 把 `vcpu_mdcr` 搬进头文件以便 host 测 | 共用一个常量已经够；搬动只为测试 |

### 实现与设计的差别

产品代码与设计一致，只多改了 `vmexit.c` 的一处注释。测试比设计多，都在范围内：

- 契约对有 PMU、没有 PMU 的 VM 各查一次，所以 TPM、TPMCR 也有对应的 ID 字段。
- 新增 `test_debug_values`：10 个断点、观察点值寄存器逐个写入、写控制寄存器、再读回。
- 审查发现 1、2 已并入测试提交：`t_undef` 的表加 TRFCR_EL1；`gfuzz` 里保留的 ID 寄存器若得到异常就失败。

## 验收条件

环境：host 测试在本机，最多 3–4 个线程，`nice`；QEMU 只在 D。

| # | 做什么 | 通过 |
|---|---|---|
| A1 | 新测试跑在基线产品代码上（RED） | `trap_fuzz_test` 失败，恰好三类：启动时的 `MDCR_EL2`、有 PMU 的 VM 的 `MDCR_EL2`、`the debug shadow`；`vdebug_test` 只在断点值处失败 |
| A2 | 新测试跑在修复后（GREEN） | 两个测试 PASS；`trap_fuzz_test` 默认步数，种子 1–3 |
| A3 | 长跑：种子 31–33，各 1000 万步 | 零失败 |
| A4 | `test-qemu-gfuzz GFUZZ_CPU=max,sve=off,sme=off`，种子 1，改前改后各一次 | 改前停在第 65 步；改后 `all steps passed`，没有 `GFUZZ: FAIL` |
| A5 | 同上，种子 2、3；另 `cortex-a76` 种子 1 | 全过。如果 `max` 上出现**别的**失败，保存日志并上报，不得放宽判断 |
| A6 | 下面的变异 | 全部按表杀掉 |
| A7 | 读代码：`vm.c` 两个分支和 `MDCR_EL2_INIT` 都含 `MDCR_EL2_DEBUG_TRAPS` | 是。host 不编译 `vm.c`，只能这样查 |
| A8 | 每个提交单独 `host-test`，构建 qemu_virt 与 rk3588 | rc=0，无告警 |

### 怎样会假通过

- A1、A2：数值若写成 `MDCR_EL2_TRAPS == MDCR_EL2_TRAPS` 一类，永远成立。必须是字面量，且调用前先填反值，证明确实写了。
- A2：契约里某行字段名拼错。现有代码会报 `no such ID field`；某个位没有行会报 `an enable bit with no row`。改表后各故意弄错一次确认。
- A4：没有走到第 65 步那条指令。先在未改的测试上看到同一条失败（`insn 0xd65f03c0d53900c7`、ESR `0x623c40e1`），再看改后。`GFUZZ_STEPS` 不得调小；改了 `gfuzz.c` 的随机数用法，序列会变，A4 就失去对照，所以不得多调用 `rnd()`。
- A4：只写“MRS 也接受 0x18”会放过 ISS 错误的异常。由 G2、G3 管。
- 用例 6：漏设 `queued` 或残留的待处理中断会让所有组合走同一条路。要求两种结果都出现过，且原来的模型核对照常进行。

### 变异

M1–M14 已在原型上跑过，14 个全部被杀（`proto-mut.log`）。测试方对正式代码重跑，并补 G1–G4。

| 变异 | 谁抓到 |
|---|---|
| M1、M2 去掉 TPMS、去掉 TTRF；M3 E2PB 置 3；M6 HPMN 掩码少一位 | 数值 |
| M4、M5 ID 白名单放出 PMSVer、TraceFilt | 现有的 ID 模型，契约也报 `MDCR_EL2.… is 0, yet …`（`proto-contract.log`） |
| M7 断点值仍去掉 bit 0；M8 观察点值不去低位 | 影子模型 |
| M9 去掉 VENG1；M10 写反；M11 总当有唤醒源；M12 不看 PPI 屏蔽；M13 不看 IMASK；M14 总当没有 | 32 种组合的用例 |
| G1 不看 IDS，一律要求 0x18 | `cortex-a76` 上的 `gfuzz`，种子 1，在第 65 步失败，与 `max` 同一步：指令序列相同，A76 的 IDS 是 0 |
| G2 期望的 ISS 错一位（如 Rt） | `max` 上第 65 步失败 |
| G3 恢复成只接受 EC 0 | 同上 |
| G4 保留的 ID 寄存器读出异常（审查发现 2 加的检查） | `cortex-a76` 上失败 |

## 门禁

- `host-test`、`make test`、`test-linux` 两次（可与同批切片共用）；A4、A5 单独跑，**不加进 `make test`**。
- `make test` 里要看的场景：`debug`（断点跨切换仍命中）、`pmu`（PMU 直通没被多出的位挡住）、`undef`、`gfuzz`、`preempt`、`ctxsw`。都不需要改。
- x86 不受影响，`test-x86-stub` 已在 `make test` 内。
- **RK3588**：两个 Linux 到 shell，有 PMU 的 VM 里 `perf` 或 PMU 计数照常。板子只能证明没有回归，A55、A76 没有 SPE 和 TraceFilt，第 1 项的效果看不到；第 2 项也没有现成程序触发。

## 计划

1. **RED**（测试专家）：第 3–5 点的测试改动，跑 A1；在 D 上跑 A4 的“改前”；日志放 `rk3588-gates/armcpu/red/`。用例 6 在基线上就通过，它的 RED 是 M9–M14。
2. **GREEN**（实现者），三个提交，各自通过 host-test：
   - `sysreg.h` 两个常量；
   - `vdebug.c`，连同 `vdebug_test.c:73` 和 `trap_fuzz_test.c` 模型那一行（原预期是错的，不一起改就单独过不了）；
   - 测试提交：契约、数值、32 种组合、`gfuzz.c`。
3. 关卡②：独立测试与审查并行。
4. 文档一次提交：来源 spec 的对应缺口标为已处理；[arm-guest-debug](2026-12-12-arm-guest-debug.md) 的“去掉 RES0 位”注明断点值除外。

## 结果

日志在 `rk3588-gates/armcpu/`，共用门禁和板子的在 `rk3588-gates/stack10/{gate,board}/`。`56026071` 是审查前的测试提交，`91edbcad` 是补上两行之后的；两者的产品代码相同。

| 检查 | 版本 | 结果 |
|---|---|---|
| A1 RED | 新测试，基线产品 | 与预期相同：`trap_fuzz_test` 报 `MDCR_EL2` 三个数值（缺 TPMS、TTRF）和 6 个断点值；`vdebug_test` 只在断点值失败。重复 10 次输出相同（`red/`） |
| A2 GREEN，默认步数 | `91edbcad` | PASS：`trap_fuzz_test` 100432983 次核对，`vdebug_test` 257 项（`arch/final-91edbcad.log`） |
| A3 种子 31–33 各 1000 万步 | `56026071`、`91edbcad` 各一轮 | 零失败，每个种子约 11.2 亿次核对 |
| A4、A5 `gfuzz`，`max,sve=off,sme=off`，种子 1–3 | 改前、改后各一轮，D | 改前：种子 1 停在第 65 步，种子 3 停在第 112 步，种子 2 通过。改后：三个都通过（`green/qemu.sum`） |
| A5 `gfuzz`，`cortex-a76`，种子 1–3 | 改后，D | 通过 |
| A6 host 变异：M1–M14，另加 18 个产品变异、2 个测试表变异、审查的“TRFCR_EL1 读 0” | `91edbcad`；测试方在门禁版本上重跑 | 35 个全部杀掉（`green/mutants.log`、`stack10/gate/mutants-armcpu.log`）。最后一个在 `56026071` 上存活，所以补了那一行 |
| A6 `gfuzz` 变异 G1–G4 | D | 全部杀掉：G1–G3 在第 65 步，G4 在第 34 步 |
| A7 | `56026071` | 审查读代码并看反汇编：启动核、从核、普通 VM、有 PMU 的 VM 都含两位，装载与恢复都写 |
| A8 每个提交 host-test，构建 qemu_virt、rk3588（各含 SMMU 配置）、x86 stub，arch 边界 | 三个提交，变基后又各一次 | rc=0，无告警，各 111 PASS、0 FAIL（`green/builds.sum`、`stack10/gate/{builds.sum,sumH}`） |
| 独立审查 | `56026071` | PASS，3 条 minor：1、2 已改，3 见已知缺口（`review.md`） |
| 共用门禁，与同批两个切片一起，D | `005b78e3` | 第一次就全部 rc=0：`make test`（64 行 `ALL PASS`）、`test-linux` 两次、30 分钟 soak、OP-TEE、x86（SVM、VMX 的 `test-x86`、Linux、DM）；`gfuzz` 在 `max` 上种子 1–3、`cortex-a76` 上种子 1 |
| 测试方长跑：`trap_fuzz_test` 种子 41–43 各 1 亿步 | `005b78e3` | 零失败，每个约 111.6 亿次核对 |
| RK3588，上电一次 | `005b78e3` | 驱动 rc=0；没有停掉的 vCPU。VM0、VM2、有 PMU 的 VM2 读到的 ID 寄存器与上一批逐字相同，`violations 0`；有 PMU 的 VM2 周期计数与采样中断照常 |

M4、M5 由契约和 ID 模型同时报。`TRFCR_EL1` 那一行改变了随机序列，所以 A3 和变异都在 `91edbcad` 上重跑过。

## 不做与已知缺口

- 不改 `tests/svm/cases/debug.c`（别的切片在用）。上下文断点真正命中没有端到端测试：QEMU 只实现链接的一种（BT=3，R）。若要补，应在 `debug.c` 加一段：地址断点链接到 5 号断点，`CONTEXTIDR_EL1` 低两位非 0。值到硬件的路径与地址断点相同，`debug` 场景已覆盖，所以不作为本片条件。 **2026-12-29 已补**链接的一种（[arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md) 第 4 节）；不链接的仍没有。
- 第 1 项没有真机或 QEMU 证据：QEMU 11.1.4 启动时把 PMSVer、TraceFilt 清 0。第一次支持有这两个特性的核（如 Neoverse N1、V1、N2）时，跑一次：guest 读 `PMSCR_EL1`、`TRFCR_EL1` 得 UNDEF。
- `vcpu_mdcr` 本身没有 host 测试，见 A7。
- **`inject_undef` 不认识 FEAT_IDST**（审查发现 3，`A/vmexit/vmexit.c:403`）：它总给 EC 0；有 IDST 的 CPU 上，ID 空间的读应当给 EC 0x18 和该指令的 ISS。今天走不到：op1=0 的读全部模拟；op1=1、3 的不陷入，因为 `HCR_EL2` 的 TID1、TID2、TID5 都是 0（R）。**重新看的条件**：打开 TID1、TID2 或 TID5，并让其中某个寄存器 UNDEF。那时 `gfuzz` 在 `-cpu max` 上会报错。 2026-12-29 复查：结论不变，条件加上 TID4（[arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md) 第 2 节）。

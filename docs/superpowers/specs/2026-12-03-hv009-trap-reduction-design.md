# HV-009：陷入减法（WFE 不陷入、ID 寄存器过滤表）

**状态**：完成（2026-12-03）。关卡① 架构师批准，关卡② 评审结论见下文。
**Linear**：H-114（HV-Extended）。**架构覆盖**：ARM（`arch/arm64`）。AMD 的 intercept 位图与 Intel 的 VMX 控制字段各自在后端票里做，本片不涉及。
**排期决定**（2026-12-03，架构师）：Intel-Core 卡在 `/dev/kvm` 权限上（用户操作），期间按 HV-Extended 的建议顺序（HV-009 → HV-008 → …）取这张票。H-243（vGIC 电平 EOI）的触发条件是“第一个用电平线的 DM 设备”，现在还没有，不取。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口，不顺延。

## 票面三项与本片的取舍

票面验收写的是“排期时补”。开工时盘点了现状（`git grep` 核实），范围锁定如下：

| 票面项 | 现状 | 本片 |
|---|---|---|
| WFI/WFE 策略 | `HCR_EL2.TWI`、`TWE` 都置位。WFI 是调度的让出 / 阻塞点；陷入的 WFE 只把 ELR 加 4 就返回（`handle_wfx`），一次空跑的退出 | **做**：清 `TWE`，WFE 不再陷入。WFI 不变 |
| ID 寄存器过滤表 | `TID3` 陷入 ID 组读，转发物理值；只有 PAuth 用两个 `if` 隐藏。EL2 不保存、不切换的特性（PMU、SPE、TRBE、系统寄存器 trace、SVE、SME、MTE、AMU、MPAM）照原样报告给 guest | **做**：改成一张“隐藏字段”表，把这些特性都报告为未实现 |
| （盘点发现）ID 组的译码 | `handle_sysreg_trap` 不看 Op0，把 Op0=2 的调试寄存器当作 ID 寄存器：`MDCR_EL2` 让调试寄存器陷入，`MDSCR_EL1`（Op0=2、CRn=0、CRm=2、Op2=2）落进 TID3 分支，读到的是 `ID_ISAR2_EL1` 的物理值，写被记成 “TID3: write to ID reg C0_C2_2 dropped”。基线 Linux 门禁里就有这一行 | **做**：TID3 分支只接 Op0=3；Op0=2 的调试寄存器走默认分支（读作 0、写丢弃、记日志），与 `MDCR_EL2` 注释写的语义一致 |
| SMC/PSCI 快路径 | PSCI 经 HVC 进 `vpsci.c`；guest 的 `smc` 被 `TSC` 拦下、回 `NOT_SUPPORTED` | **不做**：PSCI 调用只在启动、热插拔、重启时出现，没有任何测量说明它热；SMC 的去向归 HV-010（SMC 路由与 TEE 共存）。如果 XL-016 性能基线测出 PSCI 路径热，再立票 |

不做：调度器改动（票面就排除了）；HCR 的其他位（`TERR` / RAS 见下文的已知缺口）。

## 1. WFE 不再陷入

`TWE` 陷入的 WFE 在 handler 里只做一件事：ELR 加 4 后返回。这比不陷入更差：
- 每次 WFE 一次完整的退出与恢复；
- 真机上 Linux 的自旋锁（`smp_cond_load_acquire`）靠 WFE 等事件，陷入后等待变成空转，退出次数随锁竞争放大。

清掉 `TWE` 之后，WFE 在 EL1 原地等待。抢占不受影响：`HCR_EL2.IMO/FMO` 置位，物理 IRQ / FIQ 路由到 EL2，按架构是 WFE 的唤醒事件（不受 EL1 的 `PSTATE.I` 屏蔽）。时间片定时器、kick（SGI）和设备中断照样能把 vCPU 拉出来。`xvm2` 的 CPU-stop 场景已经按“WFE 不让出、SYSTEM_OFF 必须 kick RUNNING vCPU”设计，不受影响。

事件寄存器不跨 VM 切换：一个 VM 的 `SEV` 可能让另一个 VM 的 WFE 提前返回。架构允许这种虚假唤醒，等待循环都会重新检查条件；反过来丢掉的唤醒，也会被 guest 的事件流（`CNTKCTL_EL1` 按 vCPU 切换）或 10 ms 时间片兜住。

放弃的方案：KVM 的做法是同一个 pCPU 上还有别的任务时置 `TWE`，陷入后 `kvm_vcpu_on_spin` 定向让出，缓解持锁 vCPU 被抢占的问题。不采用的原因：QEMU 9.2.4 根本不陷入 WFE（`tests/svm/cases/wfe_wait.c`，`docs/debug/m11-c-survivor-freeze.md`），这条让出路径在门禁里不可验证；时间片调度已经保证锁持有者最终会被调度到。代码里用 `shortcut:` 注释写明：真机上同核超分且出现自旋放大时再改成动态 `TWE` 加让出。

QEMU 上的可观测性：QEMU 本来就不陷入 WFE，所以这一改动在 QEMU 上没有行为差异，只能静态验证（`HCR_EL2_GUEST_BASE` 的 `_Static_assert`），真机验证随 XL-007。

## 2. ID 寄存器过滤表

### 原则

一个特性的状态 EL2 不保存、不切换、不模拟，就向 guest 报告为未实现。否则 guest 会去用它，结果有两种：
- 寄存器被陷入、读作 0：Linux 的探测得到一堆无意义的值，每次访问一次退出，并打印 `EC=0x18 unhandled sysreg`。PMU 就是这样（`MDCR_EL2.TPM`）。
- 寄存器不陷入：状态跨 VM 泄漏或互相干扰。系统寄存器 trace（`CPTR_EL2.TTA` 清零）、SPE、TRBE、MPAM 属于这一类。

### 表

> 2026-12-28 补：下面的黑名单已换成白名单 `id_show[]`，没有列出的字段和寄存器读 0，见 [spec](2026-12-28-id-hidden-features.md)。原则不变，下文是当时的设计。

`hypervisor/arch/arm64/vmexit/id_filter.c`：`{ 编码, 要清零的字段掩码 }` 一行一个寄存器，`id_reg_filter(enc, v)` 查表清字段。读物理值仍由 `handle_sysreg_trap` 里的 `FWD_ID` 开关完成（`mrs` 要求编码是立即数，不能查表），读出后统一过一次 `id_reg_filter`。

| 寄存器 | 隐藏的字段 | 原因 |
|---|---|---|
| `ID_AA64PFR0_EL1` | SVE[35:32]、MPAM[43:40]、AMU[47:44] | SVE 被 `CPTR_EL2.TZ` 陷入且无处理；MPAM 分区 ID 不切换（HV-031 之前）；AMU 计数器不切换 |
| `ID_AA64PFR1_EL1` | MTE[11:8]、MPAM_frac[19:16]、SME[27:24] | MTE 标签状态不切换；SME 被 `CPTR_EL2.TSM` 陷入且无处理（2026-12-28 补：SVE、SME 的陷入现在注入 UNDEF，见[spec](2026-12-28-trap-fuzz.md)） |
| `ID_AA64DFR0_EL1` | TraceVer[7:4]、PMUVer[11:8]、PMSVer[35:32]、TraceFilt[43:40]、TraceBuffer[47:44]、BRBE[55:52] | PMU 被 `TPM` 陷入、读作 0；其余寄存器不陷入、不切换 |
| `ID_AA64ISAR1_EL1` | APA[7:4]、API[11:8]、GPA[27:24]、GPI[31:28] | PAuth 密钥不保存（原有，迁入表） |
| `ID_AA64ISAR2_EL1` | GPA3[11:8]、APA3[15:12] | 同上（原有，迁入表） |

这些字段都是无符号字段，0 就是“未实现”。

GoF 对照：这是表驱动（数据表加一个查表函数），没有引入新的间接层。KVM 那种按字段定义“安全值”和上下限的完整清洗体系没有采用：我们只需要“隐藏”这一种操作。

## 基线（改动前的 `make test-linux`）

transcript 里与陷入有关的 `[hv]` 行（三次 Linux 启动合计）：

| 行 | 次数 | 实际寄存器 |
|---|---|---|
| `EC=0x18 unhandled sysreg C9_C14_0 wr` | 3 | `PMUSERENR_EL0`（Linux 见 PMUVer≠0 时在启动时写它） |
| `EC=0x18 unhandled sysreg C1_C0_4 wr` | 3 | `OSLAR_EL1`（Op0=2，调试 OS lock） |
| `EC=0x18 unhandled sysreg C1_C3_4 wr` | 3 | `OSDLR_EL1`（Op0=2） |
| `TID3: write to ID reg C0_C2_2 dropped` | 3 | `MDSCR_EL1`（Op0=2，被误当成 ID 寄存器） |

## 验证

- **host**（`make host-test`）：新的 `id_filter_test` 编译同一份 `id_filter.c`，检查每一行把对应字段清零、其余位不变、不在表里的寄存器原样返回。
- **QEMU**（`make test`）：
  - `traps` 场景加两项：读 `ID_AA64DFR0_EL1`，PMUVer 必须是 0（`cortex-a72` 实现了 PMUv3，物理值不为 0，所以这一项能区分有没有过滤）；读 `MDSCR_EL1` 必须是 0（修复前读到 `ID_ISAR2_EL1` 的非零物理值）；
  - WFE 那一行改写为“原地执行后返回”。
- **真实 Linux**（`make test-linux`）：两个 VM 照常启动到 shell，并对比改动前后 transcript 里 `[hv]` 陷入日志的数量（结果写在下文）。
- **变异**：去掉 PMU 一行，`traps` 场景必须失败。

## 已知缺口（不在本片）

- **RAS 错误记录**：`HCR_EL2.TERR` 未置位，guest 能直接访问 `ERR*` 记录。隐藏 `ID_AA64PFR0.RAS` 会改变 Linux 的 SError 处理路径，要和 `TERR` 一起在真机上决定（随 XL-007 / HV-038）。
- **调试寄存器**：陷入、读作 0、写丢弃（见下文关卡② M1），不跨 VM 泄漏；guest 里的硬件断点与单步因此不可用。要支持就得按 vCPU 切换这些寄存器，等有需求再立票。
  > 已由 [guest 自托管调试](2026-12-12-arm-guest-debug.md) 补上（每个 vCPU 一份影子）。
- **ID 隐藏只约束守规矩的 guest**：恶意 guest 不看 ID 寄存器，照样可以直接访问下面这些寄存器，而它们现在既不陷入也不切换：
  - 系统寄存器 trace（`CPTR_EL2.TTA`）；
  - AMU（`CPTR_EL2.TAM`）；
  - SPE（`MDCR_EL2.TPMS`）；
  - TRBE（`MDCR_EL2.E2TB`）；
  - MPAM（`MPAM2_EL2`）；
  - RAS 错误记录与错误注入（`HCR_EL2.TERR`）。

  其中 trace（`TTA`）、AMU（`TAM`）、RAS 错误记录（`TERR`）三项已在 2026-12-05 置位，陷入后读作 0、写丢弃，见 `2026-12-05-hv038-arm-reg-trap-design.md`。

  > 2026-12-28 补：SPE（`TPMS`）和 `TRFCR_EL1`（`TTRF`）已置位；TRBE 在 `E2TB` 为 0 时就陷入，上面说它不陷入有误。下一段说 A76 有 SPE 也有误：QEMU 11.1.4 的 A76 模型没有。见 [spec](2026-12-28-arm-debug-trace-gaps.md)。

  `ID_AA64DFR1_EL1` 也原样转发。这些特性在 `cortex-a72` 上都不存在，对应的陷入位是 RES0，QEMU 上无从验证；RK3588（A76）至少有 RAS 和 SPE。真机 bring-up（XL-007）时按 CPU 实际实现的特性逐项打开陷入，归 HV-038（EL2 自身加固）一起做。
- **AArch32 的 ID 寄存器**（`ID_DFR0_EL1` 等）原样转发：guest 的 EL1 只能是 AArch64，只有 32 位 EL0 会读到它们。
- **动态 WFE 让出**：见第 1 节。

## 关卡②（R3）评审与裁定

独立审查结论是 changes requested，没有 blocking。

- **M1（major，已修）**：`MDCR_EL2` 原来只在 pCPU0（`cpu_arch_init`）上写，`secondary_main` 不写。
  - 后果：pCPU1–3 上 guest 的调试寄存器和 PMU 都不陷入。QEMU 复位时只设 HPMN，真机上复位值是 UNKNOWN。基线里每种日志正好 3 行、全部来自 cpu0，就是这个原因。
  - 修复：`MDCR_EL2_INIT()` 在每个 pCPU 上写同一个值。HPMN 保留固件 / 复位留下的值（`PMCR_EL0.N`），因为写 0 需要 FEAT_HPMN0。
  - 陷入位改为 KVM 的组合 `TDA|TDOSA|TDRA|TPM|TPMCR`，不再用 `TDE`。`TDE` 会把 guest 自己的 `BRK`（Linux 的 WARN/BUG）也送到 EL2，让 vCPU 被停掉；现在调试寄存器照样陷入，`BRK` 留在 guest 内处理。
- **m1**：已记入上面的已知缺口。
- **m2**：过时的注释已改。
- **m3**：`traps` 场景里的 WFE 一行只是冒烟检查，证明不了 `TWE` 已清。上文已写明 WFE 的改动只能静态验证。
- **m4**：事件寄存器不切换，已补一句说明。
- **m5**：host 测试里的掩码与表相同，只检查查表逻辑。字段位置由审查对照 Linux 的 sysreg 定义人工核对；`cortex-a72` 的 DFR0 常量是唯一的独立校验。

## 结果

- 最终代码上 `make host-test`、`make test`（31 个场景）、`make test-linux` 全部 rc=0。
- 变异：
  - 去掉 Op0 检查：`traps` 场景报 `MDSCR_EL1 BAD`；
  - 表里去掉 PMUVer：`traps` 报 `ID filter PMU BAD`，`id_filter_test` 也失败；
  - 去掉 secondary 上的 `MDCR_EL2_INIT`：`test-linux` 报 `debug traps missing on pCPU [1, 2, 3]`。
- Linux 门禁新增一条断言：每个跑 Linux vCPU 的 pCPU 都必须陷入 guest 启动时对 `OSLAR_EL1` 的写。
- Linux 门禁的陷入日志，改动前 → 改动后（三次 Linux 启动合计）：

| 寄存器 | 改动前 | 改动后 |
|---|---|---|
| `PMUSERENR_EL0`（PMU） | 3，全在 pCPU0 | 0：PMUVer 报告为 0，Linux 不再碰 PMU |
| `MDSCR_EL1` | 3，全在 pCPU0，记成 “TID3: write to ID reg” | 10，pCPU0–3 都有，按调试寄存器记成 `S2_0_C0_C2_2 wr` |
| `OSLAR_EL1`、`OSDLR_EL1` | 各 3，全在 pCPU0 | 各 10，pCPU0–3 都有（读作 0、写丢弃，按设计） |

调试寄存器的陷入次数变多，是因为 M1 修好之后 pCPU1–3 也开始陷入，这是隔离所需的代价：每个 Linux CPU 只在启动时访问几次。
WFE 的退出在 QEMU 上本来就是 0（QEMU 不陷入 WFE），真机上的减少随 XL-007 验证。

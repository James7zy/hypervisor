# ARM：ID 寄存器只报告 guest 用得了的特性

- 日期：2026-12-28。来源：vmexit 模型 fuzz 一片的已知缺口（FPMR、D128、NMI）和审查 finding 2、3
- 风险：R2（每个 ARM guest 都读这些寄存器）。时间盒：1 天
- 状态：已实现，`e21a0f43`（修复）、`b295c7d3`（测试）。独立审查 PASS。共用门禁（`6f611076`，与同批其他切片一起）PASS，RK3588 PASS，关卡② 通过

## 问题

改动前，`id_filter.c` 的 `id_hide[]` 是黑名单：没有列出的字段原样交给 guest。架构每年加字段，漏一个，guest 就看到一个会陷入或只做了一半的特性。
host 模型 `id_absent[]` 与产品表列的是同样的字段，两边都忘的看不出来。

## 依据与证据等级

- **R（读源码）**：Linux 7.4.0 的 `arch/arm64/tools/sysreg`（sha256 `5f482abd…`，56 个编码里有命名的寄存器共 42 个）、`cpufeature.c`、`kvm/sys_regs.c`；Linux 6.12.103；QEMU 11.1.4 `target/arm`。副本在 `rk3588-gates/idhide/arch/src/`。
- **C（计算）**：把 QEMU 各 CPU 模型源码里的 ID 值分别送进现在的过滤器和原型，逐字段比较（`arch/proto/cmp.py`、`cmp.log`）。
- **O（已观察）**：在 D 的 QEMU 11.1.4 上运行过，日志在 `rk3588-gates/idhide/{red,green}/`；共用门禁和 RK3588 的日志在 `rk3588-gates/stack9/{gate,board}/`。
- **I（推断）**：没有运行证据。Arm ARM 原文没有查到，架构语义来自以上源码。

“今天可见”一列（指改动前）：max = QEMU 11.1.4 `-cpu max`；“无” = max、A72、A76、A55 都是 0。RK3588 当时用 QEMU 的 A76/A55 值代替（I），后来在板上读过，见 A8。

## 不一致表：报告了，但 guest 用不了

| 字段 | 今天可见 | 为什么用不了 | Linux 怎么用 | 裁定 |
|---|---|---|---|---|
| PFR2.FPMR[35:32] | max | `HCRX_EL2.EnFPM`=0，FPMR 陷入得 UNDEF（R） | 6.12.103 `fpsimd.c:413` 恢复 FP 状态时写 FPMR。**改动前 VM0、VM1 都在 `task_fpsimd_load` 收到 UNDEF 后 panic；改动后都到 shell（O）** | 隐藏；**本片最重的一项** |
| FPFR0 整个 | max | FP8 指令要 FPMR；EnFPM=0 时在 EL1 得 UNDEF（R） | 报 `HWCAP2_F8*`，用户程序得 SIGILL（R+I） | 隐藏 |
| ISAR2.SYSREG_128、SYSINSTR_128；MMFR3.D128、D128_2 | 无 | `D128En`、`EnIDCP128`=0，MRRS/MSRR/SYSP 得 UNDEF（R） | `cpufeature.c` 不用 | 隐藏 |
| PFR1.NMI[39:36] | max | 不陷入，但 vGIC 没有 NMI，注入异常不置 ALLINT（R） | 6.12、7.4 的 `cpufeature.c` 都不用；KVM 隐藏 | 隐藏 |
| PFR1.DF2 | 无 | 要 SCTLR2_EL1（已隐藏）和 `HCRX_EL2.TMEA` | KVM 6.12 隐藏 | 隐藏 |
| PFR1.MTEX、MTE_frac；PFR2.MTE* | max（MTE_frac 无） | MTE 已隐藏 | KVM 无 MTE 时隐藏 | 隐藏 |
| PFR1.CSV2_frac | 无 | 值 2 提供 SCXTNUM，会陷入 | 不用 | 隐藏，去掉原 `shortcut:` |
| PFR2.GCIE、UINJ | 无 | 没有虚拟 GICv5；UINJ 没有核实 | 7.4 用 GCIE 选中断驱动 | 隐藏 |
| ZFR0、SMFR0 整个 | max（开着 sve/sme 时）；A710、Neoverse N2/V1 的 ZFR0 | SVE/SME 已隐藏 | 原始 6.12 只看 ZFR0 就报 SVE2 等 HWCAP；6.12.103 才加了 `has_sve_feature`（R） | 隐藏 |
| MMFR4.ASID2 | max | 要 TCR2_EL1.A2，TCR2 已隐藏 | `cpufeature.c` 不用 | 隐藏 |
| MMFR1.HAFDBS ≥ 3（HAFT、HDBSS） | 无 | HAFT 要 TCR2_EL1.HAFT | 7.4 据此认为表项 AF 由硬件置位，实际没开；源码注明软件无法补（R） | 上限 2 |
| MMFR2.VARange 2（LVA3） | 无 | 要 D128 页表（I） | 非 0 即按 52 位处理（I） | 上限 1 |
| DFR0.DebugVer 11（v8p9）；ID_DFR0.CopDbg、CopSDbg 11 | 无 | MDSELR_EL1 读 0、写丢弃，第 16 个以后的断点选不到 | KVM 对 DebugVer、CopDbg 上限 v8p8 | 上限 10；CopSDbg 与 CopDbg 应同值，一起限（I） |
| MMFR0.PARange 7（56 位） | 无 | 要 D128（I） | 6.12 的 `tcr_compute_pa_size` 自己截到 48/52 位，其他 guest 可能写保留的 IPS | 上限 6 |
| DFR0.PMUVer ≥ 9，**透传 PMU 的 VM** | 无 | FGT2 写 0，PMUACR、PMZR 陷入得 UNDEF | 7.4 `arm_pmuv3.c:802` 见 v3p9 就写 PMUACR（R） | 上限 8；0xF（IMP DEF，不是 PMUv3）读 0 |
| DFR0.PMSS、SEBEP、ExtTrcBuff、MTPMU；DFR1 整个 | 无 | PMU、SPMU、trace 都不给；`MTPME`=0 | KVM 都读 0 | 隐藏 |
| ISAR2.PAC_frac；ISAR3.PACM；MMFR3.Spec_FPACC | 仅 Spec_FPACC：max | PAuth 已隐藏 | — | 隐藏 |
| ISAR3.CPA、TLBIW、OCCMO | 无 | CPA2 要 SCTLR2；TLBIW 是 stage 2；OCCMO 没有核实 | KVM 不报告 | 隐藏 |
| ISAR0[27:24]（原 TME） | 无 | `HCR_EL2.TME`=0，TSTART 落到 EC default，停住 vCPU（I） | 已移除 | 隐藏 |
| MMFR4.SRMASK、PoPS，MMFR3/MMFR4 其余 | max：MEC、S2PIE | 陷入，或只属于 EL2/EL3 | KVM 只留 NV_frac | 整个读 0 |
| ID_DFR0（AArch32）.PerfMon、CopTrc、MMapTrc、TraceFilt | PerfMon、MMapTrc：**A72、A76、A55、max** | 64 位一侧已隐藏 PMU 和 trace，32 位一侧漏了 | PMU 驱动只看 64 位字段；KVM 无 PMU 时清 PerfMon | 隐藏；透传 PMU 的 VM 见 PerfMon，上限 8 |
| ID_PFR0（AArch32）.CSV2 2、AMU | CSV2：max；AMU：A710、N2、V1 | 同 64 位一侧 | — | CSV2 上限 1，AMU 隐藏 |
| AFR0/1、ID_AFR0、ID_DFR1 | ID_DFR1.HPMN0：max | IMP DEF，或只属于 EL2 | KVM 隐藏 | 整个读 0 |

**看过，不算不一致**：

- RAS（含 v2）：ERR* 陷入读 0，ERRIDR.NUM=0，与“没有记录”一致；`regtrap` 依赖 RAS 可见。
- MOPS：MSCEn=1。WFxT：上一片已修。ECV：CNTHCTL_EL2=3，自同步计数器不陷入。XS、CMOW：HCRX 对应位 0 就是不陷入。
- 描述 EL2 能力的字段（EL2、SEL2、VH、HCX、FGT、FWB、EVT、XNX、TGRAN*_2、VMIDBits）：EL1 用不上也用不错，KVM 也报告，保持不变。NV、RME、RNDR_trap、HPMN0：KVM 读 0，跟随。
- PARange 大于 39 位 IPA：越界地址得到 stage-2 fault，与没有内存一致。

**反方向（能用却没报告），只记录**：PRFMSLC、PCDPHINT、nTLBPA（提示或描述，今天的目标都是 0）；PMU、PAuth、TCR2、S1PIE、S1POE、FPMR 要先保存切换。

## 设计

`id_hide[]` 换成白名单，不留两张表：

1. `id_show[] = { enc, show }`：guest 可见的位。**不在表里的寄存器、不在 `show` 里的位都读 0。**
2. `id_most[] = { enc, lsb, most }`：可见但有上限的字段，合并现有三处 `count_cap` 调用。
3. `u64 id_reg_filter(u32 enc, u64 v, bool pmu)`：`pmu` 时加上 DFR0.PMUVer 和 ID_DFR0.PerfMon，上限 8，0xF 读 0（`vm_arch_pmu_ok` 本来就拒绝 0xF）。`vmexit.c` 里原来的 PMU 规则已删，规则只在一处。

准入规则（写进表头注释）：字段的全部寄存器和指令 guest 能直接用、或 EL2 模拟正确，并且跨 VM 的状态已切换，才进 `show`。默认与 KVM 一致；例外只有 CMOW、CCIDX、ID_PFR0.RAS、ID_PFR2.RAS_frac、ID_ISAR5.VCMA，现在就可见且可用。

`show` 的内容（字段名同 Linux `sysreg`）：

| 寄存器 | 可见字段 | 上限 |
|---|---|---|
| ID_AA64PFR0 | EL0–EL3 FP AdvSIMD GIC RAS SEL2 DIT CSV2 CSV3 | CSV2 1 |
| ID_AA64PFR1 | BT SSBS RAS_frac | |
| ID_AA64DFR0 | DebugVer BRPs WRPs CTX_CMPs DoubleLock（+PMUVer） | 10、5、3、5（8） |
| ID_AA64ISAR0 | 除 [3:0]、[27:24] 外全部 | |
| ID_AA64ISAR1 | 除 APA API GPA GPI LS64 外全部 | |
| ID_AA64ISAR2 | WFxT RPRES MOPS BC CLRBHB RPRFM CSSC LUT ATS1A | |
| ID_AA64ISAR3 | FAMINMAX LSFE LSUI FPRCVT | |
| ID_AA64MMFR0 | 除 [55:48] 外全部 | PARange 6 |
| ID_AA64MMFR1 | 除 LO、nTLBPA 外全部 | HAFDBS 2 |
| ID_AA64MMFR2 | 除 NV、[47:44] 外全部 | VARange 1 |
| ID_PFR0 | 除 AMU 外的低 32 位 | CSV2 1 |
| ID_DFR0 | CopDbg CopSDbg MMapDbg（+PerfMon） | 10、10（8） |
| ID_PFR1、ID_MMFR0–4、ID_ISAR0–6、MVFR0–2、ID_PFR2、ID_MMFR5.ETS | 已命名的字段 | |
| 其余 | 无 | |

注意**有符号字段**：FP、AdvSIMD、TGRAN4、TGRAN64、DoubleLock 的 0 表示“有”，0xF 表示“没有”，所以必须留在 `show`。隐藏的 MTPMU、E2H0 也有符号，在这里读 0 无害（前者 PMU 由 PMUVer 决定，后者只属于 EL2）。

`FWD_ID` 列表不动：读出后过滤成 0，不会多打 “unknown ID reg” 日志。同时改 `sysreg.h` 两处注释：HCRX（FPMR 和 D128 已隐藏）和 FGT（FGT2 的 `shortcut:` 已解除，只剩 ERXGSR 读 0）；以及 `id_filter.h`、`id_filter.c` 的表头。

白名单只挡得住**新字段**。已显示的字段出现新值时照样到 guest（HAFDBS 3、DebugVer 11 就是这样来的），要靠 `id_most[]`；加新目标核时须对照一遍。

设计模式：沿用现有查表过滤，不新增结构。

**未选**：继续加长 `id_hide[]`（行数相近，但下一个新字段仍会漏）；保存并打开 FPMR（没有 guest 需要）；像 KVM 那样按字段安全值合并多核（异构不在范围）；每 VM 缓存一份过滤后的值（读得少）；把 EL2 类字段也清零（没有修正任何行为，只改启动日志）。

## 对现有 guest 的影响（C）

| CPU | 64 位寄存器 | AArch32 寄存器 |
|---|---|---|
| cortex-a72（默认门禁） | **无变化** | ID_DFR0：PerfMon 3→0，MMapTrc 1→0 |
| cortex-a76、cortex-a55（RK3588，I） | **无变化** | ID_DFR0：PerfMon 4→0，MMapTrc 1→0 |
| max,sve=off,sme=off | FPMR、FPFR0、NMI、MTEX、PFR2.MTE*、RNDR_trap、HPMN0、NV、MEC、S2PIE、Spec_FPACC、ASID2 → 0 | 另有 CSV2 2→1、HPMN0 1→0 |
| max | 再加 ZFR0、SMFR0 → 0 | 同上 |

没有一个 CPU 失去 guest 现在能用的特性。A72/A76/A55 上 Linux 的 HWCAP 应当不变；A72、A76 在 QEMU 上已观察到逐字相同（O）。

## 验收条件

测试与产品的表必须来自不同来源：测试专家自己从 `sysreg`（以上 sha256）生成**逐字段**清单，不看 `id_show[]`；产品是**逐寄存器掩码**。清单放 `tests/host/id_fields.h`，每行 `crm op2 lsb width 名称 裁定`，裁定只有 SHOW、HIDE、MOST n、PMU n，按上面的不一致表和可见字段表填写，写明来源；只取名称和位置，不复制 GPL 文件。`id_filter_test` 和 `trap_fuzz_test` 共用它，`id_absent[]`、`id_most[]`、`id_known[]` 删掉。

| # | 条件 | 怎样会假通过 | 防法 |
|---|---|---|---|
| A1 | 对 CRm 1–7、op2 0–7 全部 56 个编码：SHOW 原样，HIDE 为 0，MOST 取较小值，**清单没有的位为 0**；输入用全 1、全 0、每个字段单独取 0–15 | 清单少一行，正好产品也漏 | 清单没有的位要求为 0，漏行只会让测试更严；另断言行数和每个寄存器的行不重叠 |
| A2 | 控制位契约：执行产品的 `HCRX_EL2_INIT()`、`FGT_EL2_INIT()`（用 `trap_fuzz_asm.h` 的寄存器表），对下表每个读回为 0 的控制位，过滤全 1 后对应字段小于门槛 | 只写了几个位；宏因 ID 位为 0 没执行，读到的是初值 | 逐一列出 `sysreg` 中 HCRX 的 `*En`/`En*` 位和 HFG* 的全部 `n*` 位，不认识的位要写原因；先把寄存器填全 1，再断言已被改写；HCRX 必须**恰好**等于 MSCEn，多开一位也算错 |
| A3 | 透传 PMU 的 VM：PMUVer、PerfMon 为 min(原值, 8)；其他 VM 为 0；PMUVer 9 时读到 8 | `pmu` 恒真或恒假 | 两种 VM 都断言，版本 0–15 全试，含 0xF |
| A4 | `trap_fuzz_test` 三个种子通过，ID 命中数不低于改动前 | 随机值太少命中高位 | 打印并断言命中数 |
| A5 | QEMU `mops` 用例（`-cpu max,sve=off,sme=off`）：guest 读 PFR2、FPFR0、MMFR3、MMFR4 都是 0，PFR1.NMI 是 0，MOPS 仍可见可用；改动前这行 FAIL | QEMU 本来就报 0（9.2.4 没有 FPMR） | RED 必须在 D 的 11.1.4 上看到 FAIL；日志记录版本 |
| A6 | Linux guest 在 `-cpu max,sve=off,sme=off` 上到 shell（一次性证据，不进门禁）。先在 base 上跑，记录是否因 FPMR 崩溃 | base 本来就能起，说明表里 FPMR 一行的推断错 | 两次都留日志；base 不崩就改表，不改裁定 |
| A7 | A72、A76、RK3588：改动前后 `/proc/cpuinfo` 的 Features 和 `CPU features: detected` 行逐字相同 | 只比较了行数 | 对原文做 diff |

A2 的对应（控制位 → 字段须小于）：

- HCRX：EnALS → LS64 1；TCR2En → TCRX 1；SCTLR2En → SCTLRX 1；D128En → SYSREG_128 1、D128 1；EnIDCP128 → SYSINSTR_128 1；TMEA → DF2 1；GCSEn → GCS 1；EnFPM → FPMR 1、FPFR0 全 0；PACMEn → PACM 1；SRMASKEn → SRMASK 1；SMPME → SME 1；EnSNERR、EnSDERR → SNERR、ANERR、SDERR、ADERR 1。MSCEn 必须为 1，MOPS 可见。
- HFG*：nAMAIR2、nMAIR2 → AIE；nS2POR → S2POE；nPOR* → S1POE；nPIR* → S1PIE；nRCWMASK、nRCWSMASK → THE；nTPIDR2、nSMPRI → SME；nGCS* → GCS；nACCDATA → LS64；nBRB* → BRBE；nPMSNEVFR、nPMBMAR、nPMSDSFR → PMSVer；以上都是 1。
- HFG*2：nPFAR → PFAR 1；n\*MASK、n\*ALIAS → SRMASK 1；nDCCIVAPS → PoPS 1；nMDSELR → DebugVer 11；nMDSTEPOP → DFR2.STEP 1；nPMUACR、nPMZR → PMUVer 9（PMU VM）；nPMICNTR、nPMICFILTR → PMICNTR 1；nPMSSCR、nPMSSDATA → PMSS 1；nPMECR、nPMIAR → SEBEP、EBEP 1；nSPM* → SPMU 1；nTRCITECR → ITE 1；nTRBMPAM → TraceBuffer 1。nERXGSR 例外：陷入读 0，正确。
- `CPTR_EL2_INIT` 的陷入位：TZ → SVE、ZFR0；TSM → SME、SMFR0；TTA → TraceVer、ID_DFR0.CopTrc；TAM → 两个 AMU。`HCR_EL2_GUEST_BASE` 中为 0 的位：APK、API → 全部 PAuth 字段；EnSCXT → 两个 CSV2 小于 2、CSV2_frac 小于 2；ATA → MTE。HCRX 的 TCR2En 另管 HAFDBS 小于 3，D128En 另管 PARange 小于 7、VARange 小于 2。

契约**不覆盖**：`vm.c` 后加的 HCR 位（TERR、TLOR、FWB）、MDCR_EL2、没有使能位的特性（如 UINJ）。这些字段的裁定只有一个来源，就是本 spec；spec 判错，产品和清单会一起错。

> 后来补：契约已包含 `MDCR_EL2`，见 [调试、采样与 trace 的小缺口](2026-12-28-arm-debug-trace-gaps.md)。

**变异**（每个都必须被 A1–A5 之一发现）：`show` 加回 FPMR、NMI、SYSREG_128、ASID2 各一；表外寄存器改为原样返回；FP 或 TGRAN4 从 `show` 去掉；MOPS 从 `show` 去掉；去掉 HAFDBS、VARange、DebugVer、PMUVer 各上限；上限差 1；`pmu` 取反；PerfMon 不看 `pmu`；AArch32 PFR0.CSV2 上限去掉。

### A8：RK3588 上 guest 读到的真实值

在 **EL1** 读（裸机 guest 或内核模块）；Linux 用户态的 `mrs` 由内核再过滤一次，不算。A55、A76 各读一次，日志同时记 MIDR_EL1，证明读的是哪种核。

期望值由产品的 `id_reg_filter` 从 QEMU 11.1.4 的 A55、A76 模型值算出（`arch/proto/board.py`），GIC 字段按有 GICv3 系统寄存器接口取 1（I）。没有 PMU 透传的 VM：

| 寄存器 | 编码 S3_0_C0_ | A55 | A76 |
|---|---|---|---|
| ID_AA64PFR0_EL1 | C4_0 | `0x0000000011112222` | `0x1100000011111112` |
| ID_AA64PFR1_EL1 | C4_1 | `0x10` | `0x10` |
| ID_AA64DFR0_EL1 | C5_0 | `0x10305008` | `0x10305008` |
| ID_AA64ISAR0_EL1 | C6_0 | `0x0000100010211120` | `0x0000100010211120` |
| ID_AA64ISAR1_EL1 | C6_1 | `0x100001` | `0x100001` |
| ID_AA64MMFR0_EL1 | C7_0 | `0x101122` | `0x101122` |
| ID_AA64MMFR1_EL1 | C7_1 | `0x10202122`（硬件 `0x10212122`，LO 隐藏） | 同左 |
| ID_AA64MMFR2_EL1 | C7_2 | `0x1011` | `0x1011` |
| ID_DFR0_EL1 | C1_2 | `0x88`（硬件 `0x04010088`） | 同左 |
| ID_PFR0_EL1 | C1_0 | `0x10000131`（按板上值更正，见下） | `0x10010131` |
| PFR2、ZFR0、SMFR0、FPFR0、DFR1、AFR0、AFR1、ISAR2、ISAR3、MMFR3、MMFR4、ID_AFR0、ID_DFR1 | C4_2、4、5、7，C5_1、4、5，C6_2、3，C7_3、4，C1_3，C3_5 | 0 | 0 |

有 PMU 透传的 VM 只差两处：ID_AA64DFR0 `0x10305408`，ID_DFR0 `0x04000088`。

判定分两类：

- **必须成立，否则不合入**：按可见字段表应隐藏的位为 0；PMUVer、PerfMon 随 VM 的配置变化；有上限的字段不超过上限。
- **不同则记录，不算失败**：可见字段的值与上表不同，说明真实的核与模型不同（板上 A76 是 r4p0，模型是 r4p1；例如 CSV2、CSV3）。写下真实值，并重新核对这个字段是否可用。

只看隐藏位为 0 会假通过：硬件本来就是 0。能证明过滤器在板上生效的是三个硬件非 0 的字段：MMFR1.LO、DFR0.PMUVer、ID_DFR0.PerfMon；要在 guest 里看到前者为 0，后两者随 PMU 配置变化。

结果（O，`stack9/board/a8.txt`，对照改动前的 `a8-base.txt`）：A55（MIDR `0x412fd050`）、A76（`0x414fd0b0`）、A76 加 PMU 透传各读一次，每次两个 vCPU 的值相同。

- 必须成立的一类：改动后违反 0 处，改动前 5 处，都在 ID_DFR0（PerfMon、MMapTrc）。改动前后只有 ID_DFR0 不同。
- 表里的值除一处外都相同。不同的是 A55 的 ID_PFR0.CSV2：板上读 0，模型给 1，改动前也是 0，所以是硬件的值，不是过滤器清掉的；上表已更正。0 表示“没有声明”，guest 不会因此多用任何东西。
- 表外还有一处与模型不同：A55 的 ID_PFR2（C3_4）是 `0x10`，模型是 `0x11`，即 CSV3 为 0，同样改动前就如此。

## 结果

| 检查 | 结果 |
|---|---|
| RED，`id_filter_test`、`trap_fuzz_test` | 失败，分别 198、453 行 FAIL；重复 10 次输出相同 |
| RED，`mops`（D，11.1.4） | rc=2；修复后 rc=0，新增 5 行都是 PASS |
| A6，`-cpu max,sve=off,sme=off` | 改动前两个 VM 的 Linux 都 panic；改动后都到 shell。返工前的版本和 `6f611076` 各跑一次。`6f611076` 上另跑了 max、A72、A76，两个 VM 都到 shell |
| A7，QEMU A72、A76 | Features 与 `CPU features` 行改动前后逐字相同（同样是返工前的版本） |
| host-test、构建（qemu_virt、rk3588、x86-svm、x86-vmx）、arch 边界，两个提交各一次 | rc=0，无告警 |
| `id_filter_test`、`trap_fuzz_test` | 37897 次断言通过；种子 1–3 约 9943 万次核对通过 |
| 变异 | 80 个杀掉 79 个。活下来的是“清单和产品同时显示 UINJ”：它没有使能位，契约看不到 |
| 独立审查 | PASS，5 条 minor，都已改：契约加入 CPTR、HCR，HCRX 改为恰好等于；CopSDbg 上限；PARange 上限；两处注释 |
| `make test`（D），单片 | ALL PASS，返工前的版本；返工后单片只重跑了 `mops`，全量由下一行补 |
| 共用门禁（`6f611076`，D） | `make test`、`test-linux` 两次、30 分钟 soak、OP-TEE、x86（SVM、VMX 的 `test-x86`、Linux、DM）都是 rc=0；host-test 每个提交 111 PASS、0 FAIL；`trap_fuzz_test` 种子 21–23 各 1 亿步通过 |
| `gfuzz`，`-cpu max` | ALL PASS |
| `gfuzz`，`-cpu max,sve=off,sme=off`（门禁外加跑） | **FAIL，改动前（`d9d94e83`）后相同**：种子 1 第 65 步。是 `gfuzz.c` 的缺口，见“已知缺口” |
| RK3588 | 改动后、改动前各一个上电周期，driver 都是 rc=0。A7：Features 逐字相同；每个 VM 的 `CPU features` 启动块在改动前的日志里都有相同的一份。A8：见上 |

实现后追加的裁定：CopDbg、CopSDbg 上限 10；PMUVer、PerfMon 的 0xF 读 0；PARange 上限 6；契约包括 CPTR_EL2 和 HCR_EL2 的常量。设计架构师都同意。

## 门禁

`host-test`；`make test`；`test-linux` 两次；RK3588 两个 Linux 到 shell，加 A7、A8；`gfuzz` 在 `-cpu max` 上短跑一次。x86 不受影响，只要求 `test-x86-stub`（已在 `make test` 内）。

## 不做与已知缺口

- **`gfuzz.c` 不认识 FEAT_IDST**（测试的缺口，不是 hypervisor 的）。有 IDST 的 CPU 上，读 ID 空间（op0=3，op1=0、1、3，CRn=0，CRm 0–7）里不存在的寄存器，同步异常的 EC 是 0x18 而不是 0（QEMU `translate-a64.c` 的 `gen_sysreg_undef`，R）。`gfuzz.c` 对 MRS 只接受 EC 0。
  - 现场：`mrs x7, SMIDR_EL1`（S3_1_C0_C0_6），`sme=off`，guest 的 ESR 是 `0x623c40e1`。
  - EL2 没有参与：`HCR_EL2.TID1` 是 0，这次读不陷入，日志里没有对应的 sysreg 行；`inject_undef` 只写 EC 0，写不出这个值。所以 EL2 既没有给值，也没有注入 UNDEF，异常是 CPU 直接送到 EL1 的，与真机行为一致（I）。
  - 反方向也没有问题（R）：CRm 1–7 的 TID3 组读都给值，不会走到 `inject_undef`，guest 不会在这里看到本该是 0x18 的 EC 0。
  - 修法：K_MRS 且编码在 ID 空间时也接受 EC 0x18，并核对 ISS 与该指令一致。`make test` 用 A72，碰不到；下次改 `gfuzz.c` 时一起做，在此之前不要把这个 CPU 配置加进门禁。
  > 已由 [调试、采样与 trace 的小缺口](2026-12-28-arm-debug-trace-gaps.md) 修：要求 ESR 与该指令完全一致。
- 异构核、迁移：每个 pCPU 各报各的，不变。
- 没有 AArch32 的 CPU 上，AArch32 ID 寄存器是 UNKNOWN，仍转发；Linux 只在支持 32 位 EL0 时读。KVM 读 0。换这样的板子时再处理。
- **SPE 与 TraceFilt 的寄存器不陷入也不切换**（早已存在，审查重提；[HV-038 spec](2026-12-05-hv038-arm-reg-trap-design.md) 已记为未陷入项）。`MDCR_EL2` 没有置 TPMS（bit 14）和 TTRF（bit 19）。ID 字段已隐藏，守规矩的 guest 不会用；不守规矩的 guest 可以读写 PMS*（如 PMSCR_EL1）和 TRFCR_EL1，值会留给同一 pCPU 上的下一个 VM。KVM 无条件置这两位（6.12 `kvm/debug.c`）。
  - **哪些核**（按 QEMU 11.1.4 模型的 ID 值）：SPE 有 Neoverse N1、V1、N2 和 Cortex-A78AE；TraceFilt 有 Neoverse V1、N2 和 Cortex-A710。A53、A55、A57、A72、A76 都没有；QEMU 启动时把两个字段清 0。
  - **后果有限（I）**：E2PB、E2TB 是 0，缓冲区寄存器 PMB*、TRB* 仍陷入，trace 寄存器由 TTA 陷入，所以采不到数据，只剩几个寄存器的内容跨 VM 可见。
  - **裁定：不作为下一片。** 今天的目标核都碰不到，也没有能跑的验证环境。第一次支持上述任一种核之前必须做：两个常量加进 `MDCR_EL2_TRAPS` 和透传 PMU 的分支，契约加 MDCR 两行，改动很小。
  > 已由 [调试、采样与 trace 的小缺口](2026-12-28-arm-debug-trace-gaps.md) 提前补上：两位都置，访问得到 UNDEF。还缺在有这两个特性的核上的证据。
- AMAIR_EL1 不切换是 [ADR-0019](../../adr/0019-two-layer-state-division.md) 的已知缺口；AFSR0_EL1、AFSR1_EL1 同样不切换，原先没有记录。QEMU 里三者恒为 0；A55、A76 上有没有可写的位没有核实。
  > 2026-12-30 板上实测：RK3588 的 A55 r2p0、A76 r4p0 上三者写什么都读回 0，两个 VM 轮流运行也读不到对方的值（[EL1 切换测试](2026-12-30-el1-switch-test.md)）。其他核没有测。

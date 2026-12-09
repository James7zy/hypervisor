# 切片报告：guest 的 FEAT_MOPS 需要 HCRX_EL2.MSCEn

> 2026-12-09。来源：Jira HV-289（FWB 一片验收时发现的缺陷，无路线图编号）。
> 设计见 [spec](../superpowers/specs/2026-12-09-arm-hcrx-mops.md)，用法与排查见 [devlog](../devlog/2026-12-09-arm-hcrx-mops.md)。
> 上一片：[Stage-2 强制写回](2026-12-09-arm-s2-fwb.md)。

## 选题（架构师裁定）

FWB 一片要在 `-cpu max` 上跑 Linux 门禁取证，结果两个 guest 都在 `/init` 处 SIGILL。在基线 develop `51f1f312` 上复现，与 FWB 无关：
guest 从 ID 寄存器看到 FEAT_MOPS，静态 glibc 的 busybox 选用 MOPS 版 memcpy，而 hypervisor 从不写 `HCRX_EL2`，MSCEn 为 0，
这些指令在 EL0 UNDEFINED。今天的目标核（cortex-a72、RK3588 的 A76/A55）都没有 MOPS，但 Armv8.8 起的核都有，属于 ARM 正确性缺陷，
当即单开一片修，并立 Jira HV-289。

## 提交

| commit | 内容 |
|---|---|
| `acadf25` | `[arch_virt][fix] cpu`：`sysreg.h` 的 `HCRX_EL2_INIT()`（有 FEAT_HCX 时完整写 `MSCEn`），`cpu_arch_init` 与 `secondary_main` 各调一次；MCE2 的 `ponytail:` |
| `68f3687` | `[tests][test] cpu`：SVM 场景 `mops`（EL1 执行 CPYF 与 SET 三段式），`make test-qemu-mops` 在 `-cpu max` 上跑，进 `make test`（44 个 QEMU 场景） |
| 文档提交 | spec、本报告、devlog、`current-architecture.md`、`CLAUDE.md`（场景数） |

## 验证

门禁在 head `0534b852` 上逐个串行运行；之后 fix 提交只加了一段注释（`ponytail:`），重建后反汇编逐字相同，在最终 head `68f3687b`
上重跑 `make host-test` 与 `make test-qemu-mops`，均 rc=0。

| gate | 结果 |
|---|---|
| `make host-test` | rc=0 |
| `make test` | rc=0，51 组 `ALL PASS`（含 `test-qemu-mops`） |
| `make test-linux` | rc=0，`Linux XVM PASS` |
| `make test-x86`（SVM） | rc=0，11 个场景 PASS |
| `make X86=vmx test-x86`（KVM） | rc=0，11 个场景 PASS |
| `make test-linux LINUX_QEMU_ARGS="… -cpu max,sve=off,sme=off"` | rc=0，`Linux XVM PASS`；guest 报告 MOPS，hypervisor 报告 FEAT_S2FWB，无 `el0_undef` |

对照与变异：
- 基线 `51f1f312` 上同一条 `-cpu max` Linux 门禁失败（两个 guest `/init` SIGILL，`el0_undef`）。
- 去掉两处 `HCRX_EL2_INIT()`：`test-qemu-mops` 失败（guest 进未安装的向量，`s2 fault ipa=0x200`）。

附带：`-cpu max` 上的 Linux 门禁同时开着 FWB，DM 经 `HC_VM_MEM_REGION` 映射 VM2、Service VM 的 io_req 页都走 FWB 格式，补上了
[FWB 一片](2026-12-09-arm-s2-fwb.md)记为未测的两条运行时路径（作为一次性证据，不在门禁里）。

教训：Linux 门禁的 `LINUX_GATE_ENV` 会覆盖环境变量 `QEMU_EXTRA_ARGS`，换 CPU 要改 make 变量 `LINUX_QEMU_ARGS`。本片与 FWB 一片之间有两次
以为在 `-cpu max`、实为 cortex-a72 的 Linux 运行，证据文件里已标为无效；判断是否真的换了 CPU，看 guest 日志里的 CPU 特性行。

时间盒：半个工作日，当天完成，未超。度量：关卡② 一轮（changes requested 只涉及 spec 与注释，代码未改）。

## 架构师评审（关卡②）

独立评审（只读 subagent，REVIEW.md，R2）：编码（`HCRX_EL2` = S3_4_C1_C2_2、MSCEn bit 11、`ID_AA64MMFR1_EL1.HCX[43:40]`）与 Linux、QEMU 一致；
两条 pCPU 初始化路径都写；首次进入 guest 的 `eret` 是上下文同步，不需要额外 `isb`；MOPS 打到模拟 MMIO 时 ISV=0，`insn_decode` 拒绝、
vCPU 停住，失败封闭；MOPS 序列被打断后，通用寄存器与 NZCV 都在上下文切换里保存。changes requested：
1. major：spec 对不置 MCE2 的理由写反了（KVM 置 MCE2 并在 EL2 处理选项不一致异常）→ 改为“vCPU 不迁移”的真实理由与触发条件，加 `ponytail:`。
2. minor：“其余位对应的特性都被隐藏或不存在”不准（`-cpu max` 有 FEAT_NMI、FEAT_CMOW，0 即不陷入）→ 注释与 spec 改正。
3. minor：门禁没覆盖副核那处写入 → 记为已知缺口。
4. minor：无参函数式宏（ACRN C-PP-02）→ 保持，与同文件 `MDCR_EL2_INIT()` 一致。
5. info：真机 EL3 须置 `SCR_EL3.HXEn` → 记入 spec「不做」。

## 已知缺口

- 副核的 `HCRX_EL2_INIT()` 只有 `-cpu max` 上的 Linux 运行覆盖，不在门禁里。
- MCE2 = 0 依赖“vCPU 不在 pCPU 间迁移”；放开迁移时须按 `ponytail:` 补。
- 其余新架构特性在 `-cpu max` 上未全面排查（本片只修 Linux 门禁暴露的这一处）。
- 真机：RK3588 没有 MOPS / HCX；新核移植时核对 EL3 的 `SCR_EL3.HXEn`。

## Jira 同步

合入 develop 后在 HV-289 评论提交、门禁结果与报告路径并转 Done；在 HV-274 补一条：FWB 的运行时映射路径已由 `-cpu max` 上的 Linux 门禁覆盖。

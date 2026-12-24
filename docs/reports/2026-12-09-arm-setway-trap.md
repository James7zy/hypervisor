# 切片报告：ARM set/way cache 维护陷入（TSW / TVM）

> 2026-12-09。来源：路线图 HV-029（Jira HV-272，原 Linear H-170）“set/way cache 维护陷入（HCR_EL2.TSW）与 FWB”的 ARM 部分。
> 设计见 [spec](../superpowers/specs/2026-12-09-arm-setway-trap.md)，用法与排查见 [devlog](../devlog/2026-12-09-arm-setway-trap.md)。

## 选题（架构师裁定）

HV-064 的 ARM 列在 QEMU 上能验收的部分已做完。剩下的 ARM 票里，只有 set/way 陷入能在 QEMU 上验收（QEMU 实现了
TSW / TVM 陷入）；HV-013 FWB / MemAttr（HV-274）、HV-014 安全内存 carveout（HV-131）、OP-TEE 中介（HV-34）、
GICv4（HV-114/166）都要 RK3588 或 QEMU 没有的固件，留到真机。理由逐条见 spec 的选题表。

## 提交

| commit | 内容 |
|---|---|
| `4378e04` | `[arch_virt][feat] stage2`：`s2_walk_wb` 按 2 MB 窗口遍历 Normal-WB 叶子（跳过 Device / NC，空 1 GB 槽整块跳过）；`stage2_clean_ram` 每窗口持一次 stage-2 表锁，经本 pCPU 的 EL2 RAM 窗口 DC CIVAC；host 测试 `walk_case` |
| `84cc860` | `[arch_virt][feat] vmexit`：`HCR_EL2.TSW` 常开；DC ISW/CSW/CISW 陷入后整 VM clean 并开 TVM；TVM 陷入的 11 个 EL1 寄存器写回硬件，SCTLR 的 M&C 变化再 clean，cache 开则关 TVM；纯函数 `setway.c` + host 测试；ID 过滤隐藏 `ID_AA64MMFR3_EL1` 的 TCRX/SCTLRX/S1PIE/S1POE/AIE；CPU_ON 的 vCPU 不继承 TVM |
| `002206b` | `[tests][test] setway`：SVM 场景 `setway`（关 cache → 两次 set/way → 开 cache），`run_svm_test.sh` 的 `SVM_EXPECT_COUNT` 按行数断言；`make test` 增至 41 个 QEMU 场景 |
| 文档提交 | spec、本报告、devlog、`current-architecture.md`（EC 0x18 行）、`CLAUDE.md`（场景数；代码不写需求编号） |

## 验证

全部在 head `a452e49`（rebase 到 develop `6ae54db` 前；rebase 后的 `002206b` 与它只差 develop 上的文档，代码与测试相同）上，逐个串行运行（同一时刻只有一个 QEMU）：

| gate | 结果 |
|---|---|
| `make host-test` | rc=0；`setway PASS (22 assertions)`、`s2 table PASS (53240)`、`id_filter PASS (136)` |
| `make test` | rc=0，47 组 `ALL PASS`（含 `test-qemu-setway`：2 行 set/way clean、1 行 caches on clean） |
| `make test-linux` | rc=0，`Linux XVM PASS`（双 VM 到 shell） |
| `make test-x86`（SVM） | rc=0，11 个场景 PASS |
| `make X86=vmx test-x86`（KVM） | rc=0，11 个场景 PASS |

`test-qemu-setway` 断言：`vcpu0: set/way: cleaned [1-9][0-9]* KB to PoC` 恰好 2 行（第二次 set/way 时 TVM 已开，
但 cache 仍关，所以仍要 clean），`vcpu0: caches on: cleaned … KB to PoC` 恰好 1 行。`SVM_EXPECT_COUNT` 在行数不符时
令脚本失败，已用错误的期望值验证过。

时间盒：1 个工作日，当天完成，未超。度量：关卡② 两轮；修复后的门禁首次即通过。

## 架构师评审（关卡②）

独立评审（只读 subagent，REVIEW.md，风险 R2：改变所有 guest 的 HCR_EL2 并新增 stage-2 遍历）。

- 第一轮：**changes requested**。1 条 major：整 VM clean 全程持全局 stage-2 表锁，一个 guest 反复 set/way 就能拖住
  其他 VM 的 MSI 注入与 DM 内存操作。minor：TVM 会陷入 TCR2 / SCTLR2 / PIR 等新寄存器但表里没有；期望正则接受 0 KB；
  文档未更新；CPU_ON 复制了 vCPU0 的 TVM；注释位置；`run_svm_test.sh` 头部说明。
- 处理（架构师裁定）：锁改为每 2 MB 窗口一次（spec 关卡② 补充）；ID 过滤隐藏 MMFR3 的对应特性，guest 不会用到这些寄存器；
  正则改成 `[1-9][0-9]*`；CPU_ON 清 TVM；其余照改。修复 squash 进对应提交。
- 复审：**approve**，条件是文档提交在合入前落地并补 `make test`、`make test-linux` 证据（见上表）。非阻塞建议三条
  （空 1 GB 槽跳过、日志上限提示、POR 措辞）已一并改掉。

## 已知缺口

- **真机效果未验证**：QEMU 不模拟 cache，clean 是否真把脏行写到 PoC 只能在 RK3588 上看出来。
- ~~**陷入的 pCPU 不让出**：clean 期间该 pCPU 不调度（256 MB 在 TCG 上约 1 s）；其他 pCPU 上的 VM 不受影响。
  `ponytail:` 注释写明了上限与重新设计的触发条件。~~
  2026-12-24 补：已修。实测 256 MB 在 TCG 上是 43 ms，不是 1 s；768 MB 让同 pCPU 的邻居等 131 ms。现在每次陷入最多清 2 MB，没清完就不跳过指令、回 guest 再陷入，两段之间 EL2 照常处理 tick、kick 和 pause，邻居最长间隔 10 ms；那条 `ponytail:` 注释已删（[set/way 分段报告](2026-12-24-arm-setway-preempt.md)）。
- **FWB 未做**：QEMU `cortex-a72` 无 FEAT_S2FWB，属 HV-013 的真机部分。
- **TCR2 等新核寄存器**：只靠 ID 过滤不让 guest 用；它们本来也不在 vCPU 上下文切换里（已有缺口）。
- **TRVM、DC 按 VA、AArch32、MTE 的 set/way 形式**：不做（见 spec「不做」）。

## Jira 同步

合入 develop 后在 HV-272 评论提交、门禁结果与报告路径。QEMU 能验收的范围已完成；FWB 与真机验证归 HV-013（HV-274），
所以 HV-272 改为 Done。

## 下一步

剩下的 ARM 票都要 RK3588 或 QEMU 没有的固件（见选题）。ARM 在 QEMU 上暂无可做的切片；下一片转 HV-064 的 x86 列
（AMD-Vi / VT-d 的桥后直通），按优先级 AMD 先行。

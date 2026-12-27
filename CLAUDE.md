# CLAUDE.md

Guidance for Claude Code (claude.ai/code) in this repository.

Architecture docs must use Mermaid: sequence, class and module-relationship diagrams.

## Ponytail：最小完整改动

参考 [Ponytail 的 AGENTS.md](https://github.com/DietrichGebert/ponytail/blob/b088b2df6e08d4306c6a3c3d575fe38c2d2d2989/AGENTS.md)
按本工程特点整合以下常驻工作原则。
适用于编码、修复、重构和评审；**本工程的架构边界、已接受的 ADR、硬件正确性和验证要求优先，不能以精简为由削弱。**

### 动手前确定影响范围

- 先读任务和相关代码，列出必须同步修改的调用方、测试、fixtures、配置和导出接口；检查是否会破坏现有调用、丢失数据或暴露数据。
- 修复 bug 前先查找受影响函数的所有调用方，沿实际执行路径定位根因，再在共同的实现处修复。

### 按顺序选择最小可行方案

1. 确认需求确实需要；范围模糊时先做满足核心需求的最小版本，说明未纳入的额外功能。
2. 优先复用仓库已有的实现、接口和模式，遵守其调用约定与分层。
3. 再考虑标准库或平台能力，但必须适用于本工程的 freestanding/EL2 环境，不能假定存在 libc 或操作系统服务。
4. 再考虑已经引入的依赖，不为几行逻辑增加一个新依赖。
5. 能用一行清楚表达就用一行；不能则写最少且可读的完整实现，不做代码压缩游戏。

### 完整性与收尾

- 改动保持在任务范围内，但必须补齐被它影响的调用方、测试和配置；不添加无人要求的抽象、包装、转换、选项或“以后可能用到”的代码。
- 保留现有架构与数据表示；规模相当的方案优先选择边界条件正确的那个。注释解释代码本身不能表达的原因，保持简短。
- 移动、合并或精简代码时保留原有校验与错误处理；信任边界、安全、可访问性、防止数据丢失的处理、硬件所需的校准/屏障/状态管理和用户明确要求均不能删减。
- 新增非平凡逻辑（分支、循环、解析、安全或状态更新等）应留下一个能验证行为的小测试或自检；它不能替代构建、回归和 QEMU 验收。
- 有已知限制的临时简化，用 `ponytail:` 注释写明适用上限和重新设计的触发条件，避免“以后再说”没有边界。
- 回复结尾用一两行说明未做或未验证的部分，以及用户需要知道的风险；未实际运行的检查不能写成已通过。

## C 编码规范

本工程自有 C 源码与头文件以 [ACRN C 编码指南](docs/reference/acrn/c_coding_guidelines.rst) 为基线。编写和评审时对新增、修改的代码应用相关规则，不为达标重排无关旧代码。若某条规则与硬件语义、既有 ABI 或已接受的 ADR 冲突，保留正确行为，并在评审中注明规则编号和原因。

## 架构师职责：优先检查设计模式

架构师在 spec、ADR、接口与模块设计时，先对照《设计模式：可复用面向对象软件的基础》
（Erich Gamma、Richard Helm、Ralph Johnson、John Vlissides）检查是否有适用的模式
可以复用（GoF 的创建型/结构型/行为型；在 C 里通常表现为函数指针表、钩子、状态表、
适配层等形态），再决定是否引入新结构。

- 模式是候选，不是目标：能用现有模式/接口表达就不另造抽象；不为了“用模式”增加间接层。
- 选用的模式、落点与放弃的模式写进 spec/ADR，供后续评审对照。
- 与 ponytail 最小完整改动、已接受 ADR、arch 边界冲突时，以后者为准。
- 评审时同时检查两类问题：本可复用既有模式却被重复实现；引入了不必要的模式。

## 里程碑前置：限时与范围锁

一个里程碑正式开工前如果又需要"前置阶段"（重构、加固、补全缺口等），该前置阶段必须：

1. 范围锁定在开工前盘点出的清单里；过程中新发现的缺口记成后续已知缺口，不追加进当前前置阶段。
2. 定时间盒（参考相近规模里程碑的历史节奏估算，写进对应 ADR 或 spec），不能无限期。
3. 到期即止：做到哪算哪，未完成部分标成已知缺口，强制进入原计划的下一个里程碑；不因为"还不够干净"
   而继续留在前置阶段，不顺延。

**Why:** 2026-10-22 定下。arch-boundary 重构之后，M11 调度器前又叠了一层 EL2 加固 + PSCI/SMCCC
补全（ADR-0017），从 M10 完工到此时三个月里没有一行 M11 相关代码落地——不是路线图设计错了，是
前置任务会自我繁殖。这条规则管的是这个会反复出现的模式，不只是 M11 这一次；M12 的页分配器 +
动态 Stage-2 等前置切片同样适用。

## Project

A research Type-1 multi-architecture hypervisor: ARM64 (AArch64) first, on QEMU `virt` and later
RK3588. The end goal is full feature parity on ARM64, AMD (SVM/NPT) and Intel (VT-x): Service VM,
HSM, user-space DM, virtio and passthrough on all three. Priority is ARM64 > AMD > Intel; the Intel
backend comes last and mostly ports ACRN's `arch/x86` code. RISC-V is out of scope (why and how the
backend is selected: ADR-0032). ARM64, AMD SVM and Intel VMX run
today (QEMU; VMX under nested KVM). Inspired by ACRN, Xvisor and bao; the directory layout
mirrors ACRN's `hypervisor/`.

**Current state**: the ACRN model runs on ARM64, AMD and Intel (QEMU): Service VM with HSM,
user-space DM launching VM2 with virtio, a static Linux VM1 the hypervisor reboots,
10 ms time-slice scheduler; PCI passthrough behind SMMUv3 / AMD-Vi / VT-d with MSI
remapping on all three. Progress and
what comes next are in Jira, not here.

**The roadmap lives only in Jira**: project [`HV`](https://hackers7corsair.atlassian.net/jira/software/projects/HV) (Hypervisor) — 8 milestones
aligned with the ACRN HLD chapters are its Epics `HV-1`…`HV-8`. Execution order comes from the
`Batch` labels (HV-Core, HSM-Core, DM-Core, …). Work that differs per architecture lives on
sub-issues (`HV-042/通用`, `HV-042/ARM`, later `/AMD`, `/Intel`) under an umbrella parent issue.
Do not restate or re-plan the roadmap in this repo; track progress there, not here. It moved
to Jira on 2026-12-09 (user direction); Linear and the GitHub repo `hyper-roadmap` are retired.
**Roadmap ids are not Jira keys**: an issue's summary starts with its roadmap id and its
label `linear-H-nnn` carries the old Linear id, so roadmap `HV-064` (Linear `H-372`) is Jira
`HV-276` — find it with `project = HV AND labels = "linear-H-372"`, and write both
(`HV-064（Jira HV-276）`) in reports and comments.

**Each unit of work ends with a Jira sync** (user direction, 2026-11-07; Jira since 2026-12-09):
after a slice, a merge or a daily report, transition the affected issue and post the evidence
(commit hashes, gate results, report links) as a comment, through the Atlassian MCP tools. If
Jira cannot be reached, say so in the report — never skip silently.

**Decisions are the agent's** (user direction, 2026-11-08): every call is delegated,
including issue closure, scope and priority. Decide, then record it where the next reader
looks (spec, ADR, report, issue comment). Delegation is not a licence to drift: the
time-box and scope-lock rules above still bind, and a decision that widens scope is only
valid if written down as one.

`M0`–`M16` in this repo are **historical names** (ADR-0016/0017, spec and devlog file
names), not the plan. The work once called M11 is `HV-003`. When starting scheduler
work, read the
[arch-boundary alignment](docs/superpowers/specs/2026-10-04-m11-arch-boundary-alignment.md)
together with the original design rather than restoring its old paths.

**Design principle:** small, fast iterations; break work into the smallest practical,
clearly defined units; high cohesion, low coupling. Each milestone gets a spec in
`docs/superpowers/specs/` and a plan in `docs/superpowers/plans/`.

## 验证

- **硬件验收 gate**：`make test`（4 项静态检查 + 46 个 QEMU 场景，ADR-0009；分钟级）。
  真实 Linux 门禁 `make test-linux`（双 VM 到 shell，前置校验镜像 sha256）是切片关卡②
  与里程碑验收的固定项，不进 `make test` 聚合（ADR-0009 2026-11-07 修订）。
- **纯逻辑改动**：`make host-test`（host gcc 直接编译同一份源文件，秒级；tests/host/，
  ADR-0009 2026-10-30 修订）。不并入 `make test`，gate 语义不变。

开工先读 [Loop 共同治理](docs/loop/README.md)，再按任务读取对应协议：
[Delivery](docs/loop/delivery.md) 交付功能、[Quality](docs/loop/quality.md) 处理缺陷与验证缺口、[Evolution](docs/loop/evolution.md) 改进研发系统。

三个 Loop 各有独立团队和上下文。总架构师（主会话）负责授权、预算、裁决跨环冲突、串行合入 `develop` 和汇总同步 Jira。
按[流水线设计](docs/loop/pipeline.md)，各环架构师在授权范围内组织领取、派发任务并裁定本环事项，执行者不得转派。
跨 run 的统一调度器是确定性程序，不是 Agent。调度器未就绪或容量未经验证时，沿用共同治理的保守代派模式。
产品切片的 RED、实现、关卡②验收与审查**必须**按共同治理派发 subagent（豁免见共同治理）；主会话和本环架构师均不得替代独立验收或审查。

## 提交信息（commit）
1、commit 只允许出现英文。
2、不允许出现路线图（Jira issue）的里程碑、特性标识。
   代码（源文件、测试、脚本、Makefile）与分支名同样不写需求编号（2026-12-09 用户指示）；需求编号只出现在 docs/ 与 Jira。
3、一个特性开发（一个切片 / 一个 issue）内，doc 类提交至多 1 个、test 类提交至多 1 个；
   中间产生的 doc/test 修正须在合入前 squash 进对应提交，不新增同类提交。细则见
   [commit-conventions.md](docs/reference/commit-conventions.md) 的「提交粒度」。
格式与范例见 [docs/reference/commit-conventions.md](docs/reference/commit-conventions.md)：
`[领域][专项] 组件: 摘要` 标题 + 正文，不写 `Test:` / `Bug:` / `Fixed:` 等尾部标签。

## Where knowledge lives

Would it still hold on another machine, for another person?
- **Yes** → the repo: lessons in `docs/debug/`, decisions in `docs/adr/`, standing rules here (`AGENTS.md` is a symlink to this file).
- **No** (local paths, personal workflow) → private memory under `~/.claude/`. No in-repo `memory/`.
- **New docs are written in Chinese** (identifiers and technical terms stay English); never keep the
  same content in two languages. Rules: [docs/README.md](docs/README.md).

## Architecture

Current modules, objects and boot/console sequences:
[current-architecture.md](docs/reference/arm/current-architecture.md).
[target-architecture.md](docs/reference/arm/target-architecture.md) is the future ACRN model, not implemented.

## Reference source trees (in `../`)

`../acrn-hypervisor` (x86; primary structural inspiration), `../xvisor` (ARM-first; Stage-2 and vCPU
design), `../bao-hypervisor`. Consult the smallest relevant file before designing a subsystem (Stage-2,
vGIC, PSCI, virtio…). Specs: [ARM ARM](https://developer.arm.com/documentation/ddi0487/latest),
[GIC](https://developer.arm.com/documentation/ihi0069/latest),
[pKVM](https://source.android.com/docs/core/virtualization).


## Code Review

产品切片关卡②按 [REVIEW.md](REVIEW.md) 执行风险分级，独立只读审查与测试验收并行，由本环架构师裁定。双关卡、打回护栏及 develop 集成规则见 [Loop 共同治理](docs/loop/README.md)。GitHub CI 仅为辅助证据，不替代独立验收。

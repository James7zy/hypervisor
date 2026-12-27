# Delivery Loop：功能交付协议

> 共同治理、专家职责、双关卡、护栏、分支规则与调度节奏见 [README.md](README.md)；
> 项目治理与决策授权见 [CLAUDE.md](../../CLAUDE.md)。本协议不替代共同规则。

**职责与输入**：Delivery 团队负责从 Jira 功能需求到可合入的切片，包括本片失败的修复。系统架构师在授权范围内组织领取与派发，在 Jira 授权范围内批准 spec/plan（关卡①；扩大范围或修改公开 ABI 须先经用户批准），依据独立验收与审查证据裁决关卡②。高级研发工程师负责实现与自测，功能测试专家分别在独立上下文完成 RED 与验收，代码审查专家负责独立只读审查。

## superpowers 技能绑定

切片各阶段通过 Skill 工具加载对应技能。

| 阶段 | 技能（Skill 调用） |
|---|---|
| 切片设计/spec | `superpowers:brainstorming`（需求不清时；盘问类交互由用户发起的可豁免） |
| 切片开工建分支 | `superpowers:using-git-worktrees`（用于 feature 分支规程） |
| 写实施 plan | `superpowers:writing-plans`（每任务精确路径 + 完整代码 + 验证步骤） |
| 实现 | 按[共同治理](README.md)派发：RED 由功能测试专家、GREEN 默认由一名高级研发工程师完成；主会话不自实现（豁免见共同治理） |
| 编码中 | `superpowers:test-driven-development`（RED-GREEN-REFACTOR，删测试前写的实现） |
| 任务间/合并前 | `superpowers:requesting-code-review`（本环关卡②的执行载体之一） |
| 收尾声明前 | `superpowers:verification-before-completion`（先跑验证再宣称完成） |

`superpowers:finishing-a-development-branch` 不适用（合并目标由本协议固定为 develop，
不走该技能的 merge/PR 选项菜单）。

## 分级 TDD

- **Host 单测层（严格 RED-GREEN-REFACTOR）**：`tests/host/` + `make host-test`，零第三方依赖的
  纯 C assert runner。被测纯逻辑模块（位图、runqueue、解析、ABI 常量）必须 **arch-neutral**
  （不含 ARM64 内联汇编 / 架构寄存器头），host gcc 编译同一份源文件。commit 纪律：
  **RED commit（仅失败测试）→ GREEN commit（最小实现）** 在 git 历史顺序可见。
- **QEMU gate 层（硬件验收）**：`make test` 全套 + 各里程碑 spec 定义的场景；gate 失败即 red。
  QEMU 在 D 上经 `remote-gate/run.sh` 运行，本机不跑（关 VM1 不关 VM0）。
- **RK3588 层（真机验收）**：涉及 ARM64 的切片合入前上板验证，一个批次共用一次；只改 x86 或只改测试的切片写明不适用。
- **提交粒度**：合并前 doc 与 test 各至多 1 个提交，中间修正 squash 进对应提交；细则见
  [commit-conventions.md](../reference/commit-conventions.md) 的「提交粒度」。RED 仍是那一个
  test 提交，GREEN 是生产代码提交。

## Delivery Loop：切片生命周期

下图按[流水线设计](pipeline.md)展示环内分工。调度器就绪前，按[共同治理的降级运行](README.md#降级运行)由主会话代派。

```mermaid
sequenceDiagram
    participant O as 总架构师
    participant A as 系统架构师
    participant T as 功能测试
    participant D as 研发
    participant V as 代码审查
    O->>A: Jira 授权范围与预算
    opt 触及 ADR、架构边界或公开 ABI
        A->>V: 关卡①只读审查
        V-->>A: 审查意见
    end
    opt 扩大范围或修改公开 ABI
        A->>O: 提请用户批准
        O-->>A: 用户决定
    end
    A->>A: 关卡①批准后才开工
    A->>T: spec 验收条件
    T-->>A: RED 失败测试提交
    A->>D: plan、worktree 与 RED 提交
    D-->>A: GREEN 实现与快速验证结果
    A->>O: 快速验证通过，切片 A 进入合入队列
    O->>A: A 与至多 2 个就绪切片组批，对齐最终 base/head
    Note over A,V: 资源足够时，A 验收期间可开发独立切片 B
    par 关卡②成对并行
        A->>T: 独立验收必需门禁与专用场景
        T-->>A: 结果、日志与未运行项
    and 独立只读审查
        A->>V: 同一 base/head 与 REVIEW.md
        V-->>A: 审查 finding
    end
    alt 系统架构师裁决通过
        A-->>O: 关卡②结论与两方证据
        O->>O: 核对后 ff-only 合入 develop，推送并同步 Jira
    else 验收或审查未通过
        A->>D: 打回修复，遵守 2-strike 护栏
        Note over A,V: 修复后在最终版本上复验、复审、重新裁决
    end
```

## Delivery Loop：增量执行规则

沿用 [共同治理与团队分工](README.md)、双阻塞关卡、本文件分级 TDD 和切片生命周期，以及共同分支协议。额外约定：

- 开工前在现有 spec/plan 明确目标、非目标、验收行为、可能的假阳性及必需 gate；不另造任务文件。
- 每个切片使用独立工作上下文，交接后新切片从 CLAUDE.md、CONTEXT.md、Jira issue、相关 ADR/spec/plan 和必要报告恢复，不继承全部聊天历史。
- GREEN 后按 plan 快速验证，通过才进入合入队列。A 进入关卡②后，仅当 B 获批且独立、写集不重叠、资源相容时，才可并行开发 B。
- 总架构师取队首至多 3 个已快验的切片，叠在最新 `develop` 上组成批次，对齐共同的最终 base/head，共用一轮关卡②。关卡②成对预留验收和审查资源，不足则等待。
- 功能测试专家从待验 commit 独立取证，记录 commit、命令、环境（包括适用的镜像与工具版本）、结果、日志位置和未运行项。快速验证不能替代 `make test`、`make test-linux`、适用的 `make host-test` 及本片专用场景的独立验收。
- 系统架构师结合 `git diff --stat`、审查 finding 和 gate 结果裁决。总架构师核对两方证据及裁决对应最终 base/head 后，串行以 `git merge --ff-only` 合入 `develop`，推送 `origin/develop` 后同步 Jira。base 或 head 变化必须重验、重审、重新裁决。
- 区分「切片可合入」与「能力可关闭」。上层能力缺证据则 Jira issue 继续进行；本片必需证据缺失则不得合入。
- 当前切片内的失败仍由 Delivery 修复，遵守 [README 护栏](README.md#护栏)的派发上限及 2-strike 护栏；不得通过转入 Quality 重置预算或绕开阻塞。

## 三类反馈的验收交接（试行）

在下一个涉及隔离、并发或硬件状态的切片中试行一次，随正常切片完成。

1. **编码**。开工前，系统架构师在切片 spec 写明要观察到的行为，以及一种会被误判为成功的情形。高级研发工程师据此实现。
2. **外部反馈**。功能测试专家独立选择能区分两种情形的观察方法。例如验证 VM 暂停时，先观察目标双核都在推进，再确认同一暂停窗口内目标双核停止推进且 Service VM 继续运行，恢复后目标双核重新推进。本片规定的专用场景与既有合入关卡均须在合入前通过。
3. **开发者反馈**。系统架构师逐条对照验收条件，给出已有证据链接、尚缺的观察和能力关闭结论，交总架构师 Orchestrator 同步到 Jira issue 及评论。实现切片合入后，能力仍缺证据时，issue 保持进行中。切片报告优先写哪项结果决定了下一步，完整日志从 issue 评论链接。

切片收尾时，由独立验收的功能测试专家只凭 spec 和 Jira issue 回答：“哪项观察足以关闭这个 issue？现在有什么证据？”能指出证据或准确说出缺哪项观察，即交接成功。若仍需高级研发工程师口头解释，只补写引起歧义的那一处。

## 与其他闭环的交接

系统架构师将本环结论、验收版本和证据交总架构师 Orchestrator，由其协调跨环冲突并转交发现：跨切片缺陷与非阻塞验证缺口交 [Quality Loop](quality.md) 裁定；重复流程失败与 Harness 瓶颈交 [Evolution Loop](evolution.md) 复盘。

## Code Review 执行细则

关卡②使用 [REVIEW.md](../../REVIEW.md) 的风险分类、审查维度和 finding 输出约定。可通过 `sh scripts/review.sh BASE HEAD` 获取独立只读审查报告，交系统架构师裁决，不增加重试预算。GitHub CI 不替代本协议的独立 gate（尤其 `make test-linux`）。

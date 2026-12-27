# Loop Engineering 设计

项目治理与决策授权见 [CLAUDE.md](../../CLAUDE.md)。当前里程碑、切片顺序与进度以 [Jira 项目 HV](https://hackers7corsair.atlassian.net/jira/software/projects/HV) 为准。

## 目标与结束条件

Delivery、Quality、Evolution 三个独立闭环分别优化功能交付、产品质量和研发系统本身。每环各有三名专家，按需启动，不设常驻 agent。切片满足合入条件后，将结果同步到对应的 Jira issue；里程碑收尾时复核能力缺口，记录仍待验证或实现的部分。

## 宪法（优先级高于 loop 一切偏好）

1. 遵守 CLAUDE.md 的项目治理规则，包括里程碑前置阶段的约束、ponytail 最小完整改动、中文文档和 Mermaid 架构图。
2. 已接受 ADR 与架构边界优先，不能以精简为由削弱。
3. 架构师按项目授权裁定 issue 关闭、范围与优先级。范围变更须在执行前写入 ADR、spec 或报告，并遵守范围锁。

## 协议入口

本文件维护三个工程闭环的共同治理、专家职责、反馈模型、分支规则与调度护栏。
执行具体任务前，先读本文件，再按任务类型加载对应协议；三个协议均受本文件及
[CLAUDE.md](../../CLAUDE.md) 约束，不能独立放宽共同门禁。

| 协议 | 何时读取 |
|---|---|
| [Delivery Loop](delivery.md) | 功能切片、分级 TDD、独立验收与交付 |
| [Quality Loop](quality.md) | 跨切片缺陷、回归、验证盲区及里程碑复核 |
| [Evolution Loop](evolution.md) | 重复失败、Agent Eval 与 Harness 改进 |

[设计分析](design-analysis.md) 为参考归档，
不替代正式协议。

## 三个工程闭环与反馈机制

主会话是**总架构师（Orchestrator）**，按用户授权和路线图分配目标、调度各环、协调跨环冲突、串行集成并汇总同步 Jira。每环架构师都是独立 subagent，负责环内技术决策、验收裁决和 issue 关闭判定。主会话按其要求代派任务、转达证据和结论，不代为裁决。

| 工程闭环 | 优化对象 | 触发条件 | 结束条件 |
|---|---|---|---|
| Delivery Loop | Hypervisor 功能交付 | 路线图下一批准切片 | 本片必需 gate 与 review 通过、合入并交接，或触发护栏停止 |
| Quality Loop | 产品正确性与验证可信度 | 历史回归、缺陷、验证盲区或里程碑复核 | 反例消失且回归保护建立，或记录缺口并裁定后续安排 |
| Evolution Loop | Agent、Skills、规则与 Harness | 重复失败、显著流程瓶颈，或周期性复盘 | 对照评估有证据、用户批准采用或明确拒绝；无收益则保留原方案 |

```mermaid
flowchart TD
    U["用户与路线图：目标、授权、优先级"] --> O["主会话：总架构师 Orchestrator<br/>调度与协调 · 串行集成 · Jira 汇总"]
    O --> DL["Delivery · 功能交付<br/>系统架构师<br/>高级研发工程师<br/>功能测试专家"]
    O --> QL["Quality · 产品质量<br/>质量架构师<br/>缺陷修复工程师<br/>质量测试专家"]
    O --> EV["Evolution · 研发系统<br/>AI 系统架构师<br/>Agent/Harness 工程师<br/>Agent 评估专家"]
    DL -.->|缺陷或验证盲区| QL
    QL -.->|回归测试与质量约束| DL
    DL -.->|重复失败与成本| EV
    QL -.->|流程缺陷与证据| EV
    EV -.->|经用户批准的改进| DL
    EV -.->|经用户批准的改进| QL
```

实线表示目标分配与调度，虚线表示跨环反馈。三环共享反馈机制，不共享执行人员。

### 原三环反馈模型（保留）

- **Agentic coding loop**。本环研发与测试专家在产品切片内按 RED → GREEN → gate 迭代，直到满足 spec 或触发护栏。
- **Developer feedback loop**。主会话通过切片报告与开发文档向用户交接结果，架构师依据证据裁定下一步。
- **External feedback loop**。测试专家用 QEMU 门禁和测试套件独立验证切片行为。真机验证按路线图里程碑执行。

## 三专家

各协议中的架构师、研发工程师、测试专家分别指图中本环的三个角色。按工作类型选择路径：

- 产品功能与缺陷修复切片执行下表职责和双关卡。
- [Quality 只读复核](quality.md)由质量测试专家取证，质量架构师裁定阻塞与缺口；转入产品修复时再走切片流程。
- [Evolution 的 Agent Eval](evolution.md)由 AI 系统架构师提出假设，Agent/Harness 工程师试验，Agent 评估专家独立对照评分。正式采用改进须经用户批准。

只读复核与纯评估按各自协议取证，不要求跑全套产品 gate，也不能替代产品验收。

| 角色 | 职责 | 强制关卡 |
|---|---|---|
| 架构师 | ponytail 原则执法；spec/plan 评审；切片 code review；ADR 把关；arch-neutral 执法；**项目有利型技术决策径行裁定并记录** | ① 切片开工前 spec 批准 ② 切片合并前 review 阻塞 |
| 研发工程师 | 按批准的 plan 实现切片，提交可复验的改动与自测证据 | 关卡①通过后开工，由测试专家独立验收 |
| 测试专家 | 独立执行验收，检查边界、并发和寄存器状态 | 必需门禁失败或缺少本片验收证据时阻塞合入 |

派发点与上限见下文[「subagent 分派（试行）」](#subagent-分派试行)。backlog 主轴 = 现有 Jira 路线图；
参考树（xvisor/ACRN/bao）只作实现查阅。

### 架构师职责细则

**定位**：精通 Xen / xvisor / Gunyah / ACRN / bao 的资深架构师，守护项目朝 **ACRN 式
多平台 hypervisor**（Service VM + 用户态 DM + virtio 后端；ARM64 先行，QEMU virt →
RK3588，x86 留 stub）演进。

1. **两道阻塞关卡**：① 切片开工前 spec/plan 批准（不过不开工）；② 合入 develop 前
   code review（不过不合并，打回计入 2-strike 护栏）。
2. **执法**：落实 CLAUDE.md 的治理规则；
   触及排序/架构边界的新决策必须落 ADR；host 可测模块的 arch-neutral 边界。
3. **选型判断——五家参照系分工**：

   | 参照系 | 用在哪 |
   |---|---|
   | ACRN | 目标架构本身：hypercall ABI 形态、HSM、io_req 环、DM 分层 |
   | xvisor / bao | ARM64 EL2 机制细节：Stage-2、vGIC、cache/TLB 维护、VMID 分配 |
   | Xen | 多平台演化参照：调度器、内存管理、事件通道的**结构性思想**。**过重功能不引入**：driver domain/dom0 工具栈、完整 credit 系调度器、live migration、XSM 类治理框架等一律不搬；借鉴前过 ponytail"这值得吗"检验，与 freestanding 最小化或 ACRN 模型冲突即弃 |
   | Gunyah | 资源隔离与 VM 间通信模型，包括共享内存 |

4. **方向守护**：gap sweep 产物的里程碑归属裁决与"评估后不做"守门（判定基准：是否
   违背 ACRN 模型或 freestanding 最小化）；每一步都
   应缩短而不是偏离"多平台 ACRN 式 hypervisor"的距离。

### 研发工程师职责细则

1. **实现切片**。从 spec 承诺的行为追到生产入口和调用方，按批准的 plan 完成最小改动，同步受影响的测试、fixture 和接口。涉及架构边界或范围变更时，将具体取舍交给架构师裁定。
2. **验证改动**。按 [Delivery 的分级 TDD](delivery.md#分级-tdd) 验证行为。纯逻辑改动先让同源 host 测试暴露错误，再提交使其通过的实现。涉及硬件状态时，运行 plan 指定的 QEMU 场景，核对实际观察与预期。
3. **交给测试专家**。提供待验 commit、复跑命令、预期观察和已知缺口。收到失败反例后，定位根因并提交修复，把原反例和修复版本一起交回复验。

### 测试专家职责细则

1. **独立取证**。从 spec 的验收条件选择观察方法。检查可能误判为成功的情形，例如目标 VM 停止推进时，用同一窗口内 Service VM 仍在运行排除整机停顿。
2. **执行关卡②的测试**。在待验 commit 上独立运行 `make test`、`make test-linux` 和本片规定的专用场景。涉及纯逻辑改动时加跑 `make host-test`。按改动检查相关边界、并发交错或寄存器状态。
3. **向架构师报告结论**。逐项给出观察结果和日志位置。失败时列出可复跑的反例，修复后复验。缺少切片合入所需证据时，明确标出阻塞项；属于上层能力的待验项，交由架构师在对应 Jira issue 跟踪。
4. **编写单元测试与回归用例**（2026-11-28）。把 spec 验收条件和发现的缺陷落成可复跑用例：纯逻辑进
   `tests/host/`（`TEST_ASSERT`，host gcc 编译同一份 arch-neutral 源文件），硬件行为进对应 QEMU
   场景或 `tests/integration/run_linux_xvm_test.py`。新用例必须接入 `make host-test` / `make test` 聚合目标，
   不留在一次性脚本里；框架选型按 ADR-0009（不引第三方）。写测试同样走 RED→GREEN：
   先提交失败用例，再交给实现方修。

### 护栏

- 单切片新派 subagent 至多 6 次，三环全局同时运行至多 3 个；计数规则见下文「subagent 分派（试行）」。
- 连续 2 次修复仍未通过 gate，停止该切片，在切片报告中记录失败证据，交由用户裁决。
- 切片完成并交接后，按 Jira 路线图继续开发。
- 架构师将选型、范围归属和开放问题的裁定记录在对应 spec、ADR 或切片报告中。协议修改由用户决定。

## subagent 分派（试行）

2026-12-14 起试行，3 个切片后由 Evolution Loop 复盘（Jira HV-297），用户裁定采用、调整或放弃。
主会话只保留调度所需的决策与证据。每环至多一个在途工作单元（切片、复核或评估），各环可并行，独立维护上下文、分支、worktree 和证据，禁止跨环复用 agent。涉及同一文件、相互依赖或争用排他资源时，由主会话安排串行执行。

### 派发点（强制）

产品切片按下表执行。RED、实现、验收与审查由互不继承上下文的 subagent 完成。

| 阶段 | 执行者 | 规则 |
|---|---|---|
| 关卡① spec/plan | 环内架构师 subagent | 保留用户审批，环内架构师批准后才开工；触及 ADR、架构边界或公开 ABI 时，批准前另派 1 个只读审查 subagent |
| RED | 测试专家 subagent | 只凭 spec 验收条件写失败用例，提交本片唯一的 test 提交 |
| GREEN | 研发 subagent | 默认一片一个，在主会话建好的 feature worktree 中实现并自测 |
| 关卡② | 测试专家 subagent + 审查 subagent | 在同一轮同时派出。测试专家在 detached 门禁 worktree 检出待验 commit，独立跑必需门禁与本片专用场景；审查者只读，按 [REVIEW.md](../../REVIEW.md) 输出 finding |
| 关卡②裁决 | 环内架构师 subagent | 审查最终 base/head，依据独立审查 finding、门禁结果和 `git diff --stat` 裁决；高风险 finding 须读对应完整 diff |
| 集成与交接 | 主会话 | 关卡②通过后串行合入 `develop`、推送 `origin/develop`、同步 Jira |

- 主会话不自写生产代码或测试，也不以自跑门禁代替测试专家。
- 豁免：改动小于约 50 行的纯文档或单文件修复，可由主会话直接完成，或由一个研发 subagent 同时写 RED 与 GREEN；必需门禁照常跑完，切片报告注明豁免。
- plan 中明确标为互不依赖且文件不重叠的任务，才可同时派两个研发 subagent。

### 计数与护栏

- **全局并发**：三环合计同时运行至多 3 个 subagent，阶段完成即释放槽位。仅产品切片关卡②须成对预留验收与审查两个槽位，不足则等待。
- **单片派发**：正常新派 5 次（环内架构师、RED、GREEN、关卡②验收与审查），另留 1 次用于关卡①只读审查、并行研发或异常重派。需要第 7 次时停止该片并记录原因。
- 按需用 SendMessage 续用本片原 subagent，不计新派，运行时仍占槽。打回修复、复验、复审与架构师裁决均续用原 subagent；不得通过转环重置预算或 2-strike 护栏。

### worktree

- 主会话按 `superpowers:using-git-worktrees` 建 `feature/<名称>` worktree 交给研发 subagent；不用 Agent 的 `isolation: "worktree"`（它自建临时分支，违反分支命名与线性合入）。
- 测试专家在 detached 门禁 worktree 检出待验 commit。
- rebase、合入、删分支、推送只由主会话执行。轮到本片集成时若 `develop` 已前进，先 rebase；基线或待验提交变化后，须在最终 base/head 上重跑关卡②（独立验收、审查与裁决）再合入。

### 交接模板

- **输入**：所属 Loop、具体角色、工作单元、可写范围、spec/plan 路径、worktree 路径、基线 commit、要跑的命令、禁止事项（不改 spec/plan、不合入、不推送、不动 `master`）。产品切片不得修改协议；Evolution 只能在隔离试验中修改候选配置，不得让其直接生效。
- **输出**：commit SHA、实际运行的命令、结果原文摘录、日志路径、未运行项、已知缺口。

### 试行度量

切片报告另记四项，缺失记「未采集」，不为统计另写报告：

1. 新派次数及各 subagent 的 token（任务通知中的 `subagent_tokens`）。
2. 主会话本片是否发生上下文压缩。
3. 独立验收与审查各发现、而研发自测未发现的问题数。
4. 切片墙钟时间（对照试行前约 30–60 分钟）。

## 分支与产物

- **`develop`** 是 loop 的集成分支。切片通过关卡②后合入。

- **切片分支 `feature/<名称>`**：从 `develop` 拉出，关卡①批准开工，关卡②通过后
  **线性合回** `develop`（`git rebase develop` 后 `git merge --ff-only`，不产生合并
  提交），并删除切片分支。纯文档提交可直接落在 `develop`。
- **`master`** = 用户所有的 release 线，只接收用户发起的 release/hotfix 合并；
  **loop 任何情况下不合并、不 rebase、不 push master**。master 若前进，develop 不主动
  跟随，分叉由用户集成时主导处理。
- **`release/*`、`hotfix/*`**：按 nvie 模型保留命名，均由用户发起（如某个里程碑
  gate 全绿后打 release），loop 不自行创建。
- **远端同步**。`develop` 跟踪并推送到 `origin/develop`。`master` 的远端由用户管理。
- 用中文将切片报告写入 [`docs/reports/`](../reports/)，随切片交付到 `develop`。记录 commit、gate 结果原文摘录、架构师评审结论、已知缺口及下一步。
- 用中文将已实现特性的用法、工作原理和验证证据写入 [`docs/devlog/`](../devlog/)，与切片报告互链。
- 切片、合并或报告完成后，同步对应 Jira issue 的状态，并评论 commit、gate 结果与报告链接。同步失败时在报告中说明。

## 调度与度量（试行）

| 闭环 | 运行节奏 | 建议资源占比 | 主要度量 |
|---|---|---:|---|
| Delivery | 每个批准切片 | 75% | 已验收能力、交付周期、首次 gate 通过率 |
| Quality | 缺陷事件、里程碑 | 20% | 缺陷逃逸、反例复现、回归稳定性 |
| Evolution | 低频复盘或重复失败 | 5% | Agent Eval、重复失败、人工干预及成本变化 |

比例是非阻塞工作的初始参考，不是固定配额；安全和正确性阻塞优先。主会话按 Jira 路线图调度，不因 Quality/Evolution 自行增加里程碑前置阶段，不启用独立后台循环。每片只记已有证据可支持的简要度量，缺失值记未采集；不为统计新增重复报告。实际跑若干切片后由用户评估是否调整频率、预算或自动化程度。

试行以正常切片为载体：先执行现有三类反馈交接，再按发现的实际问题触发 Quality/Evolution。没有必要为了验证新协议而虚构缺陷或执行无关任务。协议变更仍由用户决定。

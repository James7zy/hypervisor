# 提交信息规范（指引）

完整规则在
[scripts/commit-message/commit-message.md](../../scripts/commit-message/commit-message.md)，
本文件只记录与 git 历史、路线图 issue 相关的补充约定。

## 标题

`[领域][专项] 组件: 摘要`，领域取自规范里的领域表，摘要整行 ≤ 72 字符。
**本文件不再是格式定义处**，别在这里复制一份领域表。

## 正文

与标题之间空一行，按 72 列换行。讲为什么改、改了什么、影响了谁（哪些调用方 / VM / 场景）。
不复述 diff；不写"更新了 X"这类没有信息量的句子。有已知限制的临时方案，写明适用范围和
重新设计的触发条件（与 `shortcut:` 注释同义）。

**不写验证/追踪类尾部标签。** `Test:` / `Bug:` / `Fixed:` / `Change-Id:` /
`Reviewed-on:` / `Reviewed-by:` 一律不写；`Co-Authored-By:` 归属行可以保留。

验证证据不进 git 历史，进 GitHub issue 评论：切片结束那一条评论写清跑了什么、结果如何、报告在哪
（见 `CLAUDE.md` §验证、§Each unit of work ends with a GitHub sync）。没实际跑的检查
不能写成"已通过"，这条约束不随 `Test:` 标签一起消失。

## 提交粒度

一个特性开发（一个切片 / 一个 issue）合并前，历史里最多保留：

- **1 个 doc 提交**：`docs/`、README、AGENTS.md 等，含 spec/plan/report/devlog。切片过程中
  新增或修正的文档在收尾时一次提交；后续修正 squash 进它。
- **1 个 test 提交**：`tests/` 下的测试与 fixture。TDD 的 RED 提交就是这一个；独立复核后
  补的用例或修正用 amend / 非交互 rebase 并入，不新增 test 提交。
- **生产代码、构建/脚本提交**不受这两个上限约束，但同样按切片收敛，不每改一点就提交。

允许的例外：一个提交同时含生产代码与测试（例如 GREEN 阶段必须同步调整测试），按主题行的
主领域归类，不为凑数拆成两个提交；正文说明测试变更。不要为了满足上限隐藏 RED/GREEN 证据：
RED 仍是唯一的 test 提交，GREEN 是生产代码提交。

本条约束的是**合入后的历史形状**；过程中的 doc/test 修正用 `git commit --amend` 或非交互
`git rebase` 并进各自那一个，合入时不再出现第二个同类提交。

## 检查

```sh
./scripts/commit-message/install-git-hooks.sh          # 装本地 commit-msg 钩子
scripts/commit-message/check-commit-message <file>     # 手动检查一条
```

## 与历史提交的关系

改用 `[领域][专项]` 之前的提交是 `type(scope): subject` 写法；这些历史提交留在 `master` 上，
不再改写。`dev` 线 2026-11-26 一次性剥除了全部尾部标签，**该日期之前引用的 commit hash
已失效**。

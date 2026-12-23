# Guest 目录迁移步骤

按[验收条件](../specs/2026-12-22-guest-test-layout.md)分两步执行。基线 `3eb689b5`，独立 feature 和 detached 验收 worktree。R1，范围仅路径和引用。

0. 开工前已核对并发 worktree：`wt-small-gate` 涉及 Makefile、两份 DTS、ARM Linux 入口，`wt-xhlt` 涉及 x86 Linux 入口。当前 worktree 隔离修改，切换点为本片合入 `develop`；预演分支合并并保留 Git 可识别的重命名，若冲突未协调则不切换。合入前复查。
1. RED：用目标路径复跑现有构建或检查，确认基线不满足布局。先迁 Guest 测试，改 Makefile、x86 镜像构建及重建说明。检查 ARM64 `make hsm`、x86 测试程序和外部模块构建、两架构 Linux 门禁。通过后再挪第二批文件。
2. 根据 spec 整理 DTS、配置及测试入口，同时核对 board.mk、Makefile、相对路径和文档。用已有输出校验自测、两板 DTB、host 和 QEMU 场景复验，无需增加硬编码目录清单的测试。
3. 独立验收最终提交：`make host-test`、`make test`、`make test-linux`、x86 场景和专项构建；只读审查并核对并发分支。合入前若基线前移，保留并发内容并复核、复验。不在其他 worktree 构建或清理。

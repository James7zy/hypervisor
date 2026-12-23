# DM Virtio 源码归位步骤

按[验收条件](../specs/2026-12-23-dm-virtio-layout.md)，基线 `ff442701`。并发的 ARM WFI 开发未改动这些文件，仍用独立 worktree 并在合入前复查。

1. 在基线上按目标路径尝试编译，记录缺文件的失败；保留 `make dm dm-x86` 的产物作对照。复用现有队列、随机数与 I²C 测试，不另写目录清单断言。
2. 迁移三个 C 文件及其 Makefile 消费者，同步接口注释、根 NOTICE 和现用文档。保留源文件的许可与原始版权头。
3. 独立检出候选，比较基线产物，运行 `make dm dm-x86`、`make host-test`、`make test`、`make test-linux`，复查声明及旧路径，按 R1 审查合入。

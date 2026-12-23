# Guest 运行文件与测试分离

落实 [ADR-0046](../../adr/0046-guest-test-layout.md)。只改仓库路径及其消费者，不改变 Guest ABI、镜像内路径、生成物名称、测试内容或 make 入口。沿用既有 HSM 接口和构建规则，不加 Adapter、兼容副本或符号链接。

## 验收条件

1. `guest/hsm/` 保留驱动与 UAPI；`hsm_test.c` 移入 `tests/guest/hsm_test/`，另 11 个仅供测试的驱动、工具分别位于 `tests/guest/<名称>/`。ARM64、x86 的构建使用同一 UAPI 和测试源码；原有 Linux 镜像仍可验收。
2. `guest/arm64/` 收纳两个 DTS 和 ARM64 Linux 配置，`guest/initramfs-init.sh` 不变。仅服务验收的 x86 Kconfig 片段仍与 `tests/x86/linux/build.sh` 同目录。
3. `tests/arm64/` 收纳 irqinj 和 vspi，`tests/checks/` 收纳静态检查、输出校验及自测，`tests/integration/` 收纳运行脚本、配套控制器测试和镜像校验清单。保留 host、svm、x86、agent-eval。脚本能找到仓库根、相邻模块及跨目录依赖。
4. 构建、脚本、当前使用文档和镜像重建指南同步调整，历史报告及已完成设计不批量改写。无旧路径的可执行依赖；执行前后不改变镜像校验值，不改写共享镜像。

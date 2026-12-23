# 将 ACRN Virtio 实现归入 Device Model

执行 [ADR-0047](../../adr/0047-dm-virtio-source-layout.md)。只改源码位置、引用和归属说明，不重新导入上游或改动运行逻辑。

验收：仓库不再跟踪 `third_party/`，构建和现用接口不引用旧路径；原始许可、版权、修改说明与上游提交可追溯。ARM64、x86 DM 和 host 用例直接从新位置编译。对比两架构 DM 产物，检查迁移是否改变二进制；完整执行 host、QEMU 和 Linux 门禁。

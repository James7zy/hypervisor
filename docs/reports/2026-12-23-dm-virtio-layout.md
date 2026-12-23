# Device Model 的 Virtio 源码归位验收

[决策](../adr/0047-dm-virtio-source-layout.md) · [范围](../superpowers/specs/2026-12-23-dm-virtio-layout.md) · [步骤](../superpowers/plans/2026-12-23-dm-virtio-layout.md)

`ff442701` → `da4e12bd`。split ring 归入 `devicemodel/core/`，随机数与 I²C 归入 `devicemodel/hw/`。原先按来源单列的目录不再保留，也不提供兼容链接。直接编译旧路径的外部脚本需调整；仓库内的 make 目标未改名。

## 构建与对照

基线上，直接编译三个目标路径均报 `No such file or directory`。独立工作树清理构建产物后运行 `make dm dm-x86`，分别对新旧产物执行 `cmp`，两项退出码均为 0。

| 产物 | 两版相同的 SHA-256 |
|---|---|
| `hyper-dm` | `0e1c8f1044d983b79630f38a3d728d8e2ce20534379d6a61991847c5d1ce824c` |
| `hyper-dm-x86` | `82fa8a328af1af88359c7ebc10309d16cfde98246b3833b7e7c114e74afd9695` |

`make host-test` 通过。队列、随机数、I²C 三个用例共 594 项断言，直接编译迁移后的源码。独立检查确认源码变更仅涉及项目自己的来源注释，版权头、许可、上游提交和修改说明保留。

`make -j4 test`：`ALL PASS`（879 秒）；`make test-linux`：`Linux XVM PASS`（370 秒）。Linux 门禁使用校验过的既有镜像，未重打包；新 DM 的等价性由上面的独立编译与二进制对照验证。

## 审查

R1，独立审查 `ff442701..da4e12bd` 无发现，必需门禁通过，可合入。试行记录：新派 5 次，独立验收与审查均未发现新增问题，约 22 分钟；各代理 token 和上下文压缩未采集。未在物理板上验证。Jira MCP 不可用，未同步。

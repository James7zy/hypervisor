# 按用途划分 Guest 运行代码与测试代码

> **Status:** Accepted（2026-12-22）。**归属:** 工程布局。迁移结果见[验收报告](../reports/2026-12-22-guest-test-layout.md)。

`guest/hsm/` 同时放着正式驱动和验收程序 `hsm_test.c`，而 x86 的 Guest 镜像构建脚本又在
`tests/x86/linux/`。只看代码在哪运行，无法判断新测试该放在哪里。

**决策：** 先按用途分，再按运行环境分。去掉自动化验收后，Guest 正常启动和运行仍需的代码与配置归
`guest/`；仅用于验证的代码统一归 `tests/`，即使它会被打进同一份 initramfs。

```mermaid
flowchart TD
    A{仅用于测试？} -->|否| G["guest/：HSM、启动脚本、按架构划分的设备树和内核配置"]
    A -->|是| T{测试职责}
    T -->|Linux 虚拟机内的驱动和工具| L["tests/guest/"]
    T -->|宿主机单元测试| H["tests/host/"]
    T -->|架构专项| B["tests/arm64/、tests/x86/、tests/svm/"]
    T -->|集成编排| I["tests/integration/"]
    T -->|静态检查和输出校验| C["tests/checks/"]
```

## 备选方案

不设 `guest/tests/`：它能把测试放在驱动旁边，却保留了两个测试入口。沿用 HSM 现有接口，
测试直接使用 `guest/hsm/hsm_uapi.h`；目录变化不需要引入 Adapter 或复制 ABI 头文件。

## 影响与迁移顺序

1. **先分离 Guest 测试。** 将 `guest/hsm/hsm_test.c` 和 `guest/` 下的测试专用目录（如
   `edu_dma/`、`vsock_echo/`）移入 `tests/guest/`。HSM 驱动和共享头文件留在 `guest/hsm/`。
2. **再整理其余目录。** 按上图归类测试脚本和架构测试；正式设备树、内核配置按架构归入
   `guest/arm64/`、`guest/x86/`，共用的 `initramfs-init.sh` 留在 `guest/`。仅供验收的配置仍归测试。

迁移前先核对并发分支涉及的路径。若有重叠，等相关改动合入或与负责人约定切换点后再迁移。
每一步将文件移动与 Makefile、镜像构建脚本、测试脚本及文档引用同步更新，保持镜像内路径和测试入口不变，
通过对应架构的构建和验收后再进行下一步。迁移前现有构建仍使用原路径。

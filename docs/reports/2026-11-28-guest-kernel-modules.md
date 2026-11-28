# 前置切片：guest 内核启用模块（HSM-001 前置）报告

> 日期：2026-11-28。分支 `feature/guest-kernel-modules`，合入 `dev`。
> Linear [H-111](https://linear.app/jamestam/issue/H-111/hsm-001-hsm-内核模块骨架与-ioctl-abi)。
> 设计：[spec](../superpowers/specs/2026-11-28-guest-kernel-modules-design.md)；
> 计划：[plan](../superpowers/plans/2026-11-28-guest-kernel-modules.md)。

## 交付

- **提交**：`20dee35`（唯一 test：guest 配置 + gate pin）；本 doc 提交。
- **guest 配置**：`guest/linux-6.12-qemu_virt.config` 从旧的 6.12.93/ARM GNU 14.2
  刷新为实际构建配置 6.12.103；`CONFIG_MODULES=y`、`CONFIG_MODULE_UNLOAD=y`、
  `CONFIG_LOCALVERSION="-hv"`；`MODULE_SIG`/`MODVERSIONS`/`MODULE_COMPRESS` 保持关闭。
- **Image**：`make clean` 后用 ARM GNU 13.3.1 全量重建，`arch/arm64/boot/Image`
  4.7 MB，sha256 `39d5bbaf…`，release `6.12.103-hv+`，provenance 字符串确认
  `aarch64-none-linux-gnu-gcc` / Arm GNU 13.3，不是旧 Ubuntu gcc。
  - 构建耗时 34 s（16 核）。
- **模块自检**：最小 `hello.ko` 构建成功，`modinfo -F vermagic` =
  `6.12.103-hv+ SMP mod_unload aarch64`，与 Image 的 release 一致。
- **gate pin**：`tests/linux-gate.sha256` 第 1 行更新为新 Image；initramfs 未变，
  第 2 行不变。

## 配置差异（范围锁）

两阶段 `olddefconfig`：

- **阶段 A（工具链基线）**：相对旧 `.config` 只出现
  `CONFIG_CC_VERSION_TEXT`/`CONFIG_GCC_VERSION`（130300→130301）、
  `CONFIG_GCC_PLUGINS=y`（三个插件仍关闭）、`CONFIG_RANDSTRUCT_*` 关闭、
  `CONFIG_LOCALVERSION="-hv"`。
- **阶段 B（模块）**：相对阶段 A 只出现 `MODULES`/`MODULE_UNLOAD`/`MODULE_*`、
  `EXECMEM`/`ARCH_WANTS_EXECMEM_LATE`/`STRICT_MODULE_RWX`，以及模块依赖的三个测试
  选项默认关闭（`TEST_ASYNC_DRIVER_PROBE`、`TEST_LOCKUP`、`ARM64_RELOC_TEST`）。
- 没有其它行为符号变化。

## 关卡①（架构师）

结论 **APPROVE_WITH_CHANGES**。三个阻塞项已修：

1. 单阶段 diff 会被工具链探测符号误伤 → 改两阶段基线（`.config.toolchain`）。
2. 旧对象可能混合进 Image → `make clean` 全量重建 + `strings` provenance 检查。
3. vermagic 可能随 dirty 状态漂移 → 显式 `CONFIG_LOCALVERSION="-hv"`；`hello.ko`
   vermagic 与 Image 一致。

非阻塞项：启用 `MODULE_UNLOAD`；`make modules` 生成 modpost/Module.symvers；旧
devlog 的 Ubuntu 工具链前缀已过时（新 devlog 记录当前配方，旧 devlog 按历史记录
不改）；记录 Image 尺寸远低于 64 MB gap；in-guest `insmod` 留给 HSM-001。

## 门禁

- `make test-linux` exit 0：`Linux XVM PASS`（新 Image、initramfs 未变）。
- `hello.ko` 构建成功、vermagic 匹配。
- `guest/linux-6.12-qemu_virt.config` 与树内 `.config` 一致；
  `tests/linux-gate.sha256` 与 `sha256sum` 一致。
- `make test` 未重跑：本片无 hypervisor 源码变化；上一片 `0120ad9` 全绿。Linux
  gate 是本片相关门禁。

## 关卡②（独立测试专家）

结论 **APPROVE**（一条非阻塞文档措辞）：

- 配置：`CONFIG_MODULES=y`、`MODULE_UNLOAD=y`、`LOCALVERSION="-hv"`，
  `MODVERSIONS`/`MODULE_SIG`/`MODULE_COMPRESS` 关闭；repo 配置与树内 `.config`
  的 `diff` 为空。
- pin：第 1 行 `39d5bbaf…` 与实际 Image 一致，第 2 行 initramfs 一致；旧 Image
  `8b518aa…` 会在 sha 校验处失败。
- provenance：Image 内只有 `aarch64-none-linux-gnu-gcc` / GNU ld 2.42 字符串，无
  Ubuntu；`CONFIG_CC_VERSION_TEXT` 一致。
- `hello.ko` 重新构建成功，vermagic `6.12.103-hv+ SMP mod_unload aarch64`，与 Image
  release 一致。
- `make test-linux` exit 0：`Image: OK`、`initramfs: OK`、`Linux XVM PASS`。
- `git diff --name-only 0120ad9..96b9868` 只有 4 个 doc + guest 配置 + sha pin；
  无 hypervisor 源码变化。
- 非阻塞：spec 原写 release `6.12.103-hv`，实际 `6.12.103-hv+`（无可用 tag 的后缀，
  不是 dirty）；已修正。独立复跑未重做全量 clean build（会改变 pinned sha），
  provenance 由 Image 字符串与配置证明。

## 已知缺口 / 风险

- 编译器从 Ubuntu 13.3 换为 ARM GNU 13.3.1，属于全量重建；行为差异由 Linux gate
  覆盖，真机/性能未验。
- release 带 `+`（内核 git 树非 tagged 版本）；对同一 commit 稳定，后续 HSM 模块
  必须在这棵树上构建。
- 模块签名/Modversions/压缩均关闭：只能加载本地构建、无签名的模块；真机安全策略
  不在本片。
- initramfs 未变；在 guest 内 `insmod`/`/dev/acrn_hsm` 测试留给 HSM-001。
- 内核 Image/.config 是外部构建产物；仓库只保存配置源与 sha pin。

## 下一步

HSM-001：内核模块骨架 + `/dev/acrn_hsm` 同型字符设备 + ioctl ABI + HVC 版本查询；
需要把 `.ko` 加进 initramfs 并在 guest 内加载（届时更新 initramfs 的 sha）。

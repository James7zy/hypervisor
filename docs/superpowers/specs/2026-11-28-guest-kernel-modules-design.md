# 前置切片：guest 内核启用模块（HSM-001 的前置）

> **Status:** 前置阶段（范围锁 + 时间盒）。日期 2026-11-28。时间盒：本会话内完成或回滚。
> 归属：解锁 S1 / HSM-001（[H-111](https://linear.app/jamestam/issue/H-111/hsm-001-hsm-内核模块骨架与-ioctl-abi)）。
> 不属于 H2/HV 特性；不改变 hypervisor 代码。

## 背景与事实

- Service VM 内核 `linux-6.12.103` 的 `.config` 里 `# CONFIG_MODULES is not set`，
  `/dev/acrn_hsm` 类内核模块无法编译/加载；HSM-001 与 HSM-007 因此阻塞。
- 当前 `arch/arm64/boot/Image` 是 2026-11-06 用 Ubuntu `aarch64-linux-gnu-gcc 13.3`
  构建的；本机已无该编译器，只有 ARM GNU `aarch64-none-linux-gnu-gcc 13.3.1`。
- repo 的 `guest/linux-6.12-qemu_virt.config` 是 **6.12.93 / ARM GNU 14.2** 的旧配置，
  与实际 6.12.103 树不一致；按 devlog 的配方复制它会改变内核版本/配置。本片顺带把
  这个配置源刷新为实际构建配置。
- Linux gate 固定校验 Image 与 initramfs 的 sha256（`tests/linux-gate.sha256`）。

## 目标

1. 在 6.12.103 树上启用 `CONFIG_MODULES`（及 `olddefconfig` 选出的依赖），用仓库已有的
   ARM GNU 13.3.1 工具链重建 `Image`。
2. 生成模块构建环境（`modules_prepare`），用一个最小外部模块证明 `CONFIG_MODULES=y`
   可用（不加载进 guest）。
3. 把实际构建的 `.config` 刷新回 repo 的 `guest/linux-6.12-qemu_virt.config`，消除
   6.12.93 漂移。
4. 更新 `tests/linux-gate.sha256` 的 Image 行；initramfs 不变，其 sha 不变。
5. `make test` / `make test-linux`（新 Image）全绿。

## 非目标

- 不写/不加载 HSM 驱动（HSM-001 的下一个切片）。
- 不改 initramfs、不改 guest DTB、不改内核源码、不升级/降级内核版本。
- 不做内核签名、模块压缩、模块卸载策略等额外配置；只接受 `olddefconfig` 的必要依赖。
- 不把内核 Image 或 `.config` 之外的大文件入库。

## 步骤

1. **备份**（已做）：`linux-6.12.103/.config.before-hv-modules`、
   `arch/arm64/boot/Image.before-hv-modules`。
2. **两阶段配置差异**（避免把工具链探测符号误判为越界）：
   - 恢复 `.config.before-hv-modules`；先设 `CONFIG_LOCALVERSION="-hv"`（稳定
     vermagic，不依赖树是否 dirty），再用新工具链 `olddefconfig`（**不启模块**），
     存为 `.config.toolchain`；这一步的差异只应来自工具链探测
     （`CONFIG_CC_VERSION_TEXT`、`CONFIG_GCC_VERSION`、`CONFIG_TOOLS_SUPPORT_RELR`
     等）与本片显式的 `LOCALVERSION`。
   - 再 `scripts/config -e MODULES -e MODULE_UNLOAD`，`olddefconfig`；与
     `.config.toolchain` 比较。允许的差异只有 `MODULES`/`EXECMEM`/`MODULE_*`/
     `STRICT_MODULE_RWX` 与工具链探测符号；出现其它行为符号即停止并记录。
3. **确定性全量重建**：`make clean`（已验证不会删除备份 Image），然后
   `make -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- Image modules`。
   记录耗时、Image 大小/sha；用
   `strings arch/arm64/boot/Image | grep -m1 'Linux version'` 证明构建器是
   `aarch64-none-linux-gnu` / Arm GNU 13.3，而不是旧 Ubuntu gcc。
4. **模块自检**：在 `/tmp/hvmod` 写最小 `hello` 模块并构建；
   `modinfo -F vermagic /tmp/hvmod/hello.ko` 必须与 Image 的 release/vermagic 一致
   （树的 `6.12.103+` 由 dirty tree 的 setlocalversion 决定；构建期间保留备份文件，
   构建后把备份移出树外，避免后续 `hello.ko` vermagic 漂移）。
5. **刷新 repo 配置**：把树内 `.config` 复制到
   `guest/linux-6.12-qemu_virt.config`；确认 `CONFIG_MODULES=y` 且无无关改动。
6. **更新 gate pin**：`tests/linux-gate.sha256` 第 1 行改为新 Image 的 sha256；第 2 行
   （initramfs）不变。
7. **验收**：`make test-linux`（新 Image）exit 0、`Linux XVM PASS`；
   `make test` 与 `test-linux` 的镜像校验通过；记录 Image 尺寸（远小于 64 MB gap）。
8. **失败回滚**：若构建或 gate 失败，恢复 `.config`/`Image` 备份与 sha 文件，记录
   失败证据，不把半成品留在树上。

## 验证

- `make test-linux` exit 0，`Linux XVM PASS`。
- `hello.ko` 构建成功，且 `modinfo -F vermagic hello.ko` 与 Image 的 release 一致。
- `strings Image` 显示 `aarch64-none-linux-gnu` / Arm GNU 13.3 构建器。
- 两阶段 diff：模块阶段相对 `.config.toolchain` 只出现允许的模块/工具链符号。
- `diff` 树内 `.config` 与 repo `guest/linux-6.12-qemu_virt.config` 为空。
- `tests/linux-gate.sha256` 与 `sha256sum` 一致。
- 记录内核版本、编译器版本、Image sha/大小、构建耗时。

## 风险与已知边界

- **编译器变更**：Ubuntu 13.3 → ARM GNU 13.3.1，属于全量重建；`make clean` + 
  provenance 检查防止混合 Image。行为差异由 Linux gate 覆盖，真机/性能不在本片验证。
- **配置漂移**：两阶段 diff 是范围锁；发现无关行为符号即停止并记录。
- **vermagic**：显式 `CONFIG_LOCALVERSION="-hv"` 后 release 为 `6.12.103-hv+`；
  末尾 `+` 来自 vendored 内核仓库没有可用 tag（`setlocalversion` 的 no-tag 后缀，
  不是 dirty 后缀）。Image 与后续模块构建共用该 release。
- **构建时间**：内核全量构建分钟级；若超时/失败，按步骤 8 回滚。
- `MODULE_UNLOAD` 显式启用（HSM 开发期需要 rmmod）；模块签名/压缩/Modversions 保持
  默认关闭。
- initramfs 未变；在 guest 内 `insmod` 留给 HSM-001。

# 前置切片计划：guest 内核启用模块

> 设计见 [spec](2026-11-28-guest-kernel-modules-design.md)。范围锁：只做启用模块、
> 重建 Image、刷新配置源、更新 gate pin、跑 Linux gate；时间盒本会话。
> 分支 `feature/guest-kernel-modules`，合入 `dev`。提交：1 个 test（配置+sha）+
> 1 个 doc（spec/plan/report/devlog）。

## 任务 0：备份（已完成）

- `linux-6.12.103/.config.before-hv-modules`
- `linux-6.12.103/arch/arm64/boot/Image.before-hv-modules`

## 任务 1：两阶段配置 + 全量重建

```sh
export PATH=/home/corsair/Music/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-aarch64-none-linux-gnu/bin:$PATH
cd /home/corsair/Music/virtual/linux-6.12.103

# 阶段 A：工具链基线（不启模块），稳定 vermagic
cp .config.before-hv-modules .config
./scripts/config --set-str LOCALVERSION "-hv"
make ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig
cp .config .config.toolchain
diff .config.before-hv-modules .config.toolchain   # 只应有 LOCALVERSION/工具链探测

# 阶段 B：模块
./scripts/config -e MODULES -e MODULE_UNLOAD
make ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig
diff .config.toolchain .config                     # 只应有模块相关符号

# 确定性全量重建
make clean
make -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- Image modules
strings arch/arm64/boot/Image | grep -m1 'Linux version'   # 必须是 aarch64-none-linux-gnu / 13.3
sha256sum arch/arm64/boot/Image
```

- 记录 `grep CONFIG_MODULES .config`、构建耗时、Image 大小/sha。
- 阶段 B 的 diff 出现非模块行为符号 → 停止并记录（范围锁）。

## 任务 2：外部模块自检 + vermagic

```sh
mkdir -p /tmp/hvmod
cat > /tmp/hvmod/hello.c <<'EOF'
#include <linux/module.h>
static int __init h(void) { return 0; }
static void __exit x(void) {}
module_init(h); module_exit(x);
MODULE_LICENSE("GPL");
EOF
cat > /tmp/hvmod/Makefile <<'EOF'
obj-m := hello.o
EOF
make -C /home/corsair/Music/virtual/linux-6.12.103 M=/tmp/hvmod \
     ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- modules
ls -l /tmp/hvmod/hello.ko
modinfo -F vermagic /tmp/hvmod/hello.ko
make -s -C /home/corsair/Music/virtual/linux-6.12.103 \
     ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- kernelrelease
```

- `vermagic` 必须含 `6.12.103-hv`，与 Image 的 `Linux version` 一致。
- 构建后删除树内 `.config.toolchain`；备份文件保留在树外（`/tmp/hv-kernel-backup/`），
  避免影响后续构建的 dirty 状态；`LOCALVERSION` 已固定 release，不依赖 dirty。

## 任务 3：刷新配置源与 gate pin

```sh
cp /home/corsair/Music/virtual/linux-6.12.103/.config \
   /home/corsair/Music/virtual/hypervisor/guest/linux-6.12-qemu_virt.config
cd /home/corsair/Music/virtual/hypervisor
sha256sum /home/corsair/Music/virtual/linux-6.12.103/arch/arm64/boot/Image
# 更新 tests/linux-gate.sha256 第 1 行；第 2 行（initramfs）不变
```

## 任务 4：Linux gate

```sh
export PATH=/home/corsair/Music/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-aarch64-none-linux-gnu/bin:$PATH
cd /home/corsair/Music/virtual/hypervisor
make qemu_virt_defconfig
make test-linux        # 期望 exit 0、Linux XVM PASS
```

- 若失败：恢复 `.config`/`Image` 备份与 `tests/linux-gate.sha256`，记录门禁原文，
  本片转为“已知阻塞”。

## 任务 5：文档与收尾

- `docs/reports/2026-11-28-guest-kernel-modules.md`：构建命令、耗时、Image sha、
  模块自检、Linux gate 原文、风险。
- `docs/devlog/2026-11-28-guest-kernel-modules.md`：以后复现的步骤（与既有
  linux-gate-rebuild devlog 互链）。
- 提交：`[tests][test] guest: enable kernel modules and refresh the linux gate image`；
  `[docs][docs] guest: modules prerequisite spec, plan, report and devlog`。
- 合入 `dev`，Linear H-111 评论：前置解除，HSM-001 可开工。

## 完成判据

- `CONFIG_MODULES=y`；`hello.ko` 构建成功；
- `tests/linux-gate.sha256` 与新 Image 一致；
- `make test-linux` exit 0；
- repo 配置与树内 `.config` 一致；
- 文档与 Linear 同步。

# guest 内核启用模块：构建与复现

> 2026-11-28。前置切片，解锁 HSM-001。测试提交 `20dee35`，报告见
> [切片报告](../reports/2026-11-28-guest-kernel-modules.md)，设计见
> [spec](../superpowers/specs/2026-11-28-guest-kernel-modules-design.md)。

## 为什么

HSM-001 要在 Service VM 里提供 `/dev/acrn_hsm` 同型字符设备，当前 guest 内核
`# CONFIG_MODULES is not set`，模块无法编译/加载。本片只做前置：开模块、重建 Image、
刷新配置源与 gate pin，**不写驱动**。

## 当前构建事实

| 项 | 值 |
|---|---|
| 内核 | 6.12.103 |
| 编译器 | ARM GNU `aarch64-none-linux-gnu-gcc 13.3.1` |
| release | `6.12.103-hv+`（显式 `CONFIG_LOCALVERSION="-hv"`；`+` 来自非 tagged git 树） |
| Image | 4.7 MB，sha256 `39d5bbaf…` |
| 模块 vermagic | `6.12.103-hv+ SMP mod_unload aarch64` |
| 模块签名/Modversions/压缩 | 均关闭 |

旧的 [2026-11-06 linux gate 重建](../devlog/2026-11-06-linux-gate-rebuild.md) 配方用的是
Ubuntu `aarch64-linux-gnu-gcc`；本机已无该编译器。**当前配方以本文为准**，旧 devlog
按历史记录保留、不修改。

## 配方

```sh
export PATH=/home/corsair/Music/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-aarch64-none-linux-gnu/bin:$PATH
cd linux-6.12.103

# 阶段 A：工具链基线（不启模块），显式稳定 localversion
cp .config.before-hv-modules .config       # 旧配置备份
./scripts/config --set-str LOCALVERSION "-hv"
make ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig
cp .config .config.toolchain

# 阶段 B：模块
./scripts/config -e MODULES -e MODULE_UNLOAD
make ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig

# 全量重建（必须 clean，避免混合旧 Ubuntu 对象）
make clean
make -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- Image modules

# provenance：必须是 aarch64-none-linux-gnu / Arm GNU 13.3
strings arch/arm64/boot/Image | grep -m1 'Linux version'
sha256sum arch/arm64/boot/Image
```

外部模块自检：

```sh
mkdir -p /tmp/hvmod && cd /tmp/hvmod
printf '#include <linux/module.h>\nstatic int __init h(void){return 0;}\nstatic void __exit x(void){}\nmodule_init(h); module_exit(x);\nMODULE_LICENSE("GPL");\n' > hello.c
printf 'obj-m := hello.o\n' > Makefile
make -C ~/Music/virtual/linux-6.12.103 M=$PWD ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- modules
modinfo -F vermagic hello.ko   # 6.12.103-hv+ SMP mod_unload aarch64
```

## 配置源与 gate pin

- 把树内 `.config` 复制到 `guest/linux-6.12-qemu_virt.config`（旧的 6.12.93/14.2
  配置已刷新）。
- `tests/linux-gate.sha256` 第 1 行改为新 Image；initramfs 未变。

## 验证

- `make test-linux` exit 0：`Linux XVM PASS`。
- `hello.ko` 构建成功，vermagic 与 Image 一致。
- 范围锁：两阶段 diff 只出现工具链/模块相关符号（详见报告）。

## 已知限制

- 只能加载本地构建、无签名的模块；真机安全策略另说。
- Image/.config 是外部构建产物；仓库只存配置源与 sha。
- 在 guest 内 `insmod` 与 `/dev/acrn_hsm` 测试属于 HSM-001。

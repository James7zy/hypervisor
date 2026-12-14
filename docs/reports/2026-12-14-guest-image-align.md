# 静态 Linux VM 的 Image 按 2 MB 对齐：切片报告

> 日期：2026-12-14。HV-132（DM-002 Guest 镜像加载与 boot protocol）的 ARM 修正。设计见 [spec](../superpowers/specs/2026-12-14-guest-image-align.md)。subagent 分派试行（HV-297）的第 2 个切片，按豁免条款执行：改动少于约 50 行，由一个研发 subagent 同时写 RED 和 GREEN。

## 改了什么

| commit | 内容 |
|---|---|
| `0346380b` | qemu_virt 的 `BOARD_LINUX_IMAGE_PA` / `BOARD_LINUX2_IMAGE_PA` 从 RAM + `0x80000` 改到 RAM 起点（`0x80000000`、`0xC0000000`），入口随之变成 IPA `0x40000000`；`scripts/run-qemu.sh` 的 loader 地址和地址表同步改；RK3588 的 `board.h` 只加了一条 `shortcut:` 注释。 |
| `a110443e` | Linux gate：VM0 和 VM1 的内核日志里必须有 `Booting Linux`，而且不能有 `Kernel image misaligned`。 |

仓库外的 `remote-gate/optee-run.sh`（xtest2 场景）也按新地址改了，本机和 D 上的两份都改了。

## 原因

- `booting.rst` 要求 Image 放在“2 MB 对齐的基址 + `text_offset`”。Linux 5.8 起 `text_offset` 为 0，6.12 在 `setup_arch` 里检查 `_text` 是否 2 MB 对齐，不对齐就报固件 bug 警告。
- DM 拉起的 VM2 早已按 Image 头放置，只有静态 VM 还沿用旧值。

## 核对过的地方

- **RAM 起点到 +0x80000 之间没有别的用途**：
    - 设备树里没有预留区，也没有 spin table（CPU 启动用 PSCI）；
    - EL2 自己的内存（Stage-2 池、SMMU 表、ITS 表、VM1 的启动拷贝）都不在任何 VM 的 RAM 里。
- **VM1 重启不受影响**：VM1 重启时拷回和清零的是整个 `[RAM, +0x5000000)`，本来就包含 +0 处。
- **钉住的 Image 能放下**：`image_size` 是 0x770000（约 7.4 MB），离 +0x2000000 处的 DTB 还很远。

## 已接受的差异

- **RK3588 仍是 RAM + `0x80000`**：加载地址写在上板脚本 `hv-boot-linux*.py` 的 U-Boot 命令里，要和 `board.h` 一起改并上板验证（`shortcut:`）。
- **只检查首次启动**：断言只看两个 VM 第一次启动的日志。VM1 被 hypervisor 重启时用同一份镜像、同一个入口，结果相同。

## 验证

- **RED**：在改动前的代码上，VM0 的断言失败：`[Firmware Bug]: Kernel image misaligned at boot, please fix your bootloader!`。
- **门禁** @`a110443e` 全部 rc=0：host-test、test-linux、test-x86（svm）、test、vmx、rk3588 build。由测试专家 subagent 在 detached worktree 上独立跑，QEMU 门禁在 D 上。
    - test-linux 输出 `vm0: Image 2 MB aligned, no misaligned warning`，`vm1` 同样；VM1 两次被 hypervisor 重启都回到 shell；`grep -c "Kernel image misaligned" g-linux.log` 为 0。
- **独立审查：PASS with minors**，已处理：
    - 仓库外 `optee-run.sh` 的加载地址；
    - 三处规范文档过时：`guest-initramfs.md` 的地址表、`stage2.md` 的示例、ADR-0038 的修订；
    - spec 里写错的一个数字。

## 试行度量（HV-297）

1. **新派 subagent 3 次**（豁免：研发一次做 RED 和 GREEN，加关卡②的门禁和审查）。token：研发约 119k，门禁约 55k，审查约 120k。
2. **主会话上下文压缩**：没有。
3. **独立验收和审查发现、研发自测没发现的问题**：审查发现 3 个。
    - 仓库外脚本会挂住：它不在研发的检查范围里，主会话交接时也没提到这个目录；
    - 两处规范文档过时（研发自己报了第三处）；
    - spec 里一个数字写错（属于主会话）。
4. **墙钟**：约 60 分钟，其中 RED 和 GREEN 各跑了一轮 Linux gate，门禁跑了一轮。

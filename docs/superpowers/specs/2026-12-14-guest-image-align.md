# 静态 Linux VM 的 Image 按 2 MB 对齐放置：设计

> 日期：2026-12-14。HV-132（DM-002 Guest 镜像加载与 boot protocol）的 ARM 修正。
> 参考：Linux `Documentation/arch/arm64/booting.rst` 第 4 节（Image 放在“2 MB 对齐的基址 + text_offset”，任意可用 RAM 内）；Linux 6.12 `arch/arm64/kernel/setup.c` 的 `Kernel image misaligned at boot` 检查（`MIN_KIMG_ALIGN` 为 2 MB）；本仓库 `devicemodel/arch/arm64/launch.c`（VM2 已按 Image 头放置）。

## 问题

- qemu_virt 上 VM0（Service VM）和 VM1 的 Linux 启动时都报 `[Firmware Bug]: Kernel image misaligned at boot, please fix your bootloader!`。这一条记在 `docs/reports/2026-12-10-rk3588-linux-vms.md` 的已知缺口里。
- 原因：`BOARD_LINUX_IMAGE_PA` 和 `BOARD_LINUX2_IMAGE_PA` 是 RAM 起点加 `0x80000`。这是 Linux 5.8 以前的 `text_offset`；6.12 的 Image 头里 `text_offset` 是 0，内核要求 `_text` 2 MB 对齐。
- 后果：内核映像无法用 2 MB 块映射，相当于违反 boot protocol，固件 bug 警告每次启动都出现。

## 设计

- **只改常量**：qemu_virt 的两个 `*_IMAGE_PA` 改为各自 RAM 起点加 0（`0x80000000`、`0xC0000000`）。
    - 入口 `.entry` 仍由 `IMAGE_PA - RAM_PA + RAM_IPA` 推出，变成 IPA `0x40000000`；
    - DTB（+0x2000000）和 initramfs（+0x4000000）不动；
    - Image 放在 +0 处，要小于 32 MB 才不碰到 +0x2000000 的 DTB。钉住的 gate Image 头里 `image_size` 是 0x770000（约 7.4 MB）。
- **加载方**：`scripts/run-qemu.sh` 的 QEMU loader 地址，以及注释里的地址表，与 `board.h` 同步改。
- **VM1 重启**：从 `BOARD_LINUX2_BOOT_COPY_PA` 拷回 `[RAM_PA + BOOT_OFF, + BOOT_LEN)` 这整段，其中已经包含 +0 处的 Image，不用改。
- **不采用的方案**：
    - 运行时读 Image 头再决定入口。静态 VM 的镜像由外部加载器（QEMU loader、U-Boot）放好，hypervisor 不加载镜像，所以运行时读头多一层间接，却省不掉加载方的地址。
    - DM 读头的做法是因为 DM 自己加载镜像，这里情况不同。
- **RK3588 不在本片**：它的加载地址写在上板脚本的 U-Boot 命令里，`board.h` 的常量要和脚本一起改，并且要上板验证。本片在 rk3588 的 `board.h` 上加一条 `shortcut:` 注释，下次上板时一起改。
- **其他 RAM 低端用途**：动手前要确认 RAM 起点到 +0x80000 之间没有被别的东西占用，例如 spin table、预留区或测试探针。实现者核对后写进 commit 说明。

## 验收

- **Linux gate**（`make test-linux`）：VM0 和 VM1 的内核日志里都没有 `Kernel image misaligned`。用现有的 dmesg 检查方式断言，两个 VM 各一条。在改动前的代码上这两条断言必须失败。
- **回归**：`make test`、`make test-linux` 的其余场景（包括 VM1 被 hypervisor 重启）、x86 门禁、RK3588 构建都不回退。
- **不需要 host 测试**：改的是常量和加载地址，没有新逻辑。

# DM 经 usbdevfs 直通 Service VM 的 USB 设备：切片报告

> 日期：2026-12-14。HV-66（DM-018）第 5 片的后半（5b）。设计见 [spec](../superpowers/specs/2026-12-14-usb-passthrough.md)；前半见 [Service VM 的 USB 主控制器](2026-12-14-service-vm-usb-host.md)。

## 改了什么

| commit | 内容 |
|---|---|
| `f16611fb` | `usb_pt.c`（`usb_dev_ops` 的第二个实现）；`usb_dev_ops` 加可选的 `cancel`，`xhci.c` 的 `dev_cancel` 在端点停止、drop / 重新 add、Reset Device、Disable Slot、HCRST 时调用；`dm_add_fd_ev`（每源事件，上限 12 → 14）；`--vusb-pt USBFS`。 |
| `5778f149` | host 测试扩到 525 条断言：假 usbfs，描述符放在临时文件里，ioctl 打桩。Linux gate：QEMU 开 QMP socket，Service VM 的 QEMU USB keyboard 直通给四 vCPU 的 VM2，`sendkey a` 在 VM2 读到。initramfs 只换 `/hyper-dm`：`7c63b927` → `4f91fba5`，本机和 D 都已换，备份 `*.pre-usbptdm`。 |

## 设计要点

- **单线程 usbfs**：
    - 控制传输用同步 `USBDEVFS_CONTROL`；
    - bulk 和 interrupt 每端点一个 URB，`data()` 回 -EAGAIN（NAK），直到 DM 主循环在 POLLOUT 上收割它，再用 `wake` 重跑该端点的传输环；
    - 不用 libusb，也不用线程。ACRN 的 `usb_pmapper.c` 用的是 libusb 加事件线程。
- **usbfs 要自己处理的请求**：
    - `SET_ADDRESS` 不下发；
    - `SET_CONFIGURATION` 只认设备现有的配置；
    - `SET_INTERFACE` 和非 0 端点的 `CLEAR_FEATURE(HALT)` 换成 usbfs 的 ioctl。
- **取消**：先收割一次，已完成的 URB 先完成它的 TD；然后 `DISCARDURB`，收割时丢弃。被丢弃的 URB 收割后也唤醒端点，取消后新排的 TD 能拿到自己的 URB。

## 已接受的差异（`ponytail:`）

- 同步控制传输最长占住 DM 循环 1 s。
- 只能设现有配置；等时端点 stall。
- 失败的 URB 一律报 stall；拔出的设备对 guest 仍显示已连接（已解决，见[拔出报告](2026-12-14-usb-pt-unplug.md)）；DM 放手后 Service VM 的驱动不会重新绑回。
- 超过 4 KB 的控制传输由 usbfs 拒绝（stall）。

## 验证

- **host 测试 `xhci_test`：525 条断言。** 覆盖打开时的拒绝路径、速度换算、接口接管、各类控制传输、interrupt 和 bulk 的完成、stall、所有取消路径、不能传的端点，以及设备拔出。
- **变异测试**：第一轮 31 个，5 个存活：
    - 1 个是冗余代码，删掉；
    - 4 个补了测试。
    - 审查修复后又加 7 个，全部 37 个杀死。
- **ASan + UBSan（含 `bounds-strict`）**：全套无报告。
- **Linux gate**：
    - VM2 的 `1-2` 是 `0627:0001`、480 Mbit/s、"QEMU USB Keyboard"，由 usbhid 驱动；
    - QMP `sendkey a` 后，VM2 读到 `MSC_SCAN 0x70004`、`KEY_A` 1 / 0 和两个 `SYN`；
    - DM 计数：16 条命令、62 个事件、48 个中断。
    - 第一次跑没有读到事件。原因不在直通：`/vinput dump` 要求设备有 `ABS_X`，键盘没有。改成 `dd` + `od` 读原始 `input_event`。
- **独立审查：PASS with minors。** 已修：
    - guest 的 SET_ADDRESS 会改真实设备的地址；
    - 取消时丢掉已完成 URB 的结果（会丢 IN 数据或重发 OUT）；
    - Configure 重新 add 时没有取消；
    - EP0 的 CLEAR_FEATURE 被错误地换成 CLEAR_HALT；
    - Configure drop、Disable Slot、Reset Device 三条取消路径缺测试；
    - 自动重复事件可能让 gate 误报；
    - 已知限制补了 `ponytail:` 注释。
- **门禁** @`5778f149` 全部 rc=0：host-test、test、test-linux、test-x86（svm）、vmx、rk3588 build，QEMU 门禁在 D 上跑。

# USB 直通设备热拔：guest 看到断开

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口，见 [usb-passthrough 报告](../../reports/2026-12-14-usb-passthrough.md)：“拔出的设备对 guest 仍显示已连接”。时间盒约 2 小时。

## 背景

- `devicemodel/hw/usb_pt.c` 通过 usbfs 把 Service VM 的 USB 设备借给 VM2。设备从 Service VM 消失时（物理拔出，或 QEMU 里 `device_del`），usbfs 的 fd 返回 `ENODEV`，或者 poll 到 `POLLERR`/`POLLHUP`。
- 现在的处理：`reap` 碰到 `ENODEV` 就停下。VM2 的端口仍显示已连接，传输永远 NAK，guest 里的驱动一直等。
- 头注释的 `ponytail:` 写着“设备消失后仍显示已连接……等设备会来会走时再做”。现在 gate 里已经有真实的借出设备（U 盘、键盘），条件满足。
- ACRN 的做法：`pci_xhci_native_usb_dev_disconn_cb` 调用 `pci_xhci_disconnect_port`，清掉 CCS 和 PED，置 CSC，发 Port Status Change Event。

## 设计

- **模式**：Observer，照 `struct usb_dev` 现有的 `wake` 钩子：
    - 新增一个由控制器设置的钩子 `void (*detach)(struct usb_dev *u)`；
    - 设备发现自己消失时调用一次；
    - 不另造事件机制。
- **usb_pt 一侧**：
    - 以下任一情况都算设备消失：`reap` 读到 `ENODEV`；fd poll 到 `POLLERR`/`POLLHUP`（不采用，见“RED 之后补定”）；控制传输、提交 URB 或任何其他 usbfs ioctl 返回 `ENODEV`。
    - 处理：停用 fd 事件源（`dm_enable_fd(fd, 0)`），标记自己已消失，调用 `u->detach(u)`，只调一次。
    - 之后 `request` 和 `data` 一律返回 stall 或错误，不再碰 fd；`cancel` 只做清理，不再调 ioctl。
    - fd 留到 DM 退出时再关。
- **xHCI 一侧**（`xhci.c`），`detach` 回调做三件事：
    1. 先对这个设备做 `cancel(u, -1)`，丢掉它在途的传输；
    2. `dev_at[p] = NULL`；
    3. PORTSC 清掉 CCS、PED，链路状态改成 RxDetect，置 CSC，经 `port_change` 发一次 Port Status Change Event。
- **slot 不由控制器主动拆**：
    - 按 xHCI 规范，slot 要等驱动发 Disable Slot。
    - 在那之前，门铃或 Configure Endpoint 命令碰到一个已经没有设备的 slot，要答一个合理的完成码（定为 USB Transaction Error，见“RED 之后补定”），不能解引用 NULL。
    - 实现者要列出 xhci.c 里所有通过 slot 找设备的地方，逐个处理。
- **控制器复位以后**：`xhci_reset` 按 `dev_at[]` 重建端口状态，设备消失后那个端口就是空的。
- **热插（重新插回）不做**：需要监听 Service VM 的 udev 或 netlink，规模更大，记为已知缺口。

## 不做

- 热插和重新接回。
- DM 放手后 Service VM 驱动重新绑定（`USBDEVFS_CONNECT`）。
- tablet：它是模拟设备，不会消失。

## 验收

1. **host 测试**（`tests/host/xhci_test.c` 和 usb_pt 的测试，RED 先写）：
    - 设备调用 `detach` 后：PORTSC 的 CCS 和 PED 都清零、CSC 置位，恰好一个 Port Status Change Event，中断照常发出。
    - 之后门铃敲到这个 slot 的端点：不会调用设备的 ops，不会崩溃，回一个错误完成码。
    - Disable Slot 照常成功，控制器复位以后端口为空。
    - usb_pt：用测试替身让 `REAPURBNDELAY` 和控制 ioctl 返回 `ENODEV`，`detach` 恰好调用一次，之后不再有 ioctl。
2. **Linux gate**（`tests/run_linux_xvm_test.py`，U 盘那一段之后，或者另起一段）：
    - VM2 借着 U 盘时，通过外层 QEMU 的 QMP 执行 `device_del`，把 U 盘从 Service VM 拔掉。
    - 断言：VM2 的 dmesg 出现 `USB disconnect`；DM 不退出；VM2 之后照常关机，DM 退出码为 0。
    - 如果后面的场景还要用这个 U 盘，就用 `device_add` 插回 Service VM。
    - 实现者先确认 QEMU 的 usb-storage 支持 `device_del`，以及 `bus=usb-bus.0` 下的 id。
3. **全量门禁**：`gates.sh` 全部 rc=0。
    - 本片改了 DM，所以 arm64 的 `/hyper-dm` 和 x86 的 `bin/hyper-dm` 都要换进 gate 镜像，并重新 pin。
    - 关卡②要加跑 `test-x86-dm`（svm 和 vmx 各一次）。

## 交接注意（复盘建议 1）

- **仓库外**：`hv-artifacts/remote-gate` 的脚本不用改。
- **gate 镜像**：改 DM 之后，架构师负责换 arm64 的 `/hyper-dm` 和 x86 的 `bin/hyper-dm`，并重新 pin。

## RED 之后补定（2026-12-14）

- **完成码**：门铃碰到设备已经消失的 slot，答 **USB Transaction Error（4）**，端点进入 Halted（xHCI 1.2 表 6-90 和 4.10.2）。原文“或 Slot Not Enabled”是错的，因为 slot 仍处于启用状态。
- **Configure Endpoint、Stop Endpoint、Disable Slot**：在设备消失的 slot 上照常成功。它们只改 context；Linux 断开设备时就是这样收尾的。
- **在途的 TD**：detach 时不为它们单独发事件，只发一个 Port Status Change。Linux 会用 Stop Endpoint 收尾。
- **POLLERR 和 POLLHUP**：DM 的 fd 回调拿不到 revents，所以统一通过 reap 读到的 `ENODEV` 发现设备消失。
- **gate**：
    - Makefile 给 usb-storage 加 `id=usbstick`；
    - QEMU 拔掉设备时会一并删掉它的 `-drive` 后端，所以不插回；后面的场景也不再用这个盘。

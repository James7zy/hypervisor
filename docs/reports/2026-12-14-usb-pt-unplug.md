# 直通的 USB 设备拔出后离开端口：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口“拔出的设备对 guest 仍显示已连接”，来自 [usb-passthrough 报告](2026-12-14-usb-passthrough.md)。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-unplug.md)。

## 改了什么

| commit | 内容 |
|---|---|
| `615cdab6` | `struct usb_dev` 加 `detach` 钩子；usb_pt 遇到 `ENODEV` 时调用它；xHCI 的 `xhci_detach` 把端口清空。 |
| `867d5f8e` | host 测试：xhci_test 721 条断言，含 detach 用例和 usb_pt 的 `pt_unplug` 用例。Linux gate 场景 6 加 QMP `device_del`。两个 gate 的 initramfs 重新 pin（arm64 `57f78033`，x86 `3210788b`），里面只换了 DM。 |

### `615cdab6` 的行为

- **模式**：Observer。
    - `detach` 由控制器设置，和 `wake` 放在一起；
    - 设备发现自己消失时调用一次，不另造事件机制。
- **usb_pt**：
    - 发给设备的 usbfs ioctl 都经过 `pt_ioctl`，包括 CONTROL、SETINTERFACE、CLEAR_HALT、SUBMITURB、DISCARDURB 和 REAPURBNDELAY。
    - 任何一个返回 `ENODEV`，就调用 `pt_lost()`：停止监听 fd，调用 `detach`。它是幂等的，只生效一次。
    - 之后请求一律失败，传输一律 stall，reap 立即返回，cancel 不再调 ioctl。这样 detach → cancel → reap → ENODEV 的循环也就断了。
    - 打开设备时的 ioctl 不经过 `pt_ioctl`：那时设备还没借出，失败就直接释放。
    - fd 留到 DM 退出时再关。
- **xHCI 的 `xhci_detach`**：
    1. 先 `cancel(u, -1)`，丢掉这个设备在途的传输；
    2. `dev_at[p] = NULL`；
    3. PORTSC 清掉 CCS、PED、PLS 和速度，链路状态改成 RxDetect；
    4. 置 CSC，经 `port_change` 发一个 Port Status Change Event。
- **slot 留给 guest，直到它发 Disable Slot**：
    - 之后敲到这个 slot 的 TD 找不到设备，以 USB Transaction Error（4）完成，端点进入 Halted；
    - Stop Endpoint、Configure Endpoint、Disable Slot 照常成功。
- **参考**：ACRN 的 `pci_xhci_disconnect_port`。

### 否决的方案

- **答 Slot Not Enabled**：slot 仍处于启用状态，这个完成码不符合规范。spec 初稿写过，RED 之后改正。
- **照 QEMU 那样忽略门铃**：guest 的 TD 永远不完成，驱动会一直等。

## 验证

- **host 测试**：`xhci_test` 721 条断言。
    - detach 用例：PORTSC 变化、恰好一个事件、之后门铃回 USB Transaction Error、命令照常成功、端口复位和 HCRST 之后端口仍空。
    - `pt_unplug` 用例：假 usbfs 在设备消失后对 reap 以外的调用都答 `ENODEV`。`detach` 恰好调用一次，之后不再有 usbfs 调用。
- **Linux gate 场景 6**：VM2 借着 U 盘时，通过外层 QEMU 的 QMP 执行 `device_del usbstick`（`usbstick` 是 Makefile 给 usb-storage 加的 id）。
    - VM2 的 dmesg 出现 `USB disconnect`，`/dev/sda` 消失；
    - DM 仍在运行，VM2 照常回应 `echo`；
    - VM2 `poweroff` 后 DM 退出码为 0；
    - 拔之前的写入照常在 host 的 backing file 里找到。
    - 不插回：QEMU 拔掉设备时会一并删掉它的 `-drive` 后端，后面的场景也不再用这个盘。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/unplug/`，候选提交 `867d5f8e`。15:19 到 15:44 跑完，全部 rc=0：

- host-test；
- test-linux；
- test（58 个场景 ALL PASS）；
- test-x86（svm）和 vmx 下的 test-x86；
- rk3588 build；
- svm 和 vmx 下各一次 `test-x86-dm`。

**镜像 pin**：

| 架构 | initramfs | 里面的 DM |
|---|---|---|
| arm64 | `57f78033` | `/hyper-dm` `e4308885` |
| x86 | `3210788b` | `bin/hyper-dm` `eb3d8f23` |

旧镜像留作 `*.pre-unplugdm`。

## 独立审查：PASS with minors，3 条说明，均不改

1. **拔出时正在传输的 TD**：detach 之前那次 reap 会让它以 Stall 完成。已有的“失败的 URB 一律报 stall”说明已经覆盖这种情况，Linux 能恢复。
2. **其他端点上已完成但没收割的 URB**：设备消失后就被丢掉。
    - 不会 use-after-free：usbfs 只在 reap 时写用户缓冲区；
    - 这些 async 在 DM 退出、关 fd 时释放。
3. **Service VM 的 xHCI 进入 HALTED 时也返回 `ENODEV`**：会被当成拔出处理，可以接受。

## 流程

- **subagent 分派 5 次**：RED、GREEN、关卡②门禁、审查、本文档。
- **事故：两个会话共用 gates.sum**：
    - 15:10 到 15:14，另一个本地会话在 develop 上跑 `gates.sh`，写的是同一份 `gates.sum` 和 `g-*.log`。
    - 它的 test-linux rc=2 是因为镜像已经换掉，pin 不匹配，与本片无关。
    - 本片的证据只取 `rk3588-gates/unplug/` 下按目标分开的日志。
- **第一次 `gates.sh`（约 12:00）被会话重启杀掉**。

## 墙钟

- 约 4 小时（spec 约 11:4x，最后一个门禁 15:44 结束），其中约 3 小时因会话重启白白损失：
    - 两个提交在 11:53 到 11:59 写成；
    - 第一次门禁约 12:00 开始，被会话重启杀掉；
    - 重跑从 15:19 到 15:44。

## 已知缺口

- ~~**重新插回**：需要监听 Service VM 的 udev 或 netlink。~~ 已解决（同一物理端口），见[插回报告](2026-12-14-usb-pt-replug.md)。
- ~~**DM 放手后 Service VM 驱动重新绑定**（`USBDEVFS_CONNECT`）。~~ 已解决，见[归还报告](2026-12-14-usb-pt-rebind.md)。
- **旧 slot 指向新设备**：将来做重新插回时，guest 还没 Disable Slot 的旧 slot 不能落到新设备上。已改为 `shortcut:` 前提（见[插回报告](2026-12-14-usb-pt-replug.md)）：依赖 guest 在识别插回的设备前先 Disable Slot。
- **传输中途的 `ENODEV` 报成 Stall**，不是 Transaction Error。
- **gates.sum 只能有一个写者**：多个会话不能共用它。建议每个会话用自己的输出目录，本片不改脚本。

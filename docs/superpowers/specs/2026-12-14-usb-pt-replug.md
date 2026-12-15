# USB 直通设备插回：同一物理端口重新借出

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口，见 [usb-pt-unplug 报告](../../reports/2026-12-14-usb-pt-unplug.md) 和 [usb-pt-rebind 报告](../../reports/2026-12-14-usb-pt-rebind.md)：“消失的设备插回后不会重新借出”。时间盒约 2.5 小时。

## 背景

- 现在 `--vusb-pt /dev/bus/usb/BBB/DDD` 按 usbfs 节点借出设备。设备拔掉后，端口在 VM2 里断开（热拔片）。插回时内核给它一个新的设备号（DDD 变了），DM 不知道，VM2 看不到它。
- ACRN 按物理端口借设备：`usb_pmapper.c` 通过 libusb hotplug 收到 connect 事件（`usb_dev_native_sys_conn_cb`），交给 xHCI 的 `pci_xhci_native_usb_dev_conn_cb`，按 bus 和端口路径找到对应的虚拟端口，重新接上。
- 我们没有 libusb。同样的信息可以从内核的 uevent 拿到：`NETLINK_KOBJECT_UEVENT` 套接字上的 `add@…/2-1` 消息带 `SUBSYSTEM=usb`、`DEVTYPE=usb_device`、`DEVNAME=bus/usb/002/003`。

## 设计

- **身份**：借出时记下设备的端口路径（sysfs 名，如 `2-1`）。可以从 usbfs 文件 `fstat` 得到 `st_rdev`，再读 `/sys/dev/char/MAJ:MIN` 链接的末段。
- **监听**：设备消失（`pt_lost`）之后，usb_pt 开一个 netlink uevent 套接字，作为 DM 的 fd 事件源（`dm_add_fd`）。只在有设备消失时才开，并且只开一个，所有消失的设备共用。
    - `DM_FD_SOURCES` 从 14 加到 15，并更新它上面的注释。
- **插回**（事件种类、fd 事件源与失败处理见下文“RED 之后补定”）：收到 `add` 事件，`DEVTYPE=usb_device` 且端口路径和某个消失的设备一致时：
    - 打开 `/dev/` + `DEVNAME`，按 `usb_pt_new` 的流程重新拿下它的接口；
    - **复用同一个 `struct usb_pt` 和 `struct usb_dev`**：换上新的 fd，清掉 `gone`，重新登记 fd 事件源（作废，见“RED 之后补定”）；
    - 再通过控制器设置的新钩子通知 xHCI：设备回来了。
- **xHCI 一侧**：照 `wake`、`detach` 的 Observer 形态，再加一个控制器设置的钩子（如 `attach`）。
    - `xhci_detach` 要记住设备离开的端口（例如在 `struct xhci` 里记一个 `left[p] = u`，或在 `xhci_attach` 时记下端口）。
    - 回来时：`dev_at[p] = u`；PORTSC 设成 `port_connected(u)`（CCS 置位；guest 的 WAKE 位保留，见“审查之后补定”）；通过 `port_change(x, p, XHCI_PS_CSC)` 发 Port Status Change Event。控制器停着时只置位，不发事件，和 `detach` 一样。
    - 速度必须和端口相符（USB 3 设备只能接 3、4 号端口）。不符就不接，打印一行（记录保留，见“RED 之后补定”；设备仍被拿着，见“审查之后补定”）。
- **旧 slot**：Linux 的 hub 驱动处理断开时会先发 Disable Slot，再处理新的连接，所以插回时这个端口上不会还有启用的旧 slot。不额外检查，在代码里用 `shortcut:` 写明这个前提和升级条件（前提的准确说法见“审查之后补定”）。
- **借出失败**（例如插回的是另一种设备、拿接口失败）：打印一行，设备保持消失状态，继续监听（先归还已拿下的接口，见“RED 之后补定”）。
- 头注释里的 `ponytail:`（“设备消失后不会重新借出”）改掉。

## 不做

- 借出一开始就不存在的设备（DM 启动时设备必须在）。
- 插回到别的物理端口。
- 一个设备换成另一个设备时的身份检查（同一端口插上什么就借出什么，和 ACRN 按端口映射一致）。

## 验收

1. **host 测试**：
    - xHCI：detach 之后再走新的 attach 钩子，PORTSC 的 CCS 和 CSC 置位，恰好一个 Port Status Change Event；之后能照常 Enable Slot、Address Device，并把传输送到设备。
    - usb_pt：用假 netlink 套接字和假 sysfs 喂一条匹配的 `add` 消息，设备被重新打开、重新拿下接口、调用 attach 钩子一次；不匹配的消息（别的端口，或者 `DEVTYPE=usb_interface`）不处理。
2. **Linux gate**（热拔那个场景）：`device_del usbstick` 之后，通过 QMP 重新加一个块设备后端（`blockdev-add`，同一个后端文件），再 `device_add` 一个 usb-storage 到同一个端口。
    - 断言：VM2 的 dmesg 出现新的 USB 设备，`/dev/sda` 重新出现，读到的内容包括 VM2 之前写入的那 256 KiB。
    - 之后 VM2 关机，DM 退出码为 0。
    - 实现者先确认 QEMU 9.2.4 的 `device_add` 在端口上的选择方式（必要时两边都显式写 `port=`）。
3. **全量门禁**：逐项单独跑，日志放进本片自己的目录，不用 `gates.sh`、`gates.sum`；另加 `test-x86-dm`（svm、vmx）。两份 gate 镜像换 DM 并重新 pin。

## 交接注意

- 架构师负责换 gate 镜像里的 DM 并重新 pin。
- 另一个本地会话可能也在用 D 和 gate 镜像，换镜像前先确认没有门禁在跑。

## RED 之后补定（2026-12-14）

- **事件**：接受 ACTION 为 `add` 或 `bind` 的消息。
    - 内核先发 `usb_device` 的 `add`，之后 `usb_generic_driver` 才配置设备；配置完成后再发 `bind`。
    - DM 打开得太早时，读到的配置为 0，这次借出就算失败：设备保持消失状态，等后面的 `bind` 再试。
    - 设备已经回来以后，再收到的 `add` 或 `bind` 一律忽略。
- **fd 事件源**：沿用原来那个，不再登记新的（`DM_FD_SOURCES` 是固定槽位）。新的 usbfs 文件用 `dup2`（审查之后改为 `dup3`，见下文）换到原来的 fd 号上，再 `dm_enable_fd(p->fd, 1)`。原文写的“重新登记 fd 事件源”作废。
- **netlink 套接字**：用 `dm_add_fd` 登记。读的时候不能阻塞（`SOCK_NONBLOCK` 或 `MSG_DONTWAIT`）。不检查发送者，只有 CAP_NET_ADMIN 才能往 group 1 发消息。
- **xHCI 的离开记录**（`left[p]`）：控制器复位后仍然保留，设备回来时清掉；没有记录时 `attach` 什么都不做。速度和端口不符时不接上，打印一行，记录保留。
- **借出时读不到端口路径**（`readlink` 失败）：照常借出，只是这个设备不支持插回。
- **插回时重新拿接口**：`nifs`、`type[]` 和端点状态全部清零后重来。失败时先归还已经拿下的接口，再关掉新文件，设备保持消失。
- **gate**：QEMU 会把释放出来的端口排到队尾，所以 Makefile 的 `usbstick` 和 gate 里的 `device_add` 都显式写 `port=2`。

## 审查之后补定（2026-12-14）

- **`add` 通常就能借出成功**：usbfs 的 `open` 和 ioctl 都要拿设备锁，而 usbcore 在 generic driver 的 probe（给设备选配置）期间一直持有这把锁。所以 `add` 到达时 DM 打开节点会等到配置完成，读到的配置不为 0；`bind` 仍然接受，作兜底。代价是插回时 DM 主循环可能阻塞，直到 Service VM 的 probe 结束。
- **WAKE 位**：设备回来时 PORTSC 保留 guest 写过的 WAKE 位（WCE、WDE、WOE），其余照 `port_connected(u)` 设，CSC 由 `port_change` 置位。
- **fd 替换**：用 `dup3(fd, old, O_CLOEXEC)`。`dup2` 会清掉目标 fd 的 close-on-exec 标志。
- **速度不符**：xHCI 不接时，usb_pt 已经拿下了接口，设备留在“被借出但不在任何端口”的状态。同一个 sysfs 端口回来的设备在同一个根 hub 上，速度类别相同，所以不会发生；代码里用 `shortcut:` 写明，`attach` 可能失败时再改成交还。
- **旧 slot 的前提**：准确地说，是 guest 在枚举回来的设备**之前**停用这个端口的旧 slot（Linux 的 `hub_port_connect` 先调 `usb_disconnect`）。

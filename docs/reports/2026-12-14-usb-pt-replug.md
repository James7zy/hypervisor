# 拔掉的 USB 直通设备插回后重新借出：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口“重新插回”，来自 [拔出报告](2026-12-14-usb-pt-unplug.md) 和 [归还报告](2026-12-14-usb-pt-rebind.md)。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-replug.md)。

## 为什么要做

- usb_pt 头注释里最后一条关于拔插的 `ponytail:`：设备拔掉后，VM2 里的端口一直空着。插回时 Service VM 的 usbcore 给它一个新的 usbfs 节点（设备号变了），DM 不知道。
- ACRN 按物理端口借设备：`usb_pmapper` 用 libusb 的 hotplug，connect 回调交给 xHCI 的 `pci_xhci_native_usb_dev_conn_cb`，按端口路径找到虚拟端口，重新接上。
- 我们没有 libusb，改从内核的 uevent 拿同样的信息。

## 改了什么

| commit | 内容 |
|---|---|
| `946e439b` | usb_pt 借出时记下设备的端口路径；第一个设备消失后监听内核 uevent，同一端口上的设备回来就重新借出，经新的 `attach` 钩子通知 xHCI。`DM_FD_SOURCES` 14 → 15。 |
| `4aa39a65` | host 测试：xhci_test 823 条断言。Linux gate 场景 6 拔掉 U 盘后在同一端口插回，VM2 重新枚举并读回之前写的数据。两份 gate initramfs 重新 pin。 |

### 模式

- **Observer**：控制器设置的第三个钩子 `attach`，和 `wake`、`detach` 并列，由 `xhci_attach` 填入（`usb_dev.h`）。设备不知道控制器，只在回来时调用它。

### xHCI 一侧

- **离开记录 `left[]`**：`xhci_detach` 记下设备离开的端口。字段放在 `struct xhci` 里 `usbcmd` 之前，所以 HCRST 不清它。
- **`xhci_back`**（`attach` 的实现）：
    - 没有离开记录，或端口已被占用：什么都不做。
    - 速度和端口不符（USB 3 设备只能接 3、4 号端口）：打印一行，记录保留。
    - 否则：清掉记录，`dev_at[p] = u`；PORTSC 保留 guest 的 WAKE 位，其余设成 `port_connected(u)`（不带 CSC）；再经 `port_change(x, p, XHCI_PS_CSC)` 置 CSC 并发 Port Status Change Event。控制器停着时只置位，不发事件。
- **旧 slot**：用 `shortcut:` 写明前提：guest 在枚举回来的设备之前停用这个端口的旧 slot（Linux 的 `hub_port_connect` 先调 `usb_disconnect`）。

### usb_pt 一侧

- **端口路径**：借出时 `fstat` usbfs 文件得到 `st_rdev`，读 `/sys/dev/char/MAJ:MIN` 链接，取末段（如 `2-3.4`）。读不到时照常借出，只是这个设备不支持插回。
- **uevent 套接字**：所有设备共用一个 `NETLINK_KOBJECT_UEVENT` 套接字，非阻塞，绑定 multicast group 1。第一个借出的设备消失时才打开（`pt_lost` → `pt_listen`），经 `dm_add_fd` 挂到 DM 主循环上，所以 `DM_FD_SOURCES` 从 14 加到 15。
- **`pt_uevents`**：在收到的字节数之内严格解析 `KEY=VALUE`，只认同时满足以下条件的消息：
    - `ACTION` 为 `add` 或 `bind`；
    - `SUBSYSTEM=usb`、`DEVTYPE=usb_device`，带 `DEVNAME`；
    - `DEVPATH` 的最后一段和某个消失设备的端口路径完全相同。
- **`pt_back`**：
    1. 打开 `/dev/` + `DEVNAME`；
    2. 清零每个设备的状态（`nifs`、`type[]`、端点状态），复用 `pt_take`（从 `usb_pt_new` 拆出，两处共用）拿速度、配置和接口；
    3. 用 `dup3(fd, old, O_CLOEXEC)` 把新文件换到原来的 fd 号上，沿用原来的 DM fd 事件源和 `struct usb_dev`；
    4. 清掉 `gone`，重新启用 fd 事件源，调用 `attach`。
    - 失败时先归还已拿下的接口，关掉新文件，设备保持消失，继续监听。
- **为什么 `add` 通常就够**：usbfs 的 `open` 和 ioctl 要拿设备锁，usbcore 在 generic driver 的 probe（给设备选配置）期间一直持有这把锁。所以 `add` 到达时打开节点会等到配置完成；`bind` 留作兜底。代价是插回时 DM 主循环可能阻塞到 Service VM 的 probe 结束。
- **信任边界**：不检查 uevent 的发送者。内核只允许有 CAP_NET_ADMIN 的进程或内核自己往 uevent group 1 发消息（`af_netlink` 对这个协议只设了 `NL_CFG_F_NONROOT_RECV`）。`DEVNAME` 里的路径穿越也只有这样的特权发送者才能造出来。
- **速度不符**：xHCI 不接时，设备已被 usb_pt 拿下却不在任何端口上。同一个 sysfs 端口回来的设备在同一个根 hub 上，速度类别相同，不会发生；代码里用 `shortcut:` 写明。

## 验证

- **host 测试**：`xhci_test` 823 条断言。
    - **replug**（xHCI）：设备从端口 4 离开、guest Disable Slot 之后调 `attach`：PORTSC 读到 CCS 和 CSC，恰好一个 Port Status Change Event；guest 复位端口、Enable Slot、Address Device，控制传输到达设备。另外覆盖：已在端口上时再调无变化；控制器停着时只置位不发事件；HCRST 之后仍回到原端口；速度不符时端口保持空；guest 写的 WCE 保留。
    - **pt_replug**（usb_pt）：假 netlink 套接字（socketpair）、假 `/dev` 节点、假 sysfs 链接。
        - 不触发插回：别的端口、子端口、接口、别的子系统、`remove`、没有 `DEVNAME`、节点不存在、空的、只有头的、截断的数据报，以及设备已经回来后的 `add`。
        - 匹配的 `add`：重新打开新节点、重新拿下接口、`attach` 恰好一次、fd 事件源不变；请求和新的 URB 都到新节点。
        - 第二轮拔插共用同一个套接字；第二个接口 claim 失败时归还第一个，设备保持消失，继续监听；DM 退出时从新文件归还接口。
- **Linux gate 场景 6**：
    - Makefile 的 `usbstick` 显式写 `port=2`：QEMU 把释放出来的端口排到空闲表队尾，不写的话插回时会落到别的端口。
    - `device_del` 之后，QMP `blockdev-add`（同一个后端文件）加 `device_add usb-storage port=2`。
    - 断言 VM2 的 dmesg 里 `new SuperSpeed USB device number` 至少出现 2 次、`/dev/sda` 回来、读回之前在 1 MiB 处写入的 256 KiB 的 md5。
- **x86**：没有 USB 直通场景，插回只在 arm64 上真正运行过。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `d4be98a1` → `08e96610` | `/hyper-dm` `d95f513b` |
| x86 | `5afed698` → `72f71518` | `bin/hyper-dm` `7fd1c0cf` |

旧镜像留作 `*.pre-replugdm`，在 `hv-artifacts/archive/linux-gate-backup` 和 D 上。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/replug/`。

- **第 1 轮**，候选 `9741d1eb`（`sum`、`host.log`、`linux.log`、`test.log`）：
    - host-test rc=0；
    - test-linux rc=2：断言数的是 `New USB device found`，这一行要 `CONFIG_USB_ANNOUNCE_NEW_DEVICES`，gate 内核没开（配置在 `hv-artifacts/linux-build-storage/out/.config`）。而 VM2 的 dmesg 里已经有第二次枚举（`device number 3`）和 `[sda] Attached SCSI disk`，功能本身是好的；
    - test rc=0；
    - 到此停下，改断言。
- **第 2 轮**，候选 `4aa39a65`（`sum2`、`2-*.log`），17:16 到 17:39，8 项全部 rc=0：
    - host-test；
    - test-linux；
    - test（58 个 ALL PASS）；
    - test-x86（svm）和 vmx 下的 test-x86；
    - rk3588 build；
    - svm 和 vmx 下各一次 `test-x86-dm`。

test-linux 场景 6 那一行的结尾：

```
... plugged in again on the same port (QMP blockdev-add, device_add): lent again, VM2 enumerated it anew and read its 256 KiB back from /dev/sda; powered off
```

## 独立审查：先 FAIL，修改后 PASS

- **FAIL**：gate 断言依赖内核配置（见上）。
- **minor**：
    - feat 提交信息说 `add` 时机太早、要等 `bind`；实际 `add` 通常就成功（设备锁），改正并写明主循环可能阻塞；
    - 设备回来时 guest 的 WAKE 位被清掉，改为保留；
    - 速度不符时设备被拿着却不在任何端口，补 `shortcut:` 注释；
    - `dup2` 清掉 close-on-exec，改用 `dup3(…, O_CLOEXEC)`；
    - `shortcut:` 注释措辞。
- 全部修改后复审 PASS；复审同时确认了开发者 rebase 事故之后树的完整性。

## 流程

- **新的 subagent 分派 5 次**：RED、GREEN（另有续派）、关卡②门禁（另有续派）、审查（另有续派）、本文档。
- **事故 1：断言依赖内核配置**。RED 写的断言数 `New USB device found`，gate 内核不打印这一行。
    - 教训：gate 断言只用 gate 内核无条件打印的行；查 gate 内核真正的 `.config`（`linux-build-storage/out/.config`），不要看源码树里的。
- **事故 2：开发者 rebase**。commit hook 拒绝了一个临时提交，命令链却继续往下走，留下垃圾提交并把改动退了回去；已恢复，复审确认树完整。
    - 教训：命令链用 `&&` 连接，或每步检查返回码再继续。

## 墙钟

- 约 75 分钟，16:37 到约 17:50：
    - 16:37 建分支，16:47 RED 提交，16:53 GREEN 提交；
    - 第 1 轮门禁 16:55 到 17:14；
    - 改审查意见、rebase，17:05 到 17:16 定稿两个提交；
    - 第 2 轮门禁 17:16 到 17:39；
    - 本文档约 17:50。

## 已知缺口

- ~~**DM 启动时不在的设备**：不能借出，DM 启动时设备必须在。~~ 已解决，见[端口路径报告](2026-12-14-usb-pt-port.md)。
- **插回到别的物理端口**：不会重新借出。
- ~~**身份检查**：同一端口插上什么就借出什么，和 ACRN 按端口映射一致。~~ 已解决（按节点借出；按端口路径借出仍是插什么借什么），见[身份报告](2026-12-14-usb-pt-ident.md)。
- ~~**DM 不记录拔插**：拔出和插回时 DM 不打印，只有 VM2 的 dmesg 看得到。~~ 已解决，见[日志报告](2026-12-14-usb-pt-log.md)。
- **旧 slot 不检查**：`shortcut:` 前提是 guest 在识别插回的设备前先 Disable Slot（Linux 如此）；guest 不停用旧 slot 就重新枚举时，要改为检查这个端口上是否还有启用的 slot。
- **插回时 DM 主循环可能阻塞**：等 Service VM 的 generic driver probe 完成。
- **SIGKILL 或崩溃时不交还接口**：同[归还报告](2026-12-14-usb-pt-rebind.md)。

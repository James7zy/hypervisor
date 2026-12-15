# 直通的 USB 设备交还 Service VM 驱动：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口“DM 放手后 Service VM 驱动重新绑定”，来自 [拔出报告](2026-12-14-usb-pt-unplug.md)。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-rebind.md)。

## 为什么要做

- `usb_pt_new` 用 `USBDEVFS_DISCONNECT_CLAIM` 从 Service VM 驱动手里拿走设备的每个接口。
- DM 退出时 usbfs 的文件被关闭。Linux 6.12 的 `usbdev_release` → `releaseintf` 只释放接口，而且压掉了 uevent，不会重新探测驱动。
- 结果：VM2 关机、DM 退出之后，借出去的设备在 Service VM 里一直没有驱动。
- ACRN 的 `usb_pmapper` 对每个接口调用 `libusb_attach_kernel_driver`，做的是同一件事。

## 改了什么

| commit | 内容 |
|---|---|
| `d9f275bc` | usb_pt 记下拿走的接口，DM 正常退出时把它们交还 Service VM 驱动；借出中途失败时也交还。 |
| `63e622a2` | host 测试：xhci_test 739 条断言。Linux gate：Service VM 加载 usbhid，断言借出前和 DM 退出后键盘都归 usbhid。两份 gate initramfs 重新 pin。 |

### `d9f275bc` 的行为

- **时机**：`usb_pt_new` 第一次成功时用 `atexit(usb_pt_release_all)` 登记。只在 DM 正常退出时执行，SIGKILL 或崩溃时不执行。
- **登记表**：借出的设备经 `struct usb_pt` 的 `next` 串成链表，没有数量上限。
- **接口**：`take_config` 按描述符顺序把拿走的接口记进 `ifs[PT_IFS]`，`PT_IFS` = 32，即 usbcore 的 `USB_MAXINTERFACES`。
- **`pt_give_back`**：
    1. 对全部接口 `USBDEVFS_RELEASEINTERFACE`；
    2. 再对每个接口 `USBDEVFS_IOCTL(USBDEVFS_CONNECT)`，让内核重新给它找驱动。
    - 先全部释放，是因为 uvc、snd-usb-audio、cdc-acm 这类驱动在 probe 时会认领兄弟接口。
    - CONNECT 答 `EBUSY` 表示兄弟接口的驱动已经认领了它，算成功，不打印。其他错误各打一行，其余调用照常进行。
    - 直接调 `ioctl`，不经 `pt_ioctl`：退出时的 `ENODEV` 不能再去 detach 一个可能已经拆掉的 xHCI。
- **跳过**：已经消失的设备（`gone`）不碰；每个设备只交还一次。
- **借出失败**：`fail:` 路径上若已拿走接口（`nifs > 0`），先交还再关 fd。
- **模式**：没有新模式，复用进程退出钩子。不新增 `usb_dev_ops` 钩子：只有 usb_pt 需要交还，tablet 是模拟设备。

## 验证

- **host 测试**：`xhci_test` 739 条断言，用现有的假 usbfs：
    - 调用顺序是 R0 R1 C0 C1（先释放全部，再逐个 connect）；
    - gone 的设备、claim 被拒而没借出的设备都不发任何 ioctl；第二次调用什么也不做；
    - 一个 CONNECT 失败，其余调用照常；
    - CONNECT 答 `EBUSY` 时不打印（测试截取 stderr 检查）；
    - 第二个接口的 claim 被拒时，第一个接口立即交还。
- **Linux gate**：Service VM 先 `insmod /hid.ko /usbhid.ko`，断言 `1-1:1.0` 在借出前归 usbhid；VM2 `poweroff`、DM 退出码为 0 之后，`1-1:1.0` 又归 usbhid。
- **x86**：没有 USB 直通场景，交还只在 arm64 上真正运行过。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `57f78033` → `d4be98a1` | `/hyper-dm` `a9425463`；新增 `/hid.ko` `87f472ff`、`/usbhid.ko` `8585c7e8`，与 `vm2/initrd` 里的逐字节相同，vermagic `6.12.103-hv+` |
| x86 | `3210788b` → `5afed698` | `bin/hyper-dm` `1902fe2f` |

旧镜像留作 `*.pre-rebinddm`，在 `hv-artifacts/archive/linux-gate-backup` 和 D 上。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/rebind/`，候选提交 `63e622a2`。按其 `sum`，16:06 到 16:31 跑完，全部 rc=0，没有重跑：

- host-test；
- test-linux；
- test（56 个 ALL PASS，与 develop 相同）；
- test-x86（svm）和 vmx 下的 test-x86；
- rk3588 build；
- svm 和 vmx 下各一次 `test-x86-dm`。

test-linux 里的两行：

```
Service VM: xhci_hcd at 00:0d.0 on 1 MSI-X vectors, 1-1 the QEMU USB Keyboard (0627:0001, 480 Mbit/s) at /dev/bus/usb/001/002, usbhid bound
... powered off, the keyboard given back to the Service VM's usbhid
```

## 独立审查：先 FAIL，修改后 PASS

- **major**：按接口交替 release 和 connect，会让在 probe 时认领兄弟接口的多接口驱动失败。改为先全部释放、再逐个 connect，`EBUSY` 算成功。
- **minor**：借出中途失败时，已拿走的接口留在没有驱动的状态。`fail:` 路径改为先交还。
- **nit**：测试的 stderr 噪声（改为截取检查）；“只在正常退出时”的措辞。
- 全部修改后复审 PASS。

## 流程

- **subagent 分派 5 次**：RED、GREEN（另 1 次续派改审查意见）、审查（另 1 次续派复审）、关卡②门禁、本文档。
- **RED 发现 spec 的 3 处错误**：
    - gate 设备写成了 `1-2`，Service VM 里实际是 `1-1`；
    - Service VM 镜像没有 usbhid，键盘原本就没有驱动可回；
    - 固定数组太小（host 测试一个进程借出十几个设备），改为链表。
- **避开共用 gates.sum**：本片门禁写到自己的 `rk3588-gates/rebind/` 下；与另一个本地会话发消息协调。

## 墙钟

- 约 50 分钟，约 15:45 到 16:35：
    - 两个提交 15:53 到 16:05 写成（作者时间 15:53、15:55，提交时间 16:03、16:05）；
    - 门禁 16:06 到 16:31；
    - 本文档约 16:35。

## 已知缺口

- ~~**重新插回**：需要监听 Service VM 的 udev 或 netlink。~~ 已解决（同一物理端口），见[插回报告](2026-12-14-usb-pt-replug.md)。
- ~~**SIGKILL 或崩溃时不交还**：进程没机会执行代码。~~ 已解决：第一次借出时 fork 的 keeper 在 DM 死后交还，见 [keeper 报告](2026-12-14-usb-pt-keeper.md)。
- **多接口交还只在假 usbfs 上验证过**：gate 的键盘只有一个接口。

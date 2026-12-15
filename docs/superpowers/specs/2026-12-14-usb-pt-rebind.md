# USB 直通设备归还：DM 放手后 Service VM 驱动重新绑定

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口，见 [usb-pt-unplug 报告](../../reports/2026-12-14-usb-pt-unplug.md)：“DM 放手后 Service VM 驱动不重新绑定（USBDEVFS_CONNECT）”。时间盒约 1.5 小时。

## 背景

- `usb_pt_new` 用 `USBDEVFS_DISCONNECT_CLAIM` 从 Service VM 驱动手里拿走设备的每个接口。
- DM 退出时 usbfs 的文件被关闭。Linux 6.12 `devio.c` 的 `usbdev_release` → `releaseintf` 只是释放接口，而且压掉了 uevent，不会重新探测驱动。结果 VM2 关机后，借出去的键盘或 U 盘在 Service VM 里没有驱动，要手动 bind 才能用。
- 内核提供 `USBDEVFS_IOCTL` + `USBDEVFS_CONNECT`：接口没有驱动时让内核重新给它找驱动（`devio.c` 2363 行）。前提是接口已经不归 usbfs 所有，所以先 `USBDEVFS_RELEASEINTERFACE`。
- ACRN 的 `usb_pmapper.c` 通过 libusb 做同样的事（`libusb_attach_kernel_driver`，底层就是这对 ioctl）。

## 设计

- **时机**：DM 进程正常退出时（VM2 关机、`vm_destroy` 之后）。用标准库 `atexit()`，在 `usb_pt_new` 第一次成功时登记一个处理函数，遍历本进程借出的设备。不新增 `usb_dev_ops` 钩子：只有 usb_pt 需要归还，tablet 是模拟设备。
- **每个设备**：对它拿走的每个接口，先 `USBDEVFS_RELEASEINTERFACE`，再 `USBDEVFS_IOCTL`（`ifno`，`USBDEVFS_CONNECT`）。（审查后改为先释放全部接口、再逐个 connect，见文末“审查之后补定”。）
- **已经消失的设备**（`gone`）跳过，不碰 fd。
- **失败**：只打印一行，不改变 DM 的退出码；归还是尽力而为。
- 需要一个进程内的设备链表或数组，记下借出的设备；规模固定很小（xHCI 4 个端口），用固定数组即可。（RED 之后改为链表，见“RED 之后补定”。）

## 不做

- 被信号杀死（SIGKILL）时归还：进程没机会执行代码。
- 热插重新借出。

## 验收

1. **host 测试**（`tests/host/xhci_test.c` 里现有的 usb_pt 假 usbfs）：调用退出处理函数后，每个被拿走的接口依次收到 RELEASEINTERFACE 和 `USBDEVFS_IOCTL(CONNECT)`；gone 的设备不发任何 ioctl。
2. **Linux gate**（`tests/run_linux_xvm_test.py`）：借出键盘的那个场景，VM2 关机、DM 退出码为 0 之后，Service VM 里 `1-2:1.0` 的驱动又是 `usbhid`。（设备号应为 `1-1`，且镜像需先带上 usbhid，见“RED 之后补定”。）
3. **全量门禁**：`gates.sh` 全部 rc=0，另加 `test-x86-dm`（svm、vmx）。两份 gate 镜像换 DM 并重新 pin。

## 交接注意

- 架构师负责换 gate 镜像里的 DM，并重新 pin。
- 另一个本地会话可能在跑 develop 的 `gates.sh`，共享 `gates.sum`：门禁前先确认没有别人在跑，或者把日志写进本片自己的目录。

## RED 之后补定（2026-12-14）

- **gate 设备**：Service VM 里的键盘是 `1-1`（`/dev/bus/usb/001/002`）。原文的 `1-2` 是它在 VM2 里的端口号，写错了。
- **Service VM 镜像没有 usbhid**：键盘原本就没有 Service VM 驱动。换 DM 时把 `hid.ko` 和 `usbhid.ko`（同一内核构建，从 `vm2/initrd.cpio.gz` 取）放进 Service VM 根目录，再重新 pin。gate 先 `insmod`，并断言 DM 借出之前由 usbhid 驱动。
- **登记表**：用一个经 `struct usb_pt` 串起来的链表，不用固定数组（host 测试一个进程里借出十几个设备）。
- **接口**：`void usb_pt_release_all(void);` 声明在 `usb_dev.h` 里。每个设备只归还一次，归还之后再借出的设备照常归还。

## 审查之后补定（2026-12-14）

- **先全部释放，再逐个 connect**：原设计按接口交替 RELEASEINTERFACE 和 CONNECT。cdc-acm、uvc、snd-usb-audio 这类驱动在 probe 时会认领兄弟接口；交替做法下，兄弟接口那时还归 usbfs，驱动认领失败。实现改为先释放全部接口，再按 `take_config` 的顺序逐个 `USBDEVFS_IOCTL(CONNECT)`。CONNECT 答 `EBUSY` 表示兄弟接口的驱动已经认领了它，算成功，不打印。
- **借出失败也归还**：`usb_pt_new` 在拿走部分接口之后失败（`fail:` 路径，`nifs > 0`）时，同样把已拿走的接口还回去，再关 fd。

# DM 经 usbdevfs 直通 Service VM 的 USB 设备：设计

> 日期：2026-12-14。HV-66（DM-018）第 5 片的后半（5b）。前半见 [Service VM 的 USB 主控制器](../../reports/2026-12-14-service-vm-usb-host.md)，上一片见 [tablet 接 evdev](2026-12-14-usb-tablet-evdev.md)。
> 参考：ACRN `devicemodel/hw/platform/usb_pmapper.c`（经 libusb）、`devicemodel/hw/pci/xhci.c`；
> Linux 6.12 `drivers/usb/core/devio.c`（usbfs：`proc_control`、`proc_submiturb`、`proc_reapurbnonblock`、`usbdev_poll`、`proc_disconnect_claim`、`proc_setconfig`）、`include/uapi/linux/usbdevice_fs.h`。

## 目标与范围

- **目标**：DM 把 Service VM 上的一个 USB 设备挂到模拟 xHCI 的根端口上，VM2 的 Linux 直接驱动这个真实设备。
- **范围内**：
    - `--vusb-pt USBFS`（如 `/dev/bus/usb/001/002`）：USB 2.0 及以下的设备挂端口 2，SuperSpeed 挂端口 3；
    - 从 Service VM 的驱动手里接管当前配置的全部接口；
    - EP0 控制传输；bulk 和 interrupt 端点的传输；
    - guest 取消传输（Stop Endpoint、端点 drop、Disable Slot、Reset Device、HCRST）时放弃在途的 URB；
    - 设备拔出。
- **范围外**：
    - 等时传输；
    - 改变配置（guest 只能设设备已有的配置）；
    - 多个直通设备；
    - 热插拔；
    - ~~直通设备的复位（guest 的端口复位不复位真实设备）。~~ 2026-12-26 补：guest 的端口复位现在复位借出的设备，见[端口复位](2026-12-26-dm-usb-port-reset.md)。

## 设计模式

- **沿用 Strategy**：`usb_pt.c` 是 `usb_dev_ops` 的第二个实现，第一个是 tablet。控制器不区分模拟设备和直通设备。
- **沿用 Observer**：URB 完成时调第 4 片加的 `wake`，控制器重跑该端点的传输环。
- **新增可选的 `cancel` 回调**：对应 ACRN `usb_devemu` 的 `ue_cancel_req`（ACRN 在 `xhci_cmd_stop_ep` 等处调用）。
    - 只在控制器的状态迁移处调用，由 `dev_cancel` 统一换算 DCI 和端点地址；
    - tablet 不需要，留空。
- **事件源表加每源事件**：usbfs 用 POLLOUT 表示有完成的 URB（`usbdev_poll`），所以 `dm_add_fd_ev` 带上要等的事件。`dm_add_fd` 是它的 POLLIN 版本，原有调用方不变。
- **放弃 libusb 和线程**：ACRN 用 libusb 的异步传输加事件线程。这里 DM 是单线程循环，usbfs 本身就提供了 submit / reap / poll，不需要多一层。

```mermaid
classDiagram
    class usb_dev_ops {
        request(u, setup, data, len)
        data(u, ep, buf, len)
        cancel(u, ep)
    }
    class usb_tablet {
        evdev fd
    }
    class usb_pt {
        usbfs fd
        cfg
        type[32]
        ep[32] pt_ep
    }
    class pt_ep {
        urb
        busy / done / drop
    }
    class xhci {
        dev_cancel(x, id, dci)
        xhci_wake(u, ep)
    }
    usb_tablet ..|> usb_dev_ops
    usb_pt ..|> usb_dev_ops
    usb_pt *-- pt_ep
    xhci --> usb_dev_ops : request / data / cancel
    usb_pt ..> xhci : wake(ep)
```

## 打开设备

1. `open` usbfs 节点，`read` 出设备描述符和全部配置描述符。
2. `USBDEVFS_GET_SPEED` 换成 xHCI 端口速度：low 2、full 1、high 3、super / super+ 4。不认识的速度拒绝。
3. `GET_CONFIGURATION` 取当前配置。
4. 遍历该配置的描述符：
    - 记下每个端点的类型；
    - 对每个接口（备用设置 0）调 `USBDEVFS_DISCONNECT_CLAIM`，从 Service VM 的驱动手里接管。没有接口可接管（含配置 0）时失败。
5. `dm_add_fd_ev(fd, POLLOUT, pt_reap)`。

DM 退出时关闭 fd，内核放掉接口并杀掉在途的 URB。

## 传输

- **控制传输**：~~同步的 `USBDEVFS_CONTROL`，超时 1 s~~，失败即 stall。有四个例外（2026-12-26 补：改为 EP0 的控制 URB，超时由 guest 决定，见 [控制传输异步化](2026-12-26-dm-usb-control-async.md)）：
    - `SET_ADDRESS`：直接成功，不发给设备。地址由 Service VM 的主控制器分配，guest 不能改（ACRN 同样拦截）；
    - `SET_CONFIGURATION`：值等于设备当前配置时直接成功，否则 stall。usbfs 在接口被占用时拒绝换配置，而 Linux guest 只会设设备已有的那个；
    - `SET_INTERFACE` 走 `USBDEVFS_SETINTERFACE`；
    - 非 0 端点的 `CLEAR_FEATURE(ENDPOINT_HALT)` 走 `USBDEVFS_CLEAR_HALT`，让 usbfs 和主机控制器的端点状态同步；EP0 的照常透传。
    - ~~`ponytail:` 同步控制传输最长占住 DM 循环 1 s；设备的控制请求慢时改成异步 URB。~~ 2026-12-26 补：已改成异步 URB；`SET_INTERFACE` 与 `CLEAR_HALT` 仍同步，每轮至多一次，一次至多 5 s（usbcore 的超时，原先写的 1 s 管不到它们）。
- **bulk / interrupt**：每个端点同时至多一个 URB。

```mermaid
sequenceDiagram
    participant L as VM2 Linux
    participant X as xhci.c
    participant P as usb_pt.c
    participant K as Service VM usbfs
    L->>X: Normal TRB、门铃
    X->>P: data(ep, buf, len)
    P->>K: SUBMITURB（OUT 先拷入 guest 数据）
    P-->>X: -EAGAIN：TD 等待
    K-->>P: fd POLLOUT（DM 主循环）
    P->>K: REAPURBNDELAY
    P->>X: wake(ep)
    X->>P: data(ep, buf, len)
    P-->>X: 实际字节（IN 拷回）或 -EPIPE（stall）
    X-->>L: Transfer Event、MSI
```

- **完成状态**：URB 状态非 0（含 stall）一律当 stall 报给 guest。
- **端点状态**：`busy` 表示已提交、未收割；`done` 表示已收割，等那个 TD 来取；`drop` 表示已取消，收割后丢弃。
- **取消**：
    - `cancel` 先收割一次：usbfs 已经完成的 URB 先完成它的 TD，Transfer Event 排在停止命令的完成事件之前，与真实控制器一致；IN 数据不丢，已送达的 OUT 不会重发；
    - 然后清 `done`，在途的 URB 标 `drop` 并 `DISCARDURB`。DISCARDURB 返回 EINVAL（已完成）时，收割时一样丢弃；
    - 控制器在 Stop Endpoint、Configure Endpoint drop 或重新 add、Reset Device、Disable Slot、HCRST 时调用它。
- **收割**：收割后一律唤醒端点，被丢弃的也唤醒，这样取消后新排的 TD 能拿到自己的 URB。
- **拔出**：收割得到 `ENODEV` 后不再监听这个 fd。之后该设备的 TD 一直等待。
- `ponytail:` 已知限制，到设备需要拔插或 Service VM 要收回设备时再做：
    - 失败的 URB 一律报 stall，不区分 babble 和传输错误；
    - 拔出的设备对 guest 仍显示为已连接；
    - DM 放手后不会把 Service VM 的驱动重新绑回去（`USBDEVFS_CONNECT`）。
- 超过 4 KB 的控制传输会被 usbfs 拒绝，表现为 stall。

## DM 接口

- `--vusb-pt USBFS`：创建 xHCI 控制器（含 `--vusb`），把设备挂到端口 2（SuperSpeed 挂端口 3）。启动时打印 `dm: vmN usb USBFS on port P`。
- 打开失败、速度不认识、接口接管不了时，DM 退出。

## 验证

- **host 测试**（`xhci_test`）：用一个假的 usbfs，描述符放在临时文件里，ioctl 打桩。设备挂在 SuperSpeed 端口 4。覆盖：
    - 打开时的拒绝路径；各速度的换算；只接管配置 1 的两个接口（备用设置 1 不重复接管）；
    - 控制传输：IN 整读、短读，OUT，stall；`SET_ADDRESS` 不下发；`SET_CONFIGURATION` 同值、异值；`SET_INTERFACE`；`CLEAR_HALT`，EP0 的透传；
    - interrupt IN 短包；bulk OUT 整包；stall 后端点 halted；
    - Stop Endpoint 时 URB 在途（`DISCARDURB`），或已完成未收割（先完成 TD，再完成停止命令）；
    - Configure Endpoint 的 drop 和重新 add、Reset Device、Disable Slot、HCRST 都取消在途的 URB；
    - 不能传的端点（等时、不在配置里）；`SUBMITURB` 失败；
    - 不在控制器上的设备：完成的数据等下一次 `data()` 取，长度截断；`cancel` 只作用于指定端点；
    - 设备拔出。
- **变异测试**，加跑一次 ASan + UBSan（含 `bounds-strict`）。
- **Linux gate**：
    - Service VM 的 QEMU USB keyboard（`/dev/bus/usb/001/002`）挂到 VM2 的端口 2；
    - VM2 的 `1-2` 是 `0627:0001`、480 Mbit/s、"QEMU USB Keyboard"，由 usbhid 驱动；
    - QMP `sendkey a` 后，VM2 在 8 s 内读到 `MSC_SCAN 0x70004`、`KEY_A` 1、`SYN`，以及松开时的同样三条。如果松开来得晚，中间的自动重复事件（`KEY_A` 2 和它的 `SYN`）会先被滤掉。

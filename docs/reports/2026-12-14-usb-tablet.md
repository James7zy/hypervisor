# xHCI 枚举与模拟 USB tablet：切片报告

> 日期：2026-12-14。HV-66（DM-018）第 3 片。设计见 [spec](../superpowers/specs/2026-12-14-usb-tablet.md)，上一片见 [xHCI 控制器报告](2026-12-14-usb-xhci-controller.md)。

## 改了什么

| commit | 内容 |
|---|---|
| `9e647d56` | DM：`xhci.c` 加 slot / endpoint 命令、传输环、端口连接和复位；`usb_dev.h`（设备插入接口，Strategy）；`usb_tablet.c`；`--vusb-tablet`。 |
| `6de1400e` | host 测试扩到 289 条断言；Linux gate 里四 vCPU 的 VM2 改用 `--vusb-tablet`；initramfs 只换 `/hyper-dm`（`7205e3c4` → `457c5e61`）。 |

## 设计要点

- **设备接口**：`struct usb_dev_ops` 只有 `request` 和 `data` 两项，对应 ACRN `usb_devemu` 的 `ue_request` / `ue_data`。
    - ACRN 的其余回调服务于多线程和 libusb 异步请求，没有引入。
    - 第 4 片的 usbdevfs 直通会是第二个实现。
- **同步传输**：门铃写里同步跑完传输环。设备回 `-EAGAIN`（NAK）时 TD 留在环上。不需要 ACRN 的 `usb_data_xfer` 队列和锁。
- **输出上下文先于事件**：slot 和端点状态、dequeue 指针先写回 guest 的输出设备上下文，再写事件。Linux 处理 Stall、TRB Error 和 Stop Endpoint 完成事件时会读这些值。host 测试在 MSI 发出时记录 EP0 的状态，固定了这个顺序。
- **guest 输入一律检查**：
    - slot ID、DCI（1–31）、端口号；
    - DCBAA 项和整个 1 KB 输出上下文、输入上下文、TRB 缓冲区，都要在 guest 内存里，否则是 host system error；
    - 数据长度不超过 wLength；
    - 命令环和传输环共用一个每次门铃 4096 TRB 的预算。

```mermaid
sequenceDiagram
    participant L as VM2 Linux
    participant X as DM xhci.c
    participant T as usb_tablet.c
    L->>X: Enable Slot、Address Device（BSR）
    L->>X: GET_DESCRIPTOR 64
    X->>T: request → 18 字节
    X-->>L: Short Packet（剩余 46）、Status Success
    L->>X: 端口复位、Reset Device（Context State Error）、Address Device
    L->>X: 描述符、字符串、SET_CONFIGURATION、Configure Endpoint
    L->>X: 报告描述符、SET_IDLE、EP1 IN 的 Normal TRB
    X->>T: data(0x81) → -EAGAIN：TD 等待
```

## 已接受的差异

- **tablet 还没有事件来源**：报告不变，EP1 IN 一直 NAK。下一片接 Service VM 的 evdev，同时加一个唤醒入口，让设备有数据时重跑 NAK 住的 TD。
- **一个 TD 只有一个 TRB**：没有 stream，没有等时传输（`ponytail:`）。
- **Stop Endpoint 不发 Stopped 传输事件**：Linux 用输出上下文的 dequeue 指针，不依赖它。
- **设备在复位时不清自己的状态**：端口复位、Reset Device、HCRST 都不清 tablet 的 config、idle、protocol。Linux 每次都重发 SET_CONFIGURATION，所以现在没有影响；直通时再考虑加 `reset` 回调。

## 验证

- **host 测试 `xhci_test`：289 条断言。**
    - 按 Linux 的顺序枚举 tablet：两次 Address Device，中间的 Reset Device 回 Context State Error，第二次 Address Device 前 EP0 的 dequeue 写进输入上下文。
    - stall 和恢复、Stop Endpoint、取消的 TD、畸形 TD、各命令的拒绝路径。
    - 一个由测试控制应答的桩设备，覆盖 Normal TRB、OUT 端点和 IDT。
- **变异测试**：第一轮 52 个，11 个存活，全部补了测试；其中一个越界只在 `-fsanitize=bounds-strict` 下才看得到。审查修复后又加 20 个，全部杀死。
- **ASan + UBSan（含 `bounds-strict`）**：全套无报告。
- **Linux gate**（本机跑；D 不可达）：
    - VM2 里 `1-1` 是 `fb5d 0001`、480 Mbit/s、1 个接口，厂商 "hyper-dm"、产品 "HID Tablet"；
    - `usbhid` 和 `hid-generic` 都绑定，`/proc/bus/input/devices` 里有 "hyper-dm HID Tablet"；
    - DM 计数：7 条命令、27 个事件、21 个中断。
- **独立审查：PASS with minors。**
    - 已修：OUT 方向 8 字节以内的 IDT（Linux 用它发小的 OUT 传输）；补 Normal TRB、OUT、IDT、畸形 TD 的测试；Reset Device 把 Context Entries 置 1；`--vusb-tablet` 和 `--vusb` 顺序不限；`ponytail:` 写明的升级条件改对。
    - 留到下一片：设备唤醒入口。
- **门禁** @`6de1400e` 全部 rc=0：host-test、test、test-linux、test-x86（svm）、vmx、rk3588 build。D 不可达，全部在本机跑。

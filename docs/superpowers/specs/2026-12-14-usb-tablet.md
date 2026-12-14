# DM xHCI 枚举与模拟 USB tablet 设计

> 日期：2026-12-14。HV-66（DM-018）第 3 片。上一片：[xHCI 控制器](2026-12-14-usb-xhci.md)。
> 参考：ACRN `devicemodel/hw/pci/xhci.c`、`devicemodel/hw/platform/usb_mouse.c`、`include/usb_core.h`（`struct usb_devemu`）；
> Linux 6.12 `drivers/usb/core/hub.c`（`hub_port_init`）、`drivers/usb/host/xhci-ring.c`（`process_ctrl_td`）。

## 目标与范围

- **目标**：根端口 1 上挂一个模拟 HID tablet。VM2 的 Linux 能枚举它，`usbhid` 和 `hid-generic` 会绑定它，并生成一个输入设备。
- **范围内**：
    - slot 和 endpoint 命令，结果写回 guest 的输出设备上下文；
    - EP0 控制传输，其它端点的 Normal TRB；
    - 端口连接和复位；
    - 设备插入接口；
    - tablet 的标准请求和 HID 类请求。
- **范围外（下一片）**：tablet 的事件来源（Service VM 的 evdev）。本片中断 IN 端点一直 NAK。usbdevfs 直通是第 4 片。

## 设计模式

- **选用 Strategy**：`struct usb_dev_ops` 是函数指针表，有 `request`（EP0 控制请求）和 `data`（其它端点）两项。对应 ACRN `struct usb_devemu` 的 `ue_request` / `ue_data`。
    - 每种设备实现一张表，控制器只通过这张表调用设备。
    - 第 4 片的直通设备会是第二个实现，所以这层间接有实际用途。
- **放弃 ACRN 的其余回调**：`ue_info`、`ue_reset`、`ue_remove`、`ue_stop`、`ue_cancel_req` 等服务于多线程、热插拔和 libusb 异步请求，本工程 DM 是单线程，也还没有热插拔，所以不引入。
- **放弃 ACRN 的 `usb_data_xfer` 队列**：ACRN 把 TD 拆成 block 队列，由设备线程异步完成。这里的 TD 在门铃写里同步完成；设备 NAK 时 TD 留在环上，等下一次门铃，或者下一片里设备主动唤醒。

```mermaid
classDiagram
    class xhci {
        dev_at[4] usb_dev*
        slot[9] xhci_slot
        ep_run(id, dci)
        command(p, ctl)
    }
    class xhci_slot {
        state, port, octx
        ep[32] xhci_ep
    }
    class usb_dev {
        ops usb_dev_ops*
        speed
    }
    class usb_dev_ops {
        <<Strategy>>
        request(setup, data, len) int
        data(ep, buf, len) int
    }
    class tablet {
        config, idle, protocol, report[6]
    }
    xhci "1" o-- "0..4" usb_dev : 根端口
    xhci "1" *-- "8" xhci_slot
    usb_dev --> usb_dev_ops
    tablet --|> usb_dev
```

## 控制器

- **端口**：`xhci_attach(dev, port, u)` 在 guest 运行前把设备挂到端口上。高速、全速、低速设备只能挂 1–2 口，SuperSpeed 只能挂 3–4 口。
    - 挂上后端口为 CCS、CSC、PP、PLS=Polling，速度字段取设备的值。HCRST 后恢复成这个状态（设备一直插着）。
    - 写 PR：复位立即完成，端口变为 PED、U0，并置 PRC。
    - PED 写 1 会关闭端口；带 LWS 的写把链路设为写入的状态。
    - 变更位都是写 1 清零。
    - 变更位从 0 变 1 时，如果控制器在运行，就发一个 Port Status Change Event。
- **slot 命令**：
    - Enable Slot 在 1…`CONFIG.MaxSlotsEn` 里找一个空闲 slot，没有就回 No Slots Available。
    - Address Device：
        - 前提：slot 处于 Enabled 状态，或带 BSR=0 时处于 Default 状态；
        - 要求 A0、A1 都置位，否则回 Parameter Error；
        - 输入 slot 上下文里的根端口必须已使能，否则回 USB Transaction Error，因为没有设备应答；
        - DCBAA 项指向的 1 KB 输出上下文必须在 guest 内存里，否则是 host system error；
        - 成功时：BSR 进入 Default，否则进入 Addressed，地址等于 slot ID。设备不处理 SET_ADDRESS。
    - Configure Endpoint：drop / add 2–31 号端点，或用 DC 位全部解除；之后有端点就进入 Configured，否则 Addressed。
    - Evaluate Context：只更新 Max Exit Latency、Interrupter Target 和 EP0 的 Max Packet Size。
    - Reset Endpoint：Halted → Stopped。Stop Endpoint：Running → Stopped，dequeue 指针停在等待中的 TD 上。Set TR Dequeue：仅限 Stopped 或 Error 状态。
    - Reset Device：Addressed 或 Configured → Default，2–31 号端点关闭，输出 slot 上下文的 Context Entries 置 1。Disable Slot：清空 slot。
    - 状态不对时回 Context State Error。Linux 把 Default 状态下 Reset Device 的这个回复当作正常。
- **写回顺序**：slot 和 endpoint 的状态、dequeue 指针先写进输出上下文，再写事件。Linux 处理 Stall、TRB Error 和 Stop Endpoint 完成事件时，会读输出上下文里的端点状态和 dequeue 指针。
- **传输**：slot 门铃（DB1…DB8）的 target 是 DCI，只接受 1–31。端点处于 Disabled、Halted 或 Error 时，门铃被忽略。
    - **EP0**：一个 TD 由 Setup TRB（必须带 IDT，长度 8）、可选的一个 Data TRB 和一个 Status TRB 组成。Linux 先写后面的 TRB，最后写 Setup 的 cycle 位，所以 TD 是一次交出的。
        - 后面的 TRB 还没交出时，等下一次门铃。
        - 交给设备的数据长度取 Data TRB 长度和 wLength 中较小的一个。
        - IN 方向数据不足时，如果置了 ISP 或 IOC，就在 Data TRB 上报 Short Packet 和剩余长度。Status TRB 有 IOC 时报 Success。
        - 设备回 -1：在 Setup TRB 上报 Stall，端点进入 Halted。格式不对（Setup 缺 IDT 或长度不是 8、缺 Status TRB、Data TRB 带 chain、IN 方向或超过 8 字节的 IDT）：在 Setup TRB 上报 TRB Error，端点进入 Halted。
        - 立即数据（IDT）：OUT 方向、不超过 8 字节的 Data / Normal TRB，数据就在 TRB 的参数字段里。Linux 对 8 字节以内的 OUT 传输都用 IDT（`xhci_urb_suitable_for_idt`），例如键盘 LED 的 SET_REPORT。
    - **其它端点**：一个 TD 就是一个 Normal TRB。设备回 `-EAGAIN`（NAK）时 TD 留在环上，其它负值是 Stall。
    - **No-op TRB**：Linux 取消 TD 时会把它改写成 No-op。有 IOC 时报 Success，然后跳过。
    - **共用环遍历**：命令环和传输环都用 `ring_next`。Link TRB 的 TC 位翻转 cycle。每次门铃最多走 4096 个 TRB（Link 也算），环超出 guest 内存时是 host system error。
- **ponytail 限制**：一个 TD 只有一个 TRB（Data / Normal 不带 chain），没有 stream，没有等时传输。Linux 只在缓冲区跨 64 KB 边界或用 scatter-gather 时才 chain，块存储会这样发；块存储、音频设备需要时再实现。
- **未实现的规范行为（Linux 不依赖）**：Stop Endpoint 不为进行中的 TD 发 Stopped / Stopped - Length Invalid 传输事件，Linux 用输出上下文里的 dequeue 指针。

```mermaid
sequenceDiagram
    participant L as VM2 Linux（hub / xhci_hcd）
    participant X as DM xhci.c
    participant T as usb_tablet.c
    L->>X: PORTSC：CCS + CSC（已连接）
    L->>X: Enable Slot → slot 1
    L->>X: Address Device BSR=1 → Default
    L->>X: GET_DESCRIPTOR 设备 64（EP0 门铃）
    X->>T: request(setup, buf, 64)
    T-->>X: 18 字节
    X-->>L: Data TRB：Short Packet，剩余 46；Status TRB：Success
    L->>X: PORTSC.PR → PED、U0、PRC + Port Status Change Event
    L->>X: Reset Device → Context State Error（Default）
    L->>X: Address Device BSR=0 → Addressed，地址 1
    L->>X: 描述符、字符串、SET_CONFIGURATION 1
    L->>X: Configure Endpoint：EP1 IN（DCI 3）→ Configured
    L->>X: 报告描述符、SET_IDLE
    L->>X: EP1 IN 的 Normal TRB + 门铃
    X->>T: data(0x81) → -EAGAIN，TD 等待
```

## tablet

- 高速设备，USB 2.0，EP0 包长 64，ID 沿用 ACRN 的 `FB5D:0001`，厂商 "hyper-dm"、产品 "HID Tablet"、序列号 "1"。
- 1 个配置、1 个 HID 接口（不支持 boot protocol），中断 IN 端点 0x81，包长 8，间隔 1 ms。
- 报告描述符与 ACRN 的相同：3 个按键，X、Y 绝对坐标 0–0x7fff，滚轮。报告 6 字节。
- 支持的请求：
    - GET_DESCRIPTOR：设备、配置、字符串 0–3、接口的 HID 和报告描述符；
    - GET/SET_CONFIGURATION（值只能是 0 或 1）；
    - GET_STATUS、CLEAR/SET_FEATURE、GET/SET_INTERFACE（只有备用设置 0）；
    - HID 类请求：GET_REPORT、GET/SET_IDLE、GET/SET_PROTOCOL、SET_REPORT。
- 其余请求都 stall，包括 device qualifier 和 BOS（设备只支持高速和 USB 2.0）。
- **ponytail**：还没有事件来源，报告不会变，0x81 的每个传输都 NAK。下一片接 Service VM 的 evdev。

## DM 接口

`--vusb-tablet`：创建 xHCI 控制器（含 `--vusb` 的效果，两个选项顺序不限），并把 tablet 挂到端口 1。启动时打印 `dm: vmN usb tablet on port 1`。第 4 片起改为 `--vusb-tablet EVDEV`，见 [evdev 设计](2026-12-14-usb-tablet-evdev.md)。

下一片要加一个唤醒入口：设备有了数据（evdev 事件）时，让控制器重跑 NAK 住的 TD。`ep_run` 以 slot 为键，所以还需要从端口查到 slot。

## 验证

- **host 测试**（`xhci_test`）按 Linux 的顺序枚举 tablet，并覆盖：
    - stall 及恢复（Reset Endpoint + Set TR Dequeue）；
    - 停止、取消的 TD；
    - 格式错误的 TD；
    - 各命令的拒绝路径；
    - 输出上下文超出 guest 内存；
    - tablet 的其余请求；
    - 一个由测试控制应答的桩设备（SuperSpeed 端口 3）：Normal TRB 的成功、短包、ISP、stall，OUT 端点和 IDT，畸形 TD。
- **变异测试**，加跑一次 ASan + UBSan（含 `bounds-strict`）。
- **Linux gate**：四 vCPU 的 VM2 改用 `--vusb-tablet`。要求：
    - `1-1` 是 `fb5d 0001`、480 Mbit/s、1 个接口，厂商和产品字符串正确；
    - `usbhid`、`hid-generic` 都绑定；
    - `/proc/bus/input/devices` 里有 "hyper-dm HID Tablet"；
    - DM 计数：至少 4 条命令，事件数大于命令数，中断数大于 0。

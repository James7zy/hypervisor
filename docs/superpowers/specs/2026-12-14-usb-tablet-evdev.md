# USB tablet 接 Service VM evdev 设计

> 日期：2026-12-14。HV-66（DM-018）第 4 片。上一片：[xHCI 枚举与 USB tablet](2026-12-14-usb-tablet.md)。
> 参考：ACRN `devicemodel/hw/platform/usb_mouse.c`（`umouse_event`）、`devicemodel/hw/pci/xhci.c`（`xhci_device_doorbell`）；
> 本工程 `devicemodel/hw/virtio_input.c`（evdev 的打开、抓取与读取）；Linux 6.12 `drivers/input/evdev.c`（`EVIOCGABS`、`EVIOCGKEY`、`SYN_DROPPED`）。

## 目标与范围

- **目标**：tablet 的输入来自 Service VM 的一个 evdev。VM2 里读 tablet 的输入设备，能读到 Service VM 那边发出的坐标。
- **范围内**：
    - `--vusb-tablet EVDEV`：DM 打开并抓取这个 evdev（与 `--vinput` 同一个 `virtio_input_open`），在 DM 主循环上读它；
    - 按键（左、右、中）、`ABS_X` / `ABS_Y`（按 evdev 的 absinfo 范围缩放到 0..0x7fff）、`REL_WHEEL` 组成 tablet 状态；
    - `SYN_REPORT` 后状态变了就生成一个报告，交给中断 IN 端点 0x81；
    - `usb_dev` 加唤醒入口，设备有报告时让控制器重跑该端点的传输环，完成 NAK 住的 TD；
    - `SYN_DROPPED` 后的重新同步、evdev 消失时松开按键、滚轮累积的上限。
- **范围外**：usbdevfs 直通（下一片）；多个 tablet；键盘。

## 设计模式

- **选用 Observer（回调）**：`struct usb_dev` 加 `wake(u, ep)` 和 `hc`，由 `xhci_attach` 填入。设备不知道控制器的类型，只在有数据时通知；控制器决定是否、在哪个 slot 上重跑。对应 ACRN `usb_mouse.c` 里 `umouse_event` 调用 `xhci` 注册的 `intr` 回调。
    - 第 5 片的直通设备也会用它：URB 完成时唤醒。
- **沿用 Strategy**：`usb_dev_ops` 不变，`data` 在没有报告时仍回 `-EAGAIN`。
- **放弃 ACRN 的队列和锁**：ACRN 的 tablet 在 vnc 线程里改状态、加锁后入队。这里 evdev 回调和门铃都在 DM 的单线程循环上，不需要锁；只保留一个待发报告（`ponytail:`，见下）。
- **复用 DM 事件源表**：`dm_add_fd` + `dm_enable_fd`，与 virtio-input 的 `input_rx` 相同；没有新的事件机制。

```mermaid
classDiagram
    class usb_dev {
        ops usb_dev_ops*
        speed int
        wake(u, ep)
        hc void*
    }
    class usb_dev_ops {
        request(u, setup, buf, len)
        data(u, ep, buf, len)
    }
    class tablet {
        fd int
        abs[2] input_absinfo
        next[6] / report[6]
        wheel int
        pending / dropped int
    }
    class xhci {
        dev_at[4] usb_dev*
        xhci_wake(u, ep)
    }
    usb_dev --> usb_dev_ops
    tablet --|> usb_dev
    xhci --> usb_dev : attach 设置 wake、hc
    tablet ..> xhci : wake(0x81)
```

## 数据流

```mermaid
sequenceDiagram
    participant S as Service VM evdev
    participant D as DM 主循环
    participant T as usb_tablet.c
    participant X as xhci.c
    participant L as VM2 Linux
    L->>X: EP1 IN Normal TRB、门铃
    X->>T: data(0x81) → -EAGAIN：TD 留在环上
    S-->>D: fd 可读
    D->>T: tablet_rx：ABS_X、SYN_REPORT
    T->>T: 状态变了：pending = 1
    T->>X: wake(0x81)
    X->>T: data(0x81) → 6 字节报告
    X-->>L: Transfer Event（Success）、MSI
```

## tablet 状态

- **缩放**：`v <= min` 为 0，`v >= max` 为 0x7fff，其余 `(v - min) * 0x7fff / (max - min)`，截断取整；范围为空（`max <= min`）时为 0。打开时用 `EVIOCGABS` 读范围，取不到时按 0..0x7fff（不缩放）。
- **报告**：与报告描述符一致，6 字节：按键位、X 低高、Y 低高、滚轮（int8）。
- **合并**：一帧（到 `SYN_REPORT` 为止）只在按键、X、Y 变了或滚轮非 0 时生成报告。待发报告只有一个，新的帧覆盖未取走的状态（滚轮累加）。
    - `ponytail:` 只保留一个待发报告，guest 取得慢时中间的位置会丢；按键在一帧内按下又松开会看不到。需要逐帧可见（如手写板）时改成报告队列。
- **滚轮**：每个报告最多 ±127，余下的留给下一个报告；累积值限在 ±1270（10 个报告），用 `long long` 相加，不溢出。
- **`SYN_DROPPED`**：丢弃之后到下一个 `SYN_REPORT` 的事件，在那个 `SYN_REPORT` 处用 `EVIOCGKEY`、`EVIOCGABS` 取 evdev 的当前按键和坐标。
- **evdev 消失**（读到 EOF 或除 `EAGAIN` 以外的错误）：不再监听这个 fd，松开所有按键并生成报告，guest 里不会留下按住的键。

## 唤醒

`xhci_wake(u, ep)`：
- 控制器没在运行（R/S = 0）时什么也不做，guest 恢复运行后由门铃驱动；
- 否则对每个 slot：状态至少 Default、端口上就是这个设备、该端点（DCI = 端点号 × 2 + IN）是 Running，就调 `ep_run`；
- Stopped 的端点不唤醒，guest 的门铃会重启它（与 xHCI 规范一致）；
- `ep_run` 从 DM 主循环调用，与从门铃调用时状态相同：DM 单线程，没有重入。

## DM 接口

- `--vusb-tablet EVDEV`：创建 xHCI 控制器（含 `--vusb`），打开并抓取 EVDEV，tablet 挂到端口 1。启动时打印 `dm: vmN usb tablet on port 1 from EVDEV`。
- 打开失败、或 EVDEV 已被别的设备（如 `--vinput`）抓取时，DM 退出。

## 验证

- **host 测试**（`xhci_test`）：
    - 管道作为 evdev（没有 absinfo），第二个设备（桩设备）挂在端口 3：
        - NAK 住的 TD 在 `SYN_REPORT` 时经唤醒完成；
        - 没有 TD 时报告留到下一个 TD；
        - 滚轮 127 一步、余数、负方向；
        - 没有变化的帧不生成报告；GET_REPORT 返回最近发出的状态；
        - 不唤醒别的设备的 slot、Stopped 的端点、停机的控制器；
        - evdev 消失后不再监听。
    - 打桩 `ioctl`，给 X 范围 -100..1023（与 Linux gate 的源相同）：512 → 17856，两端与超出范围；滚轮饱和；`SYN_DROPPED` 后取 evdev 的按键和坐标；evdev 消失时松开按键。
- **变异测试**，加跑一次 ASan + UBSan（含 `bounds-strict`）。
- **Linux gate**：Service VM 里 `/vinput src` 建一个 uinput 设备，作为四 vCPU 的 VM2 的 tablet 输入。VM2 里 `/vinput dump` 读 tablet 的 evdev：absinfo 以 `abs 0 32767` 开头；源发出 `ABS_X 512`（范围 -100..1023）后读到 `ev 3 0 17856`、`ev 0 0 0`，其余事件（`KEY_A`、`REL_X/Y`）不传到 tablet。

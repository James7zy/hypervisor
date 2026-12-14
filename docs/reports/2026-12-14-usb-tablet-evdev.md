# USB tablet 接 Service VM evdev：切片报告

> 日期：2026-12-14。HV-66（DM-018）第 4 片。设计见 [spec](../superpowers/specs/2026-12-14-usb-tablet-evdev.md)，上一片见 [tablet 报告](2026-12-14-usb-tablet.md)。

## 改了什么

| commit | 内容 |
|---|---|
| `f12258b6` | DM：`usb_dev` 加 `wake` / `hc`，`xhci_attach` 填入，`xhci_wake` 重跑该设备 Running 端点的传输环；`usb_tablet.c` 读 evdev（按键、缩放后的 X/Y、滚轮，`SYN_DROPPED` 重新同步，evdev 消失时松键）；`--vusb-tablet EVDEV`。 |
| `8e778dd9` | host 测试扩到 420 条断言（管道作 evdev，打桩 `ioctl`）；Linux gate 里 VM2 的 tablet 由 Service VM 的 uinput 设备驱动；initramfs 只换 `/hyper-dm`（`457c5e61` → `979d9fd2`，本机和 D 都已换，备份 `*.pre-tabev`）。 |

## 设计要点

- **唤醒（Observer）**：设备有报告时调 `wake(u, 0x81)`。控制器在运行时，对这个设备所在、端点为 Running 的 slot 调 `ep_run`，完成 NAK 住的 TD。Stopped 的端点等 guest 的门铃。
- **单线程**：evdev 回调和门铃都在 DM 主循环上，`ep_run` 从两处调用时状态相同，没有锁。
- **合并**：只在状态变了时生成报告，只留一个待发报告（`ponytail:`，需要逐帧可见时改成队列）。

## 已接受的差异

- **只留一个待发报告**：guest 取得慢时中间位置丢失，一帧内按下又松开的键看不到。
- **Stop Endpoint 不发 Stopped 传输事件**、**设备复位不清自身状态**：与上一片相同，直通那一片再看。
- **传输长度小于 6 字节**时报告被截断，滚轮的那部分也算已发出；Linux 总是用 8 字节。

## 验证

- **host 测试 `xhci_test`：420 条断言。**
    - NAK 住的 TD 在 `SYN_REPORT` 时经唤醒完成；没有 TD 时报告留给下一个；没有变化的帧不生成报告；GET_REPORT 返回最近发出的状态。
    - 不唤醒别的设备（端口 3 的桩设备）的 slot、Stopped 的端点、停机的控制器（停机时输出上下文不被改写）。
    - X 范围 -100..1023：512 → 17856，两端和超出范围；滚轮 127 一步、余数、负方向、饱和在 ±1270；`SYN_DROPPED` 后取 evdev 的按键和坐标；evdev 消失时松键且不再监听。
- **变异测试**：第一轮 23 个，3 个存活，补测试后全部杀死；审查修复后的 18 个全部杀死。
- **ASan + UBSan（含 `bounds-strict`）**：全套无报告。
- **Linux gate**：VM2 读 tablet 的 evdev，absinfo 是 `abs 0 32767`；Service VM 的源发 `KEY_A`、`REL_X/Y`、`ABS_X 512` 后只读到 `ev 3 0 17856` 和 `ev 0 0 0`。DM 计数：9 条命令、30 个事件、23 个中断。
    - 第一次跑期望值写成 17857（四舍五入），实为截断后的 17856，gate 抓到后改正。
- **独立审查：PASS with minors**（以 Linux gate 通过为条件，已满足）。
    - 已修：host 测试补真实 absinfo 范围（原来管道没有范围，缩放是恒等，抓不到取整错误）；滚轮累积饱和；`SYN_DROPPED` 重新同步；evdev 消失时松键；停机时不唤醒；文档过时处。
    - 不修：传输短于 6 字节时滚轮的计数（Linux 不会这样用）。
- **门禁** @`8e778dd9` 全部 rc=0：host-test、test、test-linux、test-x86（svm）、vmx、rk3588 build。D 恢复，QEMU 门禁在 D 上跑。

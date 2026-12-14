# DM 模拟 xHCI 主控制器：切片报告

> 日期：2026-12-14。HV-66（DM-018）第 1、2 片，开工决定见 HV-66 评论 10632。设计见 [spec](../superpowers/specs/2026-12-14-usb-xhci.md)。
> 第 1 片（gate 内核加 USB）的做法见 [gate 重建 devlog](../devlog/2026-11-06-linux-gate-rebuild.md) 的 2026-12-14 修订（USB）。

## 改了什么

| commit | 内容 |
|---|---|
| `d5c4c1c9` | 第 1 片：gate 内核把 USB core、xHCI PCI、HID 编成模块。`USB_PCI`、`HID_SUPPORT` 是内建的，所以 Image 变成 `2f10d95c`。VM2 initrd 加 8 个模块，Linux gate 里 VM2 能加载它们，没有 USB 总线。 |
| `ef5bb936` | 第 1 片的 devlog 修订。 |
| `727a9c47` | DM：`devicemodel/hw/xhci.c` 和 `--vusb`。 |
| `74391381` | host 测试 `xhci_test`；Linux gate 里四 vCPU 的 VM2 加 `--vusb`；initramfs 只换 `/hyper-dm`（`05d80af3` → `7205e3c4`）。 |

## 设计要点

- **自己写，不 vendor。** ACRN 的 `xhci.c` 依赖 pthread、semaphore、定时器和 libusb，设备状态由多个线程共同修改。本工程 DM 是单线程，门铃写在 MMIO 处理里同步跑完整个环，不需要锁。命名沿用 ACRN 的寄存器和 TRB 名。
- **PCI 外观用 `1b36:000d`。** Linux 对它没有 quirk。ACRN 用的 Intel ID 会触发端口切换 quirk。
- **中断。** arm64 用 MSI-X（1 个向量，经 vITS），不再占 INTx 线；没有 MSI-X 的架构（x86）用 INTx。
- **事件环。** cycle 位最后写，用 release 存储；命令环读 TRB 时先 acquire 读 dword3。
    - EHB 置位期间新事件不再发中断；guest 写 `ERDP` 后，如果还有没读的事件，再发一次。
    - MSI-X 发出后自动清 IP（xHCI 5.5.2.1）。
- **guest 出错。** 下面几种情况都按 host system error 处理：置 HSE，控制器停机，直到复位。
    - 命令环、段表或事件段落在 guest 内存之外；
    - 段表不合规（`ERSTSZ` 不为 1，段大小不在 16–4096 之间，或没有对齐）；
    - 事件环满。
    - 一次门铃最多走 4096 个 TRB，自己链回自己的环也会停下。

```mermaid
sequenceDiagram
    participant L as VM2 xhci_hcd
    participant D as DM xhci.c
    L->>D: HCRST，等 HCRST / CNR 清零
    L->>D: CONFIG、DCBAAP、CRCR（指针 + RCS）
    L->>D: ERSTSZ、ERSTBA、ERDP（lo 再 hi）
    L->>D: IMOD、USBCMD.INTE、IMAN.IE、R/S
    L->>D: 读 xECP：两个 Supported Protocol
    Note over L: 注册 usb1（USB 2.0，2 口）和 usb2（USB 3.0，2 口）
    L->>D: hub 驱动读 PORTSC：PP=1、RxDetect、无设备
```

## 已接受的差异

- **本片没有设备。**
    - 除 No Op 外的命令都回 TRB Error；slot 门铃忽略；`PORTSC` 只保留唤醒使能位。
    - Linux 没有设备时不发命令（No Op 只给 NEC 主控），所以真实 Linux 下命令环、事件环和中断只由 host 测试覆盖。Linux gate 断言 DM 计数为 0 / 0 / 0，能抓到多余的事件。
- **CRCR 的 stop / abort 被忽略，也不发 Command Ring Stopped 事件。** 命令都在门铃写里做完，环从不处于运行状态。等第 3 片有了等待设备的命令再补（`ponytail:`）。
- **事件环满时丢事件并停机，不暂缓入队。** 有了传输事件后要改（`ponytail:`）。
- **x86 的 INTx 线只有 4 条。** virtio-pci 设备占满时 `--vusb` 会被拒绝（`-EBUSY`）。x86 的 Linux 绑定没有 gate 覆盖。

## 验证

- **host 测试 `xhci_test`：92 条断言。**
    - 变异第一轮 45 个，6 个存活。处理：
        - 补测试：IE 关闭时不发中断、只写 ERSTBA 低半、门铃 target 非 0、HSE 写 1 清零、walk 上界。
        - 删掉 `trb_at` 里的对齐判断：地址都已经按 16 字节对齐，那是死代码。
    - 审查修复后的第二轮 4 个变异全部杀死。
- **Linux gate（D）**：
    - VM2 加载模块后，`xhci_hcd` 绑定 00:01.0，dmesg 有 "hci version 0x100" 和两条 "2 ports detected"；
    - sysfs：`usb1 480 2 2.00`、`usb2 5000 2 3.00`；
    - DM 退出时打印 `usb commands 0 events 0 interrupts 0`。
- **独立审查：PASS with minors。**
    - 已修：gate 计数断言改为 0 / 0 / 0；CS/CA 写不改 CRCR 高半；spec 的 PORTSC 描述；有 MSI-X 时不申请 INTx；MSI-X 中断按实际发出计数；头注释的版本说明。
    - 未改：HSE 写 1 清零后可以重新置 R/S，规范允许。
- **门禁** @`74391381` 全部 rc=0：host-test、test、test-linux、test-x86（svm）、vmx、rk3588 build。

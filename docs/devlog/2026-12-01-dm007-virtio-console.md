# DM-007：virtio-console 后端（DM-Core 静态部分出口）

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-dm007-virtio-console.md)，设计见
> [spec](../superpowers/specs/2026-12-01-dm007-virtio-console-design.md)。

## 做了什么

- `devicemodel/hw/virtio_console.c`：单端口 virtio-console，端口回环——VM1 写进 hvc0 的字节原样回到它的输入。
- `hyper-dm --vcon`：挂在 VM1 的第二个 virtio-mmio 槽（`0x0b000200`、线 98）；停止时打印 `hvc0 tx N rx N`。
- guest：`CONFIG_VIRTIO_CONSOLE=m`；VM1 设备树第二个 `virtio,mmio` 节点。

## 怎么用

```sh
# VM0
/hyper-dm --vmid 1 --vcon &
# VM1
insmod /virtio.ko; insmod /virtio_ring.ko; insmod /virtio_mmio.ko; insmod /virtio_console.ko
{ stty raw -echo; (sleep 1; echo hello > /dev/hvc0) & head -n1; } < /dev/hvc0   # hello
```

```mermaid
flowchart LR
    W["VM1 写 hvc0"] --> TX["transmitq"]
    TX -->|QueueNotify| T["DM transmit()"]
    T --> P["待发缓冲（4 KB）"]
    P --> D["DM deliver()"]
    D --> RX["receiveq 的可写缓冲"]
    RX -->|"线 98 脉冲"| R["VM1 读 hvc0"]
```

## 怎么排查

- 读回的行不停重复、`tx`/`rx` 一直涨：tty 回显没关。hvc 的 tty 最后一次关闭就恢复默认 termios，`stty` 必须
  在一直打开的那个 fd 上做（见上面的 `{ …; } < /dev/hvc0`）。
- `/dev/hvc0` 不存在：`virtio_console.ko` 没加载，或 DM 没带 `--vcon`（第二个设备探测失败）。
- 停止行里有 `dropped N`：guest 一直写、却没有提供接收缓冲，待发缓冲满了。

## 为什么这样做

- 不 vendor ACRN 的 `virtio_console.c`：它依赖 ACRN 的 mevent 事件循环、多端口控制队列与 tty/pty 后端，本工程
  DM 都还没有。回环端口在 DM 单线程里就能完成，满足“回显正确”的出口；接 pty 的交互端口需要输入线程，归
  DM-011。

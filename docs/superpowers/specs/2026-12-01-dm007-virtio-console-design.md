# DM-007：virtio-console 后端（DM-Core 静态部分的出口）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-155](https://linear.app/jamestam/issue/H-155)，批次 DM-Core（静态部分）。
> 依赖 DM-006/通用（H-230）、DM-006/ARM（H-237）、XL-017（H-246），均已合入。

## 问题

出口标准：VM1 的 `/dev/hvc0` 由 VM0 用户态 DM 提供，回显正确。核心、传输层、guest 内存都已就绪，缺一个
console 后端，以及 guest 内核的 `virtio_console` 驱动。

## 设计（本片）

- **后端**：`devicemodel/hw/virtio_console.c`，单端口，两个队列（0 = receiveq、1 = transmitq，virtio 1.x
  §5.3），设备号 3，只提供 `VERSION_1`（不提供 SIZE / MULTIPORT / EMERG_WRITE），配置空间 12 字节全零。
  - transmitq 通知：取出每条链里驱动可读的字节，放进 4 KB 待发缓冲（满了丢弃并计数），交还链；
    随后把待发缓冲尽量写进 receiveq 里驱动提供的可写缓冲。
  - receiveq 通知（驱动补了接收缓冲）：同上，继续投递待发字节。
  - 方向不对的描述符（transmitq 里可写、receiveq 里只读）按驱动错误处理：交还长度 0，不读写。
  - 复位清空待发缓冲。
  - **端口语义是回环（echo）**：guest 写进 hvc0 的字节原样回到 hvc0 的输入。这正是出口要求的“回显”，
    且全部在 DM 单线程的通知路径里完成，不需要第二个线程。
- **为什么不 vendor ACRN 的 `virtio_console.c`**：它有 1214 行，建立在 ACRN 的 mevent 事件循环、多端口
  控制队列、tty/pty/socket 后端之上，本工程的 DM 都还没有（ADR-0024 把 vendor 放在“契约之后”）。
  接 pty / 真正的交互输入需要 DM 增加一个输入线程（或事件循环）与队列锁，归 DM-011（vUART 与控制台
  多路复用）；本片的单端口后端以后可被它替换。
- **DM 选项**：`--vcon` 在 VM1 的第二个 virtio-mmio 槽（IPA `0x0b000200`、线 98 = SPI 66）注册 console；
  停止时多打一行 `dm: vm1 hvc0 tx N rx N`（交给 guest 的输入字节数）。
- **guest**：内核 `CONFIG_VIRTIO_CONSOLE=m`（顺带 `HVC_DRIVER=y`），`virtio_console.ko` 进 initramfs；
  VM1 的设备树多一个 `virtio,mmio` 节点（`0x0b000200`，`<0 66 1>`）。
- **Linux gate**：DM-006/ARM 步骤改为 `hyper-dm --vmid 1 --test-dev --vcon`：
  1. VM1 加载 `virtio`、`virtio_ring`、`virtio_mmio`：出现两个设备，测试设备（`0xffff`）状态为 ACK；
  2. 加载 `virtio_console.ko`：console 设备绑定驱动、出现 `/dev/hvc0`；
  3. 在**同一个一直打开的 fd** 上关掉 tty 自己的回显（`{ stty raw -echo; …; head -n1; } < /dev/hvc0`）：
     hvc 的 tty 驱动带 `TTY_DRIVER_RESET_TERMIOS`，最后一次关闭就恢复默认 termios，单独跑
     `stty -F` 设了等于没设；回显不关，DM 的回环端口会无限反射。后台写一行，前台读回同一行；
  4. 停 DM：未命中 0、DM 与 HSM 计数相等、`hvc0 tx` 与 `rx` 相等且恰为那一行的 12 字节（`raw` 关掉输出加工）。
  这一步第一次真正走中断路径（完成 → 脉冲 → `InterruptStatus` → ACK）。DM-006/ARM 原来“恰好 8 个请求”的
  断言随之放宽为“DM 与 HSM 相等”：console 的通知与中断次数取决于 guest 的缓冲时序，不再固定。
- 选用模式：后端实现 `virtio_ops`（Strategy），挂在 virtio-mmio 传输（Bridge）上；没有新抽象。

```mermaid
sequenceDiagram
    participant A as VM1 应用
    participant C as virtio_console.ko
    participant T as virtio_mmio（DM）
    participant B as console 后端（DM）
    A->>C: write("hvc-echo-ok\n")
    C->>T: transmitq 加链，QueueNotify(1)
    T->>B: qnotify(transmitq)
    B->>B: 读链 → 待发缓冲，交还链
    B->>B: 写进 receiveq 的可写缓冲，交还（长度 n）
    B->>T: vq_endchains → notify
    T-->>C: 线 98 脉冲，InterruptStatus=1
    C->>T: InterruptACK
    C-->>A: read() 得到同一行
```

## 不做

- pty / socket / 文件输入、多端口、控制队列、窗口大小（DM-011 或以后）；DM 的输入线程与队列锁。
- 让 VM1 的系统 console 改到 hvc0（仍是 EL2 的 vuart）。

## 验收

- host `virtio_console_test`（假 guest 内存 + 传输层）：先发后收、先收后发两种顺序都把字节送达；
  一次发送跨多个接收缓冲；待发缓冲满时丢弃并计数；方向错误的描述符；复位清空；中断脉冲。
- Linux gate：VM1 的 `/dev/hvc0` 读回写入的行，DM 报告的 tx/rx 一致。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。

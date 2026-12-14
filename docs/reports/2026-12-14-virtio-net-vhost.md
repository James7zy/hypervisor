# virtio-net 走 vhost-net：切片报告

> 日期：2026-12-14。DM-023（Jira HV-69）的最后两片，决定记在 HV-69 评论 10625。
> 第 1 片（内核）的做法见 [gate 重建 devlog](../devlog/2026-11-06-linux-gate-rebuild.md) 的 2026-12-14 修订。

## 为什么

virtio-net 走 eventfd 以后，帧仍由 DM 的单线程搬运：guest 每发一次 kick，DM 被唤醒一次，读一次 tap 或写一次 tap，再打一次中断。vhost-net 让 Service VM 内核直接在环和 tap 之间搬帧，DM 退出数据面。ACRN 的 `virtio-net,tap=…,vhost` 也是这么做的。

上一片曾因“要换 Image”暂缓 vhost。复核后改判：vhost 必须有内核本体里的 `VHOST_TASK`，做不成树外模块；但换 gate 内核已有成熟流程。

## 改了什么

| commit | 内容 |
|---|---|
| `7a183c9f` | 第 1 片：gate 内核配置加 `VHOST_NET=m`（带出 `VHOST_TASK=y`），重编 Image，initramfs 追加三个 vhost 模块，两行钉住值都换（Image `a7bd1242`，initramfs `595e9280`）；Linux gate 加载模块并打开 `/dev/vhost-net`。 |
| `eea5df2d` | 第 1 片的 devlog 修订。 |
| `0abbcd5f` | DM：`--vnet TAP,vhost`；transport 表加 `kick_fd()`（virtio-mmio 给出它的 ioeventfd，virtio-pci 暂无，所以 x86 拒绝 vhost）；停 VM 时先 reset 设备再销毁。 |
| `dd8f78ac` | 测试：host 测试 `virtio_vhost_test`；Linux gate 里四个 vCPU 的 VM2 换成 vhost 网卡，两个方向互 ping；initramfs 只换 `/hyper-dm`（`595e9280` → `a15369fa`）。 |

## 设计

选用的模式：transport 表（GoF 的 Strategy，C 里的函数指针表）加一个 `kick_fd()` 槽，后端通过它拿到 ioeventfd，不直接碰 `virtio_mmio_dev`。没有新建 ACRN `vhost_dev` 那样的通用层：现在只有 net 一个 vhost 后端，加一层只是多一次间接。等出现第二个 vhost 后端（如 vsock）时再抽。

```mermaid
sequenceDiagram
    participant G as VM2 virtio-net 驱动
    participant H as HSM（Service VM 内核）
    participant V as vhost-net 工作线程
    participant T as tap0
    participant D as DM
    G->>D: 写 status：FEATURES_OK，再 DRIVER_OK（io_req）
    D->>V: SET_FEATURES / SET_MEM_TABLE / 每个队列 NUM、BASE、ADDR、KICK、CALL、BACKEND
    G->>H: QueueNotify（MMIO 写）
    H->>V: ioeventfd 唤醒（DM 不再读这个 eventfd）
    V->>T: 从 TX 环取帧写 tap
    T->>V: 收到的帧写进 RX 环
    V->>D: call eventfd
    D->>D: ISR 置位
    D->>H: irqfd
    H->>G: 99 号线中断
```

- **为什么 call 要经过 DM：** virtio-mmio 的中断状态寄存器由 DM 维护，guest 的中断处理先读它。vhost 的 call 如果直接接 irqfd，ISR 为 0，guest 就不会去看队列。两个队列共用一个 call eventfd：DM 只置队列位，guest 两个队列都检查。QEMU 的 virtio-mmio 加 vhost 也是这样做的。
- **kick 直通：** vhost 只 poll kick eventfd 的可读状态，从不读计数；DM 停止等待这两个 fd，计数一直留在那里也无害。万一还有 QueueNotify 走 io_req 过来，DM 把它写进对应的 kick，不自己碰环。
- **内存表：** 只有一段，就是 DM 映射的 VM2 RAM。guest 写进环里的每个地址，vhost 都按这张表检查。
- **特性：** 协商结果与 vhost 支持的取交集后交给它（ring 层只剩 `VERSION_1`，以及 vhost 有时的 `MRG_RXBUF`）；offload 仍是 tap 的事，`TUNSETOFFLOAD` 照旧。设备在 vhost 模式下加报 `MRG_RXBUF`：不可合并缓冲时 vhost 不写 `num_buffers`，virtio 5.1.6.4 却要求它为 1。
- **生命周期：** reset 时每个队列先 `SET_BACKEND -1`，再 `GET_VRING_BASE`，之后 vhost 不再碰环；之后再次协商会整套重新下发。停 VM 时先 `virtio_reset_all()` 再销毁，免得 vhost 在 RAM 清零期间仍往里写。

## 已接受的差异

- **TX 头不再经过 DM 的检查。** DM 路径上的 `tx_hdr_ok()` 会拒绝未协商的 GSO 类型、没有 NEEDS_CSUM 的 TSO 和太小的 gso_size。vhost 模式下 guest 的头原样交给 tap，只有 Service VM 内核的 `virtio_net_hdr_to_skb` 检查偏移，不检查 GSO 类型是否协商过，gso_size 也只要求非 0。gso_size = 1 的 64 KB 帧会被 Service VM 拆成约 65 000 个包，这是对 Service VM 的 CPU 消耗型攻击，不是内存越界。KVM 加 vhost 在同版本内核上也是一样。所以 vhost 是显式开启的选项，默认仍走 DM；代码里有 `ponytail:` 注释：guest 不可信时，或内核开始强制最小 gso_size 时，重新评估。
- **vhost 启动失败时 guest 不知道。** 只写到 DM 的 stderr，设备留在 DRIVER_OK 状态但没人服务；没有置 DEVICE_NEEDS_RESET。
- **x86 不支持 vhost。** virtio-pci 的 `kick_fd()` 还没有实现，DM 会直接拒绝。

## 测量

在 D 上用同一个 Image（`a7bd1242`）和同一组模块跑，只有 DM 不同：

- **DM 路径：** 用的是 `595e9280`，即 develop 的 DM。
- **vhost：** 加 `VHOST=1`。

工具是 `hv-artifacts/vnet-bench/` 的默认模式：16 MB HTTP 取三次取最快，100 / 20 个 ping。

| | DM 路径 | vhost-net |
|---|---|---|
| RX（vm0→vm2）MB/s | 51.6 | 61.5 |
| TX（vm2→vm0）MB/s | 38.1 | 47.1 |
| RTT vm2→vm0 min/avg ms | 4.41 / 5.66 | 3.01 / 3.58 |
| DM 搬的帧（tx+rx） | 3611 | 0 |
| DM 打的中断 | 1625 | 959 |

- **吞吐：** 两个方向都快约 20%。
- **RTT：** 最小值少 1.4 ms，平均值少 2 ms。
- **上限：** 同一次测量里 Service VM 自己 lo 的 HTTP 只有 73–76 MB/s，TCG 下 wget 和 httpd 本身就是上限，所以吞吐的提升被压住了。

## 验证

- **host 测试：** `virtio_vhost_test` 165 条断言。
  - 变异测试两轮（第一版 21 个，审查修复后 13 个），只有 1 个没杀掉，它是等价变异。它把 `SET_VRING_BASE` 的 `last_avail` 换成 0，而 DRIVER_OK 时 `last_avail` 恒为 0。
  - 测试里事件源表的初值和 `dm.c` 一样，都是“未启用”。第一版测试的桩默认启用，因此漏掉了下面那个缺陷。
- **D 上的第一次 bench 失败**（`No route to host`）。诊断数据：tap0 两个方向各 1 个包，guest 的中断计数为 0，vhost 线程在。
  - 原因：`dm_add_fd` 注册的事件源默认不启用，DM 从来没等过 call eventfd，所以 vhost 的完成信号从没变成中断。
  - 修复：注册后 `dm_enable_fd`。测试桩改成默认不启用之后，去掉这一行的变异会被杀掉。
- **门禁：** 前两轮失败，都是本片自己的问题：
  - 第一轮：host 测试的 transport 表少了新槽的初值，`-Werror` 报错；test-linux 在同步时撞上我改写提交，无效。
  - 第二轮：这个 VM2 没有控制台，init 没加载 virtio 核心模块，`virtio_net.ko` 加载失败。

  修好之后：

  - gates.sh 在 1c14a3d6 上：host-test、`make test`、x86 SVM、x86 VMX、RK3588 构建都是 rc=0。
  - test-linux 在 dd8f78ac 上 rc=0（它相对 1c14a3d6 只在这一步多加载三个模块）：“ping 3/3 both ways over vhost-net (DM moved 0 frames, read 0 kicks, raised 10 interrupts)”、`Linux XVM PASS`。
- **关卡② 独立审查：** PASS with minors，各项处理如下。
  - M1（TX 头不检查）：记为上面的已接受差异，代码里加了 `ponytail:` 注释；
  - m2：DRIVER_OK 必须带 FEATURES_OK；
  - m3：reset 之后迟到的 call 只清空，不打中断；
  - m4：`num_buffers` 改为报 `MRG_RXBUF` 来解决；
  - m5：停 VM 时先 reset；
  - n6（NEEDS_RESET）：不做，记在上面。

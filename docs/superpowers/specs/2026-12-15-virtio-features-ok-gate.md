# virtio core：没有 FEATURES_OK，就不让 DRIVER_OK 生效

日期：2026-12-15｜Jira：HV-69（ARM，QEMU；x86 DM 走同一份核心）｜时间盒：半天

## 为什么

上一片（`docs/reports/2026-12-15-virtio-input-console-ring.md`）审查的发现 1：

- `virtio_set_driver_features()`（`devicemodel/core/virtio.c`）不做检查，直接存下 driver 写入的特性字。
- 通知路径只看 DRIVER_OK：
    - `virtio_mmio.c` 的 `queue_notify`；
    - `virtio_pci.c` 的 doorbell；
    - `virtio_needs_reset`。
- 所以下面两种情况下，队列路径都会按 driver 写入的原始位运行，包括设备没提供的 EVENT_IDX、INDIRECT_DESC、net 的 CSUM/TSO 头：
    - FEATURES_OK 被拒之后，driver 仍然设了 DRIVER_OK；
    - driver 从没设 FEATURES_OK，就直接设了 DRIVER_OK。
- 影响只落在这个行为不当的 guest 自己身上，但它违背了"只有设备确认过的特性才生效"。vhost 早就要求 FEATURES_OK（`vhost.c:65`），用户态路径没有。

## 做（候选，RED 审计后定）

把门禁收在核心里一处：`virtio_set_status()` 里，只要结果状态没有 FEATURES_OK，就去掉 DRIVER_OK。

- 读回时 DRIVER_OK 不会被置上。virtio 1.x 的 driver 看到这一点就会放弃。
- 所有以 DRIVER_OK 为条件的地方自动带上 FEATURES_OK：mmio、pci 的通知，`virtio_needs_reset`，以及设备自己的 set_status 钩子。不必逐个调用方去改。
- 我们的设备都要求 VERSION_1，所以不存在 legacy driver（legacy 本来就不设 FEATURES_OK），这一步不会误伤。

另一个候选方案是在 `virtio_set_driver_features` 里存 `caps & device_caps`。它只能挡住"设备没提供的位"，挡不住"没有经过检查就运行"。可以与上面的方案同时做，但只有 RED 证明它有独立的价值时才做。

## 不做

- legacy（virtio 0.9）兼容。
- 设备在 DRIVER_OK 之后改变特性（规范禁止，现有代码已经忽略）。

## 验收

1. **host 测试（RED 先写）**：分别对 mmio 和 pci 两个传输层：
    - FEATURES_OK 被拒后写 DRIVER_OK：读回的状态没有 DRIVER_OK，队列通知不会被服务。
    - 跳过 FEATURES_OK 直接写 DRIVER_OK：同上。
    - 正常握手：行为不变。
    - 审计所有读 DRIVER_OK 的地方（核心、传输层、各设备的 set_status/qnotify、vhost），确认收口这一处就够了。
2. **门禁**：全量关卡②。DM 换进两份 gate 镜像并重新 pin。Linux 的正常握手应当完全不受影响。

## 模式

不新增结构，在已有的状态机入口 `virtio_set_status` 里加一个守卫条件。

## RED 之后补定

RED 改了 `tests/host/virtio_mmio_test.c` 和 `virtio_pci_test.c`；加上审查之后补的第 4 轮，最终分别有 268 条和 284 条断言。每个文件做三轮握手：
- 第 0 轮，FEATURES_OK 被拒；
- 第 1 轮，从没设 FEATURES_OK；
- 第 2 轮，正常握手。

每轮都断言两件事：Status 读回的值；寄存器通知和 ioeventfd kick 是否会进到 `qnotify`。

- **定案**：在 `virtio_set_status` 写回 `base->status` 之前，如果结果状态没有 FEATURES_OK，就清掉 DRIVER_OK（规范 3.1.1）。
- **审计**：读 status、DRIVER_OK 或 `negotiated_caps` 的地方全部经过 `base->status`。没有缓存的 DRIVER_OK 标志；vhost 也没有自己的状态副本，而且本来就要求 FEATURES_OK。两个传输层的 kick 路径和寄存器通知走的是同一个 `queue_notify`。
- **不做 `caps & device_caps` 屏蔽**：
    - 有了守卫之后，用到 `negotiated_caps` 的路径都需要 DRIVER_OK，也就意味着 FEATURES_OK 已经被接受。而接受的前提就是 caps ⊆ device_caps，之后不再改变。
    - driver 特性的读回走传输层自己的 `drv_features`，guest 看不到差别。
- **审查后补定：FEATURES_OK 一经接受，就一直保持到 reset**
    - 原因（审查发现 1）：只加守卫的话，guest 在运行中写一个不带 FEATURES_OK 的状态，就能重新改写特性字。已经挂上的 fd 路径（tap 收包、evdev、blk 完成）会按这些没检查过的位继续运行。
    - 做法：保留 FEATURES_OK，方式和 NEEDS_RESET 一样。
    - 第 4 轮钉住两种写法：
        - 只去掉 FEATURES_OK：状态完整保持，通知照常服务；
        - 写 ACK|DRIVER：读回 ACK|DRIVER|FEATURES_OK，DRIVER_OK 按 guest 的要求清掉，通知停止。
    - 两种写法下，没提供的特性位都写不进去。
- **已知缺口（本片不做）**：guest 不经 reset 就清掉 DRIVER_OK 时，正在运行的 vhost 不会停下。它用的特性已经检查过，影响只落在该 guest 自己身上。修法是在 `net_status`/`vsock_status` 里，DRIVER_OK 被清掉时停掉 vhost。

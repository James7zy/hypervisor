# vhost：guest 清掉 DRIVER_OK 时停下，再次置位时从停下的位置接着跑

日期：2026-12-15｜Jira：HV-69（ARM，QEMU；x86 DM 的 vhost 走同一份代码）｜时间盒：半天

## 为什么

上一片（`docs/reports/2026-12-15-virtio-features-ok-gate.md`）记下了一个已知缺口：guest 不经 reset 就清掉 DRIVER_OK 时，`net_status` 和 `vsock_status` 只会启动 vhost，从不停止它。

- `vhost_dev_start` 遇到 `running` 或者没有 DRIVER_OK，都直接返回 1。所以正在跑的 vhost-net / vhost-vsock 会继续处理这个 guest 的环。
- 这时 DM 的读回已经说设备不再活动了，vhost 却还在跑。用户态路径（mmio/pci 的 `queue_notify`）在同样情况下已经停止服务。

还有一个与此相连的问题：`vhost_dev_stop()` 用 `VHOST_GET_VRING_BASE` 停环，但把返回的位置丢掉了。

- reset 之后没有关系，因为 `last_avail` 会清零。
- 但如果 guest 不经 reset 就清掉 DRIVER_OK、之后再置位，vhost 重新启动时用的是 DM 自己过时的 `last_avail`，会重放或者跳过描述符。
- 所以"停下"必须和"保存位置"一起做，否则清掉 DRIVER_OK 只会把问题换成另一个。

## 做（候选，RED 审计后定）

1. `vhost_dev_stop()` 把 `VHOST_GET_VRING_BASE` 返回的 `num` 写回 `vq->last_avail`，与 ACRN / QEMU 的 vhost 停止流程一致。
2. `net_status` / `vsock_status` 在 `running` 且新状态没有 DRIVER_OK 时，调用各自已有的 stop（`vhost_stop()` / `vsock_stop()`）。
3. 再次置上 DRIVER_OK 时，走现有的 `vhost_dev_start`，从保存下来的位置接着跑。

## 不做

- 用户态路径恢复时的 used 环一致性：它本来就以 `last_avail` 为准，不在本片范围内。
- vhost 的 inflight 跟踪（vhost-user 的概念）。

## 验收

1. **host 测试（RED 先写，`tests/host/virtio_vhost_test.c` 已有的 fake vhost fd）**：
    - 运行中写不带 DRIVER_OK 的状态（FEATURES_OK 会保留），vhost 被停下：发出了 GET_VRING_BASE 和 SET_BACKEND -1，`running == 0`。
    - fake 在 GET_VRING_BASE 返回 N，之后 `last_avail == N`。
    - 再次写 DRIVER_OK，SET_VRING_BASE 用的就是 N。
    - net 和 vsock 两个设备都要覆盖。
    - 正常握手和 reset 路径的行为不变。
2. **门禁**：全量关卡②。DM 换进两份 gate 镜像并重新 pin。vhost 轮（dm5）的 ping 和 vsock 回显照常通过。

## 模式

不新增结构。复用已有的 stop 函数，在已有的 set_status 钩子里补上对称的分支。

## RED 之后补定

RED 只改了 `tests/host/virtio_vhost_test.c`，451 条断言。

- **定案**：
    - `vhost_dev_stop` 只在 `v->running` 时，把 GET_VRING_BASE 返回的位置写回 `last_avail`。
    - `net_status` / `vsock_status`：`running` 且状态里没有 DRIVER_OK 时，调用已有的 `vhost_stop()` / `vsock_stop()`，然后返回。
- **证据换法**：`last_avail` 在测试里读不到（`net`/`vs` 是 static），改为断言重启时 SET_VRING_BASE 的值等于停下时 GET_VRING_BASE 的返回值。
- **另外钉住**：
    - net 的 SET_BACKEND -1 先于 GET_VRING_BASE，vsock 先发 SET_RUNNING 0；
    - 停下后 completion 不再触发中断；
    - reset 之后，下一次启动的 SET_VRING_BASE 为 0。reset 时 stop 先保存，`virtio_reset_dev` 随后清零。
- **审计**：停下期间没有用户态路径会碰 vhost 的环。vhost 模式下的 qnotify 只调用 `vhost_dev_notify`，它会检查 `running`；tap 不是 DM 的 fd 源；vsock 的事件队列 DM 从不投递。
- **已知限制（审查发现 1，接受，不修）**：停下期间的 kick 和 completion 中断都会丢失。
    - kick 的情况：
        - ioeventfd kick 会唤醒 `handle_tx`，但没有 backend，它立即返回；io_req kick 被 `vhost_dev_notify` 丢掉。
        - 重启时，同一个 eventfd 的 SET_VRING_KICK 不会重新 poll。
        - 所以一个在 DRIVER_OK 清掉期间排队并 kick 的 guest，重新置位后 TX 可能停住，要等下一次 kick；在 EVENT_IDX 下也许永远等不到。
    - completion 的情况：停下前 vhost 刚发出的 completion 被丢弃、不触发中断，guest 要到 DRIVER_OK 之后的下一个中断才会看到它。
    - 只有在 DRIVER_OK 清掉期间还在用环的 guest 才会碰到，受影响的只有它自己的设备。按审查结论接受。
    - 如果以后需要，补救大约两行：重启成功后，每个 `kick[q]` 写一次，并补发一次 `vq_interrupt`。
- **nit（不补）**：`vhost_dev_stop` 里的 `&& v->running` 没有测试钉住。启动失败后一定会走 NEEDS_RESET，再 reset 清零，所以去掉它也没有可见差别。

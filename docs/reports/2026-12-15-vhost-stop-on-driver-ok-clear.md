# vhost：guest 清掉 DRIVER_OK 时停下，再次置位时接着跑：切片报告

> 日期：2026-12-15。DM 的 vhost 后端（Jira HV-69，ARM，QEMU；x86 DM 走同一份代码）。补 [FEATURES_OK 报告](2026-12-15-virtio-features-ok-gate.md)留下的缺口。设计见 [spec](../superpowers/specs/2026-12-15-vhost-stop-on-driver-ok-clear.md)。

## 为什么要做

- 上一片之后 FEATURES_OK 保持到 reset，但 driver 仍可以只清掉 DRIVER_OK。`net_status` / `vsock_status` 只会启动 vhost，从不停止：DM 读回说设备已不活动，Service VM 内核的 vhost-net / vhost-vsock 却还在处理这个 guest 的环。用户态路径（mmio / pci 的 `queue_notify`）同样情况下已经停止服务。
- 光停下不够：`vhost_dev_stop()` 用 `VHOST_GET_VRING_BASE` 收回环，却把返回的位置丢掉。reset 后 `last_avail` 清零，没关系；但不经 reset 清掉再置上 DRIVER_OK，重启用的是 DM 过时的 `last_avail`，会重放或跳过描述符。

## 改了什么

| commit | 内容 |
|---|---|
| `71f8c077` | `vhost.c`：`vhost_dev_stop` 在 vhost 运行时把 GET_VRING_BASE 返回的位置存进 `last_avail`。`virtio_net.c` / `virtio_vsock.c`：`running` 且状态没有 DRIVER_OK 时调已有的 `vhost_stop()` / `vsock_stop()`。4 个文件，+13/-2。 |
| `4b9a64cd` | host 测试：`virtio_vhost_test` 420 → 451 条断言；两份 gate initramfs 重新 pin。3 个文件，+79/-3。 |

### 设计

- **停下**：复用各后端已有的 stop。net 先把两个 backend 摘掉（SET_BACKEND -1），vsock 先 SET_RUNNING 0，然后 `vhost_dev_stop` 收回环。
- **保存位置**：`vhost_dev_stop` 只在 `v->running` 时把 GET_VRING_BASE 的 `num` 写回各队列的 `last_avail`；下一次 `vhost_dev_start` 照旧用它做 SET_VRING_BASE。半途失败的启动不动 `last_avail`。
- **reset 仍从 0 开始**：reset 的 stop 先保存，`virtio_reset_dev` 随后清零。
- **为什么先摘 backend**：6.12 内核的 vhost 在 backend 挂着时对 SET_VRING_BASE 回 `-EBUSY`；摘掉之后 `last_avail_idx` 等于 vhost 已经处理完的位置，重启时不会重复处理，也不会跳过（审查对照 6.12 源码确认）。
- **停下期间没有用户态路径碰 vhost 的环**：vhost 模式下 qnotify 只调 `vhost_dev_notify`，它检查 `running`；tap 不是 DM 的 fd 源；vsock 的事件队列 DM 从不投递。

```mermaid
sequenceDiagram
    participant G as guest driver
    participant DM as DM net_status
    participant K as Service VM vhost-net
    G->>DM: Status 去掉 DRIVER_OK（FEATURES_OK 保持）
    DM->>K: SET_BACKEND -1（两个队列）
    DM->>K: GET_VRING_BASE
    K-->>DM: num = N（已处理到的位置）
    DM->>DM: last_avail = N，running = 0
    Note over G,K: 停下期间的 kick 与 completion 中断丢失（已知限制）
    G->>DM: Status 再置 DRIVER_OK
    DM->>K: vhost_dev_start：SET_VRING_BASE N，KICK，CALL，SET_BACKEND tap
    K->>G: 从 N 接着处理
```

### 设计模式

- 不新增结构：在已有的 set_status 钩子里补上与启动对称的停止分支，复用已有的 stop 函数。

## 验证

- **host 测试**（`virtio_vhost_test`，fake vhost fd 在 GET_VRING_BASE 时按环报告位置）：
    - net 与 vsock 各自：运行中写不带 DRIVER_OK 的状态，像 reset 一样停下（net 先两次 SET_BACKEND -1 再 GET_VRING_BASE；vsock 先 SET_RUNNING 0），之后 completion 不再触发中断；再写一次没有东西可停。
    - 再置 DRIVER_OK：每个环按报告的位置重新设置（SET_VRING_BASE 等于停下时 GET_VRING_BASE 的返回值），completion 照常。`last_avail` 是 static 里的字段，测试读不到，所以用 SET_VRING_BASE 的值作证据。
    - reset 之后，下一次启动的 SET_VRING_BASE 为 0，无论 reset 的 stop 报告了什么。
- **RED**：RED 提交 `028a9ad8` 在 develop `0b1b9d91` 上（日志在 `hv-artifacts/vhstop/red.log`）：`virtio_vhost` 9 个失败（451 条断言），net 5 个、vsock 4 个：

```
FAIL tests/host/virtio_vhost_test.c:393: nth(VHOST_NET_SET_BACKEND, 1) >= 0 && calls[nth(VHOST_NET_SET_BACKEND, 0)].a[1] == (uint64_t)-1 && calls[nth(VHOST_NET_SET_BACKEND, 1)].a[1] == (uint64_t)-1
FAIL tests/host/virtio_vhost_test.c:396: nth(VHOST_GET_VRING_BASE, 1) >= 0 && nth(VHOST_NET_SET_BACKEND, 1) < nth(VHOST_GET_VRING_BASE, 0)
FAIL tests/host/virtio_vhost_test.c:398: completes(call, cb, cba, irq) == 0
FAIL tests/host/virtio_vhost_test.c:403: rd(VIRTIO_MMIO_STATUS) == S_LIVE && ncalls == 2 + 2 * 5 + 2
FAIL tests/host/virtio_vhost_test.c:404: set_base(0, 0, 5) && set_base(1, 1, 9)
FAIL tests/host/virtio_vhost_test.c:565: ncalls == 3 && calls[0].req == VHOST_VSOCK_SET_RUNNING && calls[0].a[0] == 0 && calls[1].req == VHOST_GET_VRING_BASE && calls[1].a[0] == 0 && calls[2].req == VHOST_GET_VRING_BASE && calls[2].a[0] == 1
FAIL tests/host/virtio_vhost_test.c:568: completes(vcall, vcb, vcba, virq) == 0
FAIL tests/host/virtio_vhost_test.c:571: rd(VIRTIO_MMIO_STATUS) == S_LIVE && ncalls == 2 + 2 * 5 + 1
FAIL tests/host/virtio_vhost_test.c:572: set_base(0, 0, 3) && set_base(1, 1, 11)
virtio_vhost FAIL (451 assertions)
```

  - `4b9a64cd` 上 virtio_vhost PASS 451，`make host-test` 共 95 行 PASS。
- **变异**：审查者构造的 5 个变异都会被测到。
- **清掉再置上 DRIVER_OK 只有 host 测试覆盖**：QEMU 门禁里的 Linux driver 不会不经 reset 清 DRIVER_OK。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/vhstop/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。候选 `4b9a64cd`，8 项全部 rc=0：

```
head 4b9a64cd make test-linux rc=0 time=363s
head 4b9a64cd make host-test rc=0 time=8s
head 4b9a64cd make test rc=0 time=806s
head 4b9a64cd make test-x86 (svm) rc=0 time=110s
head 4b9a64cd make X86=vmx test-x86 rc=0 time=111s
head 4b9a64cd rk3588 build rc=0 time=5s
head 4b9a64cd make test-x86-dm (svm) rc=0 time=96s
head 4b9a64cd make X86=vmx test-x86-dm rc=0 time=50s
```

- **vhost 轮（dm5）**：vhost-net 上 ping 双向 3/3（DM 搬了 0 帧、读了 0 个 kick、发了 13 个中断），vhost-vsock 上双向各回显 64 KiB。
- **复位与停机**：VM2 的 reboot 与 poweroff 照常（DM 复位、重新加载，关机后销毁并退出 0）；x86 的 i6300ESB watchdog 复位（svm、vmx）照常。
- **计数**（`test-linux` 日志，各一次运行，`fokgate` = `3fba64ec`）：

| 计数 | fokgate | 本片 |
|---|---|---|
| VM1 DM io_req | 58 | 58 |
| VM2 DM io_req / hsm 合计 | 1860 / 2130 | 1862 / 2132 |
| VM2 console 中断 | 1 | 2 |
| blk：kick / 注入中断 / guest 中断 / 写 | 131 / 114 / 84 / 24 | 131 / 114 / 84 / 25 |
| net：kick / 注入中断 | 9 / 16 | 9 / 16 |
| rng 中断 / input 事件 | 130 / 9 | 130 / 9 |
| vhost-net 中断 | 13 | 13 |
| vhost-vsock 中断 | 18 | 14 |

  - 只有抖动：console 中断在此前的 1–2 范围内，blk 写在 24–25 之间。
  - vhost-vsock 中断 18 → 14，比此前见过的 15–20 低 1；回显的数据完整。门禁的 Linux driver 不清 DRIVER_OK，不走新路径。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `001c1be1…` → `024b393a…` | 只换 `/hyper-dm` |
| x86 | `cbdb9e7b…` → `6887a25e…` | 只换 `bin/hyper-dm` |

- develop 的旧镜像留作 `*.pre-vhstopdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。

## 独立审查

一轮，结论 PASS，带 minor：

- 对照 6.12 内核的 vhost 代码确认了停止顺序与位置（见“设计”）；5 个变异都被测到。
- **第 1 条（接受为已知限制，不修）**：停下期间的 kick 和 completion 中断都会丢失。
    - ioeventfd kick 唤醒 `handle_tx`，但没有 backend 就立即返回；io_req kick 被 `vhost_dev_notify` 丢掉。重启时同一个 eventfd 的 SET_VRING_KICK 不会重新 poll，所以在 DRIVER_OK 清掉期间排队并 kick 的 guest，重新置位后 TX 可能停住，等下一次 kick；EVENT_IDX 下也许等不到。
    - 停下前 vhost 刚发出的 completion 不触发中断，guest 要到 DRIVER_OK 之后的下一个中断才看到。
    - 只有在 DRIVER_OK 清掉期间还在用环的 guest 会碰到，只影响它自己的设备。需要时补救约两行：重启成功后每个 `kick[q]` 写一次，并补发一次 `vq_interrupt`。
- **nit（不补）**：`vhost_dev_stop` 里的 `&& v->running` 没有测试钉住。启动失败后一定走 NEEDS_RESET、再 reset 清零，去掉它没有可见差别。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。

## 墙钟

- 05:01 上一片文档提交 `0b1b9d91` 之后开始：
    - 05:05 RED 提交（`028a9ad8`）；
    - 05:07 GREEN 提交（`71f8c077`），05:08 RED 重放为 `4b9a64cd`、换镜像、重新 pin；
    - 关卡② 约 05:09 到 05:35；
    - 本文档约 05:40。总共约 40 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **停下期间的 kick 与 completion 中断丢失**（审查第 1 条，接受）。
- **清掉再置上 DRIVER_OK 没有 QEMU 门禁**：只有 host 测试。
- **`&& v->running` 没有测试**（nit）。

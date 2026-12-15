# virtio-input / virtio-console 提供 INDIRECT_DESC 与 EVENT_IDX：切片报告

> 日期：2026-12-15。DM 的 virtio 设备（Jira HV-69，ARM，QEMU；x86 DM 的 virtio-console 一并覆盖）。接在[环特性报告](2026-12-15-virtio-ring-features.md)之后。设计见 [spec](../superpowers/specs/2026-12-15-virtio-input-console-ring.md)。

## 为什么要做

- 上一片只给 virtio-net 和 virtio-blk 打开了 `INDIRECT_DESC`、`EVENT_IDX`。input 和 console 没带上，因为它们依赖“设备不提供 EVENT_IDX，所以 driver 每次补缓冲都 kick”这个假设（`virtio_input.c` 的 ponytail 注释）。
- 上一片之后，`vq_has_descs()` 见环空时会写 avail_event、加屏障、再读一次；input 和 console 的取缓冲循环本来就靠 `vq_has_descs()` 退出。所以“环空、停止监听”之后，下一次补缓冲一定会 kick，和 net 收方向经过审查的论证相同。

## 改了什么

| commit | 内容 |
|---|---|
| `84aafee6` | `virtio_input.c`、`virtio_console.c`：`device_caps` 各加 `VQ_RING_FEATURES`；input 的 ponytail 注释改为说明补缓冲为什么仍会 kick，console 的 `deliver()` 加注释说明无 pending 时不看环也无害。2 个文件，+10/-6。 |
| `3eb5e396` | host 测试：`virtio_input_test`（250 条断言）、`virtio_console_test`（137 条）；Linux gate 与 x86 DM gate 断言新的 ring 行；两份 gate initramfs 重新 pin。6 个文件，+161/-22。 |

### 设计

- **只开特性位**：两个设备各一行 `device_caps |= VQ_RING_FEATURES`，其余全靠上一片的 `vq_has_descs()` 与 vendored 环处理。
- **逐个审计“停止监听 / 持有事件”的出口**：
    - input 的 `put_event`：只有在 `vq_has_descs()` 见环空、写好 avail_event 之后才放弃并停止监听 evdev，所以补缓冲会 kick，持有的事件随之送达。
    - console 的 `deliver()`：`pending_len == 0` 时不看环就退出，正常 driver 会走到这里，所以 RX 补缓冲可能不 kick。无害：`pending` 只在 `transmit()` 里增加，而每次通知最后都进 `deliver()`。已有测试钉住这一点。
    - input 的 `put_event`/`input_status` 与 console 的 `deliver`/`transmit` 在取链失败（`n<1` / `n<=0`）时退出，不经 `vq_has_descs()`：只有坏链会走到，属于上一片已记的 `shortcut:`。
- **协商打印**：核心在 FEATURES_OK 时为提供了 ring 特性的设备打印 `<name>: ring features indirect_desc N event_idx N`，这两个设备打开后自动打印。VM1 的 `--test-dev --vcon` 输出原来按位置解析（`len==4`），console 多出的一行会打乱它，门禁改为先滤掉 ring 行再单独断言。

```mermaid
sequenceDiagram
    participant E as evdev（Service VM）
    participant DM as DM put_event
    participant R as eventq（guest 内存）
    participant G as guest 驱动
    E->>DM: 事件可读
    DM->>R: vq_has_descs()：环空
    DM->>R: 写 avail_event = last_avail，屏障，再读 avail->idx，仍空
    Note over DM: 持有事件，停止监听 evdev
    G->>R: 补缓冲，avail->idx 越过 avail_event
    G->>DM: kick
    DM->>R: 取缓冲，送出持有的事件，恢复监听 evdev
```

### 设计模式

- 不新增结构：复用上一片 `vq_has_descs()` 里的 avail_event 和 vendored 环处理，只打开开关、改写注释。

## 验证

- **host 测试**（`3eb5e396`）：
    - 两个设备的特性字含这两位，driver 取用时 FEATURES_OK 保持。
    - input：EVENT_IDX 下环空时持有一个事件，avail_event 指向下一个缓冲、evdev 不再被监听；补缓冲后持有的事件送达、重新监听；used_event 控制中断。
    - console：发送环排空；接收环空而有待发输出；部分送达；无 pending 时补接收缓冲，之后的发送仍能填满它。
    - 缓冲经间接描述符提供；未协商时从不写 avail_event。
- **RED**：RED 提交 `d1bc46cb`（feat 之后重放为 `3eb5e396`，测试内容相同，只差两个 pin）。留下的 RED 输出在 `hv-artifacts/inring/red.log`，`make host-test` 在第一个失败的测试处停下，所以只有 console 的结果：

```
FAIL tests/host/virtio_console_test.c:148: rd(VIRTIO_MMIO_DEVICE_FEATURES, 4) == RING
FAIL tests/host/virtio_console_test.c:106: rd(VIRTIO_MMIO_STATUS, 4) & VIRTIO_CONFIG_S_FEATURES_OK
virtio_console FAIL (137 assertions)
```

  - input 在 RED 时的输出没有留下。`3eb5e396` 上 virtio_input PASS 250、virtio_console PASS 137，`make host-test` 共 95 行 PASS。
- **变异**：审查者构造的 5 个变异都会被测到。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/inring/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。候选 `3eb5e396`，8 项全部 rc=0：

```
head 3eb5e396 make test-linux rc=0 time=368s
head 3eb5e396 make host-test rc=0 time=8s
head 3eb5e396 make test rc=0 time=806s
head 3eb5e396 make test-x86 (svm) rc=0 time=109s
head 3eb5e396 make X86=vmx test-x86 rc=0 time=111s
head 3eb5e396 rk3588 build rc=0 time=5s
head 3eb5e396 make test-x86-dm (svm) rc=0 time=99s
head 3eb5e396 make X86=vmx test-x86-dm rc=0 time=62s
```

- **ring 行集合**（门禁断言，都是 `indirect_desc 1 event_idx 1`）：dm2 有 virtio-blk、virtio-net、virtio-console、virtio-input；VM1 的 DM 只有 virtio-console；x86 DM（svm、vmx）有 virtio-blk、virtio-console。
- **input**：`virtio-input: vm2 input events 9 status 1 refused 0`。
- **console**：VM1 `hvc0 tx 12 rx 12`，VM2 `hvc0 tx 24 rx 24`。

### 计数（各一次运行）

上一片 `4ec702d8` 对本片 `3eb5e396`，同一份 Image 与工作负载，各只跑了一次：

| 计数 | 上一片 | 本片 | 之前的波动 |
|---|---|---|---|
| VM1 DM io_req | 124 | 58 | 122–124（7 次） |
| VM2 DM io_req | 1983 | 1856 | — |
| VM2 hsm 合计 | 2250 | 2125 | — |
| VM2 console 中断（virtio0） | 2 | 1 | 1–2 |
| VM2 net：kick / 注入中断 | 9 / 16 | 9 / 16 | — |
| VM2 blk：kick / 注入中断 / guest 中断 | 128 / 110 / 80 | 130 / 112 / 82 | — |

- 数据检查结果相同。net 完全不变；blk 多了 2 个 kick、2 个中断（写次数 24 → 25）。本片没有改 blk 的路径，上一片测到的波动是 kick 134–135、irqfd 129–132，视为噪声。
- VM1 的 io_req 减半，推测来自 console 的 EVENT_IDX：hvc0 的补缓冲不再每次 kick（没有逐项计数）。console 中断 2 → 1 在之前的波动范围内。
- 只是一次运行，不能当作定论。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `b19d50f9…` → `8ac7905b…` | 只换 `/hyper-dm` |
| x86 | `3715c976…` → `15592187…` | 只换 `bin/hyper-dm` |

- develop 的旧镜像留作 `*.pre-inringdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 每项门禁前都按 pin 校验镜像（`pins.log`）。

## 独立审查

一轮，结论 PASS，带 minor：

- 逐个检查了两个设备的每个出口，结论与上面的审计一致；5 个变异都被测到。
- **第 1 条（核心的老问题，范围外）**：`virtio_set_driver_features` 不加检查就存下 driver 写入的特性字，通知路径也只看 DRIVER_OK。FEATURES_OK 被拒之后，或 driver 不设 FEATURES_OK 就设 DRIVER_OK 时，队列路径都会按 driver 写入的原始特性位运行。影响只落在这个行为不当的 guest 自己身上（avail_event 写进它自己的 used 环，间接表照样有边界检查，net 的头最后还经 tap 内核校验；vhost 要求 FEATURES_OK，不受影响）。早于本片，记为已知缺口，下一片修。
- **第 3 条**：x86 的 Linux 门禁不断言 input 的 ring 行。接受。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。

## 墙钟

- 03:38 上一片文档提交 `2b74f560` 之后开始：
    - 03:44 RED 提交（`d1bc46cb`）；
    - 03:46 GREEN 提交（`84aafee6`），03:48 RED 重放为 `3eb5e396`、换镜像、重新 pin；
    - 关卡② 约 03:48 到 04:15；
    - 本文档约 04:20。总共约 40 分钟，在 spec 的半天时间盒内。

## 已知缺口

- ~~**核心存下未检查的特性字**（审查第 1 条）：修法是存成 `caps & device_caps`，通知路径同时要求 FEATURES_OK。下一片。~~ 已解决（DRIVER_OK 只在 FEATURES_OK 之后生效，FEATURES_OK 保持到 reset，不做屏蔽），见 [FEATURES_OK 报告](2026-12-15-virtio-features-ok-gate.md)。
- **gpio、rng、i2c、vsock 的 event 队列**仍不提供这两位：rng 和 i2c 是 vendored 代码，gpio 和 vsock 的事件队列各有自己的持有逻辑。
- **x86 Linux 门禁不断言 input 的 ring 行**（审查第 3 条，接受）。
- **计数只有一次运行**。

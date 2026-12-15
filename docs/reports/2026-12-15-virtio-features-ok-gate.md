# virtio 核心：没有 FEATURES_OK 就不让 DRIVER_OK 生效，切片报告

> 日期：2026-12-15。DM 的 virtio 核心（Jira HV-69，ARM，QEMU；x86 DM 走同一份核心）。补[input / console 报告](2026-12-15-virtio-input-console-ring.md)审查第 1 条留下的缺口。设计见 [spec](../superpowers/specs/2026-12-15-virtio-features-ok-gate.md)。

## 为什么要做

- `virtio_set_driver_features()` 不加检查就存下 driver 写入的特性字；mmio 的 `queue_notify`、pci 的 doorbell、`virtio_needs_reset` 都只看 DRIVER_OK。
- 所以 FEATURES_OK 被拒之后仍设 DRIVER_OK，或从不设 FEATURES_OK 就设 DRIVER_OK 的 driver，队列照样被服务，按的是设备没确认过的位：没提供的 EVENT_IDX、INDIRECT_DESC、net 的 CSUM/TSO 头，甚至没有 VERSION_1。
- 影响只落在这个行为不当的 guest 自己身上，但违背了“只有设备确认过的特性才生效”（virtio 3.1.1）。vhost 早就要求 FEATURES_OK，用户态路径没有。

## 改了什么

| commit | 内容 |
|---|---|
| `b1ce9ab8` | `core/virtio.c` 的 `virtio_set_status`：结果状态没有 FEATURES_OK 就去掉 DRIVER_OK；已接受的 FEATURES_OK 像 NEEDS_RESET 一样保持到 reset。`virtio.h` 注释。2 个文件，+11/-3。 |
| `3fba64ec` | host 测试：`virtio_mmio_test`（268 条断言）、`virtio_pci_test`（284 条）；两份 gate initramfs 重新 pin。4 个文件，+103/-2。 |

### 设计

- **一处守卫**：`virtio_set_status` 写回 `base->status` 之前，若结果状态没有 FEATURES_OK，就清掉 DRIVER_OK。读回时没有 DRIVER_OK，virtio 1.x 的 driver 会放弃；所有以 DRIVER_OK 为条件的地方（mmio、pci 的通知与 ioeventfd kick、`virtio_needs_reset`、各设备的 set_status 钩子、vhost 的启动）自动带上 FEATURES_OK。我们的设备都要求 VERSION_1，没有 legacy driver，不会误伤。
- **审计**：读 status、DRIVER_OK 或 `negotiated_caps` 的地方都经过 `base->status`，没有缓存的 DRIVER_OK 标志；vhost 没有自己的状态副本；两个传输层的 kick 与寄存器通知走同一个 `queue_notify`。所以收口这一处就够了。
- **FEATURES_OK 一经接受就保持到 reset**（第二轮加的）：方式与 NEEDS_RESET 相同，状态写入时把它带过去。否则 guest 在运行中写一个不带 FEATURES_OK 的状态，就能重新打开特性字，而已经挂上的 fd 路径（tap 收包、evdev、blk 完成）还在按旧的、或新写入未检查的位运行。保持之后，设备检查过的特性被冻结，没提供的位写不进去。
- **ACK|DRIVER 这种写法**：读回 ACK|DRIVER|FEATURES_OK，DRIVER_OK 按 guest 的要求清掉，通知停止。
- **不做 `caps & device_caps` 屏蔽**：有了守卫，用到 `negotiated_caps` 的路径都要 DRIVER_OK，也就要 FEATURES_OK 已被接受，而接受的前提是 caps ⊆ device_caps，之后不变。driver 特性的读回走传输层自己的 `drv_features`，guest 看不到差别。

```mermaid
sequenceDiagram
    participant G as guest driver
    participant T as 传输层（mmio / pci）
    participant C as virtio_set_status
    participant B as 设备后端
    G->>T: DRIVER_FEATURES（含没提供的位）
    G->>T: Status |= FEATURES_OK
    T->>C: 检查 caps ⊆ device_caps 且有 VERSION_1
    C-->>T: 拒绝，FEATURES_OK 不置
    G->>T: Status |= DRIVER_OK
    T->>C: 结果没有 FEATURES_OK
    C->>C: 清掉 DRIVER_OK
    G->>T: QueueNotify 或 ioeventfd kick
    T--xB: 不服务（DRIVER_OK 不在）
    Note over G,B: 正常握手：FEATURES_OK 被接受，保持到 reset
    G->>T: Status 去掉 FEATURES_OK
    T->>C: FEATURES_OK 被带回，特性字冻结
    G->>T: QueueNotify
    T->>B: 照常服务，按设备检查过的特性
```

### 设计模式

- 不新增结构：在已有的状态机入口 `virtio_set_status` 里加一个守卫条件，并复用 NEEDS_RESET“只有 reset 能清”的保持方式。

## 验证

- **host 测试**（`3fba64ec`）：mmio 和 pci 两个传输层各在 eventfd 设备上走三轮握手：
    - 第 0 轮：FEATURES_OK 因一个没提供的位被拒；
    - 第 1 轮：从不设 FEATURES_OK；
    - 第 2 轮：正常握手。
    - 每轮断言 Status 读回的值，以及寄存器通知（mmio 的 QueueNotify、pci 的 doorbell io_req）和 ioeventfd kick 是否进到 `qnotify`。前两轮读不回 DRIVER_OK、都不服务；reset 后的正常握手两种都服务。
    - 之后一段（第二轮加的）：正常握手后写不带 FEATURES_OK 的状态，状态完整保持、之后写入的没提供的位被忽略、通知照常服务；再写 ACK|DRIVER，读回带 FEATURES_OK，通知停止。
- **RED**（`make host-test` 在第一个失败的测试处停下，所以两次都只有 mmio 的结果；日志在 `hv-artifacts/fokgate/`）：
    - 第一轮，RED 提交 `29dd723e` 在 develop `9c521004` 上（`red.log`）：`virtio_mmio` 5 个失败（251 条断言），都是第 0、1 轮的 Status 读回与通知服务：

```
FAIL tests/host/virtio_mmio_test.c:403: RD(eb + VIRTIO_MMIO_STATUS) == (pass == 2 ? live : ad)
FAIL tests/host/virtio_mmio_test.c:407: take(kick_fd) == 0 && qnotifies == q0 + (pass == 2 ? 2 : 0)
FAIL tests/host/virtio_mmio_test.c:403: RD(eb + VIRTIO_MMIO_STATUS) == (pass == 2 ? live : ad)
FAIL tests/host/virtio_mmio_test.c:407: take(kick_fd) == 0 && qnotifies == q0 + (pass == 2 ? 2 : 0)
FAIL tests/host/virtio_mmio_test.c:407: take(kick_fd) == 0 && qnotifies == q0 + (pass == 2 ? 2 : 0)
virtio_mmio FAIL (251 assertions)
```

    - 第二轮，补上保持 FEATURES_OK 的用例后，在只有守卫的第一轮 feat 上（`red2.log`）：`virtio_mmio` 6 个失败（268 条断言）：

```
FAIL tests/host/virtio_mmio_test.c:414: RD(eb + VIRTIO_MMIO_STATUS) == live
FAIL tests/host/virtio_mmio_test.c:417: edev[1].base.negotiated_caps == v1
FAIL tests/host/virtio_mmio_test.c:421: take(kick_fd) == 0 && qnotifies == q0 + 4
FAIL tests/host/virtio_mmio_test.c:423: RD(eb + VIRTIO_MMIO_STATUS) == (ad | VIRTIO_CONFIG_S_FEATURES_OK)
FAIL tests/host/virtio_mmio_test.c:425: edev[1].base.negotiated_caps == v1
FAIL tests/host/virtio_mmio_test.c:429: take(kick_fd) == 0 && qnotifies == q0 + 4
virtio_mmio FAIL (268 assertions)
```

    - `3fba64ec` 上 virtio_mmio PASS 268、virtio_pci PASS 284，`make host-test` 共 95 行 PASS。
- **变异**：复审确认 3 个变异都被测到，包括第一轮审查时测不到的那个。
- **拒绝路径只有 host 测试覆盖**：QEMU 门禁里的 Linux driver 都走正常握手，没有门禁触发守卫。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/fokgate/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。

- **第一轮候选 `8ee4ac9c`**（只有守卫）：起跑后、任何一项跑完之前停下，因为审查第 1 条要改代码。日志在 `aborted-8ee4ac9c/`，`sum` 只有一行 `aborted: review fix pending`。
- **候选 `3fba64ec`**，8 项全部 rc=0：

```
head 3fba64ec make test-linux rc=0 time=343s
head 3fba64ec make host-test rc=0 time=7s
head 3fba64ec make test rc=0 time=806s
head 3fba64ec make test-x86 (svm) rc=0 time=110s
head 3fba64ec make X86=vmx test-x86 rc=0 time=111s
head 3fba64ec rk3588 build rc=0 time=6s
head 3fba64ec make test-x86-dm (svm) rc=0 time=98s
head 3fba64ec make X86=vmx test-x86-dm rc=0 time=53s
```

- **每个设备照常协商**：门禁的 ring 行集合（dm2 的 blk、net、console、input，VM1 的 console，x86 DM 的 blk、console）照常通过，vhost-net、vhost-vsock 照常启动（ping 双向 3/3、64 KiB 回显）。
- **计数**（取自两次 `test-linux` 的日志，各一次运行，`inring` = `3eb5e396`）：

| 计数 | inring | 本片 |
|---|---|---|
| VM1 DM io_req | 58 | 58 |
| VM2 DM io_req / hsm 合计 | 1856 / 2125 | 1860 / 2130 |
| VM2 console 中断 | 1 | 1 |
| blk：kick / 注入中断 / guest 中断 / 写 | 130 / 112 / 82 / 25 | 131 / 114 / 84 / 24 |
| net：kick / 注入中断 | 9 / 16 | 9 / 16 |
| rng 中断 | 130 | 130 |
| input 事件 | 9 | 9 |
| vhost-net 中断 | 13 | 13 |
| vhost-vsock 中断 | 20 | 18 |

  - 只有抖动：blk 差 1–2，与上两片之间的差相当；vhost-vsock 差 2。正常握手不受影响。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `8ac7905b…` → `001c1be1…` | 只换 `/hyper-dm` |
| x86 | `15592187…` → `cbdb9e7b…` | 只换 `bin/hyper-dm` |

- develop 的旧镜像留作 `*.pre-fokdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。

## 独立审查

| 轮 | 结论 | 意见与处理 |
|---|---|---|
| 1（只有守卫） | PASS，第 1 条要改 | 运行中的设备上清掉 FEATURES_OK 会重新打开特性字，而已挂上的 fd 路径继续运行 → FEATURES_OK 保持到 reset，补用例 |
| 2（`3fba64ec`） | PASS | 3 个变异都被测到 |

- 接受的 nit：virtio-pci 的 `drv_features` 在冻结之后仍读回 driver 写入的值（核心不再采用它）。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查（两轮）、文档（本文档）。
- 两轮都把修正并进原来的 feat 和 test 两个提交（第一轮 feat `e3f3ea67`、test `8ee4ac9c`），保持 feat 在 test 之前。

## 墙钟

- 04:17 上一片文档提交 `9c521004` 之后开始：
    - 04:21 RED 提交（`29dd723e`），04:23 第一轮 feat，04:24 test 重放为 `8ee4ac9c`；
    - 约 04:25 第一轮门禁起跑，04:28 因审查第 1 条停下；
    - 04:29 补用例、第二轮 RED（`red2.log`），04:30 feat 修正为 `b1ce9ab8`，04:32 test 为 `3fba64ec`；
    - 关卡② 约 04:32 到 04:58；
    - 本文档约 05:05。总共约 50 分钟，在 spec 的半天时间盒内。

## 已知缺口

- ~~**guest 不经 reset 清掉 DRIVER_OK 时，正在运行的 vhost 不会停**：它用的特性已经检查过，影响只落在该 guest 自己身上。修法：`net_status` / `vsock_status` 在 DRIVER_OK 被清掉时停掉 vhost。~~ 已解决，见 [vhost 停止报告](2026-12-15-vhost-stop-on-driver-ok-clear.md)。
- **拒绝路径没有 QEMU 门禁**：只有 host 测试。
- **virtio-pci 的 `drv_features` 冻结后仍读回 driver 写入的值**（nit，接受）。

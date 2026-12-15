# virtio：坏描述符链让设备进入 NEEDS_RESET：切片报告

> 日期：2026-12-15。DM 的 virtio 核心与用户态设备（Jira HV-69，ARM，QEMU；x86 DM 走同一份核心）。补[环特性报告](2026-12-15-virtio-ring-features.md)审查第一条留下的 `shortcut:`（坏链后 avail_event 停在旧值）。设计见 [spec](../superpowers/specs/2026-12-15-virtio-broken-chain-needs-reset.md)。

## 为什么要做

- 设备循环遇到环处理拒绝的链（`vq_getchain` 返回 <0）就 break：avail_event 停在旧值，driver 可能再也不 kick，队列悄悄停住，guest 看不到任何错误。
- 各设备的处理也不一致：blk 计 `errors++` 后 break；net、console、input break；gpio 和 vendored 的 i2c 把 -1 当成可以交还的链，直接 `vq_relchain(idx)`。
- virtio 1.x 2.1.2：设备进入需要 reset 才能恢复的错误状态时，SHOULD 置 DEVICE_NEEDS_RESET，并在 DRIVER_OK 之后发一次配置变更通知。核心已有 `virtio_needs_reset()`，vhost 启动失败时用的就是它。

## 改了什么

| commit | 内容 |
|---|---|
| `926191ec` | vendored `virtio_vq.c`：上游函数体改名 `static vq_parsechain()`，新的 `vq_getchain()` 包住它，返回 <0 时 `virtio_needs_reset(vq->base)`，文件头的本地修改清单加一条。`core/virtio.c`：`vq_has_descs()` 在 NEEDS_RESET 时返回 0，shortcut 注释改写。gpio 两个队列与 vendored i2c 改为 `n < 1` 就 break（i2c 文件头同步）。blk 注释。5 个文件，+42/-25。 |
| `d535d075` | host 测试：9 个测试文件；两份 gate initramfs 重新 pin。11 个文件，+299/-27。 |

### 设计

- **一处钩子**：坏链的信号收在 vendored `vq_getchain` 的包装里。审计 `vq_parsechain` 的 10 个 -1 出口（环或链越界、未协商就用 INDIRECT、间接表不合法、嵌套间接、环路、缓冲在 RAM 外、超过调用方的 iov 上限），全部是设备错误，所以不需要在调用方区分。
- **停止服务**：`vq_has_descs()` 在 NEEDS_RESET 时返回 0。所有取新链的路径（各设备循环、tap 收包、evdev）都经过它，所以 mmio / pci 的 `queue_notify` 不用另加门。reset 清掉 NEEDS_RESET 后恢复。
- **shortcut 注释改写**：环空时才写 avail_event 的规则不变；坏链之后 avail_event 停在旧值已无关紧要，设备在 NEEDS_RESET，reset 之前不等 kick。
- **一个真 bug 一并修掉**：gpio 的两个队列和 vendored 的 i2c 在头索引越过环时也 `vq_relchain(idx)`，写出 id ≥ qsize 的 used 项。改为和其他设备一样 `if (n < 1) break;`。
- **新 shortcut：链长超过设备自己的 iov 上限也算拒绝**。blk 公布了 `seg_max`，超过它就是 driver 违规；其余设备的数组覆盖 Linux 会发的链。符合规范但不是 Linux 的 driver 可能超过，这种 driver 以前也得不到服务，现在至少看得到原因；真有这样的 driver，改法是加大数组（代码里有 `shortcut:` 注释）。
- **不做**：NEEDS_RESET 之后，已经取走的请求照常完成（blk worker 的完成、gpio 已持有的缓冲）。vhost 模式下内核发现的坏链由内核 vhost 自己处理。
- **Linux 6.12 对 NEEDS_RESET 不采取行动**：它只读状态，不会自动 reset。设备一直不服务，直到 guest reset 它。这一片让错误显现出来，不负责恢复。

```mermaid
sequenceDiagram
    participant G as guest driver
    participant L as 设备循环
    participant H as vq_has_descs
    participant P as vq_getchain（包装）
    participant C as virtio_needs_reset
    G->>L: kick（头索引越过环）
    L->>H: 有链吗
    H-->>L: 有
    L->>P: 取链
    P->>P: vq_parsechain 返回 -1
    P->>C: Status 置 NEEDS_RESET，发配置变更中断
    P-->>L: -1，循环 break，不写 used
    G->>L: 之后的 kick 或 tap、evdev 事件
    L->>H: 有链吗
    H-->>L: 没有（NEEDS_RESET）
    Note over G,C: guest 写 0 复位、重新握手后恢复服务
```

### 设计模式

- 不新增结构：复用核心已有的 `virtio_needs_reset()`（vhost 启动失败走的同一条路）；vendored 文件只做“改名 + 包装”的最小改动，并记进文件头的本地修改清单。

## 验证

- **host 测试**（`d535d075`）：
    - mmio 与 pci：在 eventfd 设备上用 `vq_has_descs` + `vq_getchain` 排空环。头索引越过环后，Status 读回 NEEDS_RESET、配置变更中断恰好一次；之后的好链既不被寄存器通知、也不被 kick 服务；reset 并重新握手后照常服务。
    - 每个设备的每个用户态队列（blk，net 收发，console 收发，input 的 event 与 status，gpio 的 request 与 event，rnd，i2c）都喂一条拒绝的链：头索引越过环，另有 blk 的未协商间接描述符和 35 段的链、gpio 的 3 段链、i2c 的 4 段链、缓冲在 RAM 外、`avail->idx` 越过环。都要进入 NEEDS_RESET 并发配置变更，reset 后恢复服务；gpio 和 i2c 不得为越界的头写 used 项。原来把这类链当作可恢复的 blk、gpio、i2c 用例并进这些表，计数跟着改。
    - 断言数（上一片 `vhstop` → 本片）：

| 测试 | 之前 | 之后 |
|---|---|---|
| virtio_mmio | 268 | 306 |
| virtio_pci | 284 | 321 |
| virtio_block | 238 | 308 |
| virtio_net | 316 | 393 |
| virtio_console | 137 | 218 |
| virtio_input | 250 | 333 |
| virtio_gpio | 435 | 571 |
| virtio_i2c | 309 | 410 |
| virtio_rnd | 61 | 96 |

    - `make host-test` 共 95 行 PASS。
- **RED**：RED 提交 `6cf9f8ba` 在 develop `0f52bd52` 上逐个编译运行（`hv-artifacts/brkchain/red-all.txt`），9 个测试全部失败：

| 测试 | 失败数（断言数） |
|---|---|
| virtio_mmio | 4（306） |
| virtio_pci | 4（320） |
| virtio_block | 6（308） |
| virtio_net | 4（393） |
| virtio_console | 4（218） |
| virtio_input | 4（333） |
| virtio_gpio | 10（571） |
| virtio_rnd | 2（96） |
| virtio_i2c | 9（410） |

  - 失败都是“没有 NEEDS_RESET、没有配置变更”，gpio 与 i2c 另有“为越界的头写了 used 项”（`virtio_gpio_test.c:446`、`virtio_i2c_test.c:384`）。pci 在 GREEN 上是 321 条：测试相同，通过时多走一条断言。
- **变异**：审查者构造的 5 个变异都会被测到。
- **没有门禁触发坏链**：正常的 Linux driver 不会发这样的链，只有 host 测试覆盖。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/brkchain/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。候选 `d535d075`，8 项全部 rc=0：

```
head d535d075 make test-linux rc=0 time=371s
head d535d075 make host-test rc=0 time=13s
head d535d075 make test rc=0 time=806s
head d535d075 make test-x86 (svm) rc=0 time=110s
head d535d075 make X86=vmx test-x86 rc=0 time=112s
head d535d075 rk3588 build rc=0 time=5s
head d535d075 make test-x86-dm (svm) rc=0 time=97s
head d535d075 make X86=vmx test-x86-dm rc=0 time=50s
```

- **正常 guest 不进 NEEDS_RESET**：x86 DM 的记录（svm、vmx）里直接 grep，NEEDS_RESET 与环处理的拒绝消息都是 0 条；arm64 是间接的：各设备检查都通过，blk `errors 0`，input、rng、i2c 的 `refused 0`，gpio `malformed 0`。
- **arm64 VM2 的 gpio 与 i2c 不变**：`gpio ok 17 failed 0 refused 8 malformed 0 events 1`，`i2c ok 6 failed 2 denied 3 refused 0`，与上一片相同。
- **计数**（`test-linux` 日志，各一次运行，`vhstop` = `4b9a64cd`）：

| 计数 | vhstop | 本片 |
|---|---|---|
| VM1 DM io_req | 58 | 60 |
| VM2 DM io_req / hsm 合计 | 1862 / 2132 | 1858 / 2128 |
| VM2 console 中断 | 2 | 1 |
| blk：kick / 注入中断 / guest 中断 / 写 | 131 / 114 / 84 / 25 | 131 / 112 / 80 / 24 |
| net：kick / 注入中断 | 9 / 16 | 9 / 16 |
| rng 中断 / i2c 中断 / gpio 中断 | 130 / 7 / 26 | 130 / 7 / 27 |
| vhost-net / vhost-vsock 中断 | 13 / 14 | 12 / 17 |

  - 只有抖动：都在此前几片之间见过的范围附近，数据检查全部通过。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `024b393a…` → `268d3c9c…` | 只换 `/hyper-dm` |
| x86 | `6887a25e…` → `741fb80a…` | 只换 `bin/hyper-dm` |

- develop 的旧镜像留作 `*.pre-brkchaindm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。

## 独立审查

一轮，结论 PASS，没有 medium 及以上的意见：

- 10 个出口都是真正的设备错误，Linux 6.12 的 driver 走不到。iov 上限对照：

| 设备 | DM 的 iov 上限 | Linux 6.12 最多发 |
|---|---|---|
| blk | 34 | `seg_max` 32 + 2（头、状态） |
| net | 48 | `MAX_SKB_FRAGS` + 2 |
| i2c | 3 | 3 |
| gpio | 2 | 2 |
| console / input / rnd | 16 / 4 / 16 | 1 |

- 所有取新链的路径都经过 `vq_has_descs`；5 个变异都被测到。
- **nit（按设计）**：NEEDS_RESET 之后，已经取走的请求完成时仍发中断。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。

## 墙钟

- 05:40 上一片文档提交 `0f52bd52` 之后开始：
    - 05:48 RED 提交（`6cf9f8ba`）；
    - 05:50 GREEN 提交（`926191ec`），05:52 RED 重放为 `d535d075`、换镜像、重新 pin；
    - 关卡② 约 05:52 到 06:20；
    - 本文档约 06:25。总共约 45 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **Linux 6.12 不处理 NEEDS_RESET**：出错的设备一直不服务，直到 guest reset；这一片只让错误显现。
- **链长超过设备 iov 上限也进 NEEDS_RESET**（`shortcut:`）：非 Linux 的合规 driver 可能碰到，改法是加大数组。
- **NEEDS_RESET 后已取走的请求照常完成并发中断**（按设计）。
- **没有门禁触发坏链**：只有 host 测试。

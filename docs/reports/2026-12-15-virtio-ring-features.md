# virtio-net / virtio-blk 提供 INDIRECT_DESC 与 EVENT_IDX：切片报告

> 日期：2026-12-15。DM 的 virtio 设备（Jira HV-69，ARM，QEMU；x86 DM 一并覆盖）。设计见 [spec](../superpowers/specs/2026-12-15-virtio-ring-features.md)。

## 为什么要做

- HV-69 的多份报告（如[接收 offload 报告](2026-12-14-virtio-net-rx-offload.md)）把 `INDIRECT_DESC`、`EVENT_IDX`、`MRG_RXBUF` 列为剩余缺口。
- 没有 EVENT_IDX：driver 每补一个缓冲、每提交一个请求都 kick，设备每用掉一条链都发中断；`virtio_net.c` 和 `virtio_input.c` 的注释也以“每次补缓冲都通知”为无竞争的前提。
- 没有 INDIRECT_DESC：guest 的 big-packets 接收缓冲每个占 19 个描述符，队列深度因此从 64 提到 256。
- DM 里 vendored 的 ACRN 环处理（`third_party/acrn/devicemodel/virtio_vq.c`）早已支持间接描述符（`vq_getchain`）和 used_event 抑制中断（`vq_endchains`）。缺的是：设备从不提供这两位；设备一侧的 avail_event（used 环末尾那个字段）从没写过。

## 改了什么

| commit | 内容 |
|---|---|
| `8349bbf0` | `core/virtio.c`：`vq_has_descs` 写 avail_event 并再看一次环；FEATURES_OK 时打印协商结果。`virtio.h`：`VQ_AVAIL_EVENT_IDX`、`VQ_RING_FEATURES`。virtio-blk 加报两位；virtio-net 加报两位，vhost 时只报 vhost 有的。vendored `vq_getchain` 改一个词。5 个文件，+41/-12。 |
| `4ec702d8` | host 测试：`virtio_test`、`virtio_net_test`、`virtio_block_test`、`virtio_vhost_test`；Linux gate 与 x86 DM gate 断言协商结果；两份 gate initramfs 重新 pin。8 个文件，+357/-27。 |

### 设计

- **提供特性位**：virtio-blk 与 DM 路径的 virtio-net 在 `device_caps` 加 `VQ_RING_FEATURES`（`VIRTIO_RING_F_INDIRECT_DESC | VIRTIO_RING_F_EVENT_IDX`）。`--vnet tap,vhost` 时每一位都只在 vhost 报告支持时提供。其他设备（console、input、gpio、rng、vsock）都不带：input 和 console 有和 virtio-net 一样的“每次补缓冲都通知”假设，零成本带上的条件不成立（input 与 console 后来已带上，见[input / console 报告](2026-12-15-virtio-input-console-ring.md)）。
- **间接描述符**：沿用 vendored 的 `vq_getchain`。唯一的改动是判断 INDIRECT 时看 `negotiated_caps` 而不是 `device_caps`（上游只看是否提供过）；文件头的本地修改清单加了一条。
- **used_event（中断一侧）**：沿用 vendored 的 `vq_endchains`，不改。
- **avail_event（kick 一侧）写在 `vq_has_descs()`**（本仓库自己的代码）：协商了 EVENT_IDX 且见环为空时，把 `last_avail` 写进 used 环末尾（`used + 4 + 8 * qsize`），seq_cst 屏障，再读一次 `avail->idx`。
    - 各设备循环本来就调它，设备代码不用改。virtio-net 收方向停掉 tap 监听是在这第二次读之后。
    - 没选的落点：`vq_endchains`（返回 void，且只在有链被用掉时运行）；各设备各写一份（重复）；`vq_getchain`（vendored）。
    - 未协商时行为不变：不写这个字段。
- **打印**：核心 `virtio_set_status()` 接受 FEATURES_OK 时，提供了 ring feature 的设备打印 `<name>: ring features indirect_desc N event_idx N`。不带 `dm: ` 前缀，不影响门禁按位置解析的 dm2；在协商时而不是退出时打印，因为 `launch_stop` 的 reset 会先清掉 `negotiated_caps`。
- **两个 transport**：virtio-mmio（arm64）和 virtio-pci（x86）共用这一层，x86 DM 的 virtio-blk 一并获得。

### EVENT_IDX 的握手与再读一次补上的竞争

driver（Linux `virtqueue_kick_prepare`）先发布 `avail->idx`，屏障，再读 avail_event，按 `vring_need_event` 决定要不要 kick。设备若只看一次环就停下，driver 可能恰好读到旧的 avail_event 而不 kick，这条链就没人处理。设备写完 avail_event 后的再读一次正好覆盖这个窗口：

```mermaid
sequenceDiagram
    participant D as driver（guest）
    participant R as split ring（guest 内存）
    participant V as DM vq_has_descs
    V->>R: 读 avail->idx，等于 last_avail，环空
    D->>R: 写 avail->idx = n+1
    D->>D: 屏障
    alt driver 先读到旧的 avail_event
        D->>R: 读 avail_event（旧值）
        Note over D: vring_need_event 为假，不 kick
        V->>R: 写 avail_event = last_avail
        V->>V: seq_cst 屏障
        V->>R: 再读 avail->idx = n+1
        Note over V: 返回 1，处理这条链。没有再读的话，tap 监听已停、链等不到 kick
    else driver 读到新写的 avail_event
        V->>R: 写 avail_event = last_avail
        D->>R: 读 avail_event = last_avail
        D->>V: kick（QueueNotify，arm64 经 ioeventfd）
        V->>R: 再读 avail->idx = n+1，处理
    end
```

- 两边都是“先写自己的字段，屏障，再读对方的字段”，至少有一边看到对方的写：要么 driver kick，要么设备再读时看到新链。这是 virtio 1.x 2.7.10 的流程，QEMU 的 `virtio_queue_set_notification` / `vring_set_avail_event` 也这样做。

### 设计模式

- 复用 vendored ACRN 环处理已有的能力（间接描述符、used_event），只打开开关、补上缺的 avail_event 一侧，不新增结构。vendored 代码只改一个词。
- vhost 下的特性位沿用 `MRG_RXBUF` 跟随 vhost caps 的现有做法：设备的 caps 与 vhost 报告的按位相与。

## 验证

- **host 测试**（`4ec702d8`）：
    - `virtio_test`（环层）：间接链（合法、表里的 flags、长度不对、长度 0、表在 guest 内存外、嵌套间接、next 越过表、条目超过 `iov[]`、同一链先直接后间接），以及提供了但未协商时必须拒绝；used_event 相对新旧 used 索引的各种位置，含 16 位回绕；EVENT_IDX 下忽略 NO_INTERRUPT；未协商时忽略 used_event；avail_event 跨回绕排空；把 used 页设为只读，写 avail_event 时触发 SIGSEGV，由信号处理函数发布一个缓冲，再读必须看到它；未协商时从不写这个字段。
    - `virtio_net_test`、`virtio_block_test`：特性字；两项都协商时，TX 帧、19 段的 RX 缓冲、blk 读与 flush 各经一个间接描述符；中断被 used_event 压住、越过后放出；排空后 avail_event 等于下一个索引；未协商时字段不动。
    - `virtio_vhost_test`：EVENT_IDX 提供并传给 vhost，INDIRECT_DESC 不提供（假 vhost 没有它）。
- **RED**：RED 提交 `1157edcb`（feat 之后重放为 `4ec702d8`，测试内容相同，只差两个 pin）在 develop `8b8a5cb0` 上：

| 测试 | develop | `4ec702d8` |
|---|---|---|
| virtio | 6 个失败（88 条断言）：未协商的间接描述符，avail_event 各例（含 SIGSEGV 强制的竞争） | PASS 88 |
| virtio_net | 9 个失败（316） | PASS 316 |
| virtio_block | 8 个失败（238） | PASS 238 |
| virtio_vhost | 1 个失败，加上因 FEATURES_OK 被拒而连带的 25 个（420） | PASS 420 |

  - develop 上靠 vendored 代码已经通过的：除“未协商”以外的全部间接用例，used_event 表里的每一例（含 16 位回绕），以及“未协商时从不写”。
  - `make host-test` 在 `4ec702d8` 上共 95 行 PASS。
- **变异**（每个都由审查者确认会让 host 测试失败）：
    - 去掉屏障之后的再读；
    - 不写 avail_event；
    - 未协商也写；
    - 写成 `last_avail + 1`；
    - 偏移写成 `+2` 而不是 `+4`；
    - vendored 的那个词改回 `device_caps`。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/ringfeat/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。候选 `4ec702d8`，8 项全部 rc=0：

```
head 4ec702d8 make test-linux rc=0 time=369s
head 4ec702d8 make host-test rc=0 time=6s
head 4ec702d8 make test rc=0 time=806s
head 4ec702d8 make test-x86 (svm) rc=0 time=110s
head 4ec702d8 make X86=vmx test-x86 rc=0 time=112s
head 4ec702d8 rk3588 build rc=0 time=6s
head 4ec702d8 make test-x86-dm (svm) rc=0 time=97s
head 4ec702d8 make X86=vmx test-x86-dm rc=0 time=57s
```

- **协商断言**：dm2 的 `virtio-blk` 与 `virtio-net` 两行 `ring features indirect_desc 1 event_idx 1`；vhost 那一轮的 virtio-net 同一行；svm 与 vmx 下 x86 DM 的 virtio-blk 同一行。
- **数据**：ext2 的 md5 一致，2 MB 拷贝在重新挂载和重启后完好；ping 双向 3/3；vhost-vsock 64 KiB 回显。

### 测量

同一份 Image 与工作负载，之前是 `e8ee5bef`，之后是 `4ec702d8`；最后一列是之前 7 次运行的波动范围。

| 计数 | 之前 | 之后 | 变化 | 7 次范围 |
|---|---|---|---|---|
| blk kick（ioeventfd） | 134 | 128 | -6 | 134–135 |
| blk 注入的中断（irqfd） | 131 | 110 | -21 | 129–132 |
| blk guest 的 virtio1 中断 | 90 | 80 | -10 | 89–93 |
| net kick（ioeventfd） | 13 | 9 | -4 | 13 |
| net 注入的中断 | 16 | 16 | 0 | 16 |
| rng | 130/130 | 130/130 | 0 | 相同 |
| VM2 io_req | 2021 | 1983 | -38 | 2021–2029 |
| VM2 hsm 合计 | 2298 | 2250 | -48 | 2298–2306 |

- vhost-net、vhost-vsock 的计数不变。
- 之后只跑了 1 次，对照之前 7 次。写次数 25 → 24，在之前的抖动范围内。
- TCG 上的工作负载，没有测吞吐；队列深度 256 没有据此调整。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `2c2b7acc…` → `b19d50f978584ff3f3ef2a17b5027de667b860b62087bbd59e9c53cbc16bbddb` | 只换 `/hyper-dm`（`77402ad6…`） |
| x86 | `90d245d4…` → `3715c976f2ebbb8dd888d853468135ad6a20b4ed702c69ad2196700d23e8bb98` | 只换 `bin/hyper-dm`（`322b6fcb…`） |

- develop 的旧镜像留作 `*.pre-ringdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 每项门禁前都按 pin 校验镜像（`pins.log`）。

## 独立审查

一轮，结论 PASS，只有 minor，全部接受、不改代码（记在 spec 最后一节）：

- **`getchain` 出错后 avail_event 停在旧值**：TX 或 blk 队列会永久停住，但只有坏 driver 会走到，且只停它自己的队列；代码里有 `shortcut:` 注释。QEMU 每次 pop 都写一次，所以没有这个问题；以后要补，只需在两条 break 路径上也写一次。
- **`virtio_vq_enable` 不初始化 avail_event**：依赖 driver 给的环内存一开始全零（Linux 分配的就是清零的内存）。
- **带 INDIRECT 的描述符仍跟 NEXT**：比规范宽松，但遍历有上限。
- **C-TY-03 风格**：接受。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。
- RED 提交在 feat 之前写好；合入形状是 feat `8349bbf0` 在 test `4ec702d8` 之前，test 由 `1157edcb` 重放并补上两个 pin。

## 墙钟

- 02:13 上一片文档提交 `8b8a5cb0` 之后开始：
    - 02:26 RED 提交（`1157edcb`）；
    - 02:29 GREEN 提交（`8349bbf0`），02:31 RED 重放为 `4ec702d8`、换镜像、重新 pin；
    - 关卡② 约 02:32 到 02:58；
    - 本文档约 03:02。总共约 50 分钟，在 spec 的 1 天时间盒内。

## 已知缺口

- **DM 路径没有 `MRG_RXBUF`**：big-packets 缓冲每个仍占 64 KB guest 内存。（DM 路径的 `MRG_RXBUF` 已测过，TCG 下不划算，不合入，见[MRG_RXBUF 报告](2026-12-15-virtio-net-mrgrx.md)。）
- **packed ring**：没有做。
- ~~**其他设备**：console 和 input 仍以“每次补缓冲都通知”为前提，不提供这两位。~~ 已解决，见[input / console 报告](2026-12-15-virtio-input-console-ring.md)；gpio、rng、i2c、vsock 的 event 队列仍不提供。
- **队列深度 256 没有重新评估**。
- **没有吞吐和真机数字**：只有 TCG 上的计数。
- ~~**畸形链后的旧 avail_event**：见审查第一条（`shortcut:`）。~~ 已解决：环处理拒绝的链让设备进入 NEEDS_RESET，见[坏链报告](2026-12-15-virtio-broken-chain-needs-reset.md)。

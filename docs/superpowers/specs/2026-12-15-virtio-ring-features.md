# virtio-net / virtio-blk 提供 INDIRECT_DESC 与 EVENT_IDX

日期：2026-12-15｜Jira：HV-69（ARM，QEMU；x86 DM 一并覆盖）｜时间盒：1 天

## 为什么

HV-69 的多份报告都把 `INDIRECT_DESC`、`EVENT_IDX`（以及 `MRG_RXBUF`）列为剩余缺口。

- `virtio_net.c:154` 和 `virtio_input.c:166` 的注释写明：没有 EVENT_IDX，所以每次补缓冲都要通知。
- 没有 INDIRECT_DESC，guest 的 big-packets 接收缓冲每个占 19 个描述符，所以队列深度被迫从 64 提到 256。

DM 里从 ACRN 搬来的环处理代码（`third_party/acrn/devicemodel/virtio_vq.c`）已经支持这两项：

- 间接描述符：`vq_getchain` 处理 `VRING_DESC_F_INDIRECT`，未协商时拒绝。
- 用 used_event 抑制中断：`vq_endchains`。

缺的是两件事：设备从来不提供这两个特性位；设备一侧的 **avail_event**（used 环末尾那个字段，告诉 driver 什么时候才需要 kick）也从来没写过。

## 做

1. **提供特性位**：DM 路径的 virtio-net 和 virtio-blk 在 `device_caps` 里加 `VIRTIO_RING_F_INDIRECT_DESC`、`VIRTIO_RING_F_EVENT_IDX`。
    - vhost 模式下，virtio-net 只提供 vhost 自己报告支持的那些位。现在的 `MRG_RXBUF` 就是这么处理的。
2. **avail_event**：协商了 EVENT_IDX 时，设备取完可用链后，把 avail_event 写成下一个期望的 avail 索引。
    - 写完要加屏障，再检查一次环。否则 driver 在写入前刚放进来的缓冲会丢失 kick。
    - 这是 virtio 1.x 2.7.10 规定的流程，QEMU 的 `virtio_queue_set_notification` / `vring_set_avail_event` 也是这样做的。
    - 没有协商时行为不变。
3. **两个 transport**：virtio-mmio 和 virtio-pci 共用这一层，x86 DM 也会因此获得这两个特性。
    - avail_event 怎么落点（ring 层的一个 helper，还是并进 `vq_endchains` / 各设备的循环），由 RED 和 GREEN 决定，并写明理由。

## 不做

- `MRG_RXBUF`（DM 路径），以及 packed ring。
- 其他设备：console、input、gpio、rng、vsock 的 event 队列。只有当它们和 net/blk 共用同一处改动、零成本就能带上时才一并做。
- 降低队列深度：256 先保留。是否降，看测量结果再定，这里不做。

## 验收

1. **host 测试**（RED 先写）：
    - 间接链的解析：合法链、越界、嵌套间接、未协商就用间接。
    - EVENT_IDX 下中断的抑制与触发，包括 used 索引回绕。
    - avail_event 的写入时机，以及"写入后再检查"能补回漏掉的 kick。
    - 未协商时行为与现在相同。
2. **Linux 门禁**：
    - 已有的 net ping 和 blk（ext2 写入、重启后读回）全部通过。
    - DM 退出时打印协商结果，门禁断言 net 和 blk 都协商了 INDIRECT_DESC 和 EVENT_IDX。
    - 在同一份工作负载下，与改动之前对照 kick 数（ioeventfd）和中断数（irqfd）。数字写进报告；门禁只断言"数据正确、特性已协商"，不断言具体次数。
3. **全量门禁**：逐项单独运行，另加 svm 和 vmx 下的 `test-x86-dm`。DM 变了，所以两份 gate 镜像都要换并重新 pin。

## 模式

- 复用 ACRN 环处理已有的能力，打开开关，补上缺的 avail_event 一侧，不新增结构。
- 特性位的取舍沿用 `MRG_RXBUF` 跟随 vhost caps 的现有做法。

## RED 之后补定

测试提交为 4ec702d8（由 RED 的 1157edcb 重排到 feat 之后，并补入重新 pin 的内容）。

- **avail_event 写在 `vq_has_descs()`**（devicemodel/core/virtio.c，本仓库自己的代码，不是 vendored）。协商了 EVENT_IDX 且环为空时：把 `last_avail` 写进 used 环末尾，执行 seq_cst 屏障，再读一次 `avail->idx`。
    - 各设备循环本来就调用它，所以设备代码不用改。net 收方向关闭 tap 监听，是在这第二次读之后。
    - 没选的落点：
        - `vq_endchains`：函数返回 void，且只有有链被用掉时才运行；
        - 写在各设备里：会重复；
        - `vq_getchain`：属于 vendored 代码。
- **打印**：在核心 `virtio_set_status()` 接受 FEATURES_OK 时打印。只有提供了 ring 特性的设备才打印，格式 `<name>: ring features indirect_desc N event_idx N`。
    - 不带 `dm: ` 前缀，不影响门禁按位置解析的 dm2。
    - 在协商时打印而不是退出时打印，因为 `launch_stop` 的 reset 会先清掉 negotiated_caps。
- **vendored 改动**：只改一个词。`vq_getchain` 判断 INDIRECT 时改看 negotiated_caps，不再看 device_caps；文件头的本地修改清单同步加一条。
- **其他设备都不带这两位**：input 和 console 有和 net 一样的"每次补缓冲都通知"假设，零成本带上的条件不成立。
- **vhost 模式**：每一位都只在 vhost caps 里有时才提供。
- **已知限制**：如果畸形链让设备循环提前 break，avail_event 会停在旧值，之后 driver 可能不再 kick。只有坏 driver 会这样，代码里加 `shortcut:` 注释。
- **门禁**：
    - Linux 门禁断言 dm2 有 {virtio-blk, virtio-net} 两行 `ring features indirect_desc 1 event_idx 1`，vhost 那一轮的 virtio-net 也要有这一行。
    - x86 DM 门禁只有 `--vblk`，所以只断言 blk。
- **审查补记**（PASS with minors）：
    - `getchain` 出错后 avail_event 停在旧值，TX 或 blk 队列会永久停住。只有 driver 坏了才会走到这里，只停它自己的那个队列；已经用 shortcut 注释写明。QEMU 每次 pop 都写一次 avail_event，所以没有这种情况；以后要补，只需在两条 break 路径上也写一次。
    - `virtio_vq_enable` 不初始化 avail_event，依赖 driver 给的环内存一开始是全零（Linux 分配的就是清零的内存），接受。
    - 带 INDIRECT 的描述符仍会继续跟 NEXT，比规范宽松，但遍历有上限，接受。

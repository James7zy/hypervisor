# virtio-input / virtio-console 提供 INDIRECT_DESC 与 EVENT_IDX

日期：2026-12-15｜Jira：HV-69（ARM，QEMU；x86 DM 的 virtio-console 一并覆盖）｜时间盒：半天

## 为什么

上一片 ring features（`docs/reports/2026-12-15-virtio-ring-features.md`）只给 net 和 blk 打开了这两项，没带上 input 和 console。理由是这两个设备都依赖同一个假设，见 `virtio_input.c` 约 166 行的 ponytail 注释：设备从不提供 EVENT_IDX，所以 driver 每次补缓冲都会 kick；设备在缓冲用完时停止监听，靠下一次 kick 恢复。

上一片之后这个假设可以换掉了：

- `vq_has_descs()` 发现环为空时会写 avail_event，再加屏障、重读一次。
- input 和 console 的取缓冲循环本来就靠 `vq_has_descs()` 退出（`virtio_input.c:142/210`，`virtio_console.c:35/66`）。

所以协商了 EVENT_IDX 之后，"环空了、停止监听"这一步之后，driver 的下一次补缓冲一定会 kick。这和 net 收方向在上一片里经过审查的论证完全相同。

## 做

1. virtio-input 和 virtio-console 的 `device_caps` 加上 `VIRTIO_RING_F_INDIRECT_DESC` 和 `VIRTIO_RING_F_EVENT_IDX`。
2. 改写两个设备里依赖"不提供 EVENT_IDX"的注释。逐条检查每个"停止监听 / 持有事件"的出口，确认都在 `vq_has_descs()` 返回 0 之后。如果有不经过它就停的出口，要么补上，要么记成 shortcut。
3. 协商打印：上一片在核心里加了 `ring features` 那一行，只对提供了 ring 特性的设备打印。这两个设备打开后会自动打印，门禁改为断言这两行。

## 不做

- gpio、rng、i2c、vsock 的 event 队列。理由是：
    - rng 和 i2c 是 vendored 代码；
    - gpio 和 vsock 的事件队列各有自己的持有逻辑。
- 这些留到有需要时再说，本片不扩大范围。

## 验收

1. **host 测试（RED 先写）**：
    - 两个设备的特性字包含这两位。
    - EVENT_IDX 下，事件持有 → 环空 → avail_event 已写 → 补缓冲 kick → 事件送达。
    - 间接描述符承载一个事件缓冲。
    - 未协商时行为不变。
2. **Linux 门禁**：
    - dm2 的 ring features 行集合加上 virtio-input，以及 VM2 有 virtio-console 时的 virtio-console。
    - 已有的 input 事件检查、console 检查照常通过。
    - x86 DM 门禁有 `--vcon`，加 virtio-console 的那一行。
3. **全量门禁**：另加 svm 和 vmx 下的 `test-x86-dm`。两份 gate 镜像都换上新 DM 并重新 pin。

## 模式

不新增结构。依赖上一片在 `vq_has_descs()` 里写的 avail_event，打开两个设备的特性位，再改写注释。

## RED 之后补定

测试提交为 3eb5e396（RED 时为 d1bc46cb，重排到 feat 之后），virtio_input_test 有 250 条断言，virtio_console_test 有 137 条。

- **实现**：只改两行 `device_caps |= VQ_RING_FEATURES`，外加注释：
    - input 的 ponytail 注释改为：补缓冲之所以仍会 kick，是因为 `put_event` 只有在 `vq_has_descs()` 发现环空、并写好 avail_event 之后才会放弃；
    - console 的 `deliver()` 在 `pending_len == 0` 出口处加一条注释。
- **审计不经过 `vq_has_descs` 的出口**：
    - input 的 `put_event`/`input_status`，以及 console 的 `deliver`/`transmit`，在 `n<1` 或 `n<=0` 时退出。只有坏链才会走到这里，已经记在上一片的 shortcut 里。
    - console `deliver` 在 `pending_len==0` 时不看环就退出。正常 driver 会走到这里，但没有害处：`pending` 只会在 `transmit()` 里增加，而每次通知最后都会进 `deliver()`，所以 RX 补缓冲不需要单独 kick。已有测试钉住这一点。
- **门禁**：
    - Linux 门禁 dm2 的 ring 行集合，加上 virtio-console 和 virtio-input 两行。
    - VM1 的 `--test-dev --vcon` 输出原来是按位置解析的（`len==4`），console 多打一行会打乱它。改成先过滤掉 ring 行，再单独断言那一行。
    - x86 DM 门禁加上 virtio-console 那一行。
- **已知缺口（核心，范围外；审查后补全）**：
    - `virtio_set_driver_features` 不加检查就存下 driver 写入的特性字，通知路径也只看 DRIVER_OK。
    - 所以下面两种情况下，队列路径都会按 driver 写入的原始特性位运行：
        - FEATURES_OK 被拒之后；
        - driver 根本没设 FEATURES_OK，就直接设 DRIVER_OK。
    - 影响只落在这个行为不当的 guest 自己身上：avail_event 写进它自己的 used 环；间接表照样有边界检查；net 的 CSUM/TSO 头最后还会经 tap 内核校验。vhost 要求 FEATURES_OK，不受影响。
    - 这个问题早于本片。修法：存成 `caps & device_caps`，并且通知路径同时要求 FEATURES_OK。

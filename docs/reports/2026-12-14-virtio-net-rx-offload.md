# virtio-net 接收 offload：切片报告

> 日期：2026-12-14。DM-023 vhost 后端接入（Jira HV-69）的第三片，接在[发送 offload](2026-12-14-virtio-net-tx-offload.md)之后。
> 发送 offload 之后，接收（12 MB/s）成了较慢的方向，所以这一片做接收 offload。决定记在 Jira HV-69 评论 10619。

> **更正（同日）**：本报告的 RTT 结论被[同一时段对照测量](2026-12-14-virtio-net-rtt.md)取代：最小 RTT 的“回退”大部分是本机负载漂移，eventfd 路径的真实代价是平均约 0.2–0.5 ms。

## 改了什么

| commit | 内容 |
|---|---|
| `a3ab63d8` | DM：提供 `GUEST_CSUM`、`GUEST_TSO4`、`GUEST_TSO6`；接收路径重写；队列深度 64 → 256；一条链最多 48 段。下文“设计”逐条说明。 |
| `4c38b950` | 测试：socket pair 的 `readv` 改用 `recvmsg(MSG_TRUNC)`，和 tun 一样返回整帧长度；加一个 `ioctl` 替身，记录 tap 的 offload 设置；补齐接收 offload 的接受和拒绝用例。initramfs 只换了 `/hyper-dm`，钉住值从 6bfb81fb 改为 ffb43a6e。 |

## 设计

- **tap 的 offload 跟着协商走**：`apply_features`（FEATURES_OK 那一刻）把 `TUNSETOFFLOAD` 设成 guest 协商的那些：`TUN_F_CSUM`，再按协商加 `TSO4`/`TSO6`。reset 时清零。
- **交给 guest 的头由 `rx_hdr()` 决定**：
  - guest 协商了 `GUEST_CSUM`，就把 tap 的头交给它；否则给零头。
  - 头里要求 guest 没协商的东西就丢帧：没协商 `GUEST_CSUM` 时的部分校验和；任何 GSO（没协商 `GUEST_CSUM`、没协商对应的 TSO 类型、ECN、UDP）。tap 里可能还留着 reset 之前的帧，ioctl 也可能失败，所以这一层检查不依赖 tap 的状态。
  - `num_buffers` 一律设为 1。
- **零拷贝读**：先取 guest 的接收链，tap 的头读进 DM 自己的副本，帧直接读进 guest 缓冲（跳过头的 12 字节）。
  - 原来那块 1518 字节的 `net.frame` 和那次拷贝都没有了。
  - 帧长超过缓冲时丢帧（tun 截断时仍返回整帧长度），缓冲留给下一帧。
  - 只读的坏缓冲直接退还，不读 tap，帧留给下一个缓冲，不再因此丢一帧。
- **没有 `MRG_RXBUF`**：Linux guest 协商了 `GUEST_TSO` 时使用 big-packets 缓冲：第一个描述符放 12 字节头，后面是页，默认共 19 个描述符。设备不支持 `INDIRECT_DESC`，64 项的队列只放得下 3 个这样的缓冲，所以队列深度改为 256，约 13 个。
- **一条链最多 48 段**：够 `MAX_SKB_FRAGS` 的最大值 45 再加 2。超过时 `vq_getchain` 会吞掉这条链、不回 used，接收就悄悄停了。

## 测量

方法、环境与前两片相同（`hv-artifacts/vnet-bench/bench.py`，QEMU 9.2.4 TCG，16 MB 文件三次取最快，`ping -c 20`）。基线是发送 offload 那一版。

| | 发送 offload（两次） | 接收 offload 第 1 次 | 接收 offload 第 2 次 |
|---|---|---|---|
| VM0→VM2（VM2 收）MB/s | 11.76 / 12.21 | 51.61 | 51.61 |
| VM2→VM0（VM2 发）MB/s | 34.78 / 36.36 | 39.02 | 36.36 |
| 接收帧数 | 35 686 / 35 633 | 2 216 | 1 900 |
| RTT 最小 / 平均 ms | 5.25 / 5.85，5.11 / 6.29 | 5.38 / 6.23 | 4.77 / 6.32 |

第 1 次跑的是评审修正前的版本：修正只把一条链的段数上限从 32 提高到 48，测试用的 guest 只用 19 段，不受影响。第 2 次是最终版本。

读法：
- 接收约 4.2 倍，接收帧数降到原来的 6%。现在两个方向都在 VM0 自己 lo（72–76 MB/s）的一半到七成之间，瓶颈已经不在 DM 的逐帧处理上了。
- 发送不变，在噪声范围内。
- RTT 和上一片一样，没有改善，也没有变坏。上一片记下的回退仍然没有查明。

三片合起来，与 eventfd 之前相比：
- 发送：6.0–8.3 → 36–39 MB/s；
- 接收：2.6–8.9 → 51.6 MB/s；
- 每秒 I/O 请求数大幅下降：一次 16 MB 的往返测量，io_req 从 37 000 多降到 2 000 多。

## 验证

- `make host-test` rc=0。`virtio_net` 257 项。
  - 变异 23 个，22 个杀掉。
  - 存活的 1 个是等价变异：头跳过循环里的 `<=` 改成 `<`，只会多出一个零长度的 iovec。
- 4c38b950 上运行 gates.sh：
  - host-test、`make test`、x86 SVM、x86 VMX、RK3588 构建 rc=0。
  - `make test-linux` 第一次在 D 上 rc=2：D 的 gate 镜像还是 eventfd 之前的 initramfs，钉住值检查没过，测试本身没有跑。把镜像同步到 D 之后重跑，rc=0：Linux XVM PASS，“vm2 net tx 8 rx 8 dropped 0”，ioeventfd 13，irqfd 16。
- 关卡②：没有阻断性问题。次要问题四条，都已处理：
  - 架构文档过时：已更新；
  - 链段数上限：→ 48；
  - 缺少只协商 `GUEST_TSO4` 的用例：已补，交换 TSO4/TSO6 的两个变异都能杀掉；
  - 一处注释措辞：已改。

## 已知缺口

- 没有 `MRG_RXBUF`、~~`INDIRECT_DESC`、`EVENT_IDX`~~（后两项已解决，见[环特性报告](2026-12-15-virtio-ring-features.md)）；`MRG_RXBUF` 已测过，TCG 下不划算，不合入，见[MRG_RXBUF 报告](2026-12-15-virtio-net-mrgrx.md)。big-packets 缓冲每个占 64 KB 的 guest 内存，小帧也一样。
- RTT 回退：未查明，见上一片的报告。
- 没有真机数字。

# virtio-net DM 路径的 MRG_RXBUF：测过，不合入，切片报告

> 日期：2026-12-15。DM 的 virtio 设备（Jira HV-69，ARM，QEMU）。设计与结果见 [spec](../superpowers/specs/2026-12-15-virtio-net-mrgrx.md)。这一片的结论是“测过，TCG 下不划算”：feat 和测试都不合入，develop 只加文档，gate 镜像不变。

## 为什么要做

- DM 路径（不走 vhost）的 virtio-net 不提供 `VIRTIO_NET_F_MRG_RXBUF`，这是 HV-69 多份报告的剩余缺口（如[接收 offload 报告](2026-12-14-virtio-net-rx-offload.md)、[环特性报告](2026-12-15-virtio-ring-features.md)）。
- 协商了 GUEST_TSO 时，Linux 只能给每个接收缓冲准备一个约 64 KB 的 big-packet（有 INDIRECT 后是 1 个间接描述符，此前是 19 个描述符），小帧也占一整个；队列深度当初为它提到了 256。
- 期望：mergeable 缓冲约 1.5 KB 一个，小帧只占一个，可能提高接收吞吐，也为降低队列深度提供依据。vhost 模式已经跟随 vhost 的 caps 提供 MRG_RXBUF，不在本片范围。

## 两种做法

协商之后一帧可以分散写进多个接收缓冲，第一个缓冲头部的 `num_buffers` 写实际用掉的缓冲数；缓冲不够装下整帧时不能写出半帧。难点是 tun 在读之前不告诉帧长。

- **原型**：零拷贝，可用空间要够装下 tap 可能给的最长帧（开了 GUEST_TSO 时 12+65550）才读，凑够约 43 条链，读完把多余的逐个 `vq_retchain` 退回。每帧都要取、退大量链。在 D 上各跑一次：接收 42.1 MB/s，基线 72.7 MB/s。这一结果促成了下面两种做法的对比。
- **(a) 零拷贝，留链给下一帧**：仍按最长帧凑够链再 readv 直接读进 guest 缓冲，但同一次 `receive()` 里多余的链不退回，留给下一帧，只在 `receive()` 结束时把剩下的退回。每条链在一次 `receive()` 里只解析一次。
- **(b) DM 的弹跳缓冲**：先把帧读进 DM 自己的 64 KB 缓冲，知道帧长后只取够用的 guest 缓冲，拷贝进去（QEMU 的 tap 后端就是这样）。不再多取链，但每帧在 Service VM 的 DM 里整帧多拷贝一次。

```mermaid
sequenceDiagram
    participant T as tap
    participant DM as DM receive()
    participant G as guest 接收缓冲
    Note over DM: (a) 零拷贝
    DM->>G: vq_getchain 凑够最长帧的链（上一帧剩下的先用）
    T->>G: readv（头进 DM 的副本，帧直接进 guest 缓冲）
    DM->>G: 用掉的按环序 vq_relchain，num_buffers 写回第一个缓冲
    Note over DM: 剩下的链留给下一帧，receive() 结束时退回
    Note over DM: (b) 弹跳缓冲
    T->>DM: read 进 DM 的 64 KB 缓冲，得到帧长
    DM->>G: 只取够用的链，拷贝，vq_relchain
```

## 测试（RED）

- RED 提交 `45fcdac8`（`virtio_net_test` 316 → 487 条断言，另加 Linux 门禁对 `virtio-net: mrg_rxbuf 1` 的断言）：特性字带 MRG_RXBUF；一帧一个缓冲（`num_buffers` 1），剩下的缓冲给下一帧；跨 2 个和 3 个 600 字节缓冲的帧（used id 按环序、各自的 used 长度、`num_buffers`、每个切分点的数据）；缓冲不够时取出的链退回、什么都不写、帧留在 tap 里且不再监听 tap，补缓冲的 notify 重新监听后帧落地；带接收 offload 的 10000 字节 TSO 帧跨三个 4 KB 缓冲；与 EVENT_IDX、INDIRECT_DESC 组合。未协商的路径和 vhost 的测试不变。
- **(a)** 487 条全部通过。
- **(b)** 4 条失败（`design-b-hosttest-fails.txt`）：

```
FAIL tests/host/virtio_net_test.c:630: recv(sv[0], got, sizeof(got), MSG_PEEK | MSG_DONTWAIT) == 12 + 1200
FAIL tests/host/virtio_net_test.c:634: tap_on == 1
FAIL tests/host/virtio_net_test.c:675: recv(sv[0], got, sizeof(got), MSG_PEEK | MSG_DONTWAIT) == 12 + 1200
FAIL tests/host/virtio_net_test.c:678: tap_on == 1
```

  - 测试假定装不下的帧留在 tap 里；(b) 要先读出来才知道帧长，帧已经离开 tap。这是测试对做法的假设，不是 (b) 的数据错误；(b) 若合入要改这几条。
- RED 提交没有合入：没有 feat 时它会让 develop 的 host-test 失败。它存成补丁（见“留档”）。

## 合入条件（测量之前定下）

- 在 D 上交替跑 base / mrg 至少各 2 次，mrg 的接收不低于基线超出波动范围，发送和 RTT 也不变差。
- 两种做法都达不到时，本片不合入 feat；测试和测量写进报告，DM 路径的 MRG_RXBUF 记为“测过，TCG 下不划算”。

## 测量

在 D 上交替跑，每次传 16 MB，每轮只起一个 QEMU（`d-bench.sh`）；每次 mrg 运行都在控制台打印了 `virtio-net: mrg_rxbuf 1`。

| 运行 | 接收 MB/s | 发送 MB/s | RTT min/avg/max ms |
|---|---|---|---|
| base1 | 66.67 | 64.00 | 3.20/5.00/9.24 |
| a1 | 48.48 | 48.48 | 3.43/5.06/8.61 |
| b1 | 44.44 | 64.00 | 3.36/4.84/8.56 |
| base2 | 64.00 | 51.61 | 3.58/4.60/7.18 |
| a2 | 64.00 | 47.06 | 4.14/5.51/9.09 |
| b2 | 47.06 | 44.44 | 3.42/4.55/8.63 |
| base3 | 66.67 | 64.00 | 3.53/4.83/8.69 |
| a3 | 61.54 | 59.26 | 3.39/4.83/7.21 |
| base4 | 34.78 | 50.00 | 4.06/5.03/7.40 |
| a4 | 59.26 | 64.00 | 3.68/4.71/7.89 |

- **base4 剔除**：宿主机离群。它的 DM 发了约 1900 个 tx 帧，其他 base 运行约 1400 个（`dm: vm2 net tx 1903` 对 1321–1444）。
- **计时精度**：bench 按 0.01 s 计时，在 65 MB/s 附近一个刻度约 2.6 MB/s（0.24 s 是 66.67，0.25 s 是 64.00）。

## 决定与分析

- **决定：两种做法都不合入。**
    - 接收：基线 64.00–66.67（中位数 66.67）；(a) 48.48 / 64.00 / 61.54 / 59.26（中位数 60.4，约低 9%），四次里三次低于基线范围；(b) 44.44 / 47.06，约低 30%。
    - 发送和 RTT 两边噪声都大（基线发送 51.61–64.00，(a) 47.06–64.00），看不出改善。
- **(a) 为什么比 (b) 接近**：每条链在一次 `receive()` 里只解析一次，不再每帧大量取、退；(b) 每帧在 DM 里整帧多拷贝一次，在 TCG 下要花模拟周期。原型（42.1 对 72.7）的差距主要来自每帧取、退约 43 条链，(a) 去掉了大部分。
- **推测剩下的差距在 guest 一侧**：mergeable 缓冲让每帧要补充、完成的缓冲多得多，而 TCG 下 guest 的 CPU 本来就是瓶颈。没有 profile。
- **测量的弱点**：a2–a4 与基线只差 0 到 3 个刻度（a1 差 9 个），每种只有 2–4 次。约 9% 的差距是否真实，要更大的传输量或更细的计时才能定。

## 对队列深度的影响

- 接收路径仍是 big-packets（每个缓冲 1 个间接描述符，guest 侧约 64 KB），队列深度保持 256，不调整。

## 留档

都在 `hv-artifacts/mrgrx/`：

- `design-a.patch`、`design-b.patch`：两种做法（相对 develop 的 `virtio_net.c`），`prototype.patch` 是原型；
- `0001-*.patch`：RED 测试补丁（原提交 `45fcdac8`）；
- `design-b-hosttest-fails.txt`：(b) 在 RED 测试上的 4 条失败；
- `d-bench.sh`：bench 脚本，结果和控制台日志在 `bench/`（`result-<run>.txt`、`console-<run>.log`）；
- 镜像：`initramfs-base.cpio.gz`、`initramfs-a.cpio.gz`、`initramfs-b.cpio.gz`、原型的 `initramfs-mrg.cpio.gz`，以及对应的 `hyper-dm.*`。

## 流程

- 没有关卡②与独立审查：没有要合入的代码。跑过的只有构建（`hv-artifacts/mrgrx/builds/`）、两种做法的 host-test 和 D 上的 bench。

## 墙钟

- 03:01 上一片文档提交 `1c6860e3` 之后开始：
    - 03:08 RED 提交（`45fcdac8`）与原型；约 03:15 原型各跑一次（42.1 对 72.7）；
    - 03:19–03:20 两种做法、(a) 的 host-test 与 (b) 的 4 条失败；
    - 03:20 到 03:34 交替 bench 十次；03:35 留档补丁；
    - 本文档约 03:40。总共约 40 分钟，在 spec 的 1 天时间盒内。

## 已知缺口

- **约 9% 的差距没有定论**：用更大的传输量或更细的计时重跑才能定。
- **guest 一侧的原因没有 profile**。
- **真机上的数字可能不同**：TCG 下 guest CPU 是瓶颈，真机上 (a) 的结论可能反过来。
- **DM 路径仍没有 `MRG_RXBUF`**；接收缓冲每个仍占约 64 KB guest 内存。

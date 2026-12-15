# virtio-net 发送 offload：切片报告

> 日期：2026-12-14。DM-023 vhost 后端接入（Jira HV-69）的第二片。
> 第一片（[eventfd 报告](2026-12-14-virtio-net-eventfd.md)）的测量表明，发送方向的瓶颈在逐帧处理，而不在通知路径。
> 所以先做发送 offload，再考虑 vhost。这是一个范围决定，记在 Jira HV-69 的评论 10618 里。

> **更正（同日）**：本报告的 RTT 结论被[同一时段对照测量](2026-12-14-virtio-net-rtt.md)取代：最小 RTT 的“回退”大部分是本机负载漂移，eventfd 路径的真实代价是平均约 0.2–0.5 ms。

## 改了什么

| commit | 内容 |
|---|---|
| `4afc7f89` | DM：tap 以 `IFF_VNET_HDR` 打开，`TUNSETVNETHDRSZ 12`，`TUNSETOFFLOAD 0`。设备提供 `VIRTIO_NET_F_CSUM`、`HOST_TSO4`、`HOST_TSO6`，见下面的“发送”和“接收”。一条描述符链最多 32 段（Linux 的 `MAX_SKB_FRAGS + 2` 默认是 19）。 |
| `0bc7298d` | 测试：host 测试的 socket pair 每帧都带 tap 头；补齐 offload 的接受和拒绝用例；用插桩的 `readv` 模拟 tun 返回超长长度。initramfs 只换了 `/hyper-dm`，钉住值从 77bbd11a 改为 6bfb81fb。 |

**发送**：guest 的 `virtio_net_hdr_v1` 交给 Service VM 内核，由它补算部分校验和、对 TSO 帧分段。交出去的是 DM 自己那份检查过的头拷贝，不是 guest 内存。guest 内存在检查之后仍可能被改写。头里只能要求 guest 协商过的能力：
- 部分校验和要求协商了 `CSUM`；
- TSO 帧要求：
  - 协商了对应类型的 `HOST_TSO` 位；
  - 带 `NEEDS_CSUM`（virtio 5.1.6.2.1）；
  - `gso_size` ≥ 8；
  - 不超过 `GSO_LEGACY_MAX_SIZE`（64 KB，guest 的 virtio_net 默认值）加 MAC 头；
- 不接受 ECN 和其他 GSO 类型。

`gso_size` ≥ 8 这一条是因为 Linux 6.12 的 `virtio_net_hdr_to_skb` 还没有 `TCP_MIN_GSO_SIZE` 限制。没有它，guest 用 `gso_size = 1` 就能让 Service VM 把一帧拆成六万多段。`hdr_len`、`csum_start`/`csum_offset`、`gso_size = 0` 由 tun 和 `virtio_net_hdr_to_skb` 自己检查。

**接收**：tap 没有 offload，交来的都是分好段、算好校验和的帧。tap 的头丢掉，换成零头（没有提供 `GUEST_CSUM`）。超过 1518 字节的帧丢弃：tun 截断拷贝时仍返回整帧长度，原来的代码会按这个长度从帧缓冲区越界读，把 DM 内存拷给 guest。这个缺陷在本片之前就存在，默认 MTU 下触发不了，评审时发现，顺手修掉。

## 测量

方法和环境与第一片相同（`hv-artifacts/vnet-bench/bench.py`，QEMU 9.2.4 TCG，16 MB 文件三次取最快，`ping -c 20`），基线是 develop 上第一片的版本。

| | eventfd（第一片，两次） | 发送 offload 第 1 次 | 发送 offload 第 2 次 |
|---|---|---|---|
| VM2→VM0（VM2 发）MB/s | 7.31 / 8.51 | 34.78 | 36.36 |
| VM0→VM2（VM2 收）MB/s | 12.21 / 12.60 | 11.76 | 12.21 |
| 发送方向的帧数 | 36 543 / 36 246 | 2 466 | 2 684 |
| RTT 最小 / 平均 ms | 4.45 / 5.64，3.94 / 5.43 | 5.25 / 5.85 | 5.11 / 6.29 |

说明：第 1 次跑的是评审修正前的版本，修正只多拒绝了几种 guest 头，不影响正常流量；第 2 次是最终版本。

读法：
- 发送约 4.5 倍。帧数降到原来的 7%：每次写进 tap 的是至多 64 KB 的 TSO 帧，不再是 1518 字节的帧。现在发送已达到 VM0 自己 lo 的一半（70–73 MB/s），瓶颈转到了 Service VM 的协议栈。
- 接收不变：这一片没有接收 offload。
- **RTT 变慢**：
  - 最小值从基线的 3.2–3.5 ms，到 eventfd 版的 3.9–4.5 ms，再到这一版的 5.1–5.3 ms。两次都如此，不能再当作噪声。
  - 原因没有查明。ping 是 84 字节的小包，不走 TSO，不需要部分校验和。差别只剩下每帧多一个 12 字节的 iovec，以及 tun 处理 vnet 头的路径，按理不该多出 1 ms。
  - VM2 是非实时 VM，DM 不给实时 VM 模拟设备，所以吞吐优先。时延要在真机上才有意义，先记为已知缺口。

## 验证

- `make host-test` rc=0。`virtio_net` 138 项，变异 11 个全部杀掉：`csum`、`ecn`、`pertype`、`needcsum`、`mss`、`gsomax`、`nonemax`、`maxseg`、`rxhdr`、`rxmax`、`unknown`。
- b66be3e8 上运行 gates.sh（本机），全部 rc=0：
  - `make test`：ALL PASS；
  - `make test-linux`：Linux XVM PASS，“vm2 net tx 8 rx 8 dropped 0”；
  - x86 SVM、x86 VMX、RK3588 构建。
- 关卡②：第一轮 request changes，指出：
  - TSO 头的三个缺口：
    - 很小的 `gso_size`；
    - 没有 `NEEDS_CSUM`；
    - 只协商了 TSO6 却接受 TCPV4；
  - 上面说的接收越界；
  - 一处注释错误。

  全部修正。改修正时我丢了 ECN 检查，被 host 测试抓到，已经补回。之后复审。

## 已知缺口

- RTT 回退：未查明，见上。
- 接收 offload（`GUEST_CSUM`、`GUEST_TSO`、`MRG_RXBUF`）：接收是现在较慢的方向，但要动接收缓冲区的布局，规模更大，留作下一片。（DM 路径的 `MRG_RXBUF` 已测过，TCG 下不划算，不合入，见[MRG_RXBUF 报告](2026-12-15-virtio-net-mrgrx.md)。）
- 没有真机数字。

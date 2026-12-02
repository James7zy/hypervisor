# DM-009：virtio-net 后端 —— 设计

> 2026-12-02。关卡①评审 approve with changes（1 blocker、2 major、5 minor），已并入下文“关卡①修订”。Linear [H-159](https://linear.app/jamestam/issue/H-159)（批次 DM-Core 设备部分）。前提：DM-006（virtio 核心与
> virtio-mmio）、DM-005（中断线表）、DM-003（DM 的 `ppoll` 事件循环）、DM-008（同类后端的写法）。票面写 “VM1”，DM 拉起
> 并挂设备的是 VM2（ADR-0038），按 VM2 验收。

## 目标

DM 给 VM2 一个 virtio-net 设备，后端是 Service VM 里的 tap；VM2 与 Service VM 互相 ping 通。

## 决定

1. **后端**：`devicemodel/hw/virtio_net.c`（ACRN 同名），两个队列（RX 0、TX 1，各 64 项），tap 经 `/dev/net/tun`
   （`IFF_TAP | IFF_NO_PI`，非阻塞）。不打开 `IFF_VNET_HDR`：不提供任何 offload，virtio 头（`virtio_net_hdr_v1`，12 字节，
   virtio 1.x 总是带 `num_buffers`）在 DM 里加 / 去：
   - **TX**（guest → tap）：链 = 头 + 帧；读出头（只确认长度 ≥ 12、段只读）、把其余段 `writev` 到 tap；帧长不在 14..1518 丢弃（见“关卡①修订” 6）。
     `used.len = 0`。
   - **RX**（tap → guest）：有可用的接收链才从 tap `read` 一帧（读进 DM 的 1518 字节缓冲），把 12 字节零头（`num_buffers = 1`）
     和帧拷进链（段都必须可写、总长 ≥ 12 + 帧长，否则丢帧、`used.len = 0` 还回链）。没有接收链时**不读** tap，帧留在内核
     队列里，并把 tap fd 从事件循环里摘掉；guest 往 RX 队列 notify 时再挂回去（不忙等，也不丢）。
2. **特性**：`VERSION_1`、`MAC`（`52:54:00:12:34:02`）、`STATUS`（`LINK_UP` 常为 1）。不提供 `MRG_RXBUF`、`CSUM`、`GUEST_*`
   / `HOST_*` offload、`CTRL_VQ`、`MQ`。没有 `MRG_RXBUF` 时 Linux 投放“小缓冲”（头 + 1514），帧不会超过它。
   配置空间：`mac[6]`、`status`（le16）。
3. **事件循环**：DM-003 的 `ppoll` 只等 HSM fd 与 eventfd。加一个最小的事件源表（ACRN `mevent` 的最小形态）：
   `dm_add_fd(fd, cb, arg)` / `dm_enable_fd(fd, on)`，至多 4 个；`dm_run` 把启用的源一起放进 `ppoll`（`dm_wait_event` 不变：有设备就走 `dm_run`），
   可读就调 `cb`。只有一个线程，回调里可直接动 virtqueue。
4. **DM 用法**：`--vnet <tap 名>`（与 `--kernel` 一起，在 console、disk 之后分线）；DM 打开并配置 tap，接口的 up 与地址由
   Service VM 的管理员（gate）做。guest 复位（DM-003）时设备经 `virtio_mmio_reset_all` 复位，tap 保留。
5. **内核配置**：`NET`、`INET`、`NETDEVICES`，`TUN=m`（VM0 用），`VIRTIO_NET=m`（自动带出 `NET_FAILOVER=m`、
   `FAILOVER=m`）；关 `IPV6`、`NETFILTER`、`WLAN`、`ETHERNET`（物理网卡驱动）。重建 Image，两行 sha256 都更新。
   VM0 initramfs 加 `tun.ko`；VM2 initrd 加 `failover.ko`、`net_failover.ko`、`virtio_net.ko`。

## 关卡①修订（优先于上文）

1. **TX 的头常与帧在同一段（blocker）**：VERSION_1 下 Linux 打开 `any_header_sg`，把 12 字节头推进 skb 的 headroom，头与帧一起作为
   一段发出。所以不是“丢掉第 0 段”，而是**从第 0 段裁掉 12 字节**（`iov_base += 12`、`iov_len -= 12`，空了就跳过；要求
   `iov[0].iov_len >= 12`，同 ACRN `rx_iov_trim`）。TX 段必须全部只读；TX 头的内容不看（无 offload、无 `MRG_RXBUF` 时
   `num_buffers` 也不写）。host 测试覆盖两种布局：头单独一段、头与帧同段。
2. **RX 的重新挂回只在以下前提下无竞争**：DM 从不置 `VRING_USED_F_NO_NOTIFY`、也不提供 `EVENT_IDX`，所以 Linux 补充接收缓冲后
   一定 notify；单线程只在看到 `avail == last_avail` 之后才摘掉 tap。`ponytail:` 写在代码里——采用 NO_NOTIFY 或 EVENT_IDX 时，挂回
   前要再看一次环。三个状态写明：tap 源**初始停用**；网卡的 `reset`（探测时的 status 0 与 `virtio_mmio_reset_all`）把它停用；回调在
   `read` 之前先 `vq_has_descs`（环没就绪时为 0）。`ppoll` 的 fd 数组每轮重建（回调与 qnotify 会开关源）。每次回调至多处理一圈环的
   帧，不饿死 HSM 的请求。
3. **gate 不是“不变”**：`vio` 多一个设备（`0x0001`）；DM 输出多一行 `net`，行数与下标随之变；查线 99 / `virtio2` 的中断；`main.c` 的
   `devices` 要算上 vnet（否则走 `dm_wait_event`、没人服务请求）。顺序：VM0 在 DM 建好 tap0（`TUNSETIFF`）之后、聚焦 VM2 之前配置
   tap0；VM0 的 ping 要在 VM2 还在跑、`reboot -f` 之前 `focus(0)` 做。
4. 事件源表 4 项足够；`dm_wait_event` 不动（有 `--vnet` 就一定走 `dm_run`）。
5. **RX 长度**：小缓冲上限是 `GOOD_PACKET_LEN` 1518；`used.len = 12 + 帧长`；格式正确但装不下帧 → 丢帧、`vq_retchain`（链留给下一帧）；
   格式错（段方向错、总长 < 12）→ `relchain(0)`，环不卡。零头、`num_buffers = 1` 合乎 virtio 1.x 5.1.6。
6. **TX 长度**：无 GSO，帧长限 14..1518；`writev` 出错（如 tap0 未 up 时的 EIO）计入丢弃，链照常还回。
7. **内核配置**：去掉 `CONFIG_UNIX`（busybox 的 `ip` / `ping` 用不到）。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/hw/virtio_net.c`、`include/virtio_net.h`（新） | 决定 1、2；tap 的打开与配置（`TUNSETIFF`、`O_NONBLOCK`） |
| `devicemodel/core/dm.c`、`include/dm.h` | 事件源表与 `ppoll` 的接入（决定 3） |
| `devicemodel/core/main.c` | `--vnet`；分线、推窗口、注册；结束时打印 `net tx N rx N dropped N` |
| `tests/host/virtio_net_test.c`（新） | 用 `socketpair(AF_UNIX, SOCK_SEQPACKET)` 当 tap（保留帧边界）：TX 去头写出、RX 加头送入、无接收链时不读并摘掉、notify 后挂回、短链 / 方向错 / 帧过大丢弃、配置读 MAC 与状态 |
| `tests/host/dm_test.c` | 事件源：可读时回调、停用后不再调用 |
| `tests/run_linux_xvm_test.py` | VM0：`insmod tun.ko`；DM 加 `--vnet tap0`；`ip link set tap0 up`、`ip addr add 10.0.2.1/24 dev tap0`。VM2：`insmod failover net_failover virtio_net`、`ip addr add 10.0.2.2/24 dev eth0`、`ip link set eth0 up`、`ping -c 3 10.0.2.1`；VM0：`ping -c 3 10.0.2.2` |
| `guest/linux-6.12-qemu_virt.config`、rebuild devlog | 决定 5 |

```mermaid
sequenceDiagram
    participant G as VM2 virtio_net
    participant DM as DM（ppoll：HSM fd、eventfd、tap）
    participant T as tap0（VM0 内核）
    G->>DM: TX notify（io_req）→ 去 12 字节头 → writev
    DM->>T: 以太网帧
    T-->>DM: tap 可读（ppoll）
    DM->>DM: 有接收链？有：read → 加零头 → 拷进链；没有：摘掉 tap，等 RX notify
    DM->>G: SET_IRQLINE 脉冲
```

## 设计模式

- 选用：**Reactor 的最小形态**——一个 `ppoll`，事件源表（fd → 回调），与 ACRN `mevent` 同义而不带它的线程与边沿 / 水平
  切换；后端仍是 `virtio_ops` 的又一个实现（Strategy）。
- 放弃：ACRN 的 net 后端整套（`mevent` 线程、`vhost`、多队列、`netmap` / `vale`）；为 tap 另开线程。

## 验收

- host：`virtio_net_test`、`dm_test` 的事件源用例。
- Linux gate ×3：上表 VM0 / VM2 步骤，两个方向的 `ping` 都是 0% 丢包；原有各步不变。`make test`：新 Image 下从零构建一次。

## 已知缺口

- 无 offload、无 `MRG_RXBUF`（小缓冲，吞吐低）、单队列对；tap 的 up / 地址不归 DM；一个 DM 一块网卡。
- TX 头被拆到多个描述符（第 0 段不足 12 字节）时丢帧：与 ACRN `rx_iov_trim` 一致，Linux 从不这样拆，但不完全合乎 virtio 1.x 2.6.4“不假设布局”。

## 时间盒

1.5 天。

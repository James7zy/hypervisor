# virtio-vsock 走 vhost-vsock：切片报告

> 日期：2026-12-14。Jira HV-69（vhost）的 vsock 部分，决定记在 HV-69 评论 10629，进展在 10630。
> 第 1 片（内核模块与 `vsock_echo`）的做法见 [gate 重建 devlog](../devlog/2026-11-06-linux-gate-rebuild.md) 的 2026-12-14 修订（vsock）。
> 上一个 vhost 后端见 [virtio-net 走 vhost-net](2026-12-14-virtio-net-vhost.md)。

## 为什么

VM 和 Service VM 之间缺一条不依赖网络配置的通道：virtio-net 要 tap、地址和路由，ivshmem 要两边自己约定协议。virtio-vsock 给每个 VM 一个 CID，两边用普通 socket（`AF_VSOCK`）通信。ACRN 的 `virtio-vsock` 设备也只有 vhost 一种实现：数据面全在 Service VM 内核的 vhost-vsock 里，DM 只负责建立设备。本工程照这个做。

## 改了什么

| commit | 内容 |
|---|---|
| `8525725b` | 第 1 片：gate 内核把 `VSOCKETS`、`VIRTIO_VSOCKETS`、`VHOST_VSOCK` 编成模块（Image 不变，仍是 `a7bd1242`）；外层 initramfs 和 VM2 initrd 加模块和静态 `vsock_echo`（initramfs `fb2ac5e5`）；Linux gate 打开 `/dev/vhost-vsock`。 |
| `0bf55c05` | 第 1 片的 devlog 修订。 |
| `262d5de2` | DM：从 virtio-net 抽出公共的 `vhost.c`；新增 `virtio_vsock.c` 和 `--vsock CID`；`dm_run` 的事件源表从 8 扩到 12。 |
| `c7c66654` | host 测试 `virtio_vhost_test` 加 vsock 部分；Linux gate 中四个 vCPU 的 VM2 加 `--vsock 3`，两个方向各回显 64 KiB；`vsock_echo` 的发送端改为 `poll()`，并对还没 listen 的对端重试 connect；initramfs 只换 `/hyper-dm` 和 `vsock_echo`（`fb2ac5e5` → `a4d399a4`）。 |

## 设计

**选用的模式。** 有了第二个 vhost 后端，上一片推迟的公共层这次抽出来了。它对应 ACRN 的 `struct vhost_dev`（`devicemodel/hw/pci/virtio/vhost.c`），形态是 GoF 的 Template Method：`vhost_dev_start()` 和 `vhost_dev_stop()` 固定步骤顺序，各后端在前后接上自己的 ioctl。

- virtio-net 在 start 之后为每个环 `SET_BACKEND` tap；stop 之前先 `SET_BACKEND -1`。
- virtio-vsock 在 init 时 `SET_GUEST_CID`；start 之后 `SET_RUNNING 1`，stop 之前 `SET_RUNNING 0`。

公共层没有回调表：每个后端只有一两个 ioctl，函数调用比函数指针少一层间接。

公共层负责以下几件事：

- `SET_OWNER`、取 features（要求有 `VERSION_1`）；
- 登记 call eventfd 并开启监听：`dm_add_fd` 登记的源默认是停用的；
- 取 transport 的 kick eventfd，并停止让 DM 等它们；
- DRIVER_OK 时（要求已 FEATURES_OK，且每个 vhost 队列都已 enable），下发 features、内存表，以及每个队列的 NUM/BASE/ADDR/KICK/CALL；
- 把 io_req 方式到达的 notify 写进对应的 kick；
- 收回环（`GET_VRING_BASE`）。

```mermaid
sequenceDiagram
    participant G as VM2 virtio-vsock 驱动
    participant D as DM（virtio_vsock.c + vhost.c）
    participant V as vhost-vsock（Service VM 内核）
    participant S as Service VM socket（CID 2）
    D->>V: SET_OWNER / GET_FEATURES / SET_GUEST_CID 3
    G->>D: status：FEATURES_OK，再 DRIVER_OK（io_req）
    D->>V: SET_FEATURES / SET_MEM_TABLE / rx、tx 各 NUM、BASE、ADDR、KICK、CALL
    D->>V: VHOST_VSOCK_SET_RUNNING 1
    G->>V: tx 队列 QueueNotify → ioeventfd
    V->>S: 包交给 CID 2 的 socket
    S->>V: 回包进 rx 环
    V->>D: call eventfd
    D->>G: ISR 置位，irqfd
    G->>D: status 0（reset）
    D->>V: SET_RUNNING 0，再 GET_VRING_BASE ×2
```

```mermaid
classDiagram
    class vhost_dev {
      base : virtio_base*
      fd, nvqs, caps
      kick[2], call, running
      vhost_dev_init()
      vhost_dev_kicks()
      vhost_dev_start()
      vhost_dev_stop()
      vhost_dev_notify()
    }
    class virtio_net { tap; SET_BACKEND }
    class virtio_vsock { cid; SET_GUEST_CID; SET_RUNNING }
    virtio_net *-- vhost_dev
    virtio_vsock *-- vhost_dev
    vhost_dev --> virtio_transport : kick_fd()
```

- **event 队列留在 DM。** vsock 有三个队列：rx、tx、event。vhost-vsock 只接管前两个。guest 只会往 event 队列里放一次缓冲，不会等它。DM 没有事件可发（这些事件只报告迁移后的 transport reset），所以缓冲一直留在队列里，event 队列的 ioeventfd 仍由 DM 照常读取。`vhost_dev_notify()` 只认 `q < nvqs`，对 event 队列的 notify 什么也不做。
- **CID。** DM 拒绝 0、1、2 和 `0xFFFFFFFF` 及以上的值，与内核 `vhost_vsock_set_cid()` 的判断一致。另一个 VM 已经在用的 CID 由内核拒绝（`EADDRINUSE`），DM 报错后退出。config space 只有一个 8 字节的小端 `guest_cid`，越界读由 transport 挡住。
- **特性。** 设备只报 `VERSION_1`。vhost-vsock 的 `SEQPACKET` 这次不开，`vsock_echo` 用的是 stream。
- **重启。** `SET_RUNNING 0` 会清掉 vhost-vsock 每个环的 backend。所以 reset 之后再次协商时，`SET_VRING_NUM`/`BASE` 不会遇到 `EBUSY`，整套重新下发即可。
- **抽层后 virtio-net 的变化。** 只有 ioctl 的先后：原来是每个环各自 NUM…CALL 再 BACKEND，现在先下发两个环，再分别 BACKEND；停止时先两个 `BACKEND -1`，再两个 `GET_VRING_BASE`。上一片审查后修过的几处都保留了：FEATURES_OK 门槛、启动前积压的 call 只读掉不打中断、`MRG_RXBUF` 依据 vhost 的能力。
- **fd 预算。** 一个 vsock 设备占用 4 个 DM 事件源（3 个队列 ioeventfd 加 call）。原表上限 8，blk + vhost 网卡 + vsock 已经用满，再加 `--vrnd` 就起不来（审查发现）。扩到 12 后，设备全开时用 11。HSM 每个 VM 有 8 个 ioeventfd：blk + net + vsock + rng 用 7 个。

## 已接受的差异

- **没有 vhost-vsock 就没有设备。** DM 没有 vsock 的数据路径，`--vsock` 打不开 `/dev/vhost-vsock` 时直接退出。ACRN 也是如此。
- **x86 不支持。** virtio-pci 还没有 `kick_fd()`（同上一片），`vhost_dev_init` 在没有 ioeventfd 的 transport 上返回 `ENOTSUP`。
- **启动失败 guest 不知道。** 与 vhost-net 一样，只写 stderr，并收回环。
- **`--vsock` 的数值解析和 `--pt` 一样用 `strtoull`。** 它接受前导空格、`+`、八进制、十六进制写法；负数绕回后如果落在合法范围内也会被接受。范围检查不变。

## 验证

- host 测试：`virtio_vhost_test` 276 个断言（net 加 vsock），`virtio_net_test` 257 个。
- 变异：vsock 13 个、vhost 公共层 12 个，全部被杀死。第一轮有一个 notify 上界的变异（`q < 3`）存活：它会把 event 队列的 notify 写进 call eventfd。补了一条断言后被杀死。另外两个变异第一轮只死于编译错误，换成能编译的写法后也被杀死。
- `vsock_echo` 在本机 vsock loopback（CID 1）上验证过：64 KiB 和 1 MB 回显无误；先发后听（发送端早 1 秒）重试成功；端口无人监听时报 `connect: Connection reset by peer`。
- 独立审查：PASS with minors。已修 fd 预算、listener 竞争、发送端忙等、NIC 停止顺序断言；`--vsock` 解析一条按 `--pt` 的惯例保留。
- 门禁 @`c7c66654` 全过：host-test、test、test-linux、test-x86（svm）、vmx、rk3588 build，均 rc=0。Linux gate 输出：“ping 3/3 both ways over vhost-net (DM moved 0 frames, read 0 kicks, raised 13 interrupts); 64 KiB echoed each way over vhost-vsock, CID 3 <-> 2 (DM: 1 event-queue kicks, 16 interrupts)”。DM 唯一读到的那次 kick 来自 event 队列：guest 放缓冲时发出，符合设计。

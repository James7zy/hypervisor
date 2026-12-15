# virtio-net 的通知走 ioeventfd / irqfd：切片报告

> 日期：2026-12-14。DM-023 vhost 后端接入（Jira HV-69）的第一片。
> 本票的开工条件是“用户态 virtio-net 性能不够”，要先测量；这一片先测量，再做 vhost 的前置：把 kick 和 call 接到 HSM 的 ioeventfd 和 irqfd 上。

> **更正（同日）**：本报告的 RTT 结论被[同一时段对照测量](2026-12-14-virtio-net-rtt.md)取代：最小 RTT 的“回退”大部分是本机负载漂移，eventfd 路径的真实代价是平均约 0.2–0.5 ms。

## 改了什么

改之前，只有 virtio-rnd 接了 HSM 的 ioeventfd / irqfd（`w.eventfds = 1`）。virtio-net 的每次 QueueNotify 都以 io_req 送到 DM，每次完成都靠一次 `SET_IRQLINE` hypercall 发中断。

| commit | 内容 |
|---|---|
| `c19cdaa9` | DM：virtio-net 与 rng 走同一条路径：每个队列一个按队列号 datamatch 的 ioeventfd（RX 是 0，TX 是 1），线 99 一个 irqfd。`virtio_mmio_eventfd_counts` 按 virtio 设备 ID 计数，DM 退出时 net 和 rng 各打一行 notify 计数。DM 主循环的事件源上限从 4 改为 8，因为挂全设备的 VM2 要 6 个（tap、3 个队列 ioeventfd、evdev、GPIO chip）。 |
| `7d0ed3b5` | 测试：host 测试检查计数按设备 ID 分开；Linux gate 检查 VM2 网卡的 QueueNotify 没有以 io_req 到 DM、kick 来自两个队列的 ioeventfd、中断经线 99 的 irqfd 发出，且 HSM 处理总数 = DM 的 io_req + HSM 发出的全部 ioeventfd 信号。initramfs 只换了 `/hyper-dm`，钉住值从 2b31ca0a 改为 77bbd11a。 |

RX 重新挂回仍然无竞争。guest 先写 `avail->idx`，再写 QueueNotify；eventfd 在被 `mmio_kick` 读走之前一直可读；DM 是单线程的电平触发 poll 循环。所以 `receive()` 看到环空而停掉 tap 时，补缓冲的那次 kick 只有两种情况：要么还没被处理，之后会重新打开 tap；要么已经被读走，那么环检查已经能看到新缓冲。这个推理成立的前提不变：设备不置 `NO_NOTIFY`，也不提供 `EVENT_IDX`。（2026-12-15 起提供 `EVENT_IDX`，改由 `vq_has_descs` 写 avail_event 后再看一次环保证，见[环特性报告](2026-12-15-virtio-ring-features.md)。）

## 测量

方法：
- 驱动：`hv-artifacts/vnet-bench/bench.py`（仓库外），复用 gate 的 `Qemu` 类。镜像与 `make test-linux` 相同，VM2 只挂 `--vnet tap0`，vCPU 绑在 pCPU 3、2 上。
- 吞吐：两端都起 busybox `httpd`，另一端用 `wget` 取一个 16 MB 的文件，按 `/proc/uptime` 计时，三次取最快。
- RTT：`ping -c 20`。
- 对照：VM2 自己的 lo。
- 基线的 `/hyper-dm` 就是 develop 上 `make dm` 的产物，与原钉住镜像里的逐字节相同（62d0da75）。

环境：QEMU 9.2.4 TCG，主机 i5-13400，主机上同时有其他负载。

| | 基线第 1 次 | 基线第 2 次 | eventfd 第 1 次 | eventfd 第 2 次 |
|---|---|---|---|---|
| VM0→VM2（VM2 收）MB/s | 2.64 | 8.94 | 12.21 | 12.60 |
| VM2→VM0（VM2 发）MB/s | 5.99 | 8.25 | 7.31 | 8.51 |
| VM2→VM0 RTT 平均 ms | 4.59 | 4.46 | 5.64 | 5.43 |
| VM2 lo 吞吐 MB/s / RTT ms | 267 / 0.33 | 267 / 0.29 | 229 / 0.34 | 267 / 0.34 |
| 全程 io_req | 37 410 | 37 184 | 6 649 | 6 639 |

读法：
- 稳定的结论有三条：
  - io_req 少了 82%。剩下的是 virtio 寄存器、中断确认等其他访问，没有逐类拆分。
  - 收方向至少快 1.4 倍。基线的收方向波动很大（2.6 到 8.9），eventfd 版稳定在 12 MB/s 以上。
  - 发方向基本不变。
- 平均 RTT 两次都慢了约 1 ms。单个包往返要多经过 eventfd 唤醒 DM，再走 irqfd 注入，比原来阻塞在 io_req 上让 DM 直接处理多一跳。吞吐上的收益来自 kick 合并：TX 一次读 eventfd 可以排空多帧。
- virtio-net 与 lo 相比仍差一个数量级以上。发方向不受通知路径影响，说明瓶颈在逐帧处理：没有 GSO / checksum offload，每帧最多 1518 字节，DM 每帧一次 `writev` 或 `read` 加一次拷贝。

## 对 vhost 的决定

暂不做 vhost-net，本票退回 To Do。原因：
1. TCG 上的数字不能代表真机。真机上用户态 virtio-net 够不够快，要有吞吐或时延目标才能判断，目前没有这样的目标。
2. 即使要提速，下一步也该先做 offload 和 mergeable buffers（GSO/TSO、`VIRTIO_NET_F_CSUM`）。发方向的瓶颈在逐帧处理，vhost 只是把同样的逐帧处理搬进内核。
3. vhost 的前置已经就位：kick 和 call 已经走 ioeventfd 和 irqfd。有目标时，可以直接把这两个 fd 交给 vhost-net。

## 验证

- `make host-test` rc=0（`virtio_mmio` 169 项、`dm` 55 项）。
- 7d0ed3b5 上运行 gates.sh（本机），全部 rc=0：
  - `make test`：ALL PASS；pause-fault 那一轮是有意的受控红；
  - `make test-linux`：Linux XVM PASS，日志为 “vm2 net notify io_req 0 ioeventfd 9 irqfd 16, HSM signalled 1+8, injected 16”、“hsm 2302 = io_req 2163 + 130 + 9”；
  - x86 SVM、x86 VMX、RK3588 构建。
- 关卡②：第一轮 REJECT。blocker 是事件源上限 4 不够：gate 的 VM2 起不来，`input: No space left on device`。只挂 `--vnet` 的测量驱动发现不了这个问题，这是本片的教训。另有误提交的 `.pyc`、测试里的裸数字。三处修正后重跑了门禁。

## 已知缺口

- 测量只在 TCG 上做过，没有真机数字。RK3588 板上的 Linux VM 没有 DM 拉起的 VM2，不能直接对比。
- RTT 多出约 1 ms 的原因没有拆分测量：不知道是 DM 唤醒慢，还是 irqfd 注入慢。

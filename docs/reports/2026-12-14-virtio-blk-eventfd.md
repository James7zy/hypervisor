# virtio-blk 改走 eventfd：切片报告

> 日期：2026-12-14。DM-023（Jira HV-69）的一片，决定记在 HV-69 评论 10623。
> vhost-net 这一轮不做：vhost 需要 `CONFIG_VHOST_TASK=y` 编进 Service VM 内核，编成外部模块时 modpost 报 `vhost_task_*` 未定义，只能换 Image。

## 为什么

virtio-blk 在 DM 的单线程里同步读写文件。走 io_req 时，guest 写 QueueNotify 的那次 MMIO 要等 DM 做完 `preadv` / `pwritev` / `fdatasync` 才完成，这段时间 vCPU 一直停着。`virtio_block.c` 的 `ponytail:` 注释记的就是这件事。

net 和 rng 已经在走 HSM 的 ioeventfd / irqfd，blk 接上同一条路就行。

## 改了什么

| commit | 内容 |
|---|---|
| `70828554` | DM：arm64（`GUEST_VIRTIO_BASE`）上 `--vblk` 也设 `w.eventfds = 1`，退出时打一行 `blk notify`；更新 fd 源的注释和 `ponytail:` 注释。 |
| `b025b2b9` | 测试：Linux gate 断言新的那一行（DM 行数 17 → 18，后面的下标顺移）、HSM 那边 0xb000250 的 ioeventfd 和 98 号线的 irqfd，以及 `hsm == io_req + 内核完成的` 这个等式里加上 blk 的那份；soak 测试结尾的同一个等式也加上。initramfs 只换了 `/hyper-dm`，钉住值 ffb43a6e → 55e39c12。 |

x86 不变。它的 virtio-pci eventfd 计数不按设备分开，blk 一开就会和 rng 的计数混在一起。

## 语义

- **QueueNotify 在 HSM 里就完成了，vCPU 马上继续。** DM 稍后从 eventfd 醒来，处理队列，做完文件 I/O，先置 ISR，再写 irqfd 打中断。这个顺序在 `core/virtio.c` 的同一个线程里完成。
- **reset 不会和进行中的请求竞争。** DM 仍然是单线程，reset 本身也是一个 io_req，由同一个线程按顺序处理。reset 时还留在 eventfd 里的 kick，会落到已经关闭的队列上，`queue_notify` 会检查 DRIVER_OK 和 `enabled`。
- **FLUSH 的语义不变。** `fdatasync` 做完之后，才写状态字节和 used ring。
- **fd 预算**：
  - DM：设备全开时用 7 个 fd 源，上限 8（tap，blk 1，net 2，rng 1，evdev，GPIO）；
  - HSM：每个 VM 用 4 / 8 个 ioeventfd、3 / 8 个 irqfd。

## 测量

在 D 上一个 gate 槽里交替跑：改之前、改之后、改之前、改之后。

- 每次测量：VM2 带 `--vblk /vm2/disk.img`（8 MB）；每次读写前先清 page cache，三次取最快。
  - 读：`dd if=/dev/vda bs=64k`；
  - 写：`dd of=/dev/vda bs=64k conv=fsync`。
- 工具：`hv-artifacts/vnet-bench/` 的 `BLK=1` 模式。

| | 改之前（两次） | 改之后（两次） |
|---|---|---|
| 读 MB/s | 50.0 / 47.1 | 72.7 / 72.7 |
| 写（含 fsync）MB/s | 40.0 / 47.1 | 114.3 / 72.7 |
| blk notify | — | io_req 0，ioeventfd 914 / 922，irqfd 252 / 260 |

读快了约 50%，写快了 1.5–2.5 倍。每次测量只有 0.07–0.20 s，`/proc/uptime` 的分辨率是 10 ms，所以每个数有约 ±10% 的误差；但四次交替测量的方向是一致的。

## 验证

- `make host-test` rc=0。
- soak 的 `--self-test` PASS。在 D 上跑了 240 s 的 `make test-soak`，用的是修正后的测试：SOAK PASS，241 s，io_req 63 716；blk notify 的 ioeventfd 16 024、irqfd 13 368。
- gates.sh 在 61be03a5 上全部 rc=0：host-test、`make test`、`make test-linux`、x86 SVM、x86 VMX、RK3588 构建。QEMU 场景在 D 上跑。
  - test-linux 里：VM2 的 vblk 写 ext2、重启后数据还在；“vm2 blk notify io_req 0 ioeventfd 134 irqfd 128, HSM signalled 134, injected 128”；“hsm 2298 = io_req 2021 + 130 + 13 + 134”。
  - 之后测试提交只改了 soak 测试，它不在这几道门禁里，所以合入的哈希是 b025b2b9。
- 关卡②：第一轮 changes requested，1 个 major：soak 测试结尾的 io_req 等式没有算 blk。已修，并补进测试提交。其余项都核对过：
  - DM 行的下标；
  - `--launch-test` 那组 DM 行（不带 vblk，不受影响）；
  - x86 没有动；
  - 语义；
  - fd 上限。

## 已知缺口

- DM 仍然在单线程里做同步文件 I/O。慢存储上，一个请求会挡住其他设备的处理，换成 block_if 那样的 worker 才能解决。
- x86 仍走 io_req。
- DM 的 fd 源只剩 1 个空位，再加一个走 eventfd 的设备就得调大上限。

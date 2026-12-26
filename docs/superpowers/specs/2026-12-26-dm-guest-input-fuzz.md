# DM：不可信 Guest 输入的随机测试

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

用户态 DM（`hyper-dm`）在 Service VM 里直接处理后加载 VM 给的数据：virtqueue 描述符与环、各设备请求、配置空间与 BAR 访问、
xHCI 的 TRB / 上下文。后加载 VM 不可信，DM 崩溃或越界写等于它影响到 Service VM。现有 host 测试是定向用例（已带 ASan / UBSan），
没有随机输入。

## 范围

1. 用 host 构建（同一份 DM 源码，ASan + UBSan）对下列入口做固定种子的随机测试：virtqueue 解析（`virtio_vq.c`）、
   virtio-mmio / virtio-pci 传输层寄存器、各 virtio 后端的请求处理、PCI 核心（配置空间、BAR）、xHCI 与 USB 模型、
   vRTC / PL031 / ivshmem 等小设备。
2. Guest 内存内容（环、描述符、请求头、TRB）由生成器写入：以合法结构为主，混入边界值、环、重叠、越界地址，
   并在处理过程中改写（TOCTOU：DM 两次读同一字段）。
3. 期望：无越界、无未定义行为、无死循环（每次通知的处理量有上限）、无无界内存分配；坏输入只影响该设备（NEEDS_RESET 或丢弃），复位后可恢复。
4. 短版进 `make host-test`（几秒），长版手动，在 D 上跑，不占用本机。
5. 小缺陷本片修；大的记为已知缺口，另开一片。

不做：覆盖率引导的 fuzz 框架（libFuzzer、AFL）——host 工具链用 gcc，固定种子生成器足够且可复现；DM 的命令行与配置文件（可信输入）；
真实的 vhost / TAP / libusb 后端（用现有替身）。

## 验证

host 测试；修了 DM 代码才需要换镜像、跑 Linux 门禁与 RK3588 回归。

## 发现与决定（2026-12-26）

| 编号 | 严重度 | 问题 | 决定 |
|---|---|---|---|
| F1 | 高 | virtio-mmio：`QUEUE_READY 0` 之后环指针仍在，再写更大的 `QUEUE_NUM`，异步完成（blk、gpio）就按新大小越界写 DM 内存 | 关队列后设备不再碰这个环；环指针与大小同时生效、同时作废；归还描述符的公共函数对已关闭的队列什么都不做 |
| F2 | 中 | eventq 持有缓冲时重新使能失败，`used` 为空，DM 崩溃 | 同上，在公共函数处修 |
| F3 | 中 | 各后端 `while (vq_has_descs)` 没有上限，Guest 能让 DM 主循环永远不返回 | 每次处理最多一个环的量；还有剩余就安排主循环再次处理，不丢通知，期间其它事件与 SIGTERM 能得到响应 |
| F4 | 低 | 接受不对齐的环地址 | 使能时按 virtio 规范检查对齐，不合格与地址越界同样处理 |
| ERST | 低 | xHCI 对 ERST 项先检查后再读一次 | 只读一次到局部变量 |
| F5 | 低 | 修复后的长跑发现：间接表不对齐时，按结构体读描述符是未定义行为（UBSan，`virtio_vq.c:80`）；virtio 不要求间接表对齐 | 用 memcpy 读进副本，加编译器屏障，保证仍是一次取 |
| F6 | 中 | 评审发现：virtio-rnd 的一条链可以要 16 个描述符、每个最多 4 GiB，在主循环线程上读，一次通知 64 条：可达数分钟 | 每条链最多填 4 KiB（Linux 要 32–128 字节；virtio 1.x 5.4.6.2 允许设备少用） |

已知缺口：USB 直通的同步控制传输最长能阻塞主循环约 34 分钟（取决于设备），需要改成异步，另开一片。

DM 改动要换门禁镜像（ARM 与 x86 两套 initramfs），并跑 Linux 门禁与 RK3588 回归。

## 入口地图

路径相对 `devicemodel/`。

| 入口 | 位置 | 已有覆盖 | 随机测试 |
|---|---|---|---|
| virtio-mmio 寄存器 | `hw/virtio_mmio.c` `mmio_access` → `reg_write` / `reg_read` | `virtio_mmio_test` | 覆盖 |
| 队列使能 | `core/virtio.c` `virtio_vq_enable` | `virtio_test` | 覆盖 |
| 解析链、交还链 | `core/virtio_vq.c` `vq_parsechain`、`vq_relchain`、`vq_endchains` | `virtio_test` | 覆盖 |
| 后端 qnotify | rnd、console、blk、gpio、i2c、input、net | 各后端测试 | 覆盖 |
| 后端异步完成 | blk worker、net 收包、input 事件、gpio 边沿 | blk、gpio 测试 | 覆盖 |
| 后端配置空间 | blk、net、console、input、gpio | 各后端测试 | 覆盖 |
| PL031、CMOS RTC | `hw/pl031.c`、`hw/vrtc.c` | `pl031_test`、`vrtc_test` | 覆盖 |
| virtio-pci 传输 | `hw/virtio_pci.c` | `virtio_pci_test` | 不覆盖：x86 的传输，核心与后端相同，没有关队列 |
| vsock、vhost-net | `hw/virtio_vsock.c`、`hw/vhost.c` | `virtio_vhost_test` | 不覆盖：环交给内核 vhost，DM 只转地址 |
| xHCI / USB | `hw/xhci.c`、`usb_tablet.c`、`usb_pt.c` | `xhci_test`（4006 行） | 不覆盖：TRB 格式要单独的生成器；评审过 |
| PCI 核心、ivshmem | `core/pci_core.c`、`hw/ivshmem.c` | `pci_core_test`、`ivshmem_test` | 不覆盖：寄存器面小，评审没有发现 |

## 随机测试怎么做

- 新测试是 `tests/host/dm_fuzz_test.c`，产物 `build/host/dm_fuzz_test`，进 `make host-test`。
- 一个进程里像 DM 那样挂 7 个 virtio-mmio 设备（rnd、console、blk、gpio、i2c、input、net），外加 PL031 和 CMOS RTC。用的是同一份 DM 源码，开 ASan 和 UBSan。
- 生成器扮演 guest，用固定种子的 xorshift。每步做下面一种：
  - 写寄存器：多数按驱动的顺序；也有边界尺寸和地址、READY 0、随机状态和特性、任意宽度的配置访问。
  - 发链：每个设备一个形状生成器，约 1/3 被改坏。改坏的方式有：长度取边界值、方向翻转、删段、40 段、间接表（长度坏、嵌套、next 越界）、回到链头的环、越过环的 next、地址落在 RAM 末尾或之外。
  - 主机事件：blk 完成、tap 收包、evdev 事件、gpio 边沿。
  - RTC 访问。
- 假实现的钩子扮演“另一个 vCPU”。DM 调用 `paddr_guest2host`、中断、gpio/i2c ioctl 时，钩子按概率做以下改动：
  - 改刚映射的描述符：长度变大，或地址挪走；
  - 乱写刚映射的缓冲；
  - 改 used idx，或改别的描述符；
  - 补链。“风暴”模式下无限补链。
- 判定：
  - ASan 和 UBSan 不得报错。
  - guest RAM 在堆上，末尾有红区。DM 运行时，环区除“使能时映射的环”和“最近 64 次 `paddr_guest2host` 的结果”外都被 poison。
  - 一次访问最多调用 `paddr_guest2host` WORK_MAX（1 << 17）次。
  - 每步有 10 s 看门狗。
  - 每 4096 步把每个设备复位一次，然后发一个已知正确的请求，它必须被正确服务。
- blk worker 用 `--wrap=pthread_cond_broadcast` 计数。生成器等 worker 空闲后才改 poison，所以同一种子得到同一结果。
- 不检查无界分配：评审确认这些后端没有 malloc。

## 复现

```sh
make host-test                       # 短版：种子 0x5eed0001，20 万步
DMFUZZ_SEED=n DMFUZZ_STEPS=n build/host/dm_fuzz_test
```

- `DMFUZZ_SKIP` 屏蔽已知发现会反复命中的输入类：1 风暴，2 关队列，4 不对齐，8 avail/used 重叠。
- `DMFUZZ_LOG` 保留 DM 自己的输出。
- 失败行是 `dmfuzz: seed … step … at <事件> <设备>`。同一种子在本机和 D 上命中同一步，例如 seed 0xbb8 step 18797。

## 结果

### 修复前（RED，基于 864f7313）

在 D 上跑了 75 个种子，共 4.64 亿步，用的是普通进程（`nice -n 19`）：

| DMFUZZ_SKIP | 放开的输入类 | 种子 | 结果 |
|---|---|---|---|
| 15 | 无 | 30 × 1000 万步 | 30 PASS |
| 7 | avail/used 重叠 | 15 × 1000 万步 | 15 PASS |
| 13 | 关队列加改尺寸 | 15 | 15 FAIL：14 个 blk 越界（F1），1 个 gpio 空指针（F2），在 18797–1539503 步之内 |
| 14 | 风暴补链 | 15 | 15 FAIL，超出 work 上限（F3b）：input 7、rnd 4、console 2、gpio 1、net TX 1 |

- F3 由本机 seed 0x2 和定向 RED 证实。
- F4 由默认种子以及 seed 1–4 在 4000 步内命中。
- 定向 RED 在修复前都失败。

### 修复后（D）

- 在树 46767bc8 上跑了 12 个种子（6000..6011），每个 1000 万步，共 1.2 亿步，全部 PASS。`DMFUZZ_SKIP` 不设，即所有输入类都放开。日志是 `green/rv/long-seeds-D.log`，开头一行记着这些设置。
- 修订之前的一版修复上跑过 48 个种子（5000..5047），每个 1000 万步，全部 PASS。本机另跑了 10 个种子，每个 200 万步，不设 `DMFUZZ_SKIP`，也全部 PASS。
- 修复后的第一轮长跑有 3 个种子失败：
  - seed 5005、5042：测试自己在 blk worker 运行时改了 poison，改为先等 worker；
  - seed 5008：就是 F5。

  这一对应关系按日志的时间先后和提交信息推断。
- `virtio_block_test` 用 TSan 构建跑了 5 次，都 PASS，没有报告（`green/rv/tsan-*.txt`）。

### 构建与门禁

- 修复后，`make host-test` 在三个提交上分别跑过，都通过；三项静态检查，以及 arm64 和 x86 的 DM 与 hypervisor 构建也都通过（`green/rv/`）。
- 独立评审：PASS，评审意见已并入（F6、blk 的停队列、vhost 重启、读描述符的屏障、serve-again 源在初始化时加入）。
- 门禁镜像只换 `hyper-dm`：arm64 initramfs `7b2e8d4f` → `ab2f6814`，x86 `e9a9564e` → `758eadd0`。hypervisor 与 dtb 二进制不变。
- 装着新 DM，在 D 上全部通过：`make test-linux` ×2、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`。
- 新旧 DM 交替启动各 5 次的吞吐中位数：blk 读 92.1 → 90.9 MB/s，blk 写 160.5 → 157.6 MB/s，net 收 38.9 → 49.1 MB/s，net 发 36.0 → 36.5 MB/s，
  rnd 41.5 → 40.8 KB/s。同一个 DM 各次之间就相差 7–50%，看不出损失，也不能据此说有提升。
- RK3588（1 次上电）：Linux 回归通过，VM2 用新 DM 启动，内存回收与 PMU 采样正常。

## 修复的实现

**一、关队列不碰环**（b609b9bc：F1、F2、F4、F5、ERST）

- 环指针只在队列使能期间有效。QueueReady 0 时调用 `virtio_vq_disable()`，顺序是：
  1. 后端的新钩子 `qstop` 放下从这个队列取走的东西；
  2. 环指针清空。

  此后 `vq_relchain()` 和 `vq_endchains()` 对这个队列什么都不做。
- 各后端的 `qstop`：
  - blk：收回 worker 还没开始的请求，~~只等正在执行的那一个~~，丢弃已完成的结果。停队列和复位都这样处理。2026-12-26 补：不再等正在执行的那一个，换代后立即返回，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)。
  - gpio：丢弃持有的 eventq 缓冲。
  - virtio-net 和 virtio-vsock（vhost）：从 vhost 收回两个环。驱动重新使能队列并写 status 后，vhost 再启动。
- 使能时按 virtio 1.x 2.7 检查环的对齐（desc 16、avail 2、used 4 字节）。不合格时与地址越界同样处理，QueueReady 读 0。
- 描述符用 memcpy 读进副本，并加编译器屏障，所以仍是一次取，间接表也可以任意对齐。
- xHCI 的 ERST 项只读一次，检查和使用的都是这份副本。去掉的表地址检查原本就是死代码，因为写寄存器时那些位已经清掉了。
- virtio-pci 只能通过复位来停队列，它和 mmio 共用核心的检查。

**二、每轮最多一个环的量**（f4207d5a：F3、F3b、F6）

- 一个队列自上次见空以来已经交出 qsize 条链时，`vq_has_descs()` 返回“没有了”。驱动在外的链最多 qsize 条，所以不边服务边补链的驱动碰不到这个上限。
- 碰到上限的队列挂进一张表。一个 eventfd 让主循环在下一轮回来处理它，排在其它源、欠着的 io_req 和信号之后，处理方式和收到 notify 时一样。
- 这个 eventfd 在 DM 启动时、任何设备之前就加入事件源。事件源表满时，启动直接失败，而不是在 EVENT_IDX 下留着一个没人服务的队列。事件源上限从 19 改为 20。
- virtio-rnd 每条链最多填 4 KiB。

## guest 看到的变化

- 写 QueueReady 0 并读回 0 之后，环和缓冲都归驱动所有：
  - 在途的 blk 请求和持有的 gpio 缓冲不再被应答。
  - vhost 设备停止服务这个队列，直到驱动重新使能它并写 status。
- 环地址不对齐时，QueueReady 读 0，这个队列不可用。
- 一次通知最多服务一个环的量，其余在主循环的下一轮服务。guest 看到的只是延迟，链不会丢。
- virtio-rnd 每条链最多给 4 KiB，used 长度如实反映给了多少。
- Linux 按对齐分配环。它只在复位之后或 probe 失败时写 QueueReady 0，所以行为不变。这一点出自评审者对 Linux 源码的阅读，所引源码凭记忆，未逐行核对；由 Linux 门禁确认。

## 栽入缺陷

在 scratch 副本里栽入（不提交）。用 `DMFUZZ_SKIP=15`，种子 1–6，每个 20 万步：

| 栽入 | 改动 | 命中 |
|---|---|---|
| 越界 | `_vq_record` 只映射 1 字节，iov 仍按 guest 给的长度 | 6/6，step 28–4253，ASan heap-buffer-overflow |
| 链环 | 长度为 0 且带 NEXT 的描述符跳过、不计数 | 3/6，step 63211 / 86091 / 196350，看门狗 |
| 双取 | 映射用第一次读到的长度，iov 用第二次读到的长度 | 6/6，step 2384–34885，ASan heap-buffer-overflow |

“双取”只有在钩子在两次读之间改了长度时才会出错。这说明“另一个 vCPU”的钩子是必要的。

## 已知缺口

1. **仍会阻塞主循环的同步操作**
   - ~~USB 直通的同步控制传输：最多约 34 分钟，取决于设备。~~ 2026-12-26 补：已改为异步 URB；剩下的 `SET_INTERFACE` / `CLEAR_HALT` 每轮至多一次、一次至多 5 s，见 [控制传输异步化](2026-12-26-dm-usb-control-async.md)。
   - ~~virtio-i2c：总线慢时阻塞。~~
   - ~~blk：停队列或复位时要等正在执行的那个请求，后端文件卡住时主循环也跟着卡住。~~

   这些都要改成异步，另开一片（2026-12-26 补：i2c 与 blk 两项仍开着）。2026-12-26 补：i2c 与 blk 两项已关：i2c 在自己的 worker 里执行，blk 的复位、停队列不再等后端，两者都经 bounce buffer 与代际保证复位后旧请求不碰 guest 内存，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)。仍在主循环上同步、但有上限的是 gpio 的 ioctl（约 1 s）和 usb_pt 的控制传输与端口复位，见该片的已知缺口。
2. **每轮上限按链计数，不按字节计数。** 一条链本身的工作量由各后端自己限制（例如 rnd 的 4 KiB）。
3. **ivshmem 的 BAR2 地址**：不按 PCI 窗口裁剪，直接交给 HSM 映射。hypervisor 对“在已有映射上再做一次 MAP”怎样处理，没有验证。2026-12-26 补：已查清，guest 选的 BAR2 地址在每一层都被拒。落在已有映射上时，HSM 先以 EBUSY 拒绝（与记录重叠，此时还没 pin）；hypervisor 的 `s2_map` 遇到已有表项返回 EINVAL，并且全有或全无。窗口外由窗口检查拒，超出 IPA 的有上限兜底。失败时 BAR2 不映射，访问陷入 DM。见 [HSM 映射记账](2026-12-26-hsm-map-bookkeeping.md)。
4. **没有随机覆盖的部分**
   - ~~virtio-pci、vsock/vhost、xHCI/USB、ivshmem 和 PCI 核心：原因见入口地图。~~ 2026-12-26 补：除 vsock/vhost 外已有随机测试，见 [PCI 侧](2026-12-26-dm-pci-input-fuzz.md)。
   - blk 请求头的 TOCTOU：请求头在 worker 线程里解析，而钩子只在主线程上，所以没有覆盖。评审确认请求头只取一次。2026-12-26 补：请求头已改在主循环上拷贝，worker 只看副本（[主循环不等慢后端](2026-12-26-dm-loop-stall.md)）；随机测试仍未对它单独设钩子。

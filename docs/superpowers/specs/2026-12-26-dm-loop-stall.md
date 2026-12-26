# DM 主循环不等慢后端：i2c 与 blk

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

DM 用一个主循环服务一个 VM 的全部设备：控制台、网络、转发的 MMIO、复位和关机。主循环停住，Guest 所有访问 DM 设备的 vCPU 都跟着停。
[DM 不可信输入随机测试](2026-12-26-dm-guest-input-fuzz.md)的已知缺口 1 还剩两处：

- **virtio-i2c**：`I2C_RDWR` 在主循环里同步执行。总线慢或从设备拉住时钟时，每个请求都可能等到适配器超时，Guest 可以排满 64 个。
- **virtio-blk**：请求在工作线程里跑，但停队列或复位时主循环要等正在执行的那个请求。后端文件卡住（坏盘、网络文件系统）时，主循环一直停住，VM 连复位和关机都做不了。

## 方案（RED 核实后定稿）

- i2c：请求交给工作线程，主循环只收结果；请求顺序与 FAIL_NEXT 的语义不变。复用 blk 工作线程的已有形状，不引入通用框架。
- blk 与 i2c 的停队列 / 复位：不能在主循环里无限等。约束：**复位完成后，旧请求不得再写 Guest 内存**。
  开工时有两个候选：复位状态保持“进行中”，或让 I/O 先落到 DM 自己的缓冲区。RED 核实 Linux 驱动的行为后选了后者，理由见下文“Linux 在复位时怎么做”。
- DM 退出、VM 重启与销毁：有卡住的请求时怎么结束，写成明确的上限说明。

时间盒：RED 一轮、修复一轮、评审补充一轮。做不完的记成已知缺口。

## 验证

host 测试（可控的慢后端，不靠真实时间）；ARM Linux 门禁里做一次慢总线；RK3588 回归。DM 改动会换门禁镜像。
QEMU 门禁里做慢盘的想法放弃了：两种架构的 Service VM 内核都没有 dm-delay、NBD、FUSE（见“已知缺口”）。

## 主循环会在哪里等、等多久

依据 RED 的盘点（`rk3588-gates/dmstall/red/scope.md`，Linux 事实取自门禁内核 6.12.103 的源码）。

| # | 位置 | 上限 | 谁能触发 |
|---|---|---|---|
| S1 | i2c 的 notify 里逐个请求 `ioctl(I2C_RDWR)` | 每条消息受适配器超时约束（i2c-core 默认 1 s，rk3x 1000 ms，EAGAIN 时按 `retries` 重试）。健康的 100 kHz 总线上一次 8192 B 读约 0.74 s；一次 kick 可以挂约 21 个请求，约 15 s | Guest 在健康总线上合法地读一大块；从设备拉住 SCL 时每条消息约 1 s × 重试次数 |
| S2 | blk 的 `drain()`：复位与停队列都调用，等 worker 正在跑的那个请求 | 无上限：backing file 的 `preadv` / `pwritev` / `fdatasync` 不返回就一直等 | Guest 复位设备或写 `QUEUE_READY 0`；DM 的 `virtio_reset_all()`（退出路径 `launch_stop` 与 guest 复位） |
| S3 | blk 的“槽满”路径：`wait_idle()` 后在主循环上同步执行 | 同 S2 | 在途请求超过环的容量（驱动有缺陷） |

卡住期间停掉的东西：

- 所有转发的 MMIO（console、net、blk、rnd、input、gpio、usb），发出 notify 的 vCPU 一直卡在 io_req 上；
- guest 复位（lifeline），以及 DM 退出（SIGTERM 只在 `ppoll` 里生效）；
- S2 还会让 `launch_stop` 停在 `vm_destroy` 之前：VM 一直暂停，内存一直被 pin，`--reclaim` 被拒。

现在三处都不在主循环上等：i2c 的 I/O 移到自己的 worker；blk 的复位与停队列不再等；槽满时链留在环上。

## Linux 在复位时怎么做

| 传输 | 写复位之后 | 出处（6.12.103） |
|---|---|---|
| virtio-pci modern | 写 0，然后 `while (vp_modern_get_status(mdev)) msleep(1);`，没有上限 | `virtio_pci_modern.c` `vp_reset` |
| virtio-pci legacy | 只回读一次 | `virtio_pci_legacy.c` `vp_reset` |
| virtio-mmio | 只写 `STATUS` 为 0，不等、不回读 | `virtio_mmio.c` `vm_reset` |
| virtio-mmio 删队列 | 写 `QUEUE_READY 0`，接着 `WARN_ON(readl(QUEUE_READY))`，随后立即释放环 | `virtio_mmio.c` `vm_del_vq` |

另外几条：

- 6.12 的 virtio core 没有 shutdown 钩子，guest 重启时驱动不复位设备，由 DM 走 lifeline 的 GUEST_RESET 复位。
- virtio_blk 没有超时处理，挂住的请求在 guest 里永远等下去。
- i2c-virtio 用 `wait_for_completion_interruptible`，没有超时；收到信号就释放缓冲（guest 侧自己的隐患）。

**为什么“复位进行中”在 virtio-mmio 上不行**：这个办法要求 status 读非 0、直到旧请求结束，只有 PCI modern 的驱动会等。
arm64 的 DM 链接的是 virtio-mmio：驱动写完 0 就当复位完成；`QUEUE_READY` 必须立即读 0，否则 WARN，而且环已经被释放。
要在 mmio 上做，就得把写复位的那个 vCPU 的 io_req 挂起（dm.c 延迟完成，STOP 时处理 EBUSY），代价大，而且主循环之外的 vCPU 照样卡住。
所以选了另一条路：**后端线程不直接碰 guest 内存**，复位和停队列立即返回。

## 设计

模式：沿用 blk 已有的单 FIFO worker、`put` / `run` / `get` 槽位、经 eventfd 回到主循环的 `blk_complete`（Command 队列 + Half-Sync/Half-Async）。i2c 复用同一形状，不另造抽象。

- **bounce buffer**：每个 worker 一块私有缓冲区。blk 256 KiB（`VTBLK_CHUNK`），请求按块分段 I/O；i2c 8192 B（`VIRTIO_I2C_MAXLEN`），一次一条消息。
  文件或适配器只读写 bounce，worker 从不把 guest 地址交给系统调用。
- **锁与代际**：每个设备一个 `gen`。worker 在 bounce 与 guest 之间拷贝时（blk `guest_copy`、i2c `virtio_i2c_copy`）持设备锁，并且只在请求的 `gen` 等于设备的 `gen` 时拷贝。
  I/O 本身不持锁。
- **复位 / 停队列**：在锁下 `gen++` 后返回（blk 同时收回 worker 还没开始的槽：`put = run + busy`），最多等一次 memcpy。
  此后旧请求的数据、状态字节、used 环都碰不到 guest。i2c 的停队列以前没有处理函数，现在有了。
- **应答在主循环上**：状态字节由主循环在应答时写（以前 blk 由 worker 写），计数也在应答时累加；`gen` 不符的完成直接丢弃。
- **事件源**：i2c worker 的完成 eventfd 是主循环的又一个源。DM 接受的最满的 VM 要 21 个（`dm.c` 注释里逐项数过），所以 `DM_FD_SOURCES` 从 20 改成 21；超出的设备 init 失败，DM 在 VM 启动前报错退出。
  按 fold 作者的统计，arm64 最多 21、x86 最多 20，门禁里最满的 VM 用 13 个。
- **请求头**：blk 的请求头改在主循环上拷一份（以前在 worker 里读），worker 只看副本；i2c 的 `out_hdr` 本来就在主循环上检查。
- **槽满**：blk 的 64 个槽都被占着（旧代际的请求可能还占一个）时，链留在环上，`stalled` 置位，下次完成时再取。不再在主循环上同步执行。
- **i2c 的一次 job**：主循环一次从环上取走的链合成一个 job，worker 一次跑一个 job，保留顺序、拒绝地址和拒绝坏链的语义。
  job 在外时 kick 来的链留在环上，应答之后再取。
- **FAIL_NEXT 跨 job（`jfail`）**：一个 job 可能在一组请求的中间结束，因为 Linux 每加一个请求就发布一次，主循环可能只取到组的前半。所以：
  - job 结束时若有一个置了 FAIL_NEXT 的请求失败了，而且应答之前环上还有链，`jfail` 置位，下一个 job 的第一个请求直接失败；
  - 判断放在写应答之前：那时环上的链是驱动看到应答之前排的，属于同一个 transfer；
  - 环空时不带过去：Linux 等这个 transfer 应答后才排下一个，而只排进一部分的 transfer 以 FAIL_NEXT 结尾；
  - 复位、停队列清掉 `jfail`，过期（`gen` 不符）的 job 也不带。上游一直带，复位之后也带。

```mermaid
sequenceDiagram
    participant G as Guest 驱动
    participant L as DM 主循环
    participant W as blk worker
    participant F as backing file
    G->>L: kick（读请求）
    L->>L: 取链，拷请求头，记 gen=1
    L->>W: put++
    W->>F: preadv 到 bounce（卡住）
    G->>L: 写 STATUS 0（复位）
    L->>L: 持锁 gen=2，收回未开始的槽，返回
    L-->>G: STATUS 立即读 0
    Note over L: 主循环照常服务其他设备、复位、退出
    F-->>W: preadv 终于返回
    W->>W: guest_copy：持锁比较 gen，1≠2，不拷
    W->>L: eventfd 完成
    L->>L: blk_complete：gen 不符，丢弃，不写状态、不进 used 环
```

### 放弃的方案

| 方案 | 为什么不要 |
|---|---|
| 复位进行中（status 读非 0 直到旧请求结束） | 只有 PCI modern 的驱动会等；virtio-mmio 写完 0 就当完成，见上节 |
| 每个槽一块 bounce | 一个 worker 一次只跑一个请求，64 块里 63 块闲着；blk 要 16 MiB |
| worker 直接读写 guest 内存，复位时等它 | 就是原来的 S2，后端不返回主循环就停住 |
| 每个请求一个线程 | i2c 和 blk 都要 FIFO 顺序（flush 要排在之前的写后面） |
| `pthread_cancel` 或信号打断 | 卡在 D 状态的系统调用取消不了 |

### 被截断的写

- blk：被复位截断的写可能已经部分写进文件，跟断电一样；之后的块不再发出。每块在发出之前从 guest 拷进 bounce，拷贝时比较 `gen`，所以写进文件的总是提交时 guest 给的数据，复位后 guest 改写缓冲区也不影响。
- 读按整块进 guest：一块要么整块拷进去，要么一字节都不拷。
- i2c：job 在外时复位，正在适配器上的那条消息照样跑完；之后的消息发出前比较 `gen`，不再发。

### 线程卡在 D 状态时怎么退出

- 卡住的 worker 只占一个槽和它的文件（或适配器），不占主循环：DM 仍能复位、`vm_destroy`、清零并 unmap guest RAM，内存按正常流程还给 hypervisor（`launch_stop`）。
- 进程自己的退出仍要等这个线程：D 状态的线程要等系统调用返回才吃到退出的 SIGKILL，在那之前进程、它的 fd（包括 HSM 的）和内存都还在，但已经不含 guest 的页。
- 不会写到别的 VM：buffered I/O 经 copy_to_user 写 DM 自己的映射，worker 只写 bounce；guest 页只有在 HSM 的 DESTROY 成功 unpin 之后才会被回收。
- 这一条是上限说明，不是代码能消除的；进程退不出时 HSM 槽一直不还（`hsm_release` 只在 fd 关闭时调用）。

### 拷贝的代价

host 微基准（`green/bench/bench.c`，x86 host，256 MiB 文件在 page cache 里，单线程、锁无争用，三次取最好）：

| 大小 | 读：直接 / bounce | 写：直接 / bounce |
|---|---|---|
| 4 KiB | 0.58 / 0.60 µs（+4.5%） | 0.61 / 0.64 µs（+5.1%） |
| 128 KiB | 12.13 / 14.50 µs（+19.5%） | 12.07 / 14.43 µs（+19.6%） |
| 1 MiB | 107.19 / 129.44 µs（+20.8%） | 116.93 / 127.18 µs（+8.8%） |

文件在 page cache 里时 I/O 本身就是一次拷贝，所以 bounce 多出的那次拷贝最多让耗时翻倍左右，实测 +5% 到 +21%。
落到真盘上时 I/O 占大头，比例会更小（推断，未测）。

端到端（D，新旧 DM 交替启动 10 次，VM2 的磁盘在 VM0 内存里，全部命中 page cache，即最坏情况），中位数变化：

| 1 MiB | 直接读 | 直接写 | 缓冲读 | 缓冲写 |
|---|---|---|---|---|
| 新对旧 | +1.7% | −6.1% | −5.6% | −1.1% |

- 按前后两次启动配对，直接写每对都慢 3.4%–7.1%，缓冲读平均慢约 8.5%。接受：低于事先定的 15% 上限。
- **4 KiB 与 128 KiB 没有得到干净的结论**：D 上的启动分快慢两档，新旧 DM 都有。新 DM 5 次里 3 次落在慢档，旧 DM 2 次，所以中位数低 15% 和 26%；同一档内新旧相当。
- 没测 4 KiB 随机读写：VM2 的 busybox 没有能随机定位的工具。

## 测试

- **新测试 `dm_stall_test`**：i2c、blk、rnd 挂在同一个 virtio-mmio 总线上，适配器的 ioctl 和磁盘 I/O 接到同一个闸门上（`--wrap=ioctl,preadv,pwritev,fdatasync`），闸门可以把它们挡住。
  10 s 后安全网放开闸门，所以失败时报错而不是挂住。磁盘是 memfd，被闸门挡住的 `fdatasync` 返回 0；没有真实磁盘 I/O，只有挂住才会让等待超时。断言：
  - 一个 i2c 请求被挡住时不在主循环上执行，同时别的设备照常服务；顺序与 FAIL_NEXT 保持；
  - 请求被挡住时，复位、停队列或 `virtio_reset_all` 立即返回，status 和 `QUEUE_READY` 读 0；放开之后被挡的读什么都没写进 guest 内存；
  - 被挡的写按提交时的数据写进文件；
  - bounce 的边界：300 KiB 的读写被 256 KiB 的块切开时数据准确；两块的写在第一块复位，第二块不发出；请求头比 guest RAM 末尾短时不越界读；
  - i2c：复位让 job 的剩余部分停下；job 在外时的 kick 在它之后服务；停队列丢掉 job；只取到一部分的组，FAIL_NEXT 带进下一个 job；环空、复位、过期的 job 都不带；写消息的缓冲不回写。
- **已有测试改成新契约**：`virtio_block_test`、`virtio_i2c_test`（复位或停队列返回时请求仍在外面，第 65 条链等空槽、只应答一次），`dm_fuzz_test` 等每个 worker 的完成写（`--wrap=write`），`dm_test` 验 21 个源装得下、第 22 个被拒。这些测试的磁盘也换成 memfd，等待放宽到 10 s。
- **门禁步骤（ARM Linux）**：测试适配器 `i2c_regchip` 加了可写的 `delay_ms`，每条消息先等这么久。设成 5 s 并读回确认后，VM2 读一个芯片，读等在 DM 的 i2c worker 里，同时 VM2 的 hvc0 在 1–2 s 内回显；这次读本身至少 4 s（按整秒计），证明延迟确实生效。然后 VM2 带着一次慢读重启，DM 既不应答也不计数这次读（i2c 计数 `ok 7`）；最后把 `delay_ms` 设回 0 并读回确认。

## 结果

提交：`1647f8dd [device_virt][fix] dm: a slow i2c bus or disk no longer holds the loop`、`3c6c64bf [tests][test] devicemodel: a slow backend must not hold the loop`（在 e756db2a 上）。

- **RED**（`red/`）：`dm_stall FAIL (239 assertions)`，24 条 FAIL，约 14 s（每处都等当时 1 s 的安全网放开）。`make -i host-test` 其余 95 个 PASS。
- **修复提交**（`green/host-test-fix.log`）：`make host-test` 99 个全过（这一提交里还没有 dm_stall_test）；`dm PASS (76 assertions)`。
- **最终**（`green/host-test-test.log`）：`make host-test` 100 个全过；`dm_stall PASS (499 assertions)`、`virtio_block PASS (356 assertions)`（基线 352）、`virtio_i2c PASS (401 assertions)`（基线 410）。
- **重复**：在 D 上加载时（PSI cpu `some avg10` 最高约 46%）`virtio_block_test` 与 `dm_stall_test` 各 20 次，40/40 通过（`green/repeat-load-D.txt`）。`dm_fuzz` 的多种子重复（种子 1–8 各 20 万步、种子 9 两百万步）是评审前那一版跑的（`green/repeat.txt`）；最终版只跑了 host-test 里的默认种子。
- **TSan**：最终版三个测试各跑 3 次，0 个警告（`green/tsan-final.txt`）。正对照：去掉 `blk_complete` 里读 `blk.run` 那一对加锁，`virtio_block_test` 报 1 个 data race（`green/tsan/control.log`，`mutants.txt` 有记录）。
- **镜像**：DM 与 `i2c_regchip.ko` 换进门禁镜像，arm64 initramfs `4dd20996`，x86 initramfs `2dcd1fef`（`green/img/sha256.txt`）；DM 二进制 arm64 `0033811d`、x86 `c67f179d`（`green/dm-fold/`）。

### 变异（`green/mutants.txt`，40 个，在最终的代码树上）

编号：B1–B19（没有 B13）、I1–I22（没有 I12）、D1。38 个被抓到，2 个存活且是等价变异。

| 范围 | 变异 | 怎么被抓到 |
|---|---|---|
| blk 代际 | B1 `guest_copy` 不看代际；B2 应答旧代际；B3 drain 不换代；B19 槽不记代际 | 断言；B19 超时 |
| blk 复位 | B4 drain 不收回排队的槽；B5 drain 又等 worker（原来的卡顿） | B4 由 `virtio_block_test`；B5 两个测试都超时 |
| blk 分块 | B6 拷贝被拒仍写盘；B8 每块都读首偏移；B9 每次从第一段走 iovec；B18 块不受 bounce 大小限制 | 断言；B18 由 ASan |
| blk 应答与槽满 | B10 完成时不再取环；B11 槽满检测不到（复跑：第 65 条链改成读之后才抓到）；B12 槽满不标记；B14 不写状态；B15 不计数 | `virtio_block_test`，B14 两个都抓到 |
| blk 输入 | B16 主循环拷请求头不查方向和长度；B17 GET_ID 拷 20 字节进短缓冲 | ASan / UBSan |
| i2c 代际与停止 | I1 拷贝不看代际；I2 应答旧 job；I3 停止不换代；I4 停队列不停 job；I5 复位不停 job；I15 job 不记代际 | `dm_stall_test`；I15 超时 |
| i2c job | I6 job 在外时又取一个；I7 完成后不取环；I16 拷贝被拒仍发写；I17 `busy` 不清 | `dm_stall_test`；I17 超时 |
| i2c FAIL_NEXT | I8 像上游一样一直带；I18 不带进下一个 job；I19 环空也带；I20 复位不清；I21 过期 job 的带进新代际；I22 worker 不交回 | `dm_stall_test` |
| i2c 其他 | I9 不看缓冲方向（写缓冲被回写）；I10 读的 used 长度漏掉数据；I11 拒绝的链不计数；I13 坏链到达适配器 | I9 由 `dm_stall_test`，I10 两个都抓到，I11、I13 由 `virtio_i2c_test` |
| 事件源 | D1 源表改回 20 | `dm_test` |

- **存活 B7**：读块的拷贝被拒后照样继续。等价：请求已经过期，永远不会被应答。
- **存活 I14**：job 不按环大小封顶。等价：环代码一次最多取 qsize（≤ 64）条链。
- 第一轮的结果在 `green/mutants-round1.txt`，B13、I12 的编号在那一轮丢掉了。

### 门禁、上板与评审

- D，全部通过：`make test-linux` ×3、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`、`make test`。其中 soak 与 x86 DM 的 SVM 一次跑在合入前的上一版测试提交上，DM 二进制相同。hypervisor 不变。
- 慢总线一步三次都是：读被总线拖住 5 s，hvc0 在 1 s 内回显，VM2 带着慢读重启后恢复正常。
- RK3588（1 次上电）：Linux 回归通过。VM2 带 `--vblk`、`--vrnd`，在读负载下连续重启三次都恢复，磁盘错误 0、未处理的访问 0；这也补上了 hypercall 那一片没跑成的一步。板上没有慢盘或慢 i2c 的测试。
- 独立评审：第一轮 PASS，三个 Minor，都已并入；第二轮 PASS，只改了一处注释。

## 已知缺口

1. **gpio 和 usb_pt 仍在主循环上做同步调用，都有上限**：
   - `virtio_gpio.c` 的 GPIO_V2 GET / SET_VALUES ioctl：挂在 I2C / SPI 扩展芯片上（`can_sleep`）的 GPIO 受总线超时约束，约 1 s；
   - `usb_pt.c` 的 `SET_INTERFACE`、`CLEAR_HALT`：同步控制传输，USB core 超时约 5 s，每轮至多一次；
   - `usb_pt.c` 的 `USBDEVFS_RESET`：通常 0.1–0.15 s，设备不应答时最坏约一分钟（见 [USB 端口复位](2026-12-26-dm-usb-port-reset.md)）。RED 的盘点只按 5 s 的控制超时算了它。
2. **门禁里没有慢盘**：两种架构的 Service VM 内核都没有 dm-delay、NBD、FUSE、UBLK；blk 要求后端是普通文件，FIFO 也用不了。blk 的卡顿只在 host 测试里验证。
3. **卡住的 worker 挡住下一个 Guest 的同一设备**（读代码推断，未测）：
   - blk 只有一个 FIFO worker，旧请求卡在文件里时，复位后新 Guest 的磁盘请求排在它后面，一直等它返回。主循环和别的设备不受影响。
   - i2c 在旧 job 应答之前不取新链；旧 job 只剩正在适配器上的那条消息，受适配器超时约束。
4. **D 状态的线程让进程退不出**：见上文。guest 的内存已经还了，但进程、HSM fd 和槽一直留到系统调用返回。
5. x86 的 virtio-pci 路径没有单独写测试：同一后端，传输层的复位语义见“Linux 在复位时怎么做”。
6. **非 Linux 驱动的 FAIL_NEXT 组**：驱动在看到应答之后才排组的后半时，`jfail` 不带过去，后半照常执行。Linux 不这样排（见“设计”）；上游一直带，但会把复位前的失败带给新的 Guest。
7. 只有一个 worker：blk 吞吐受单线程限制，代码里的 `shortcut:` 写明了何时改成多 worker 加 flush 屏障。

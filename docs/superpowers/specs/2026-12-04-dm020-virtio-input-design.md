# DM-020：virtio-input 后端

**状态**：实现完成、自测通过，待关卡②（架构师）。
**Linear**：H-194（DM-020）。
**架构覆盖**：通用。后端经 `virtio_attach` 挂在各 arch 自己链接的传输上：arm64 是 virtio-mmio（gate 在这里），x86 是
virtio-pci（`make dm-x86` 编过；x86 的 Linux gate 没接，见"不做"）。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的记成已知缺口。
**风险**：R1（DM 用户态的虚拟设备；guest 内核配置只加模块）。不改 hypervisor 与 HSM。

## 现状（`git grep -n "virtio_input\|EVIOCG\|dm_add_fd\|DM_FD_SOURCES" devicemodel Makefile tests guest`、`grep INPUT guest/linux-6.12-qemu_virt.config` 核实）

- **没有任何 input 代码**：DM 里没有 `virtio_input`、没有 `EVIOCG*` 调用。后端的接法与 virtio-net / virtio-rnd 相同：填 `struct virtio_ops`、
  `struct virtio_base` 放第一个成员、`virtio_attach(base, id, where)`；`main.c` 的 `next_where` 按顺序发位置（arm64 是最低的空线，
  console、disk、NIC、熵源占 97–100，下一个是 101、`virtio_mmio@b000800`）。
- **DM 的 fd 源**（`core/dm.c`）：`DM_FD_SOURCES` 是 4，`dm_add_fd` 登记后默认关，设备用 `dm_enable_fd` 开关；回调在 `dm_run` 的
  单线程 `ppoll` 循环里跑。gate 的 DM 已占 2 个：virtio-net 的 tap、virtio-rnd 的 QueueNotify ioeventfd（H-190）。
- **H-190 的 eventfd 路径**（`virtio_where.eventfds`）：virtio-mmio 给每个队列登记一个 ioeventfd，**每个队列占一个 fd 源**，再加一个 irqfd。
- **ACRN 的 `virtio_input.c`**（`../acrn-hypervisor/devicemodel/hw/pci/virtio/virtio_input.c`，Intel，BSD-3-Clause）：两个队列各 64 项；
  config 在每次读时按 select/subsel 现查 `EVIOCGNAME/GID/GPROP/GBIT/GABS`（EV_BITS 只认 KEY/REL/ABS/MSC/SW/LED，位数按 `count / 8`
  截断，SW_CNT=17 丢一位）；serial 来自命令行 `-s n,virtio-input,/dev/input/eventX[,serial]`；打开时 `EVIOCGVERSION` 验明是 evdev、
  `EVIOCGRAB` 独占；evdev 在 mevent 线程里读、加锁，事件攒在一个 `realloc` 无上限增长的缓冲里，到 `SYN_REPORT` 一次投出，描述符不够就整包
  丢弃；statusq 只取一段、不看 flags、不看长度就 `memcpy` 8 字节，丢掉 `EV_MSC`（避免回环），其余全写回 evdev，used 长度写 8。
- **Linux 驱动**（`drivers/virtio/virtio_input.c`）：probe 时（DRIVER_OK 之前）逐项写 select、subsel（各 1 字节），读 size，再按字节读
  string / bitmap、按 4 字节读 abs；问 EV_REP 只看 size 非零；eventq 每个事件一个 8 字节可写缓冲，消费一个立刻补一个再 kick；statusq 只送
  `dev->event` 收到的事件（LED、SND 等）。
- **gate 内核**：`INPUT=y`，但 `INPUT_EVDEV`、`INPUT_MISC`（含 `INPUT_UINPUT`）、`VIRTIO_INPUT` 都没开（都可做模块）；`DEVTMPFS_MOUNT=y`，
  `/dev/input/eventN` 与 `/dev/uinput` 自动出现；`VT=y`（键盘 handler 会连上有按键的设备）。

## 决定

### D1 自写后端，结构照 ACRN，不 vendor

`devicemodel/hw/virtio_input.c`（BSD-3-Clause，本工程）。ACRN 的版本只有 config 的查表能留下来，线程、锁、mevent、无界缓冲、
整包丢弃和不校验描述符都要换掉，留下的不到三成，与 console / blk / net 同理自写；文件头写明参照了 ACRN 的哪些行为。

| ACRN | 本工程 | 原因 |
|---|---|---|
| 每次 config 读都现查 ioctl | select 或 subsel 被写时查一次，答案存在 `cfg` 里 | 一次 probe 几百次字节读不再各做一次 ioctl；读到的是同一份快照 |
| EV_BITS 认 KEY/REL/ABS/MSC/SW/LED，`count / 8` | 再加 EV_SND（Linux 会问），字节数向上取整 | SW_CNT 是 17，截断丢 `SW_MACHINE_COVER` |
| 不回答 EV_REP | 同（写进注释） | Service VM 的 input core 已经产生重复按键，guest 再开会重复两次 |
| ABS_INFO 只查设备有没有 EV_ABS | 查 subsel < ABS_CNT 且该轴的位已置 | subsel 是 guest 给的，`EVIOCGABS(≥64)` 会编码成别的 ioctl |
| mevent 线程读 evdev，攒包到 SYN，描述符不够整包丢 | DM 循环的 fd 源回调：每读一个事件放进一个缓冲；没缓冲时留住这一个事件、停看 evdev，等 eventq 的 notify | 单线程；不丢事件（剩下的留在 evdev 的内核缓冲，溢出时 evdev 自己报 `SYN_DROPPED`）；一次唤醒读到的事件一次中断 |
| eventq / statusq 不看 flags、长度 | 链里每段方向必须对（eventq 可写、statusq 只读），第一段 ≥ 8 字节；否则 used 0、不写、计 `refused`；`vq_getchain` 出错也计 | guest 不可信：不能写只读缓冲，不能读越过描述符 |
| statusq 除 EV_MSC 外全写回 evdev | 只写回 EV_LED、EV_SND；其余计 `refused` | guest 不能借 statusq 往 Service VM 的设备注入按键；EV_MSC 的回环理由照旧成立 |
| statusq 的 used 长度 8 | 0 | 设备没写缓冲（virtio 1.x 2.7.8） |
| 打开：`EVIOCGVERSION` + `EVIOCGRAB` | 同，失败就拒绝启动；非阻塞、`O_CLOEXEC` | 票面要求 Service VM 自己不再消费；DM 退出时关 fd 即放开 |

字节序：config 与事件都按 virtio 的小端写（`htole16/32`），两个 arch 上都是原值。

### D2 通知走 io_req，不开 eventfd

H-190 的 `eventfds` 是一行开关，但每个队列占一个 fd 源：本设备两个队列加 evdev 自己一个，gate 的 DM 合计 tap 1 + rnd 1 + evdev 1 + 2 = 5，
超过 `DM_FD_SOURCES`（4）。票面条件（"一行开关且 DM_FD_SOURCES 放得下"）不满足，所以走 io_req。输入的流量是每次按键几次 notify，
io_req 的往返不是瓶颈。**触发**：DM 的 fd 源表改成可增长（或别的设备也要 eventfd 而放不下）时，再给本设备开。

### D3 命令行与 gate

`--vinput EVDEV[,SERIAL]`（与 `--kernel` 一起；照 ACRN 的 `EVDEV[,serial]`），排在熵源之后：arm64 上是线 101、`virtio_mmio@b000800`、
`virtio4`。退出时多打一行 `dm: vmN input events E status S refused R`。x86 的 virtio-pci 类码表加一行 `VIRTIO_ID_INPUT → 0x098000`
（input / other，与 ACRN、QEMU 相同；原来落到 0xFF0000）。

### D4 guest 内核：只加模块，Image 不变

`guest/linux-6.12-qemu_virt.config` 加 `INPUT_EVDEV=m`、`INPUT_MISC=y`（菜单开关，下面只开 `INPUT_UINPUT=m`，`olddefconfig` 带出的其余
`INPUT_*` 都是 `is not set`）、`VIRTIO_INPUT=m`。在私有副本 `../linux-6.12.103-input`（从 `-rng` 复制）里 `make modules`：vmlinux 与 Image
没有重链（时间戳与 sha256 `bd67015b…` 不变），树里没有一个 `.cmd` 依赖 `include/config/{INPUT_EVDEV,INPUT_MISC,INPUT_UINPUT,VIRTIO_INPUT}`，
源码里除这三个驱动自己外也没有引用。`evdev.ko`、`uinput.ko`、`virtio_input.ko` 的 vermagic 是 `6.12.103-hv+ SMP mod_unload aarch64`，
与钉住的 Image 一致；gate 里在钉住的 Image 上 `insmod` 成功是最终证据。Service VM 装 `evdev.ko`、`uinput.ko`，VM2 装 `evdev.ko`、
`virtio_input.ko`。

### D5 gate 工具 `guest/vinput/vinput.c`

一个静态程序两头用：`vinput src NAME`（Service VM：建 uinput 设备——KEY_A、BTN_LEFT、REL_X/Y、ABS_X（-100..1023、fuzz 4、flat 8、res 10）、
LED_NUML/CAPSL、`INPUT_PROP_POINTER`，ids `0006:1234:5678:0102`——打印 `/dev/input/eventN`；每收到一次 SIGUSR1 发一组固定的 9 个事件，
设备收到的 LED 事件打印成 `led CODE VALUE`）；`vinput dump DEV N`（打印 ABS_X 的 absinfo，再读 N 个事件）；`vinput led DEV CODE VALUE`
（写一个 LED 事件加 SYN）。

### D6 GoF 对照

- **复用**：`struct virtio_ops`（Strategy 的函数指针表）与传输接缝 `virtio_attach`（Bridge），和其他后端同一种接法；evdev 的读是
  DM 循环 fd 源表（`dm_add_fd`，Reactor / Observer）的又一个订阅者，开关时机照 virtio-net 的 RX（没缓冲就停看，notify 再开）。
- **放弃**：给 evdev 抽一层"输入源"接口以便测试（host 测试在链接时用自己的 `ioctl()` 顶替 libc 的，生产代码不多一层间接）；ACRN 的
  mevent 线程与互斥锁；按 SYN 攒包的缓冲（单事件留住就做到不丢且按序）。

## 时序

```mermaid
sequenceDiagram
    participant S as Service VM uinput 设备（vinput src）
    participant E as evdev（DM 已 EVIOCGRAB）
    participant DM as hyper-dm（VM0，dm_run 循环）
    participant HV as hypervisor（EL2）
    participant G as VM2 virtio_input 驱动
    G->>HV: probe：写 select/subsel，读 size 与答案（陷入）
    HV->>DM: io_req
    DM->>E: 写 select/subsel 时查 EVIOCGNAME/GID/GPROP/GBIT/GABS
    G->>HV: DRIVER_OK；eventq 放 64 个 8 字节缓冲，QueueNotify(0)
    HV->>DM: io_req → qnotify(eventq)：开始看 evdev
    S->>E: KEY_A 1、SYN …（被 grab，Service VM 的其他读者收不到）
    E-->>DM: 可读：每个 input_event → 一个缓冲（type/code/value，小端）
    DM->>HV: vq_endchains → 线 101 脉冲
    HV-->>G: 中断，input_event() 进 VM2 的 input core
    G->>HV: 用户写 EV_LED CAPSL 1 → statusq 只读缓冲，QueueNotify(1)
    HV->>DM: io_req → qnotify(statusq)：校验后 write(evdev, EV_LED)
    E-->>S: uinput 收到 EV_LED（led 1 1）
```

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/hw/virtio_input.c`、`devicemodel/include/virtio_input.h`（新） | D1 |
| `devicemodel/core/main.c` | `--vinput EVDEV[,SERIAL]`：打开、取位置、注册；退出时打印计数 |
| `NOTICE` | 登记照 ACRN 的行为（config 查表、serial、打开时的检查与 grab、statusq 不送 EV_MSC），实现是自己的（与 ivshmem 同一写法） |
| `devicemodel/hw/virtio_pci.c` | 类码一行（D3） |
| `Makefile` | `hyper-dm` / `hyper-dm-x86` 链接它；`virtio_input_test` 进 `host-test` |
| `guest/linux-6.12-qemu_virt.config` | D4 |
| `guest/vinput/vinput.c`（新） | D5 |
| `tests/host/virtio_input_test.c`（新） | 见"验证" |
| `tests/run_linux_xvm_test.py` | Service VM 建源设备、DM 加 `--vinput`；VM2 节点表、virtio 设备表多一项；DM-020 检查；DM 退出行多一行 |
| `tests/linux-gate.sha256` | 只换第 2 行 |

## 不做

- 图形输出、超出 evdev 位直通的多点触控处理、热插拔（票面不做）。多点触控设备的 `ABS_MT_*` 位与 absinfo 照样直通，guest 驱动自己
  `input_mt_init_slots`；没测。
- 本设备走 eventfd（D2 的触发条件）。
- x86 的 Linux gate 接 virtio-input：要改 x86 guest 配置、重建钉住的 bzImage、改 `run_x86_dm_test.py` 的 lspci 期望。**触发**：AMD 侧
  gate 补齐的那张票（与 virtio-rnd 的 x86 缺口一起）。
- 多个 input 设备（一个 DM 一个，第二次 `init` 回 `-EBUSY`）。**触发**：要同时转发键盘和鼠标两个 evdev 时，把单例改成小数组。
- guest 复位时清空 evdev 里积压的事件：复位只丢掉留住的那一个，Service VM 那边复位期间产生的事件在新驱动起来后照常送达（可能是半个按键）。

## 验证

- **host**（`make host-test`）：`virtio_input_test` 经 virtio-mmio 寄存器驱动后端；evdev 是 socketpair 的一端，`EVIOCG*` 由测试自己的
  `ioctl()` 回答（链接时顶替 libc）。覆盖：打开时验 evdev 并 grab、不是 evdev 回 `-ENOTTY`；设备号 18、只有 `VERSION_1`、第二次 init `-EBUSY`；
  name / serial / devids / prop / EV_BITS（KEY 35 字节、REL、LED、SW 3 字节（第 17 位，ACRN 的截断会丢）、MSC 为 0）/ ABS_INFO 的 size 与内容；EV_REP、EV_FF、类型 0xFF 不问 evdev；
  缺的轴、≥ ABS_CNT 的轴 size 0、不发越界 ioctl；未知 select 0；2 字节写同时设 select 与 subsel；size 只读；config 136 字节外读 0；
  notify 之前不看 evdev；事件逐个进缓冲、小端、负值、按序、一次唤醒一次中断；缓冲用完留住事件、停看 evdev，补缓冲后按序送达；
  只读 / 4 字节 / 第二段只读的 eventq 链 used 0 且不写；statusq 的 LED 写回 evdev、EV_MSC 与 EV_KEY 不写、可写段与短缓冲拒绝、used 0；
  复位丢掉留住的事件；evdev EOF 后停看；计数。
- **Linux gate**（`make test-linux`，钉住的 Image + 本票 initramfs）：Service VM `insmod evdev.ko uinput.ko`，`vinput src` 建源设备，DM 加
  `--vinput /dev/input/eventN,hyper-vinput-01`。VM2：设备树多 `virtio_mmio@b000800`；virtio 设备表第 5 个是 `0x0012`；`insmod evdev.ko
  virtio_input.ko` 后 sysfs 的 name、ids、properties、capabilities（ev/key/rel/abs/led）与 Service VM 源设备的逐行相同，uniq 是
  `hyper-vinput-01`；`vinput dump` 读到 ABS_X `-100 1023 4 8 10`。Service VM 发 9 个事件（按键按下 / 抬起、REL_X 5、REL_Y -3、ABS_X 512，
  各带 SYN）：VM2 按序收到同样的 type/code/value；同时 Service VM 里另一个读者 4 秒读到 0 字节（grab 生效）。VM2 写 CAPSL 1：源设备打印
  `led 1 1`。`/proc/interrupts` 里 `GICv3 101 Edge virtio4` 大于 0。DM 退出行 `input events 9 status 1 refused 0`。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`virtio_input PASS (201 assertions)` |
| `make dm` / `make dm-x86` | 退出码 0 / 0 |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（44 个 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_INITRD=…/build/gate/initramfs.cpio.gz`（Image 用钉住的 `bd67015b…`） | 第 1 轮退出码 2：gate 脚本自己的错（`ls input*/ \| grep event` 也匹配 `uevent`），改成 `grep '^event'`；第 2 轮退出码 0（`Linux XVM PASS`） |
| `test-x86-dm` | 未跑：x86 gate 没有挂 input 设备（见"不做"） |

本票的 gate 输出：

```
DM-014/ARM: VM2's device tree from the Service VM's: … virtio_mmio@b000600 virtio_mmio@b000800; hsm only in VM0
DM-020: VM2 /dev/input/event0 is the Service VM's /dev/input/event0 'hyper vinput' (ids, properties, capabilities equal), serial hyper-vinput-01, ABS_X -100 1023 4 8 10; key, rel, abs events arrived in order; a Service VM reader saw 0 bytes (grabbed); VM2's CAPSL reached the source as 'led 1 1'; virtio4 interrupts 2
DM-020: vm2 input events 9 status 1 refused 0
```

VM0 / VM1 与 VM2 的其余既有检查（含 DM-019 的 rng、H-190 的 ioeventfd 计数）同一轮照常通过。

**镜像**：Image 不变（`bd67015b…`，第 1 行未动）。initramfs 是 worktree 的 `build/gate/initramfs.cpio.gz`（8157574 字节），sha256
`d904ccb9ebcce550dce3dbcf167ad3ae704b9d8e195810475a595f932169e10a`，以 H-190 的 initramfs（`0b536d4e…`，即合入后钉住的 `/tmp/initramfs.cpio.gz`）为底：
根目录加 `evdev.ko`、`uinput.ko`、`/vinput`，换 `/hyper-dm`；VM2 的 initrd 加 `evdev.ko`、`virtio_input.ko`、`/vinput`。模块树
`../linux-6.12.103-input`。合入后换装：先确认 `/tmp/initramfs.cpio.gz` 仍是 `0b536d4e…`（否则以新的为底按 linux-gate devlog 的 H-194 修订重做），
再拷过去并 `sha256sum -c tests/linux-gate.sha256`。

**变异**（副本上做，源文件不动）。host 级 22 个，21 个被抓：

| 变异 | 结果 |
|---|---|
| 不查段方向 / 不查长度 / 只查第一段方向 | 被抓（坏 eventq 链） |
| statusq 写回所有类型 / 只滤 EV_MSC（ACRN） | 被抓（EV_KEY 被写回） |
| statusq used 长度写 8（ACRN） | 被抓 |
| 位图字节数 `count / 8`（ACRN） | 被抓（EV_SW 第 17 位） |
| ABS_INFO 不查轴位 | 被抓（发了 `EVIOCGABS(ABS_Y)`） |
| ABS_INFO 不查 `subsel < ABS_CNT` | **存活**，等价变异：轴位图只有 8 字节，其后已清零，≥ 64 的轴查位必为 0；保留这一检查作为信任边界上的显式校验 |
| 没缓冲时丢事件 / 没缓冲仍看 evdev / eventq notify 只开 fd 不投 | 被抓 |
| 复位不丢留住的事件 / 投完不发中断 / EOF 后仍看 evdev | 被抓 |
| 忽略 serial / select、subsel 只认精确偏移（ACRN） / 回答 EV_REP | 被抓 |
| 打开时不 grab | 被抓 |
| 失败时不清旧答案 / size 用整个位图长度 / 坏链不计数 | 被抓 |

gate 级 4 个（变异的 `hyper-dm` 换进 initramfs 副本，sha 文件用临时的，跟踪文件不动）：

| 变异 | 结果 |
|---|---|
| DM 读了事件不投给 guest | 被抓：`make test-linux` 退出码 2，VM2 收到 `[]` |
| devids 的 vendor / product 对调 | 被抓：退出码 2，sysfs 两边 `1234 5678` 对 `5678 1234` |
| LED 不写回 evdev | 被抓：退出码 2，源设备最后一行是 `sent 9` 而不是 `led 1 1` |
| 打开时不 EVIOCGRAB | 被抓：退出码 2，Service VM 的读者读到 216 字节（9 × 24） |

**已知缺口**：
- x86 的 Linux gate 没有挂 input 设备（"不做"里的触发条件）。
- 多点触控设备没测；没有在真板上跑过。

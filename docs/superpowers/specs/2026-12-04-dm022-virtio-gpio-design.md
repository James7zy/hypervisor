# DM-022：virtio-gpio 后端

**状态**：实现完成、自测通过，gate 与变异结果见“结果”，待关卡②（架构师）。
**Linear**：H-196（DM-022）。
**架构覆盖**：通用。后端经 `virtio_attach` 挂在各 arch 自己链接的传输上：arm64 是 virtio-mmio（gate 在这里），x86 是
virtio-pci（`make dm-x86` 编过；x86 的 gate 是后续票）。
**时间盒**：1 天（12-04）。到期没做完的记成已知缺口。
**风险**：R1（DM 用户态的虚拟设备）+ gate 内核 Image 重建（`GPIOLIB` 是 bool）。不改 hypervisor、HSM。

## 现状（`grep -n "dm_add_fd\|DM_FD_SOURCES" -r devicemodel`、`grep -n "GPIO\|DEBUG_FS" guest/linux-6.12-qemu_virt.config` 核实）

- **后端怎么挂**：与 DM-021 virtio-i2c 相同（`struct virtio_ops` + `virtio_attach`，`next_where` 按顺序发线 / 槽）。gate 里
  console、disk、NIC、熵源、输入、I2C 占线 97–102，下一个是线 103、`virtio_mmio@b000c00`、`virtio6`。
- **fd 源**：`DM_FD_SOURCES` 是 4。gate 那一轮现用 3 个：tap（virtio-net）、rng 唯一队列的 ioeventfd（virtio-mmio 的 kick）、
  virtio-input 的 evdev。架构师票面说“4 且已满”，按代码数是 3/4。H-286（develop `88dc63d`）让 x86 的 virtio-pci 也给开了 eventfd 的
  设备每个队列登记一个 kick fd 源，只在 x86 DM 上。
- **ACRN 的 `virtio_gpio.c`**（`../acrn-hypervisor/devicemodel/hw/pci/virtio/virtio_gpio.c`，eb8bcb06b）：**不是标准 virtio-gpio**。
  设备号是 ACRN 私有的 `VIRTIO_TYPE_GPIO 0xFFF7`，三个队列（请求、IRQ 控制、IRQ 事件），请求格式 `{u8 cmd, u8 offset, u64 data}`，
  IRQ 的 mask / 状态走配置空间里的“PIO 寄存器”。Linux 6.12 的 `gpio-virtio`（`GPIO_VIRTIO`）实现的是 virtio 1.2 §5.20：设备号 41、
  `requestq` + `eventq`（`VIRTIO_GPIO_F_IRQ`），请求 `{le16 type, le16 gpio, le32 value}`，响应 `{u8 status, u8 value}`，
  中断是驱动给每条线在 eventq 上挂一个缓冲、设备在沿到来时交还。两者不能互通。
  ACRN 在 Service VM 一侧用 GPIO chardev **v1** uAPI：每条线一个 linehandle（换方向就关了重开），IRQ 每条线一个 lineevent fd，各进 mevent。
- **交叉 sysroot**：`linux/version.h` 是 4.20，`linux/gpio.h` 只有 v1（v2 是 5.10 加的），没有 `GPIO_MAX_NAME_SIZE`，没有 `linux/virtio_gpio.h`。
- **gate 内核**：`# CONFIG_GPIOLIB is not set`，`GPIOLIB` 是 bool，开它 Image 就变。`GPIO_MOCKUP` 的 debugfs 要 `DEBUG_FS`（也没开）；
  `GPIO_SYSFS` 要 `EXPERT`。QEMU virt 给 Service VM 的设备树里没有 pl061。
- **busybox** 没有 gpio applet。

## 决定

### D1 不 vendor：按规范实现标准设备，Service VM 一侧用 v2 uAPI

ACRN 的协议 Linux 驱动不认，vendor 它等于重写；文件放 `devicemodel/hw/virtio_gpio.c`（BSD-3-Clause，本工程自写），文件头注明
角色取自 ACRN、为什么不 vendor，`NOTICE` 不登记。与 ACRN 的差异：

| ACRN | 本工程 | 原因 |
|---|---|---|
| 私有设备 0xFFF7，3 队列，IRQ 寄存器在配置空间 | virtio 1.2 §5.20：设备号 41，`requestq` + `eventq`，`VIRTIO_F_VERSION_1 | VIRTIO_GPIO_F_IRQ` | gate 内核的 `gpio-virtio` 只认这个 |
| 每条线一个 v1 handle，换方向关了重开；每条线一个 lineevent fd | init 时一次 `GPIO_V2_GET_LINE_IOCTL` 拿下所有允许的线（输入），换方向 / 沿是一次 `GPIO_V2_LINE_SET_CONFIG_IOCTL`，所有线的沿事件从同一个 fd 来 | 一个 fd 源，不管几条线；线从 DM 启动起就归 DM，Service VM 中途抢不走；重开 handle 的空窗没有了 |
| 线按需打开；被 Service VM 内核占着的线标 busy、请求失败 | 被占的线 init 就失败（`EBUSY`），DM 不启动 | 与 vi2c 的 `I2C_SLAVE` 检查同一口径：不归 DM 给的线不给 |
| guest 线号是重新编号的 vline，可改名 | guest 线 N 就是 Service VM 线 N；guest 看到 0 到最大允许线（`ngpio = max + 1`）；不给线名（`gpio_names_size = 0`） | 见 D2 |
| mevent 线程 + 互斥锁 | 全在 DM 的 io_req 循环里 | DM 单线程 |
| 不查描述符 | 严格校验，不合格 used 0、不写 | guest 不可信 |

v2 结构体在 `#ifndef GPIO_V2_LINES_MAX` 下按内核 uapi 原样补上（sysroot 是 4.20；x86 与 host 编译用系统头，有 v2，走系统定义）。
virtio-gpio 的常量同样在文件里定义（sysroot 没有 `linux/virtio_gpio.h`）。

**请求**（`requestq`，链必须是 8 字节只读 + 2 字节可写，used 2）：

| type | 行为 |
|---|---|
| `GET_DIRECTION` | 按 DM 记的标志答 OUT / IN（线归 DM 独占，记录即事实） |
| `SET_DIRECTION` | OUT → 该线标志 `OUTPUT`，值用最近一次 `SET_VALUE`；IN → `INPUT` + 当前沿；NONE（guest 释放）→ 同 IN（线仍归 DM，高阻是安全态）；其它值拒绝 |
| `GET_VALUE` | `GPIO_V2_LINE_GET_VALUES_IOCTL`，只带这条线的 mask |
| `SET_VALUE` | 0 / 1；线是输出时 `SET_VALUES`，是输入时只记下（Linux 的 `direction_output` 先发 SET_VALUE 再发 SET_DIRECTION） |
| `IRQ_TYPE` | NONE / RISING / FALLING / BOTH → `INPUT` + 对应沿；level 类型拒绝；输出线上开沿回 ERR；改类型时清掉锁存的沿；改成 NONE 时把挂着的 eventq 缓冲以 `IRQ_STATUS_INVALID` 交还 |
| `GET_NAMES`、其它 | 拒绝 |

`SET_CONFIG` 一次给全部线：默认标志 `INPUT`，其余每种标志组合一个属性（`OUTPUT`、三种沿，最多 4 个），输出值一个属性，最多 5 个
（上限 10）。ioctl 失败时这条线的标志恢复原样，回 ERR、计 `failed`。

**中断**（`eventq`，链必须是 2 字节只读线号 + 1 字节可写状态）：缓冲挂在线上不交还；同一条线第二个缓冲 used 0、计 `malformed`。
沿事件从 line request 的 fd 读出（`O_NONBLOCK`，读到 `EAGAIN`），按事件里的 `offset` 找线：有缓冲就写 `IRQ_STATUS_VALID`、used 1、
交还并中断，计 `events`；没有缓冲就锁存（`pending`），缓冲来时立刻交还。中间来的多个沿合成一次，与边沿触发的控制器相同。
fd 一直开着、每次读空，不把事件留在内核的 kfifo 里（多条线共用一个 fd，留着就会挡住别的线）。

**复位**（driver 写 status 0）：所有线回 `INPUT`、无沿，值、类型、锁存清零，挂着的缓冲丢弃（环已不在）。

### D2 允许表：线号不重排，表外的线一律拒绝

`--vgpio CHIP:LINE[,LINE...]`：`CHIP` 十进制，打开 `/dev/gpiochipCHIP`；`LINE` 十进制、不重复、`< 64`（一个 v2 line request
最多 64 条线）。init 时每条线必须小于芯片的线数（`GPIO_GET_CHIPINFO_IOCTL`），否则 `-EINVAL`。

guest 线号等于 Service VM 线号（与 vi2c 的地址一样，两边读同一个数），`ngpio` 是最大允许线 + 1。表外但小于 `ngpio` 的线 guest 能
看到编号，但没有名字、方向、值：对它的任何请求回 `STATUS_ERR` 且不碰芯片，eventq 缓冲 used 0，都计 `refused`。大于最大允许线的
线 guest 看不到。

另一种做法是把允许的线重排成 `0..n-1`，表外的线完全不出现。没选它：stock Linux 驱动从不请求 `>= ngpio` 的线，gate 就没法在 VM2
里制造一次“表外线被拒”；重排还要多一张反查表，guest 与 Service VM 的线号也对不上。代价是 guest 在 probe 时会对表外线各发一次
`GET_DIRECTION`（gpiolib 注册时读方向），这些也计入 `refused`，gate 按精确值检查。

eventq 上表外线的缓冲回 used 0 而不是 `IRQ_STATUS_INVALID`：Linux 驱动对一个它认为已开的中断收到 INVALID 会立刻重挂缓冲，
设备再回 INVALID 就是死循环。

### D3 fd 源：一个，不提上限

一个 v2 line request 就是一个 fd，所有线的沿都在里面，用 `dm_add_fd` 登记一次。arm64 gate 那一轮 fd 源变成 4/4（tap、rng kick、
evdev、gpio），`DM_FD_SOURCES` 不改。下一个需要 fd 源的设备要先提上限（一行）。x86 上 H-286 的 virtio-pci kick 也占 fd 源，x86 gate 目前不带
`--vgpio`；以后 x86 同时开 net、input、rng（eventfd）和 gpio 时 `dm_add_fd` 会回 `-ENOSPC`、DM 拒绝启动（不会静默丢）——那时提上限。
请求走 io_req，不开 eventfd（理由同 DM-021 D3）。

### D4 gate 内核：重建 Image，合并模块树

- `guest/linux-6.12-qemu_virt.config` 加 `CONFIG_GPIOLIB=y`、`CONFIG_GPIO_CDEV=y`（带出 `GPIO_CDEV_V1=y`、`GPIOLIB_IRQCHIP=y`、`OF_GPIO=y`）、
  `CONFIG_GPIO_VIRTIO=m`、`CONFIG_GPIO_MOCKUP=m`（带出 `IRQ_SIM=y`）、`CONFIG_DEBUG_FS=y`（gpio-mockup 的拉高 / 拉低接口在 debugfs；
  带出 `DEBUG_FS_ALLOW_ALL=y`、`BLK_DEBUG_FS=y`），其余新出现的都是 `is not set`。`GPIO_PL061` 不开。不开 `GPIO_SYSFS`（要 `EXPERT`），
  VM2 用树外小工具 `guest/vgpio/` 走 chardev。
- **Image 重建**，不在共享源目录里编：`git archive` 共享树的 HEAD 到 `../linux-build-gpio/src`（干净源目录），
  `O=../linux-build-gpio/out` 树外构建，`nice -n 19`、`-j4`。`LOCALVERSION=+` 让 release 仍是 `6.12.103-hv+`（共享树带 `.git`，
  `setlocalversion` 会加 `+`；干净副本没有 `.git`），以后对这棵树编的模块 vermagic 与旧的一致。
- **模块树合并**：`-rng`、`-input`、`-i2c` 三棵私有树的模块和树外模块（`hsm.ko`、`mmio_peek.ko`、`i2c_regchip.ko`）全部从这一个
  `O=` 目录重编；两层 initramfs 里每个 `.ko` 都换成新的（30 个，vermagic 都是 `6.12.103-hv+ SMP mod_unload aarch64`），`/vm2/Image`
  换成新 Image。之后的票以 `make -C ../linux-build-gpio/src O=../linux-build-gpio/out LOCALVERSION=+ M=…` 编模块。
- **撤掉 DM-021 的 i2c 补丁**：Image 重建后 `I2C_BOARDINFO=y` 的 `i2c-boardinfo.o` 按 kbuild 的本意进了 vmlinux（`System.map` 有
  `__i2c_board_list`），`drivers/i2c/Makefile` 用原样，`i2c-core.ko` 不再带它。`I2C` 本身仍是模块。

### D5 Service VM 的线源：gpio-mockup

QEMU virt 不给 Service VM GPIO。`gpio-mockup gpio_mockup_ranges=-1,8` 给一个 8 线的 `gpiochip0`；
`/sys/kernel/debug/gpio-mockup/gpiochip0/N` 读是线值，写 0 / 1 是拉低 / 拉高——线是输入时就是一次沿，DM 的 line request 收到事件。
gpio-mockup 已标 DEPRECATED（推荐 configfs 的 gpio-sim），架构师已选它；换 gpio-sim 要开 `CONFIGFS_FS`，gate 里多一段 mkdir。

### D6 GoF 对照

- **复用**：`struct virtio_ops`（Strategy 的函数指针表）与 `virtio_attach`（Bridge），和 vi2c / input 同一种接法；`dm_add_fd`
  回调（Observer 形态的 fd 源）与 virtio-input 同一用法；芯片是调用方注入的 fd。
- **放弃**：ACRN 的 `gpio_line` / `native_gpio_chip` / `gpio_irq_chip` 三层对象——一个 line request 把它们压成几张按线号索引的数组；
  给芯片抽 ops 表（Adapter）——host 测试用 `--wrap=ioctl` 加一根 pipe 当 line request 就能换掉；每条线一个 fd 源再加 epoll 聚合
  （Composite）——v2 的多线 request 本来就只有一个 fd。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 gpio-virtio 驱动
    participant HV as hypervisor（EL2）
    participant DM as hyper-dm（VM0）
    participant C as VM0 gpiochip0（gpio-mockup）
    DM->>C: GPIO_V2_GET_LINE（线 1、3，输入）→ line fd 进 dm_add_fd
    G->>HV: requestq：IRQ_TYPE 3 RISING
    HV->>DM: io_req（QUEUE_NOTIFY）
    DM->>C: SET_CONFIG（线 3：INPUT|EDGE_RISING）
    DM-->>G: status OK（线 103 脉冲）
    G->>HV: eventq：缓冲 {gpio 3}
    HV->>DM: io_req
    DM->>DM: held[3] = 链（不交还）
    Note over C: VM0 写 debugfs 3 = 1（上升沿）
    C-->>DM: line fd 可读：event offset 3
    DM->>DM: status VALID，交还 held[3]，events++
    DM-->>G: 线 103 脉冲
    G->>G: generic_handle_domain_irq → 用户的 lineevent 收到 rising
    G->>HV: unmask → eventq 重挂缓冲
```

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/hw/virtio_gpio.c`（新） | D1、D2 |
| `devicemodel/include/virtio_gpio.h`（新） | `virtio_gpio_parse`、`virtio_gpio_init`、`virtio_gpio_counts` |
| `devicemodel/core/main.c` | `--vgpio`：解析、打开 `/dev/gpiochipN`、取位置、注册（chip fd 注册后关掉，line fd 留着）；退出时打印计数 |
| `Makefile` | `hyper-dm` / `hyper-dm-x86` 链接它；`virtio_gpio_test` 进 `host-test` |
| `guest/linux-6.12-qemu_virt.config` | D4 |
| `guest/vgpio/vgpio.c`（新） | VM2 的 chardev 小工具（v1 uAPI：`info`、`in`、`out`、`edge`） |
| `tests/host/virtio_gpio_test.c`（新） | 见“验证” |
| `tests/run_linux_xvm_test.py` | VM0 装 gpio-mockup、挂 debugfs；DM 加 `--vgpio 0:1,3`；GPIO 检查；DM 退出行多一行 |
| `tests/linux-gate.sha256` | 两行都换（Image 变了） |

## 不做

- GPIO 控制器直通（票面）。
- **level 中断**：`IRQ_TYPE` 的 LEVEL_HIGH / LEVEL_LOW 回 ERR、计 `refused`。v2 uAPI 只有沿事件，level 要设备自己在每次重挂缓冲时
  读线值再决定是否立刻交还。**触发**：放行的设备是电平中断（多数 I2C 外设的 INT 脚），或 RK3588 上要转的线是电平的。
- 线名（`GET_NAMES`）、偏置 / 开漏等 `SET_CONFIG` 以外的配置、防抖：Linux 驱动的 virtio 协议本身没有偏置 / 开漏；名字不给也能用。
- 多个 gpiochip / 多个 virtio-gpio 设备：一个芯片够用。**触发**：板上要转的线分在两个控制器上。
- 线从 DM 启动起就是输入：原来是输出的线在 DM 拿下时会松开。**触发**：放行的线上有启动期间必须保持电平的外设（那时改成 v2 的
  “as-is” 请求，再按 `GET_LINEINFO` 记方向）。
- eventfd（同 DM-021 D3）。
- x86 的 gate：要重建 x86 gate 的 bzImage（同样 `GPIOLIB` 是 bool）、改 `run_x86_dm_test.py`。后续票。
- gate 里构造坏描述符：坏链只有 host 覆盖（同 DM-021）。

## 验证

- **host**（`make host-test`）：`virtio_gpio_test` 经 virtio-mmio 寄存器驱动后端；芯片是 `--wrap=ioctl` 的假实现（4 条线），
  line request 是一根 pipe，沿事件写进 pipe 再手动跑 fd 源回调：
  - 选项：十进制芯片、十进制线；空串、缺线、非数字、重复、`64`、负数、多余逗号、冒号分隔、分号都 `-EINVAL`。
  - init：芯片没有的线 `-EINVAL`；线被占 `-EBUSY`；成功时一个 request 带线 1、3，`INPUT`，consumer `hyper-dm`；fd 源登记并打开；
    第二次 init `-EBUSY`；设备号 41，特性 `F_IRQ` 与 `VERSION_1`，配置 `ngpio 4`、`gpio_names_size 0`。
  - 方向与值：输入线上的 SET_VALUE 只记下；SET_DIRECTION OUT 一次 config（`OUTPUT` 属性 + 输出值属性）；输出线 SET_VALUE 一次
    `SET_VALUES`；GET_VALUE 按 mask 取位。
  - 表外线（0、2）与 `>= ngpio` 的线（4–63、0xFFFF）：ERR，芯片一次都没被调。不支持的 type、方向值、值、level 中断：ERR；输出线开沿：ERR。
  - 中断：开 RISING 时 config 同时保留线 1 的输出与值；缓冲挂着；沿来了交还 VALID、used 1、有中断；没缓冲时两个沿锁存成一次；
    第二个缓冲、表外线的缓冲 used 0；没开中断的线、表外线的事件不报；IRQ_TYPE NONE 交还 INVALID；之前的沿不残留（锁存随类型清掉）。
  - config 失败回 ERR、线保持原方向；NONE 变输入；7 种坏请求链、2 种坏 eventq 链 used 0；复位后一次全输入的 config。
  - 计数 `ok 18 failed 2 refused 133 malformed 10 events 2`。
- **Linux gate**（`make test-linux`，本票的 Image + initramfs）：见“结果”。

## 结果

最终数据都在 rebase 到 develop `88dc63d`（含 H-286）之后的树上跑，`hsm.ko`、`/hsm_test`、`/hyper-dm` 都按这棵树重编。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`virtio_gpio PASS (435 assertions)`（一行 `virtio-gpio: mapping to host failed` 是 3 段坏链用例里 `vq_getchain` 的正常打印） |
| `make dm` / `make -s dm-x86` | 退出码 0 / 0 |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（44 个 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_IMAGE=… LINUX_INITRD=…`（本票的两个镜像） | 退出码 0（`Linux XVM PASS`） |
| x86 gate | 未跑（见“不做”） |

本票的 gate 输出：

```
DM-014/ARM: VM2's device tree from the Service VM's: … virtio_mmio@b000a00 virtio_mmio@b000c00; hsm only in VM0
DM-022: VM2 gpiochip0 over virtio-gpio (line 103), virtio6 interrupts 25: line 1 set out high (VM0 reads 1, held by hyper-dm), line 3 read 0 then VM0's rising edge reached VM2 as an interrupt (value 1); lines 0 and 2 refused in VM2, free in VM0; vm2 gpio ok 16 failed 0 refused 8 malformed 0 events 1
```

`refused 8`：VM2 的 gpiolib 在 probe 时读线 0、2 的方向（2）；`in 2` 读方向、设输入、失败后释放（3）；`out 0` 读方向、先设值、失败后释放（3）。
`ok 16` 都在线 1、3 上，`events 1` 是那一次上升沿。VM0 的 `/sys/kernel/debug/gpio` 只有两行，都是 `hyper-dm`：线 1 `out hi`、线 3 `in lo`。

调 gate 时的三次失败都是期望写错，后端没改：`ls` 带颜色码；以为 chardev 的沿请求会让 gpio-mockup 的线显示 `IRQ`（中断来自 mockup 的
`irq_sim` 域，gpiolib 不 `lock_as_irq`）；以为 VM2 的 `/proc/interrupts` 里能看到线 3 的那一行（`vgpio` 读到沿就退出、释放中断，那一行随之消失；
lineevent 只能由中断处理函数产生，`edge 3 rising` 本身就是 VM2 收到中断的证据）。

**镜像**（合入后由架构师换装到钉住的路径；`tests/linux-gate.sha256` 两行已更新）：

| 文件 | 路径 | 大小 | sha256 |
|---|---|---|---|
| Image | `../linux-build-gpio/out/arch/arm64/boot/Image` | 6909960 | `b0ddd04bd9c66ce4309a9f94af654e16dc2fed311eda540bb81971e6b1e9b3d0` |
| initramfs | `../linux-build-gpio/initramfs.cpio.gz` | 8533407 | `2879057ddd4dd0e730860661dd0f2255bad4d01126002d9d349a8aa4b1705aff` |

**变异**（host，副本上做，源文件已恢复）：

| 变异 | 结果 |
|---|---|
| 请求不查允许表（只查 `>= ngpio`） | 被抓 |
| 没缓冲时的沿不锁存 | 被抓 |
| 改中断类型不清锁存 | 起初存活，补了“锁存随类型清掉”的用例后被抓 |
| 输出线上开沿不拒绝 | 被抓 |

gate 侧没做变异（每轮约 10 分钟，时间盒内没排）。

**已知缺口**：
- level 中断、线名、多芯片（见“不做”）。
- 线在 DM 启动时被改成输入（见“不做”的触发条件）。
- x86 的 gate 没有挂 GPIO；没有在真板上跑过；gate 不构造坏描述符，坏链只有 host 覆盖。

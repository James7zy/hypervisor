# DM-021：virtio-i2c 后端

**状态**：实现完成、自测通过，gate 与变异结果见“结果”，待关卡②（架构师）。
**Linear**：H-195（DM-021）。
**架构覆盖**：通用。后端经 `virtio_attach` 挂在各 arch 自己链接的传输上：arm64 是 virtio-mmio（gate 在这里），x86 是
virtio-pci（`make dm-x86` 编过；x86 的 gate 没接，见“不做”）。
**时间盒**：1 天（12-04）。到期没做完的记成已知缺口。
**风险**：R1（DM 用户态的虚拟设备；guest 内核只加模块，Image 不变）。不改 hypervisor、HSM。

## 现状（`git grep -n "virtio_rnd\|eventfds\|DM_FD_SOURCES" devicemodel Makefile tests`、`grep -n "CONFIG_I2C" guest/linux-6.12-qemu_virt.config` 核实）

- **后端怎么挂**：与 DM-019 virtio-rnd 相同——后端填 `struct virtio_ops`、`struct virtio_base` 放在自己结构体第一个成员，
  `virtio_attach(base, device_id, where)`；`main.c` 的 `next_where` 按顺序发线/槽。gate 里 console、disk、NIC、熵源、输入
  （H-194，先合入）占线 97–101，下一个是线 102、`virtio_mmio@b000a00`、`virtio5`。`qnotify` 在 DM 的单线程循环里同步执行（2026-12-26 补：已改为在 i2c 自己的 worker 线程里执行，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)）。
- **eventfd**：`virtio_where.eventfds = 1` 一行就能让 virtio-mmio 给设备登记 ioeventfd / irqfd（H-190），fd 源上限
  `DM_FD_SOURCES` 是 4，现用 3（tap、rnd 的 kick、virtio-input 的 evdev）。但 `virtio_mmio_eventfd_counts` 把所有走 eventfd 的设备加在一起，`main.c`
  把这个和打印成 `rng notify …`，Linux gate 的 HSM-010 检查又用它等于 rng 一个设备的 HSM 计数（`hsm = io_req + rng signalled`）。
- **ACRN 的 `virtio_i2c.c`**（`../acrn-hypervisor/devicemodel/hw/pci/virtio/virtio_i2c.c`，14d244b99 与当前 HEAD 相同）：一个队列、64 项；
  选项 `virtio-i2c,<bus>[:<addr>[@<node>]]…[,<bus>…]`（bus 十进制，地址十六进制，`@node` 给 ACPI DSDT 加节点）；打开
  `/dev/i2c-<bus>`，`I2C_FUNCS` 必须有 `I2C_FUNC_I2C`（只做 plain I2C，不认 SMBus-only 适配器），每个地址 `I2C_SLAVE` 探一次
  （被 Service VM 驱动占用则 `EBUSY`，整个设备失败）；请求线程对每条链 `vq_getchain(…, 3, flags)`，`n` 不是 2 或 3 就
  `continue`（链不交还），`addr >> 1` 查表，不在表里回 `I2C_MSG_ERR`、不碰适配器，在表里一次 `I2C_RDWR`（`nmsgs = 1`）；
  `FAIL_NEXT`：本请求失败且置位就让下一个直接失败；used 长度恒为 1。它不把一组请求合成一个 `I2C_RDWR`，组内每个请求单独执行。
  不检查描述符的方向和长度，就地读 `out_hdr`。地址取 `addr & 127`（任何数都映射进 7 位）。
- **gate 内核**：`# CONFIG_I2C is not set`。I2C、I2C_CHARDEV、I2C_VIRTIO 都是 tristate；但 `I2C_BOARDINFO` 是无提示的 bool，
  `I2C` 一开就是 `y`，`drivers/i2c/Makefile` 把 `i2c-boardinfo.o` 编进 vmlinux，`i2c-core-base.c` 无条件引用它导出的
  `__i2c_board_list`、`__i2c_board_lock`、`__i2c_first_dynamic_bus_num`。钉住的 vmlinux 里没有这三个符号（`System.map` 无 i2c）。
- **i2c-stub**：`drivers/i2c/i2c-stub.c` 只有 `.smbus_xfer`，没有 `.master_xfer`；`I2C_RDWR` 到它走 `__i2c_transfer`，直接
  `-EOPNOTSUPP`。ACRN 的 init 也会因为没有 `I2C_FUNC_I2C` 拒绝它。树里没有别的纯软件、带 `master_xfer` 的适配器
  （`i2c-gpio` 要 GPIOLIB，内建，Image 要变）。
- **busybox**：VM0 与 VM2 的 busybox 都有 `i2cget`、`i2cset`、`i2ctransfer`、`i2cdetect`、`i2cdump`。
- **x86**：`virtio_pci.c` 的 `class_of` 对不认识的设备号给 `0xFF0000`；ACRN 给 i2c 的是 SMBus 类码 `0x0C05`，Linux 的
  i2c-virtio 只按 virtio 设备号绑定，不看类码，x86 侧不改。交叉 sysroot 的 uapi 太老，没有 `VIRTIO_ID_I2C_ADAPTER` 和
  `linux/virtio_i2c.h`，`linux/i2c-dev.h` 有 `I2C_RDWR`。

## 决定

### D1 vendor ACRN 的请求处理，按本 DM 的 virtio 核心改

文件放 `third_party/acrn/devicemodel/virtio_i2c.c`，保留 Intel 版权头（BSD-3-Clause），文件头列出改动，`NOTICE` 登记 14d244b99。

| ACRN | 本工程 | 原因 |
|---|---|---|
| PCI vdev 类型、ACPI DSDT、`@node` | `virtio_i2c_init(ctx, where, fd, allow)` → `virtio_attach(34)`；不要 ACPI | 传输由 arch 决定；arm64 不用 ACPI |
| 多个总线，自己打开 `/dev/i2c-N` | 一个总线；`virtio_i2c_parse` 解析选项，DM 打开、传 fd | 票面一个适配器；host 测试能把适配器换成假的 |
| 地址 `& 127`，可重复检查 | 只收 `0x08`–`0x77`，重复拒绝 | `0x00` 是 general call（总线上所有设备都收），`0x78`–`0x7b` 是 10 位地址前缀：放进表就绕过了表 |
| 请求线程 + 条件变量 | 在 `qnotify` 里同步处理（2026-12-26 补：~~同步处理~~ 改回一个 worker 线程，一次一个 job，经 eventfd 交回主循环，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)） | DM 单线程循环；请求在 vCPU 等待期间完成（2026-12-26 补：慢总线会让主循环停到适配器超时，所以改了） |
| `n` 不对就 `continue`（链丢了），不查方向和长度，就地读头 | 严格校验，不合格整条拒绝：used 0，不写状态，不碰适配器，计 `refused` | guest 不可信；就地读头有 TOCTOU |
| used 长度恒为 1 | 1（状态）+ 成功读到的缓冲长度 | virtio 规定 used 是写进设备可写段的字节数 |
| `fail_next` 跨 notify 保留 | 只在一次 notify 内 | Linux 驱动把一个 transfer 的请求全部入队后才 kick；跨 notify 的组只可能来自坏驱动，最坏是少失败一次 |
| 计数无 | `ok / failed / denied / refused`，DM 退出时打印 | gate 与票面要求“计数” |

**严格校验**（任一不满足即拒绝）：链 2 或 3 个描述符（多于 3 个时 `vq_getchain` 返回 -1，照样交还并计数）；第 1 段设备只读、
恰好 8 字节（`out_hdr`，拷一次再用）；最后一段设备可写、恰好 1 字节（`in_hdr`）；`flags` 只能有 `FAIL_NEXT`、`M_RD`；3 段时中间
缓冲 1–8192 字节（i2c-dev 的 `I2C_RDWR` 上限），`M_RD` 时设备可写、否则设备只读。描述符出 guest RAM 也是 -1、拒绝。
avail 索引本身越界（`vq_getchain` 返回 -1 且没取走链）时停止处理：没有链可交还，继续就是死循环。被拒绝的请求不算请求，
它的 `FAIL_NEXT` 不传给下一个。

**地址**：`out_hdr.addr` 必须是 7 位格式（只用 bit 7:1），其余位有值（奇数地址、10 位编码）一律按“不在表里”处理：回
`VIRTIO_I2C_MSG_ERR`，不调 ioctl，计 `denied`。在表里的用一次 `I2C_RDWR`（`nmsgs = 1`，`I2C_M_RD` 随 `M_RD`），失败回 ERR、计
`failed`；前一个请求失败且带 `FAIL_NEXT` 时本请求直接 ERR、计 `failed`。组里的请求像 ACRN 一样各自一次 `I2C_RDWR`，之间是
STOP 不是重复 START（见“不做”）。

**init**（沿用 ACRN 的检查）：`I2C_FUNCS` 没有 `I2C_FUNC_I2C` → `-EOPNOTSUPP`；每个允许的地址 `I2C_SLAVE`，被 Service VM 的
驱动占着 → `-EBUSY`（这个地址不归 DM 给）；第二个设备 `-EBUSY`。提供 `VERSION_1` 与 `VIRTIO_I2C_F_ZERO_LENGTH_REQUEST`（Linux
驱动必须有它；0 长度请求 = 2 段链，转成 0 字节消息）；没有配置空间。

### D2 DM 命令行与 gate

`--vi2c BUS:ADDR[:ADDR...]`（与 `--kernel` 一起），即 ACRN 选项去掉 `virtio-i2c,` 前缀、`@node` 和多总线，与 `--vblk DISK`、
`--ivshmem NAME[,SIZE]` 同一种写法；例如 `--vi2c 0:50` 只放行 `0x50`。设备顺序 console、disk、NIC、熵源、输入、I2C；gate 六个
都给，arm64 上 I2C 是线 102、`virtio_mmio@b000a00`、`virtio5`（初版在线 101，H-194 先合入后顺延一位，线号由 `next_where` 按顺序
分配，代码不写死）。退出时多打一行 `dm: vmN i2c ok O failed F denied D refused R`，放在 ivshmem 那行之后，`stopped` 那行之前。

### D3 走 io_req，不开 eventfd

`w.eventfds = 1` 本身是一行，fd 源也够（4/4，用满），但不是“一行”的改动：计数和打印把所有 eventfd 设备算在 `rng notify` 一行里，
gate 的 HSM-010 检查把这个和等同于 rng 一个设备的 HSM 计数，开了就要改计数接口、DM 输出和 gate。I2C 请求量很小，io_req
足够；开了也会把 `DM_FD_SOURCES` 用满，下一个设备就得先改上限。**触发**：virtio-mmio 的 eventfd 计数改成按设备（或 DM 输出不再按设备分行）时，
I2C 加这一行。

### D4 gate 内核：只编模块，Image 不变

- `guest/linux-6.12-qemu_virt.config` 加 `CONFIG_I2C=m`、`CONFIG_I2C_CHARDEV=m`、`CONFIG_I2C_VIRTIO=m`，`olddefconfig` 带出
  `I2C_BOARDINFO=y`、`I2C_HELPER_AUTO=y`、`RTC_I2C_AND_SPI=m`（不产生对象），其余新出现的都是 `is not set`。树里唯一依赖
  `include/config/I2C*` 的内建对象是 `drivers/of/platform.o`（经头文件，不调 I2C 代码），`make modules` 不重编内建对象、不重链
  vmlinux：Image 与 vmlinux 的 sha256 前后一样（`bd67015b…`、`a8e0df39…`）。
- **`I2C_BOARDINFO` 的符号**：照原样 `make modules`，modpost 报 `__i2c_board_list`、`__i2c_first_dynamic_bus_num`、
  `__i2c_board_lock` 在 `i2c-core.ko` 里 undefined——这三个本该在 vmlinux 里，钉住的 vmlinux 没有。私有树
  `../linux-6.12.103-i2c` 的 `drivers/i2c/Makefile` 改一行，把 `i2c-boardinfo.o` 链进 `i2c-core.ko`
  （`obj-$(CONFIG_I2C_BOARDINFO)` → `i2c-core-$(CONFIG_I2C_BOARDINFO)`）。`i2c_register_board_info` 只给内建的板级代码用，本配置
  没有调用者。**触发**：下次重建 Image 时 vmlinux 自带 boardinfo，撤掉这行改动，照常 `make Image modules`。
- **Service VM 的后备适配器**：i2c-stub 只有 SMBus（现状），ACRN 也不转 SMBus；在 DM 里把读写翻成 SMBus ioctl 是票面不允许
  的扩范围。改为树外的测试模块 `guest/i2c_regchip/`（GPL-2.0-only，和 `mmio_peek` 一样只给 gate 用）：一个 plain-I2C 适配器
  （`I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL`），`chip_addr`（默认 `0x50`、`0x51`）各有 256 字节寄存器，24C02 式：写的第一个字节设指针，
  其余从指针起存；读从指针起返回；指针自增回绕；别的地址 NAK。`xfers` 计到达芯片的消息数，gate 用它证明被拒的请求没到适配器。
- 模块 vermagic 都是 `6.12.103-hv+ SMP mod_unload aarch64`（本配置无 `MODVERSIONS`）；只有 `.ko` 进镜像。

### D5 GoF 对照

- **复用**：`struct virtio_ops`（Strategy 的函数指针表形态）与 `virtio_attach` 传输接缝（Bridge），和 console / blk / net / rnd 同一种接法；
  适配器是一个 fd，和 rnd 的熵源、net 的 tap 一样由调用方注入。
- **放弃**：给适配器抽一层 ops 表（Adapter / Proxy）好让测试换实现——只有 i2c-dev 一种，host 测试用链接期 `--wrap=ioctl` 就能换成
  假适配器，生产代码不多一层间接；ACRN 的多总线表（`adapter_map`）——一个总线用不上；把 `FAIL_NEXT` 组合成一次 `I2C_RDWR`
  的组装器——ACRN 不做，见“不做”。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 i2c-virtio 驱动
    participant HV as hypervisor（EL2）
    participant DM as hyper-dm（VM0）
    participant A as VM0 /dev/i2c-0（i2c_regchip）
    G->>G: i2c_transfer(msgs[k])：k 个请求入队，除最后一个都带 FAIL_NEXT
    G->>HV: 写 QUEUE_NOTIFY（Stage-2 未映射）
    HV->>DM: io_req（经 HSM）
    loop 每条链
        DM->>DM: vq_getchain(3) + 严格校验
        alt 链不合格
            DM->>DM: used 0，refused++
        else 前一个失败且带 FAIL_NEXT
            DM->>DM: status ERR，failed++
        else 地址不在表里
            DM->>DM: status ERR，denied++（不调 ioctl）
        else 地址在表里
            DM->>A: ioctl(I2C_RDWR, 1 条消息)
            A-->>DM: OK / 错误
            DM->>DM: status OK 或 ERR，used 1(+读长)
        end
    end
    DM->>HV: vq_endchains → 线 102 脉冲；IO_REQ_COMPLETE
    HV-->>G: 中断，驱动按状态完成 transfer
```

## 改动

| 位置 | 内容 |
|---|---|
| `third_party/acrn/devicemodel/virtio_i2c.c`（新，vendor） | D1 |
| `devicemodel/include/virtio_i2c.h`（新） | `virtio_i2c_parse`、`virtio_i2c_init`、`virtio_i2c_counts` |
| `devicemodel/core/main.c` | `--vi2c`：解析、打开 `/dev/i2c-N`、取位置、注册；退出时打印计数 |
| `Makefile` | `hyper-dm` / `hyper-dm-x86` 链接它；`virtio_i2c_test` 进 `host-test` |
| `NOTICE` | 登记 vendor 文件 |
| `guest/linux-6.12-qemu_virt.config` | D4 |
| `guest/i2c_regchip/`（新） | D4 的测试适配器 |
| `tests/host/virtio_i2c_test.c`（新） | 见“验证” |
| `tests/run_linux_xvm_test.py` | VM0 装适配器并预置寄存器；DM 加 `--vi2c 0:50`；VM2 节点表、virtio 设备表多一项；I2C 检查；DM 退出行多一行 |
| `tests/linux-gate.sha256` | 只换第 2 行 |

## 不做

- I2C 控制器直通、SMBus 专用的翻译、10 位地址（票面）。10 位编码的请求按“不在表里”回 ERR。
- **组合成一次 `I2C_RDWR`（重复 START）**：ACRN 每个请求一次 ioctl，组内之间是 STOP。寄存器型芯片（24Cxx、多数传感器）
  STOP 后指针仍在，gate 的 write-then-read 照常工作。**触发**：放行的设备要求重复 START（STOP 会复位指针或丢事务）。
- 多个适配器 / 多个 virtio-i2c 设备、ACPI 节点、`@node`：一个适配器够用。**触发**：板上有第二条要转给 guest 的总线（RK3588）。
- eventfd（D3 的触发条件）。
- x86 的 gate 接 virtio-i2c：要改 x86 guest 配置（同样有 boardinfo 的问题）、重建钉住的 bzImage、改 `run_x86_dm_test.py`。
  **触发**：下一次因别的原因重建 x86 gate 的 bzImage，或开 AMD 侧的 virtio 设备收尾票。
- gate 里构造坏描述符：Linux 驱动不会发，要另写一个绕过驱动驱动队列的 guest 模块；坏链的拒绝与计数由 host 测试覆盖，gate
  只证明正常驱动的请求一个都没被拒（`refused 0`）。

## 验证

- **host**（`make host-test`）：`virtio_i2c_test` 经 virtio-mmio 寄存器驱动后端，适配器是 `--wrap=ioctl` 的假实现，记下每条到达的消息：
  - 选项：十进制总线、十六进制地址；空串、缺地址、非数字、重复、`0x00`–`0x07`、`0x78`–`0x7f`、多总线、多余冒号都 `-EINVAL`。
  - init：SMBus-only 适配器 `-EOPNOTSUPP`，允许的地址被占 `-EBUSY`，第二次 init `-EBUSY`；设备号 34，特性 `ZERO_LENGTH_REQUEST` 与 `VERSION_1`，无配置空间。
  - 写、读（数据进 guest 缓冲，used 5）、0 长度请求各一次 `I2C_RDWR`，地址与方向对；发了中断。
  - 不在表里、general call、奇数地址、10 位编码：ERR，不调 ioctl，读缓冲不动；适配器 NAK：ERR，used 1。
  - 组：write-then-read 两个都执行；首个被拒时组内其余 ERR 且不调 ioctl，组后的请求照常执行。
  - 13 种坏链（头可写 / 短 / 长，状态只读 / 2 字节，方向反了两种，空缓冲，8193 字节，未知 flag，1 段，4 段，出 RAM）：used 0、
    状态不写、不调 ioctl；带 `FAIL_NEXT` 的坏链不连累下一个；8192 字节的读可以；avail 索引越界时不交还、不打转。
  - 计数 `ok 8 failed 4 denied 7 refused 14`。
- **Linux gate**（`make test-linux`，钉住的 Image + 本票 initramfs）：
  - VM0：`insmod i2c-core i2c-dev i2c_regchip`，`i2c-0` 名为 `hyper i2c regchip`，预置 `0x50:0x10 = 0x5a`、`0x51:0x00 = 0x33`；DM 带 `--vi2c 0:50`。
  - VM2：设备树多 `virtio_mmio@b000a00`，第 6 个 virtio 设备是 `0x0022`；`insmod i2c-core i2c-dev i2c-virtio` 后 `i2c-0` 名为
    `i2c_virtio at virtio bus 5`；`i2cget 0x50 0x10` 读到 `0x5a`；`i2cset 0x50 0x11 0xa5`；`i2ctransfer w3@0x50 0x20 0xc0 0xde`；
    `i2ctransfer w1@0x50 0x10 r2` 读到 `0x5a 0xa5`（write-then-read）；`/proc/interrupts` 里 `GICv3 102 Edge virtio5` 大于 0。
  - 拒绝：VM2 对 `0x51` 的 `i2cget`、`i2cset`、`i2ctransfer` 都返回非 0；前后 VM0 的 `xfers` 不变，`0x51:0x00` 仍是 `0x33`。
  - VM0 读到 VM2 的写：`0x50:0x11 = 0xa5`，`0x20`–`0x21 = 0xc0 0xde`。
  - DM 退出行 `dm: vm2 i2c ok 6 failed 2 denied 3 refused 0`（6 个放行请求；3 次拒绝；两个 write-then-read 组的读半因 `FAIL_NEXT` 失败）。

## 结果

最终数据都在 rebase 到 develop `06b8836`（含 H-194）之后的树上跑。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`virtio_i2c PASS (309 assertions)`（两行 `mapping to host failed` 和一行 `ndesc … out of range` 是坏链用例里 `vq_getchain` 的正常打印） |
| `make dm` / `make dm-x86` | 退出码 0 / 0（`virtio_pci.c` 未改） |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（44 个 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_INITRD=…/build/gate/initramfs.cpio.gz`（Image 用钉住的 `bd67015b…`） | 退出码 0（`Linux XVM PASS`），一次过 |
| x86 gate | 未跑（见“不做”） |

本票的 gate 输出：

```
DM-014/ARM: VM2's device tree from the Service VM's: … virtio_mmio@b000800 virtio_mmio@b000a00; hsm only in VM0
DM-021: VM2 i2c-0 over virtio-i2c (line 102), virtio5 interrupts 7: read 0x5a, wrote 0x11 and 0x20-0x21, write-then-read ok, VM0 sees them; 0x51 failed x3 in VM2, VM0's chips got 10 -> 10 messages, 0x51 still 0x33; vm2 i2c ok 6 failed 2 denied 3 refused 0
```

`xfers` 的 10 = VM0 预置与读回 4 条 + VM2 放行的 6 条；VM2 三次访问 `0x51` 前后不变。DM-020 等其余既有检查同一轮照常通过。
rebase 前（线 101、`0b536d4e…` 为底）同一套检查也跑通过一次；那一轮发现 busybox 的 `i2ctransfer` 在短传输时只打
`warning: only 0/2 messages sent`、退出码 0，gate 改为检查这行。

**镜像**：Image 不变（`bd67015b…`，第 1 行未动）。initramfs 是 worktree 的 `build/gate/initramfs.cpio.gz`（8218011 字节），sha256
`773c25f736f2de1f64dc28ffd7289ed59c42f32a4fec142ecfea7348708fd0b9`，以 H-194 钉住的 `d904ccb9…` 为底：根目录加 `i2c-core.ko`、`i2c-dev.ko`、
`i2c_regchip.ko`，`/hyper-dm` 换成本票的；VM2 的 initrd 加 `i2c-core.ko`、`i2c-dev.ko`、`i2c-virtio.ko`。合入后换装：先确认
`/tmp/initramfs.cpio.gz` 仍是 `d904ccb9…`（否则以新的为底按 devlog 的 H-195 修订重做），再拷过去并 `sha256sum -c tests/linux-gate.sha256`。
模块树 `../linux-6.12.103-i2c`。

**变异**（副本上做，源文件不动；gate 那几项临时换第 2 行 sha，跑完恢复，`hyper-dm` 重编后与镜像里的逐字节相同）：

| 变异 | 结果 |
|---|---|
| host：24 个——忽略允许表、不查地址编码、读长不计入 used、拒绝 / 拒访不计数、头可写 / 长度不查、缓冲方向不查、忽略 `FAIL_NEXT`、成功也传 `FAIL_NEXT`、接受未知 flag、状态段长度 / 方向不查、去掉 8192 上限、接受空缓冲、不写状态、不查 `I2C_FUNC_I2C`、不探 `I2C_SLAVE`、解析放行 `0x00`–`0x07` / `0x78`–`0x7f` / 重复、不提供 ZERO_LENGTH、坏 avail 索引仍处理、ioctl 失败报 OK | 24/24 被抓（“坏 avail 索引”起初存活，补了用例后被抓：超时） |
| gate：忽略允许表 | 被抓：`make test-linux` 退出码 2，VM2 读到 `0x33`、写进 `0x77`，三个 `rc=0` |
| gate：读请求不带缓冲（读到的数据丢掉） | 被抓：退出码 2，VM2 读到 `0x00`、`0x00 0x00` |
| gate：拒访不计数 | 被抓：退出码 2，DM 行是 `denied 0` |

“拒绝不计数”在 gate 里抓不到（Linux 驱动不发坏链，`refused` 恒为 0），由 host 测试抓。gate 变异在 rebase 前的树上跑（线 101），
后端代码 rebase 前后相同。

**已知缺口**：
- 组内请求不合成一次 `I2C_RDWR`（重复 START），见“不做”。
- gate 不构造坏描述符，坏链只有 host 覆盖。
- x86 的 gate 没有挂 I2C；没有在真板上跑过。
- 私有模块树对 `drivers/i2c/Makefile` 的一行改动要在下次重建 Image 时撤掉。

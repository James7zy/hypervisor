# AMD 跟进：x86 Linux gate 覆盖 virtio-input、virtio-i2c 与 virtio-gpio

**状态**：实现完成、自测通过，待关卡②（架构师）。分支 `feat/x86-vdev-gate`，基于 develop `ad264e6`。
**Linear**：H-290（DM-020 / DM-021 / DM-022 的 AMD 跟进）。
**架构覆盖**：AMD（x86 SVM）。不涉及 Intel/VMX。
**时间盒**：1 天（12-04）。到期没做完的记成已知缺口。
**风险**：R1。不改 hypervisor、HSM、DM 的产品代码；改的是 x86 guest 内核配置片段、镜像配方 `build.sh`、gate 脚本，
并重钉 `tests/x86-linux-gate.sha256`。

## 现状（`grep` 核实）

- **三个后端都已链进 `hyper-dm-x86`**（`Makefile` 的 `DM_CORE_SRCS`），经 `virtio_attach` 挂在 x86 的 virtio-pci 上；三张 ARM 票的
  spec 都把 x86 gate 记成跟进（DM-020“不做”、DM-021“不做”、DM-022“不做”）。
- **钉住的 x86 内核**（`x86-linux-gate/linux-build/.config`）：`INPUT`、`INPUT_EVDEV`、`VIRTIO_INPUT`、`I2C`、`DEBUG_FS` 已经是 `y`
  （x86_64_defconfig 带来；片段里的 `CONFIG_INPUT=n` 没有 `EXPERT` 不生效）。缺 `INPUT_UINPUT`、`I2C_CHARDEV`、`I2C_VIRTIO`、
  `GPIOLIB`（bool，必须重链）、`GPIO_CDEV`、`GPIO_VIRTIO`、`GPIO_MOCKUP`。busybox 的 defconfig 有 `i2cget/i2cset/i2ctransfer`。
- **INTx 线**：x86 VM2 的 PCI INTA 是 GSI 16 + slot % 4（`pci_intx_gsi`），`pci_lintr_request` 一条线只给一个设备，第二个回 `-EBUSY`
  （`ponytail:` 注释：第五个 INTx 设备时加共享）。gate 的第一个 VM2 已有 console、disk、rng（slot 1–3，GSI 17–19）；再加三个 virtio 设备，
  slot 5 落回 GSI 17，DM 启动失败。
- **DM 的 fd 源**（`DM_FD_SOURCES` 4）：x86 上 rng 走 eventfd 占 1 个（每队列一个 kick fd），virtio-input 的 evdev 1 个，
  virtio-gpio 的线请求 fd 1 个；virtio-i2c 走 io_req、在 `qnotify` 里同步处理，不占（2026-12-26 补：现在在自己的 worker 里执行，完成的 eventfd 占 1 个源，`DM_FD_SOURCES` 已是 21，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)）。x86 没有 virtio-net。

## 决定

### D1 三个设备挂在 gate 的第二个 VM2 上

第二个 VM2 原来只为验证“DM 收到 SIGINT 自己停”，启动到 `Linux version` 就停。现在它带 `--vinput --vi2c --vgpio`（选项与 arm64 相同），
slot 1–3、GSI 17–19、virtio0–2，起到 shell，跑完与 arm64 同样的检查后仍由 SIGINT 结束。第一个 VM2 的设备、slot、检查一字不动。

放弃的方案：
- **全挂在第一个 VM2 上**：要先给 `pci_core.c` 加 INTx 共享（每条 GSI 一个电平计数，LEVEL irqfd 只在 0→1 时写），这是共用代码、
  ARM 也链接，还要重跑 `make test` / `make test-linux`，超出本票“只补 gate”的范围。它是真实的产品限制：x86 VM2 最多 4 个 INTx 设备。
  记成已知缺口（见“不做”），交关卡②裁定。
- **扩大 GSI 池（16–22）**：改 hypervisor 的 DSDT `_PRT`（`x86_boot.c`，hypervisor 与 DM 共用），不是 PCI 的标准 swizzle，范围更大。

### D2 内核：能内建的都内建

镜像本来就要重链（`GPIOLIB` 是 bool），所以 `INPUT_UINPUT`、`I2C_CHARDEV`、`I2C_VIRTIO`、`GPIOLIB`、`GPIO_CDEV`、`GPIO_VIRTIO` 内建，
initramfs 不放这些 `.ko`。`GPIO_MOCKUP` 是模块：它在加载时按参数建 chip，只应出现在 Service VM。`i2c_regchip` 照 `hcver` 的方式在
`build.sh` 里外部编译。删掉片段里不生效的 `CONFIG_INPUT=n`。

### D3 检查照搬 arm64，只换 x86 的差异

- Service VM 的源：`/vinput src` 建 uinput 设备，`insmod /lib/i2c_regchip.ko`，`insmod /lib/gpio-mockup.ko gpio_mockup_ranges=-1,8`
  并挂 debugfs；命令前加 `busybox`（x86 rootfs 只链了几个 applet）。
- VM2 侧：input 设备按 `/sys/bus/virtio/devices/virtio0/input/input*` 找（x86 VM2 还可能有别的 input 设备）；i2c 适配器名是
  `i2c_virtio at virtio bus 1`；gpiochip 标签 `virtio2`；中断行是 `IO-APIC 17/18/19-fasteoi virtio0/1/2`。
- VM2 内核日志里三个设备的 ID 与 class：`[1af4:1052] class 0x098000`、`[1af4:1062] class 0xff0000`、`[1af4:1069] class 0xff0000`。
- DM 退出行与 arm64 相同：`input events 9 status 1 refused 0`、`i2c ok 6 failed 2 denied 3 refused 0`、
  `gpio ok 16 failed 0 refused 8 malformed 0 events 1`，以及 `stopped, io_req N unhandled 0 hsm N`（这个 VM2 没有 eventfd 设备）。
- 常量 `INPUT_SYSFS`、`XFERS`、`MOCK` 从 `run_linux_xvm_test` 导入，与 `Qemu` 一样。

### D4 GoF 对照

没有新结构，复用 arm64 gate 的检查写法和三个 guest 工具。放弃：给 x86 另写工具（重复参数解析）。

### D5 fd 源

本票的 x86 VM2 用 2 个（evdev、gpio 线请求）；把三个设备和 rng 放在同一个 VM2 上也只有 3 个，`DM_FD_SOURCES` 不改。

```mermaid
sequenceDiagram
    participant G as gate（run_x86_linux_test.py）
    participant V0 as VM0（Service VM）
    participant DM as hyper-dm
    participant V2 as 第二个 VM2
    G->>V0: /vinput src、insmod i2c_regchip / gpio-mockup
    G->>V0: hyper-dm --vinput … --vi2c 0:50 --vgpio 0:1,3
    V0->>DM: 启动
    DM->>V2: virtio-pci slot 1–3（GSI 17–19）
    G->>V2: 读 evdev、i2c 读写、gpio 方向/值/边沿
    G->>V0: 注入输入事件、看寄存器与线、拉高 line 3
    G->>V0: kill -INT DM
    DM-->>V0: 计数行（input / i2c / gpio / stopped）
```

## 不做

- **x86 PCI INTx 共享**：一条 GSI 一个设备，x86 VM2 最多 4 个 INTx 设备。**触发**：一个 x86 VM2 要同时带 5 个及以上 INTx 设备
  （例如 x86 有了 virtio-net）。做法：`pci_core.c` 按 GSI 记断言数，0→1 拉高（有 irqfd 的设备写 irqfd），1→0 拉低。
- MSI / MSI-X（票面）。
- `DM_FD_SOURCES` 不改（D5）。
- 任何 Intel/VMX 内容。

## 验证

- `make host-test`、`make dm`、`make -s dm-x86`。
- `make test-x86`（9 个场景）：hypervisor 没改，回归。
- `make test-x86-linux X86_LINUX_IMAGE=… X86_LINUX_INITRD=…`（本票镜像）：新增三行证据 `DM-020/AMD`、`DM-021/AMD`、`DM-022/AMD`，
  原有各行不变，`x86 Linux PASS`。
- `make test-x86-dm`（同一镜像）：回归。
- `make test` / `make test-linux`：不跑，没有改共用 DM 代码或 arm64 侧。
- **变异**：每个设备两个，让 DM 的一条路径坏掉，gate 应失败；其中一个只有计数断言能看出来。

## 结果

全部在 develop `ad264e6` 上的分支、用本票镜像跑（2026-12-04，TCG，`/dev/kvm` 不可用）。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0 |
| `make dm` / `make -s dm-x86` | 退出码 0 / 0；`hyper-dm-x86` 与镜像里的 `/bin/hyper-dm` 逐字节相同 |
| `make test-x86-linux`（本票镜像） | 退出码 0，`x86 Linux PASS`。第一次运行失败在 gate 自己的正则（PCI 行的 `[vm2]` 与 `pci` 之间有时间戳），改正则后通过 |
| `make test-x86` | 退出码 0，9 个 `x86 test: PASS` |
| `make test-x86-dm`（同一镜像） | 退出码 0，`x86 DM PASS` |
| `make test` / `make test-linux` | 未跑（没有改共用 DM 代码或 arm64 侧） |

本票的 gate 输出：

```
DM-020/AMD: VM2 /dev/input/event0 (virtio-pci 00:01.0, GSI 17) is the Service VM's /dev/input/event0 'hyper vinput' (ids, properties, capabilities equal), serial hyper-vinput-01, ABS_X -100 1023 4 8 10; key, rel, abs events arrived in order; a Service VM reader saw 0 bytes (grabbed); VM2's CAPSL reached the source as 'led 1 1'; virtio0 interrupts 2; vm2 input events 9 status 1 refused 0
DM-021/AMD: VM2 i2c-0 over virtio-i2c (virtio-pci 00:02.0, GSI 18), virtio1 interrupts 7: read 0x5a, wrote 0x11 and 0x20-0x21, write-then-read ok, VM0 sees them; 0x51 failed x3 in VM2, VM0's chips got 10 -> 10 messages, 0x51 still 0x33; vm2 i2c ok 6 failed 2 denied 3 refused 0
DM-022/AMD: VM2 gpiochip0 over virtio-gpio (virtio-pci 00:03.0, GSI 19), virtio2 interrupts 25: line 1 set out high (VM0 reads 1, held by hyper-dm), line 3 read 0 then VM0's rising edge reached VM2 as an interrupt (value 1); lines 0 and 2 refused in VM2, free in VM0; vm2 gpio ok 16 failed 0 refused 8 malformed 0 events 1
```

三行计数与 arm64 gate 逐字相同；第二个 VM2 的 `stopped, io_req 1953 unhandled 0 hsm 1953`。原有各行（DM-019/AMD、DM-016/AMD、HSM-010/AMD、
HSM-011/AMD）照常；第一个 VM2 的 rng 计数 `io_req 0 ioeventfd 138 irqfd 138`。VM2 启动时 `gpio_virtio virtio2: GPIO request failed: 0`、
`… 2` 是 gpiolib 探测时读线 0、2 的方向被拒，与 arm64 相同（计入 `refused 8`）。

**镜像**（私有输出目录 `~/Music/virtual/x86-linux-gate-h290/`，合入后由架构师装到 `x86-linux-gate/`）：

| 文件 | sha256 | 变化 |
|---|---|---|
| `bzImage` | `caa2f3cb537d9105fe6077e892d0e8c6bec14934ce20a0c1c1ae45dc0cd7c3be` | D2 的内核选项（`.config` 与 h286 的只多 `GPIOLIB` 一组、`I2C_CHARDEV`、`I2C_VIRTIO`、`INPUT_UINPUT`、`IRQ_SIM`、`SERIAL_MCTRL_GPIO`） |
| `initramfs.cpio.gz` | `3872dfbc56e6455b59d98e5adb848f9dafe46b0412974a849e355a22d86d9a1a` | 加 `/vinput`、`/vgpio`、`/lib/i2c_regchip.ko`、`/lib/gpio-mockup.ko`；`/guest/` 里 VM2 的 bzImage 与 initramfs 同步 |

重建方式：`linux-src` 软链到 `x86-linux-gate-h285/linux-src`，`linux-build`、`busybox-src` 从 h286 `cp -a`，`HOSTCFLAGS` / `HOSTLDFLAGS`
指向 `x86-linux-gate/hostdeps`，`OUT=… J=4 nice -n 19 sh tests/x86/linux/build.sh`。环境里不能带 `CROSS_COMPILE`（arm64 的交叉前缀会被内核
`make` 拿去编 x86 内核，`checkbin` 报非 retpoline 编译器）。

**变异**（只换 initramfs 的 `/bin/hyper-dm`，按 `build.sh` 的 `pack` 重新打包，在锁下直接跑 `run_x86_linux_test.py`；源文件跑完恢复，恢复后
编出的 `hyper-dm-x86` 与镜像里的逐字节相同）。全部退出码 1：

| 变异 | 抓住它的断言 |
|---|---|
| A input：不 `EVIOCGRAB` | 功能：Service VM 的读者读到 `216` 字节（9 个事件） |
| B i2c：放行表不查（任何 7 位地址都转） | 功能：VM2 对 0x51 的三次访问 `rc=0`，读到 `0x33` |
| C gpio：`request` 不拒放行表外的线 | 功能：VM2 申请线 0、2 成功（`rc=0`） |
| D input：每个状态事件写回 evdev 两次 | **只有计数**：`input events 9 status 2`（Service VM 最后一行仍是 `led 1 1`） |
| E i2c：忽略 FAIL_NEXT（组内后续照常处理） | **只有计数**：`i2c ok 6 failed 0 denied 5`（读半段也被放行表拒，guest 看到的一样） |
| F gpio：放行表外的线也回答 GET_DIRECTION | **只有计数**：`gpio ok 20 failed 0 refused 4`（申请照样失败） |

**flake**：变异 E 第一次运行时 QEMU 在第一个 VM2 的 ivshmem 检查处退出（`BrokenPipeError`，日志无 hypervisor 消息；那一段不经过被改的 i2c
代码），属 H-289 的整机复位一类，日志在 `~/Music/virtual/flake-logs/h290-E-qemu-exit-ivshmem.{log,out}`；重跑一次得到上表的结果。

**fd 源**：第二个 VM2 用 2 个（evdev、gpio 线请求），没有到 `-ENOSPC`；`DM_FD_SOURCES` 不改。

**已知缺口**：
- x86 PCI INTx 不共享，一个 x86 VM2 最多 4 个 INTx 设备（见“不做”的触发条件）。
- 没有在真机上跑过；没有跑 MSI/MSI-X（票面不做）。

**时间盒**：1 天内完成。

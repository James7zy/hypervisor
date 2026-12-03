# DM-012/ARM：ECAM 与设备树的 PCI 节点（含 H-282：VM2 绑定 rtc-pl031）

**状态**：实现完成、自测通过，待关卡②（架构师）。
**Linear**：H-234（父票 DM-012）；同一次 Image 重建顺带做了 H-282（DM-015 留下的 guest RTC 驱动），见 D7。
**架构覆盖**：ARM（qemu_virt）。x86 的 PCI（CF8/CFC，DM-012/AMD）不动；本票不做 x86 的 MMCONFIG。
**时间盒**：1 天（12-03，架构师选定方案 A 起算）。到期没做完的记成已知缺口。
**风险**：R1（DM 用户态的虚拟设备与 guest 内核配置）。不改 hypervisor 代码；Stage-2 只加了"未映射"的断言。

## 现状（`git grep -n -i pci devicemodel`、`grep CONFIG_PCI guest/linux-6.12-qemu_virt.config` 核实）

- **PCI 核心已有**（DM-012/common）：`devicemodel/core/pci_core.c` 管配置空间、BAR 与它们在 DM-010 范围表里的注册；
  `hw/hostbridge.c` 是 slot 0 的主桥（1275:1275，class 0600）；`hw/virtio_pci.c` 是 virtio-pci 传输（DM-006/AMD）。
  入口 `emulate_pci_cfgrw(bus, slot, func, coff, bytes, value)` 已经处理 ECAM 才有的情况：`coff` 256–259 读 0（没有扩展
  capability），更远读全 1。头文件写明"guest 怎么到配置空间（CF8/CFC、ECAM）是 arch 的事"。
- **只有 x86 接上了**：`arch/x86/pci_conf1.c` 用 CF8/CFC 调 `emulate_pci_cfgrw`，并提供 `pci_intx_gsi`（PCI0 的 `_PRT`）。
  arm64 的 `hyper-dm` 不链接 `pci_core.c`。
- **virtio 传输是二选一**：每个 arch 只链接一个 `virtio_attach`（Makefile 注释 "each arch links one virtio transport"），arm64 是
  virtio-mmio。
- **gate 内核没有 PCI**：`guest/linux-6.12-qemu_virt.config` 第 899 行 `# CONFIG_PCI is not set`，`RTC_CLASS` 也关着（DM-015 的 D1）。
  VM2 的内核是 initramfs 里的 `/vm2/Image`，是共享 Image 的拷贝，所以 Image 一变，两行 sha256 都变。
- **VM2 的 Stage-2** 只映射 hypervisor 自己服务的 GIC 2 MB 窗口和 vuart 页；RAM 由 DM 给。其余 IPA 的 abort 都经 io_req 转给 DM
  （DM-015 的现状一节；`stage2_build_test` 的 `test_post_launched` 断言 RTC 页未映射）。
- `guest/qemu_virt.dts`（VM0/VM1 的树）没有 `pci` 节点，所以内核开 PCI 不会让 VM0/VM1 探测任何新东西。

## 决定

### D1 内核：方案 A，在私有副本里重建

架构师选方案 A：gate 内核配置加 `CONFIG_PCI=y`、`CONFIG_PCI_HOST_GENERIC=y`，同时把 H-282 的 `CONFIG_RTC_CLASS=y`、
`CONFIG_RTC_DRV_PL031=y`、`CONFIG_RTC_HCTOSYS=y` 一起加进去，其余只有 `olddefconfig` 带出来的项（`PCI_ECAM`、`PCI_HOST_COMMON`、
`PCI_MSI`、`PCI_QUIRKS`、`PCIEASPM`、`VGA_ARB`、`ARM_GIC_V2M`、`RTC_SYSTOHC`、`RTC_INTF_*`、`NVMEM` 等，见配置的 diff）。
`VIRTIO_PCI` 保持关闭。为了不打扰并行的 gate，构建在私有副本 `../linux-6.12.103-pci` 里做，共享的 `../linux-6.12.103` 与
`/tmp/initramfs.cpio.gz` 一律不碰；合入后由架构师换装（见"镜像"一节）。

### D2 地址：照 QEMU virt（highmem-ecam 关）

| 资源 | IPA / 编号 | 说明 |
|---|---|---|
| 32 位 MMIO 窗口 | `0x1000_0000`–`0x3F00_0000` | BAR 从这里分（`init_pci` 的窗口）；Stage-2 不映射，BAR 访问经范围表到设备 |
| ECAM | `0x3F00_0000`，1 MB | 只有 bus 0：32 slot × 8 function × 4 KB；`bus-range = <0 0>` |
| INTx | SPI 3–6（INTID 35–38） | slot s 的 pin p → SPI `3 + (s + p) % 4`，QEMU 的 swizzle，电平高 |
| I/O 窗口、MSI | 无 | 核心没有 I/O BAR；MSI 要 vITS（HV-021） |

守护：`guest_layout.h` 两条 `_Static_assert`（PCI 夹在 virtio 槽位之后、RAM 之前，MMIO 在 ECAM 之下；INTx 的 SPI 夹在 vuart 的
SPI 1 与 virtio 的 SPI 65 之间），`fdt.c` 一条（`GUEST_PCI_SPIS == 4`，mask 的两位 slot 才对得上）。`stage2_build_test` 断言 VM2 的
表里 ECAM 与 MMIO 窗口两端都未映射。宿主板子的 PCIe 也在 `0x3F00_0000`，但那是物理地址、只出现在 VM1 的 HV-028 测试配置里，
与 VM2 的 IPA 无关。

ECAM 只开 1 MB（一条总线），而不是 QEMU 的 16 MB：核心只实现 bus 0，`bus-range` 照实写；Linux 看到 `bus-range` 就不会抱怨
"ECAM area can only accommodate"。

### D3 ECAM 前端（`arch/arm64/pci_ecam.c`）

一个 DM-010 范围（`pci-ecam`）覆盖 ECAM 窗口，handler 把偏移拆成 bus（27:20）、device（19:15）、function（14:12）、register（11:0），
原样交给 `emulate_pci_cfgrw`。访问约定沿用核心：1/2/4 字节且对齐才生效，其余读全 1、写丢弃，**都算已处理**（不是 miss）。
8 字节读（`ldr x`）回 64 位全 1；更窄的值由 hypervisor 按访问宽度截断（`data_abort_mmio.c`），DM 不再截一次。窗口外（bus 1 起）
没有我们的范围，走 DM 的空总线：读全 1、记一行、`unhandled` 计数。

`arm64_pci_init` 与 x86 的 `x86_pci_init` 同形：`init_pci`（MMIO 窗口）→ slot 0 放主桥 → 注册 ECAM 范围。`main.c` 在 arm64 的
`--kernel` 路径里、PL031 之后调用它，并把 `pci = 1` 计入"有设备"（挂 io_req consumer）。arm64 的 `pci_intx_gsi` 就在这个文件里，
返回 HSM 线号（SPI + 32），与设备树的 `interrupt-map` 用同一组宏。

### D4 设备树节点

`fdt.c` 在 `rtc@9010000` 之后写 `pcie@3f000000`，照抄 QEMU virt 的 pcie 节点：

```
compatible = "pci-host-ecam-generic"; device_type = "pci";
#address-cells = <3>; #size-cells = <2>; #interrupt-cells = <1>;
bus-range = <0 0>; reg = <0 0x3f000000 0 0x100000>;
ranges = <0x02000000 0 0x10000000  0 0x10000000  0 0x2f000000>;
interrupt-map-mask = <0x1800 0 0 7>;
interrupt-map = <16 项：slot 0–3 × INTA–INTD → &gic 0 0 GIC_SPI 3+(s+p)%4 IRQ_TYPE_LEVEL_HIGH>;
dma-coherent;
```

没有 `msi-parent`、没有 I/O 的 `ranges` 项、没有 `linux,pci-domain`。节点总是写（`--launch-test` 的树里也有，那个 guest 不碰它），
与 DM-015 的 rtc 一样，不给 `struct guest_dt` 加开关。字符串块（不去重）全 32 个 virtio 槽时约 1.9 KB，仍在 2 KB 之内，
`guest_fdt_test` 的"全部槽位都放得下"断言守着它。

### D5 总线上只放主桥，不放 virtio-pci

架构师允许"几乎免费才放"。判断不是：arm64 已经链接 virtio-mmio 的 `virtio_attach`，再链接 `virtio_pci.c` 会重复定义，要先把
传输选择改成运行时的；guest 还要 `CONFIG_VIRTIO_PCI` 与 VM2 initrd 里的 `virtio_pci.ko`，gate 里 virtio 设备的顺序与 `unhandled`
计数也都要重写。所以本票总线上只有 00:00.0 主桥，没有 BAR 可供 sizing（`pci_core_test` 已覆盖 BAR sizing）。

后果（如实记录）：Linux 只在有 INTx pin 的设备**绑定驱动**时（`pci_assign_irq`）才解析 `interrupt-map`；主桥 pin 为 0、没有驱动，
所以这次启动里 Linux 没有走到解析。现有证据是：`guest_fdt_compare.py` 用独立写出的 QEMU swizzle 逐项比对（条目长度
= 子地址 3 + 子中断 1 + phandle 1 + GIC 地址 2 + GIC 中断 3）；gate 里 VM2 的 `/proc/device-tree/pcie@3f000000/interrupt-map`
逐字节等于期望；VM2 启动日志里 PCI 相关行没有错误或告警。**触发条件**：ARM 总线上出现第一个有 INTx 的设备（virtio-pci on arm64，
或 PCI 直通）时，gate 加 `/proc/interrupts` 的 `GICv3 35–38 Level` 行与驱动的中断计数。

### D6 GoF 对照

- **复用**：DM-010 范围表的回调注册（ACRN `register_mem`，函数指针 + `arg1`，Command/回调表的 C 形态），与 PL031、virtio-mmio
  同一种接法；PCI 核心的 `pci_vdev_ops`（bhyve/ACRN 的设备操作表，即 Strategy 的函数指针表）与 `pci_ops_hostbridge` 原样复用。
- **Adapter**：`pci_ecam.c` 与 `pci_conf1.c` 是同一个核心前面的两个适配器——把各自的访问机制（MMIO 偏移 / CF8 锁存 + CFC 端口）
  翻译成 `emulate_pci_cfgrw` 的 (bus, slot, func, reg, bytes)。这是核心头文件预留的分层，不是新抽象。
- **放弃**：给两种配置机制抽一个公共的"config access" 接口或函数指针表——两个 arch 各只有一种机制，编译期二选一已经够；
  把 ECAM 解码拆成单独导出的纯函数——经范围表的 host 测试已经能覆盖每个字段，导出只多一个接口。

### D7 H-282：VM2 绑定 rtc-pl031

同一次 Image 重建里打开 `RTC_CLASS`、`RTC_DRV_PL031`、`RTC_HCTOSYS`。DM 的 PL031（DM-015）不变；VM2 启动时 AMBA 总线绑定
rtc-pl031，注册成 `rtc0`，`RTC_HCTOSYS` 用它设系统时间。验收（与 H-234 同一次 gate）：`/sys/class/rtc/rtc0/name` 为
`rtc-pl031 9010000.rtc`、`/dev/rtc0` 存在、`hwclock -r -u` 成功；`since_epoch` 与 VM2 自己的 `date +%s` 都落在前后两次 Service VM
`date +%s` 的 ±2 s 内；启动日志有 `registered as rtc0` 与 `setting system clock`。这一组检查放在 DM-015 写 RTCLR 之前（之后
VM2 的 RTC 被有意拨快 10^6 秒）。DM-015 原有的寄存器级检查（`mmio_peek.ko`）保留：驱动绑定后它们仍然成立，坏访问的覆盖也只有
它能做。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 Linux（pci-host-generic）
    participant HV as hypervisor（EL2）
    participant DM as hyper-dm（VM0）
    participant C as PCI 核心
    G->>HV: readl 0x3F00_0000 + (dev<<15 | fn<<12 | reg)（Stage-2 未映射）
    HV->>DM: io_req（mmio_forward，经 HSM）
    DM->>DM: emulate_mem → ecam_access：拆 bus/dev/fn/reg
    DM->>C: emulate_pci_cfgrw(bus, dev, fn, reg, size)
    alt bus 0、有设备、1/2/4 字节对齐
        C-->>DM: cfgdata / vdev_cfgread 的值
    else 空 slot、非 0 function、不对齐或 8 字节
        C-->>DM: 全 1（写丢弃）
    end
    DM->>HV: IO_REQ_COMPLETE（值；hypervisor 按宽度截断）
    HV-->>G: vCPU 继续
```

## 改动

| 位置 | 内容 |
|---|---|
| `guest/linux-6.12-qemu_virt.config` | D1 的 5 个选项与 `olddefconfig` 的连带项 |
| `devicemodel/arch/arm64/pci_ecam.c`、`pci_ecam.h`（新） | ECAM 前端、`pci_intx_gsi`、`arm64_pci_init` |
| `devicemodel/arch/arm64/guest_layout.h` | PCI 的 IPA、SPI 与两条断言 |
| `devicemodel/arch/arm64/fdt.c` | `pcie@3f000000` 节点 |
| `devicemodel/core/main.c` | arm64 `--kernel` 时 `arm64_pci_init`，算作有设备 |
| `Makefile` | `hyper-dm` 链接 `pci_ecam.c`、`pci_core.c`、`hostbridge.c`；`pci_ecam_test` 进 `host-test` |
| `tests/host/pci_ecam_test.c`（新） | 解码、窗口边界、访问约定、INTx swizzle |
| `tests/host/guest_fdt_compare.py` | pcie 节点逐行比对；`--host` 的节点表 |
| `tests/host/stage2_build_test.c` | VM2 的表里 PCI 窗口未映射 |
| `tests/run_linux_xvm_test.py` | VM2 的顶层节点多 `pcie@3f000000`；枚举、配置读写、interrupt-map、负面检查；H-282 的 rtc0 |
| `tests/linux-gate.sha256` | 两行都换（新 Image；initramfs 的 Image、模块、`hyper-dm` 都换了） |

## 不做

- MSI / MSI-X（要 vITS，HV-021 没做）：节点没有 `msi-parent`。**触发**：HV-021 的 vITS 合入后，加 `msi-parent` 与核心的 MSI-X capability。
- virtio-pci 或任何新的 PCI 设备上 ARM 的总线（D5）；I/O 窗口与 I/O BAR；多总线、桥、热插拔。
- x86 的 MMCONFIG（ACPI MCFG）。
- 真板（RK3588）上的验证。

## 验证

- **host**（`make host-test`）：`pci_ecam_test`——00:00.0 的 ID、class、header type（4/2/1 字节读）；INTLINE 写读回、ID 写不进；
  slot 5 的测试设备证明 device 位与 register 位（钩子看到的 offset 与宽度）；05.1、05.7、slot 4、slot 31 全 1；`0x100` 读 0、`0xFFC` 全 1；
  窗口最后一个字被处理，窗口外、跨窗口末尾、窗口前一个字都是 `-ESRCH`；8 字节读全 1、不对齐与 3 字节读全 1、8 字节 / 不对齐 /
  跨寄存器的写不改 INTLINE；`pci_intx_gsi` 的 swizzle 与 `pci_lintr_request` 写进 INTLINE 的线号。`guest_fdt_compare.py`：
  pcie 节点逐行等于期望（interrupt-map 由脚本按 QEMU 的公式独立生成），`--host` 的节点表含它。
  `stage2_build_test`：VM2 的表里 ECAM 与 MMIO 窗口两端未映射。
- **Linux gate**（`make test-linux`，私有 Image 与 initramfs）：见"结果"。
- **变异**：见"结果"。

## 镜像（合入后架构师执行）

| 文件 | 路径 | sha256 |
|---|---|---|
| Image | `../linux-6.12.103-pci/arch/arm64/boot/Image`（6842376 字节） | `bd67015b0908a49a60f74a8f1586ca3cc6cd0cdc172297bd177eade6bc3a59fa` |
| initramfs | worktree 的 `build/gate/initramfs.cpio.gz`（7.1 MB） | `48c6b1e6f95217c2dd91a75e9d8e21f0fadf6f4f3a8b6599ac6727b06b40ac42` |

两个都已写进 `tests/linux-gate.sha256`。initramfs 以 `/tmp/initramfs.cpio.gz`（`a181e62a…`）为底，按 linux-gate devlog 的 2026-12-03（H-234）
修订重建。合入后换装（先确认共享的两个文件仍是旧的；如果已被别的票换过，就以新的为底按配方重做一遍）：

```sh
sha256sum ../linux-6.12.103/arch/arm64/boot/Image /tmp/initramfs.cpio.gz   # 31f655c3… / a181e62a…
mv ../linux-6.12.103/arch/arm64/boot/Image ../linux-6.12.103/arch/arm64/boot/Image.pre-pci
cp ../linux-6.12.103-pci/arch/arm64/boot/Image ../linux-6.12.103/arch/arm64/boot/Image
cp .claude/worktrees/arm-dm-pci/build/gate/initramfs.cpio.gz /tmp/initramfs.cpio.gz
sha256sum -c tests/linux-gate.sha256
```

只换 `Image` 文件，共享源目录的 `.config` 与模块产物仍是旧配置；之后要在共享树里编模块（`hsm.ko`、`mmio_peek.ko`）的票，应先把
`guest/linux-6.12-qemu_virt.config` 拷进去重编，或者直接以 `../linux-6.12.103-pci` 为 `make -C` 的树。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`pci_ecam PASS (56 assertions)`，`guest_fdt PASS (54 assertions)`，`guest_fdt_compare PASS (6 shared nodes)`，`--host PASS (49 host nodes, 10 guest nodes)`，`stage2_build: 18435 assertions, 0 failed` |
| feat 提交单独 | 用临时 index 拼出只含 feat 的树，`git archive` 到空目录：`make host-test` 退出码 0，`make dm` 退出码 0 |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（42 个 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_IMAGE=…-pci/…/Image LINUX_INITRD=…/build/gate/initramfs.cpio.gz` | 第 5 轮退出码 0（`Linux XVM PASS`），见下 |
| `make dm-x86` | 退出码 0；`main.c` 新旧两版用 host gcc 按 x86 头文件编成目标文件，`.text` 逐字节相同 |
| `test-x86-dm` / `test-x86` | 未跑：x86 DM 的代码不变（上一行） |

Linux gate 第 5 轮的本票输出：

```
DM-014/ARM: VM2's device tree from the Service VM's: apb-clk chosen cpus interrupt-controller@8000000 memory@40000000 pcie@3f000000 pl011@9000000 psci rtc@9010000 timer virtio_mmio@b000000 virtio_mmio@b000200 virtio_mmio@b000400; hsm only in VM0
DM-012/ARM: VM2 pci-host-generic enumerated 00:00.0 Class 0600: 1275:1275; ECAM config read/write ok (INTLINE 0x5a, IDs read-only); 9 PCI boot lines, none an error
H-282: VM2 rtc0 is rtc-pl031 9010000.rtc, since_epoch 33 and date 33 within Service VM [33, 33]; hwclock: Thu Jan  1 00:00:33 1970  0.000000 seconds
DM-005/ARM: ... vm2 stopped, io_req 1086 unhandled 1 hsm 1086
```

VM2 的启动日志：`pci-host-generic 3f000000.pcie: ECAM at [mem 0x3f000000-0x3f0fffff] for [bus 00]`、`root bus resource [mem 0x10000000-0x3effffff]`、
`pci 0000:00:00.0: [1275:1275] type 00 class 0x060000 conventional PCI endpoint`、`rtc-pl031 9010000.rtc: registered as rtc0`。
VM0 / VM1 的全部既有检查照常通过（同一轮）。Service VM 自己没有 RTC，时钟从 epoch 起走，所以 H-282 比较的是 33 s 附近的值；
比较本身成立（VM2 的时间来自 DM 的 PL031，而 PL031 读的就是 Service VM 的时钟）。

前 4 轮失败都是 gate 脚本或打包问题，不是 DM：第 1 轮 initramfs 里的 `hyper-dm` 是加 fdt 节点之前编的（重编重打包）；第 2 轮 `ls` 输出带颜色转义
（改成 `echo *`）；第 3 轮 `hexdump` 不以换行结尾，gate 的应答模式等不到行首的 END（补 `echo`）；第 4 轮 busybox `dmesg` 没有时间戳，
按 `[` 过滤把行全滤掉了（改为非空行）。

**变异**（都在副本或临时改动上做，判定后恢复）：

| 变异 | 结果 |
|---|---|
| ECAM 解码：device 位右移 16 / function 位右移 13 / register 掩码 `0xFF` | 各自被抓（`pci_ecam_test`） |
| 8 字节读不回 64 位全 1 | 被抓 |
| 不注册 ECAM 范围 / 不放主桥 | 各自被抓 |
| `pci_intx_gsi` 少加 32 / swizzle 改成 `slot + 2 * pin` | 各自被抓（只用 `slot` 的那一版因 `pin` 未用而编译失败，也算被抓，但换了一版确认断言本身能抓） |
| `GUEST_PCI_ECAM_SIZE` 改 2 MB | `pci_ecam_test` 存活（它按宏取窗口末尾，不独立断言大小），`guest_fdt_compare.py` 抓住（`reg` 写死 1 MB） |
| 设备树：去 `device_type` / `bus-range` 改 0-1 / INTx 改边沿 / 加 `msi-parent` / 去 `dma-coherent` / swizzle 改 `slot + 3 * pin` | 各自被抓（`guest_fdt_compare.py`） |
| `GUEST_PCI_MMIO` 压到 virtio 窗口 / `GUEST_PCI_SPI` 改成 vuart 的 1 | 编译期 `_Static_assert` 失败 |
| VM2 的 `vm_configs` 加一个覆盖 ECAM 首页、ECAM 末页、MMIO 末尾两页的 `dev_win` | 各自被抓（`stage2_build_test` 断言失败） |
| 同上，覆盖 MMIO 首页 `0x1000_0000` | `stage2_build_test` 段错误退出（非 0，算被抓，但不是断言抓的；原因未查） |
| gate：DM 的 ECAM device 位右移 16（私有 initramfs，临时换第 2 行 sha） | 被抓：`make test-linux` 退出码 2，VM2 枚举出 `00:00.0` 与 `00:01.0` 两个主桥 |

开发中试过让 dtc 校验 interrupt-map：DTC 1.7.0 对 DTB 输入、甚至对一个条目少一格的 interrupt-map 都不告警，这项检查没有效果，删掉了。

**已知缺口**：
- Linux 还没有真正解析过 `interrupt-map`（D5）。**触发**：ARM 总线上第一个有 INTx 的设备。
- MSI / MSI-X（没有 `msi-parent`）。**触发**：HV-021 的 vITS 合入。
- guest 复位（DM-003）不复位 PCI 配置空间：`init_pci` 只在启动时调用，命令寄存器、INTLINE 之类跨 guest 重启保留。现在总线上只有主桥、
  Linux 会重新枚举，不影响；**触发**：第一个带 BAR 或 INTx 的设备上 ARM 总线时，在复位路径里复位配置空间。
- 没有在真板上跑过。

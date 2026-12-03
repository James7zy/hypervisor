# DM-015/ARM：DM 里的 PL031 vRTC，给 VM2 墙上时钟

**状态**：实现完成、自测通过，待关卡②（架构师）。验收口径由架构师在开工后定为“方案 3”（见 D1），本文按它写。
**Linear**：H-169（父票 DM-015）。**架构覆盖**：ARM（qemu_virt）。x86 的 CMOS RTC 是后续的 AMD / Intel 子票，不在本票。
**时间盒**：1 天（12-03）。到期没做完的部分记成已知缺口。
**风险**：R1（DM 用户态的虚拟设备）。不碰 Stage-2、vGIC 与 hypervisor；只多一个 DM 转发的 MMIO 窗口。

## 现状（`git grep -n -i 'rtc\|pl031\|wallclock'` 核实）

- DM 没有任何 RTC。`devicemodel/` 里没有 `rtc` / `pl031`；`guest/qemu_virt.dts` 也没有 RTC 节点，VM0 / VM1 同样没有。
- **gate 内核没有 RTC 驱动**：`guest/linux-6.12-qemu_virt.config` 第 1302 行 `# CONFIG_RTC_CLASS is not set`（因此 `RTC_DRV_PL031`
  也没有）。`../linux-6.12.103/.config` 相同，`Image` 的 sha256 等于 `tests/linux-gate.sha256` 第 1 行（`31f655c3…`），
  其中没有 `pl031` 字串。VM2 跑的 `/vm2/Image` 也是这个文件（`initramfs-init.sh` 第 19 行：两个 VM 同一个 Image）。
- **gate 内核也没有 `/dev/mem`**：同一份配置第 1183 行 `# CONFIG_DEVMEM is not set`；`UIO`、`DEBUG_FS` 也关着。BusyBox 有 `devmem`
  applet，但它要打开 `/dev/mem`，在这个内核上用不了。`CONFIG_MODULES=y`、`MODULE_SIG` 关、`ARM_AMBA=y`。
- DM 的 MMIO 设备都走 DM-010 的范围表：`register_mem(&(struct mem_range){ handler, arg1, base, size })`，`dm_emulate_mmio`
  → `emulate_mem` 分派；没有范围接的访问按“空总线”处理（读全 1、记一行、`unhandled` 计数）。virtio-mmio
  （`hw/virtio_mmio.c`）对寄存器区的约定是“只认 32 位对齐访问，其余读 0、写丢弃”，算已处理。
- VM2 的 Stage-2 只映射 DM 给的 RAM；hypervisor 自己服务 GIC 的 2 MB 窗口和 vuart 那一页（`0x0900_0000`），其余 IPA 的数据
  abort 都经 io_req 转给 DM（`data_abort_mmio.c` 的 `mmio_forward`）。`guest_layout.h` 里已用：GICD/GICR `0x0800_0000`
  起、vuart `0x0900_0000`、virtio-mmio `0x0B00_0000` 起，RAM `0x4000_0000` 起。
- `hyper-dm --kernel` 只有在有设备时才挂 io_req consumer（`main.c` 的 `devices`），否则只等 lifeline 事件。

## 决定

### D1 验收口径：寄存器级证据，不靠 guest 驱动

架构师决定（开工后，“方案 3”）：本票不重建共享 Linux Image，也不改 `tests/linux-gate.sha256` 第 1 行。gate 里不查
`/dev/rtc0`、`hwclock`，改查寄存器：VM2 的设备树有 `rtc@…`；PrimeCell ID 正确；RTCDR 与 Service VM 的 `date +%s` 一致；
写 RTCLR 只移动 VM2 的时钟，Service VM 的时钟不变；坏访问按 DM 的 MMIO 约定处理，DM 不退出。
**guest 绑定 rtc-pl031、`hwclock` 是后续票 H-282**，下次因别的原因重建 gate 镜像时一起做（加 `CONFIG_RTC_CLASS=y`、
`CONFIG_RTC_DRV_PL031=y`）。

架构师原话是“用 VM2 里的 `devmem`”。开工后核实 gate 内核没有 `/dev/mem`（见现状），所以换成 **`mmio_peek.ko`**：一个约
60 行的树外模块，按模块参数做 1–8 次 1 / 4 字节读或写，读到的值留在 `/sys/module/mmio_peek/parameters/val`。它和 `hsm.ko`
一样对着同一棵内核树构建（`guest/mmio_peek/`，单独一个目录，不动 `hsm.ko` 的 Kbuild 与配方），放进 VM2 的 initrd。**Image 不变**，只多一个模块文件，
第 2 行 sha256 本来就要因 `hyper-dm` 而变。PrimeCell ID 另有一条不靠模块的证据：AMBA 总线在 guest 启动时自己读
`0xFE0–0xFFC`，读对了才在 `/sys/bus/amba/devices/9010000.rtc/id` 给出 `00141031`（rtc-pl031 按掩码 `0x000fffff` 匹配 `0x00041031`）。

### D2 位置：`0x0901_0000`，4 KB，不带中断

IPA 取 QEMU `virt` 放 PL031 的地方 `0x0901_0000`（`GUEST_RTC_BASE`）：在 vuart 页之后、virtio 窗口之前，不在 GIC 2 MB 窗口里，
VM2 的 Stage-2 不映射它，访问会转给 DM。守护：`guest_layout.h` 的 `_Static_assert`（在 vuart 页与 virtio 窗口之间），
`stage2_build_test` 断言 VM2 的表里它未映射且不是 vuart 页。

节点照抄 QEMU 的 `pl031@9010000`，只是名字用通用的 `rtc@9010000`、**没有 `interrupts`**：
`compatible = "arm,pl031", "arm,primecell"`，`reg`，`clocks = <&apb-clk>`，`clock-names = "apb_pclk"`（AMBA 总线读 ID 前要
使能 `apb_pclk`）。节点总是写，`--launch-test` 的树里也有：那个 guest 不碰它。

### D3 闹钟中断：不做

RTCMR、RTCIMSC 可读写并保留，RTCRIS、RTCMIS 恒为 0，RTCICR 写了无事可清，节点没有 `interrupts`。理由：
DM 现有的线路径只服务 virtio 槽位（线表从 `GUEST_VIRTIO_GSI` 起，一槽一线，`guest_check` 要求线都在表里），给 RTC 一条线
要扩线表或另开一段 SPI，还要一个 timerfd（`dm_add_fd`）在到点时拉电平、`RTCICR` 时放下——这不是“几乎免费”。没有
`interrupts` 时 rtc-pl031 不注册闹钟功能（驱动按 `adev->irq[0]` 判断），guest 读写时间不受影响。需要闹钟时再开票。

### D4 寄存器模型

计数器 = Service VM 的 `time(NULL)`（`CLOCK_REALTIME` 秒）+ `offset`，模 2^32。

| 偏移 | 寄存器 | 读 | 写 |
|---|---|---|---|
| `0x000` | RTCDR | `now + offset` | 忽略（只读） |
| `0x004` | RTCMR | 上次写的值 | 保存 |
| `0x008` | RTCLR | 上次写的值（TRM） | 保存，`offset = v - now` |
| `0x00C` | RTCCR | 1（一直在走） | 忽略（start 位不能清） |
| `0x010` | RTCIMSC | bit 0 | 保存 bit 0 |
| `0x014` / `0x018` | RTCRIS / RTCMIS | 0（D3） | 忽略 |
| `0x01C` | RTCICR | 0（只写） | 忽略 |
| `0xFE0–0xFFC` | PeriphID0–3、PCellID0–3 | `31 10 14 00` / `0D F0 05 B1` | 忽略 |
| 其余 | 保留 | 0 | 忽略 |

- **访问约定**沿用 virtio-mmio：不是 32 位或不对齐，读 0、写丢弃，返回“已处理”。窗口外（`0x0901_1000` 起）不是本设备，
  走 DM 的空总线（读全 1，记一行）。
- **按 VM**：一个 DM 进程只服务一个 VM，状态是 `pl031.c` 里的静态变量，所以 offset 天然按 VM；DM 从不写宿主时钟。
- **guest 复位不清 offset**：DM-003 的复位只重置 virtio 设备（`virtio_reset_all`），RTC 像带电池的那样跨重启保留。
- **宿主时钟被调**（`date -s`、NTP 跳变）时 VM2 的时间跟着移，与 QEMU `-rtc clock=host` 一致；不另存基准。
- 2106 年回绕是 PL031 32 位计数器本身的上限，不处理。

### D5 GoF 对照

- 沿用 DM-010 范围表的**回调注册**（ACRN `register_mem` 的函数指针 + `arg1`，算 Command / 回调表的 C 形态），与 virtio-mmio、
  testdev 同一种接法：`pl031_init(ipa)` 注册一个 `mem_range`，不新增注册接口。
- 寄存器逻辑拆成纯函数 `pl031_read` / `pl031_write`（显式传入 `now`），handler 只做访问约定与取时间：便于 host 测试，
  不是新模式。
- 放弃 **State**（按 RTCCR 启停切换行为对象）：PL031 一旦启动就停不了，只有一个状态。
- 放弃为 RTC 抽一个“时钟源” **Strategy**（可换 `time()` / 单调钟 / 固定值）：只有一种实现，测试直接调纯函数传 `now`。
- 放弃把 `rtc` 做成 `struct guest_dt` 的开关（像 `virtio_slots`）：`--kernel` 启动的 VM 总有 RTC，开关只会多一个永远为 1 的字段。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 Linux
    participant HV as hypervisor（EL2）
    participant HSM as HSM（VM0 内核）
    participant DM as hyper-dm（VM0）
    G->>HV: ldr/str 0x0901_0xxx（Stage-2 未映射，数据 abort）
    HV->>HSM: io_req（mmio_forward），vCPU 阻塞
    HSM-->>DM: IO_REQ_WAIT 返回
    DM->>DM: emulate_mem → pl031_access：32 位对齐？
    alt 是
        DM->>DM: pl031_read / pl031_write（now = time(NULL)）
    else 否
        DM->>DM: 读 0 / 写丢弃
    end
    DM->>HSM: IO_REQ_COMPLETE（读的值）
    HSM->>HV: done，vCPU 继续
```

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/hw/pl031.c`、`devicemodel/include/pl031.h`（新） | 寄存器模型与 `pl031_init` |
| `devicemodel/arch/arm64/guest_layout.h` | `GUEST_RTC_BASE` 与位置断言 |
| `devicemodel/arch/arm64/fdt.c` | `rtc@9010000` 节点（pl011 之后） |
| `devicemodel/core/main.c` | arm64 `--kernel` 时注册 RTC；有 RTC 就挂 consumer |
| `Makefile` | `hyper-dm` 加 `pl031.c`；`pl031_test` 进 `host-test` |
| `guest/mmio_peek/`（新：`mmio_peek.c`、`Makefile`） | gate 用的 MMIO 读写模块 |
| `tests/host/pl031_test.c`（新） | 寄存器模型与范围表上的访问 |
| `tests/host/guest_fdt_compare.py` | rtc 节点内容；`--host` 的节点表 |
| `tests/host/stage2_build_test.c` | VM2 的表里 RTC 未映射 |
| `tests/run_linux_xvm_test.py` | VM2 的顶层节点多 `rtc@9010000`；寄存器级检查；重启后 offset 仍在 |
| `tests/linux-gate.sha256` | 第 2 行：换了 `/hyper-dm`、VM2 initrd 加 `mmio_peek.ko` |

## 不做

- guest 的 RTC 驱动、`/dev/rtc0`、`hwclock`（D1，H-282）；不重建共享 Image。
- 闹钟中断（D3）；RTC 直通；x86 CMOS RTC。
- 每个 VM 可配的时区 / 起始时间：offset 只由 guest 写 RTCLR 决定。

## 验证

- **host**（`make host-test`）：`pl031_test`——八个 ID；复位后 RTCDR = 宿主时间；RTCLR 装载后随宿主时间走、RTCLR 读回装载值、
  装载值小于宿主时间时 offset 回绕；RTCDR / RTCCR / RTCRIS / RTCMIS 写了不变，RTCCR 恒 1；RTCMR、RTCIMSC（只 bit 0）保存；
  匹配时间到了 RIS / MIS 仍 0；RTCICR 与保留字读 0、写不影响别的寄存器。经 `emulate_mem`：重复注册 `-EEXIST`；
  RTCDR 等于 `time()`；装载一天后 RTCDR 跟着走；1 字节、不对齐 4 字节、8 字节读都得 0 且算已处理；2 字节和不对齐写不改
  RTCLR；`0xFFC` 是最后一个寄存器，`0x1000` 不归本设备（`-ESRCH`）。`guest_fdt_compare.py`：rtc 节点逐行等于预期，`--host`
  的节点表含它；`stage2_build_test`：VM2 的表里它未映射。
- **Linux gate**（`make test-linux`，私有 initramfs）：VM2 的顶层节点多 `rtc@9010000`；`/sys/bus/amba/devices/9010000.rtc/id`
  为 `00141031`（rtc-pl031 按掩码 `0x000fffff` 匹配 `0x00041031`）；`mmio_peek` 读八个 ID；RTCDR 落在前后两次 Service VM `date +%s` 之间；VM2 写 RTCLR = RTCDR + 10^6 后，
  RTCLR 读回、RTCDR 在 [RTCLR, RTCLR + 经过秒数 + 1]，Service VM 的时间只走了这么多；VM2 写 RTCDR 后它不变；RTCRIS、RTCMIS、
  RTCICR、`0x020` 读 0；`0x0901_0001` 的 1 字节读得 0；DM 结束行仍是 `unhandled 0`（坏访问都按约定处理，不是 miss），之后
  virtio 与重启照常；VM2 重启后 RTCDR 仍 ≥ 装载值。
- **`make test`**：DM 不在其中，作为回归跑。`test-x86-dm`：`main.c` 是共享文件，但改动都在 `#ifdef GUEST_VIRTIO_BASE`
  里，x86 DM 不链接 `pl031.c`；跑 `make dm-x86` 编译确认（见结果）。
- **变异**：见“结果”。

## initramfs（合入后架构师执行）

本分支的镜像在 worktree 的 `build/gate/initramfs.cpio.gz`，基于 `/tmp/initramfs.cpio.gz`（`29ef030f…`）：根目录换
`/hyper-dm`（`make dm`），`/vm2/initrd.cpio.gz` 里加 `mmio_peek.ko`（linux-gate devlog 的 H-169 修订有配方）。

新镜像 sha256 `a181e62a098890779a4cdff1cb7d99dcfd053337b54b944a7daf2901f54f0614`（已写进第 2 行）。合入后装到共享位置
（先确认 `/tmp` 上的仍是 `29ef030f…`，即没有别的票已经换过；换过就以那个为底按 devlog 配方重做一遍）：

```sh
sha256sum /tmp/initramfs.cpio.gz        # 期望 29ef030fb71283a61b46f3f5221d4a42b912a2b71790de91b9ddf79da4a9b4db
cp .claude/worktrees/arm-vrtc/build/gate/initramfs.cpio.gz /tmp/initramfs.cpio.gz
sed -n 2p tests/linux-gate.sha256 | sha256sum -c -   # a181e62a…
```

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`pl031 PASS (37 assertions)`，`guest_fdt_compare PASS (6 shared nodes)`，`--host PASS (49 host nodes, 9 guest nodes)` |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（每组 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_INITRD=…/build/gate/initramfs.cpio.gz` | 退出码 0（`Linux XVM PASS`）；`DM-015/ARM: VM2 rtc@9010000 amba id 00141031; RTCDR 32 within Service VM [32, 32]; RTCLR 1000032 -> RTCDR 1000033, Service VM 33; RTCDR write ignored, RIS/MIS/ICR/reserved and a byte read 0`；DM 结束行 `io_req 849 unhandled 0 hsm 849`，重启后的 RTC 检查通过。第一轮退出码 2：gate 期望的 AMBA id 写成了 `00041031`，实际 `00141031`（PeriphID2 的高 4 位是版本 1），改期望后重跑 |
| `make dm-x86` | 退出码 0；`main.c` 新旧两版用 x86 编译器编成目标文件，`.text` 逐字节相同 |
| `test-x86-dm` / `test-x86` | 未跑：x86 DM 的代码不变（上一行） |

**变异**（都在副本上做，判定后恢复）：

| 变异 | 结果 |
|---|---|
| RTCLR 不装载计数器 / offset 符号反了 | 被抓（`pl031_test`） |
| ID 表错位一格 / PeriphID1 与 PCellID1 对调 | 被抓 |
| RTCCR 读 0 / RTCIMSC 不只留 bit 0 / RTCLR 读成计数器 | 各自被抓 |
| RTCDR 可写 / 保留字 `0x020` 读出计数器 / 匹配时 RTCRIS 置位（闹钟） | 各自被抓 |
| 去掉访问宽度检查 / 去掉对齐检查 / 窗口 8 KB | 各自被抓（对齐检查起初存活：不对齐偏移都落进“读 0”的默认分支；补了 `0xFE2` 的 4 字节读，否则会读出 PeriphID0） |
| 设备树：rtc 节点去掉 `clocks` / 加 `interrupts` / 去掉 `arm,primecell` / `reg` 改 8 KB | 各自被抓（`guest_fdt_compare.py`） |
| `GUEST_RTC_BASE` 改成 vuart 的 `0x0900_0000` | 编译期 `_Static_assert` 失败 |
| gate：DM 里 RTCDR 可写 | 被抓：`make test-linux` 退出码 2，`AssertionError: (1000033, 0)` |

`stage2_build_test` 新加的“VM2 的表里 RTC 未映射”没有做变异：要让它失败得改 hypervisor 的 `vm_configs[2]`，给它一个覆盖
`0x0901_0000` 的设备窗口，超出本票范围；它是防以后有人这样改的守卫。

**已知缺口**：guest 不绑定 rtc-pl031、没有 `/dev/rtc0` / `hwclock`（D1，H-282）；没有闹钟中断（D3）；没有在真板上跑过。

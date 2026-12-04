# DM-013：实时 VM 不依赖 DM（裁剪设备、绕开 DM）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**Linear**：H-156（DM-013）。
**架构覆盖**：DM 两个 arch 共用（`core/main.c`、`core/launch.c`），arm64 的设备树、x86 的 ACPI 表与命令行各一处；hypervisor 只改 x86 的
`io_fwd.c` 一行。gate 覆盖 arm64（`make test-linux`）和 AMD（`make test-x86-linux`）。
**ABI**：不变（1.8）。`hsm_test vmop` 多一个 `pause`，只是测试工具。
**风险**：R1。DM 的启动与退出策略、设备树 / ACPI 表的内容；hypervisor 只少转发一类 VM 的访问，不碰调度、Stage-2、生命周期。
**不做**：hypervisor 侧的 PCI 配置空间模拟（HV-037）。

## 现状：DM 停住或退出时，今天会发生什么

都是读代码再在 gate 上核对过的（`guest/hsm/hsm_main.c`、`devicemodel/core/{dm,launch}.c`、两个 arch 的转发路径）：

1. **关 HSM 的 fd 不销毁 VM。** `hsm_release` 只把这个 fd 拿着的请求放回 `ready`；consumer 留着，处于 detached 状态，等同一 VM 的下一个
   DM 接手（H-245）。HSM 不持有 VM 对象，生命周期全在 hypervisor（ADR-0037）。
2. **vCPU 会卡在 io_req 上。** post-launched VM 访问 hypervisor 不认领的地址时，请求发进它的 io_req 页，vCPU 进入 `BLOCKED_IO`，等
   `HC_IO_REQ_DONE`。arm64 是任何没有 hypervisor 区域的 MMIO，x86 是 CF8–CFF 和任何不认领的 NPF。DM 停住（SIGSTOP）时，访问 DM 设备的
   vCPU 就停在那里；没有 consumer 时，请求永远没人收。
3. **没有轮询。** HSM 的 consumer 线程由 upcall 中断唤醒（HSM-007），DM 在 `ppoll` 里睡。ACRN 的 `IO_COMPLETION_POLLING` 是 hypervisor
   轮询完成状态，用来缩短 io_req 的往返；这里没有这种模式。
4. **DM 退出。** SIGTERM / SIGINT 走 `launch_stop`：暂停到静止、销毁、清零 RAM。SIGKILL 时 VM 留下来，consumer 变成 detached。
5. **每个 DM 拉起的 VM 都离不开 DM。** 不给任何选项，arm64 的 DM 也会给 VM2 一个 PL031（DM-015）和一条 ECAM 上的 PCI 总线（DM-012/ARM），
   x86 会给 CF8/CFC 后面的 PCI 总线（DM-012/AMD）。所以 VM2 开机时要扫 PCI 总线，读 RTC 时也要等 DM。

H-118 之后的 `--rtvm` 只管 pCPU（独占、不设量子），这五条都没变。gate 里实时 VM2 还带着全部 virtio 设备。

## ACRN 怎么对待 RTVM（`is_rtvm`），哪些照搬、哪些不搬

| ACRN | 位置 | 这里 |
|---|---|---|
| `GUEST_FLAG_RT` + `IO_COMPLETION_POLLING` | `vmmapi.c` `vm_create` | RT 标志已由 H-118 设置。轮询不搬：实时 VM 根本没有 io_req，比轮询更彻底 |
| RTVM 的 vRTC 放在 hypervisor | hypervisor `vm.c`、`vrtc.c` | **不搬**：实时 VM 没有 RTC（见 D2） |
| DSDT 不描述 PIC | `lpc.c` | 不适用：我们的表本来就没有 PIC。x86 实时 VM 用静态 VM 的表（D2） |
| MADT 没有 IRQ0 → pin 2 的覆盖 | `acpi.c` | 不适用：表里没有 PIT |
| 不允许 GVT-D | `passthrough.c` | 不适用：没有 GVT-D |
| 销毁时不清零 RTVM 的内存（“RTVM may still run”） | `vmmapi.c` `vm_unsetup_memory` | 照搬：DM 留下运行中的实时 VM 时不清零（D4） |
| 监控命令拒绝销毁 RTVM | `command_handler.c` | 照搬它的结果：DM 退出时不销毁运行中的实时 VM（D4） |
| hypervisor 对运行中的 RTVM 忽略 pause，guest 关机后才行 | hypervisor `vm.c` `pause_vm`、`poweroff_if_rt_vm` | **不搬**：Service VM 仍能暂停、销毁它。DM 退出后只有 Service VM 能收拾这个 VM，hypervisor 不改 |
| RTVM 仍可以用 virtio（只是别放在实时路径上） | — | **不同**：这里一律拒绝 DM 模拟的设备（架构师的范围决定，D1） |

## 决定

### D1 带 `--rtvm` 时拒绝 DM 模拟的设备

`--rtvm` 加上 `--vcon`、`--vblk`、`--vnet`、`--vrnd`、`--vinput`、`--ivshmem`、`--vi2c`、`--vgpio` 中的任何一个，DM 在打开 HSM 之前就退出，
退出码 1，stderr 一行（按上面的顺序报第一个）：

```
dm: vm2 real-time: --vblk refused, the device model would emulate it
```

这些都是 guest 运行期会访问的设备（队列通知、配置空间、BAR），DM 一停，访问它们的 vCPU 就停。

允许的只剩 hypervisor 自己模拟的设备（vUART、vGIC、定时器、PSCI，x86 的 vLAPIC / vIOAPIC / 16550 / 电源寄存器）和直通设备。
今天 `--pt` 只能和 `--launch-test` 一起用，`--kernel` 启动的 VM 拿不到直通设备，所以 DM 的设备选项白名单实际是空的。代码里用 `shortcut:` 注释
写明了：等 `--kernel` 启动的 VM 能接直通设备（需要设备树节点或 ACPI）时，再在这里放行 `--pt`。

### D2 实时 VM 也没有 DM 自带的 RTC 和 PCI 总线，因此没有 io_req client

`main.c` 遇到 `--kernel --rtvm` 直接调用 `launch_boot(..., st = NULL, ...)`：不建 PL031，不建 PCI 总线，不挂 io_req client，只等 guest 的
电源事件（`dm_wait_event`，DM-003）。guest 也不知道有这些设备：

- arm64：`struct guest_dt` 多一个 `rtvm`，`guest_fdt_build` 不写 `rtc@9010000` 和 `pcie@3f000000`。VM2 的设备树只剩
  `apb-clk chosen cpus interrupt-controller memory pl011 psci timer`。
- x86：`guest_load` 给实时 VM 静态 VM 的表和命令行：`pci_mmio_size = 0`（DSDT 没有 PCI0），默认命令行是 `X86_BOOT_LINUX_CMDLINE`
  （带 `pci=off`）。`--bootargs` 仍然整行替换。

RTC 被拿掉而不是像 ACRN 那样搬进 hypervisor：arm64 的 hypervisor 没有 PL031，x86 的 DM 从来没模拟过 CMOS。实时 VM 的时间来自架构定时器 /
TSC，开机墙上时间从 1970 开始。等真有实时 guest 需要墙上时间时，再做 hypervisor 侧的 vRTC（ACRN 的做法）。

### D3 x86：hypervisor 不为实时 VM 转发

`x86_io_forwards` 改成 `post-launched && !rt`。端口和 MMIO 就像静态 VM 一样留在 hypervisor：不认领的端口读全 1，不认领的 NPF 不再算 DM 的。
这一行的作用是：用户给实时 VM 一个不带 `pci=off` 的 `--bootargs` 时，Linux 仍会探测 CF8；没有这一行，这次访问会发进一个没人收的 io_req
页，vCPU 永远卡在开机，有了这一行，它读到全 1，没有 PCI 也照样开机。

arm64 不加对应的判断：guest 只能从设备树知道 DM 的地址范围，D2 已经把它们拿掉。实时 guest 访问一个野地址时，vCPU 会卡在没人收的 io_req 上
（pCPU 照常空闲，VM 仍能暂停和销毁）。这和今天的结果一样，也和加了判断后的结果（停住 vCPU 并打一行日志）一样。

### D4 DM 停住与退出

- **停住（SIGSTOP）**：实时 VM 没有任何东西要 DM 处理，vCPU 不受影响。只有 guest 自己的复位 / 关机要等 DM：vCPU 已经由 hypervisor 停下，
  事件留在 eventfd 里，DM 恢复后照常处理。这是 guest 自己让出 CPU，不算被拖慢。
- **退出**：DM 收到 SIGTERM / SIGINT 时，如果实时 VM 还在运行（`dm_wait_event` 因信号返回，而不是因为 guest 的事件），DM 不暂停也不销毁它：
  注销 eventfd，解除自己的 RAM 映射，打印 `dm: vm2 real-time, left running`，退出码 0。VM 的 RAM 仍由 HSM 钉住（ADR-0038 规则：直到 VM
  DESTROY 才释放），**不清零**（VM 正在用；ACRN 同样不清零 RTVM 的内存）。SIGKILL 时本来就是这样。
  - guest 自己的复位或关机之后，没有 DM 再管它：VM 停在“全部 vCPU 关闭”的状态，pCPU 空闲。Service VM 用 `VM_PAUSE` + `VM_DESTROY`
    收拾（gate 用 `hsm_test vmop pause/destroy`），destroy 时 HSM 释放 RAM。
  - 出错退出（查询失败、未知的电源事件、加载失败）和 guest 已发事件时收到信号，仍按原来的流程销毁。
  - 新的 DM 不能接管一个留下的实时 VM（`VM_CREATE` 返回 EEXIST）。没有做“接管”：要有接管需求再做，那时 DM 要能在不重建的情况下重新挂 eventfd。

选择“留下”而不是“干净地销毁”：本票的目标是 DM 停住或重启时实时 VM 不受影响。如果 DM 退出就销毁 VM，那么 DM 一重启就会杀掉实时 VM。
两种都不会挂住 pCPU：留下的 VM 继续占着自己的 pCPU，关机后 pCPU 空闲。

### 设计模式（GoF）检查

- **Null Object**（给实时 VM 一个“什么都不做”的设备表 / consumer）：没有采用。`launch_boot` 本来就支持 `st == NULL`（不挂 io_req client，只等
  电源事件，DM-003 的无设备路径），直接复用，不新增对象。
- **Strategy**（按 RT / 非 RT 选不同的启动策略对象）：放弃。差别只有三处：设备树少两个节点、x86 的表与命令行、退出时是否销毁。用策略对象属于
  CLAUDE.md 说的“为了用模式而加间接层”。
- **Template Method**：`launch_boot` 的步骤（create → load → start → wait → stop）对 RT 不变，只是最后一步多一个分支，不需要钩子。
- arch 的一半（`guest_load`、`guest_fdt_build`）仍是现有的链接期 Strategy（`launch.h`），只是多读一个 `rtvm`。

## 时序

```mermaid
sequenceDiagram
    participant DM as hyper-dm --rtvm
    participant H as hsm.ko
    participant HV as hypervisor
    participant G as VM2（实时）
    DM->>DM: 设备选项检查：有 --vblk 等就退出 1
    DM->>H: VM_CREATE、VM_SET_AFFINITY(RT)、SET_MEMSEG
    DM->>DM: guest_load：设备树无 rtc / pcie（x86：无 PCI0，pci=off）
    DM->>H: SETUP_EVENT_FD、VM_START（不挂 io_req client）
    H->>HV: HC_VM_START
    HV->>G: 进入 vCPU（独占 pCPU，无量子）
    Note over DM: SIGSTOP：DM 停住
    G->>HV: 定时器等退出，原地处理后返回 guest
    Note over G: 没有访问会发进 io_req（x86：rt 不转发）
    Note over DM: SIGCONT + SIGTERM
    DM->>H: 注销 eventfd，close
    DM->>DM: 打印 "real-time, left running"，退出 0
    G->>HV: guest 自己关机（PSCI SYSTEM_OFF / S5）
    Note over H: Service VM：VM_PAUSE、VM_DESTROY，HSM 释放 RAM
```

## 测试

- host（`make host-test`）：
  - `guest_fdt_test`：RT 的树没有 `rtc@9010000`、`pcie@3f000000`，有 `pl011@9000000`、`apb-clk`，比普通的树短。
  - `dm_x86_load_test`：RT 的 ACPI 区没有 `PCI0`，默认命令行是 `X86_BOOT_LINUX_CMDLINE`，`--bootargs` 仍整行替换。
  - `x86_io_fwd_test` 的 `test_rt`：RT 的 post-launched VM，CF8 的端口访问和 MMIO 都不转发，槽位空闲，vCPU 仍是 RUNNING，没有 upcall。
  - 三个用例都在旧源文件上跑过，都失败（`x86_io_fwd`、`dm_x86_load`、`guest_fdt` 各报 FAIL），换回新源文件后通过。
- arm64 Linux gate：
  - 带全部设备的 VM2 改为非实时（`--cpu_affinity 3,2`，没有 `--rtvm`）。HSM-011 窗口里 pCPU2/3 仍只进入 VM2 自己的 vCPU，
    但允许被量子抢占；DM 日志里那一行变成 `dm: vm2 affinity 3,2`。
  - 新增实时 VM2 一段（在 DM-004 拉起测试之前）：
    1. `--rtvm --vblk` 被拒绝，输出逐字比对，`rc=1`。
    2. 先把 pCPU2/3 trace 缓冲里前一个 VM2 的记录读空，再从 create 之前开始收集，用 `--cpu_affinity 3,2 --rtvm` 启动没有设备的 VM2。
       设备树逐项比对，只有 8 个节点。H-118 的检查搬到这里：pCPU3 只有 (vm2, vCPU0)，pCPU2 只有 (vm2, vCPU1)，都没有 PREEMPTED；
       运行后再设亲和返回 -22。
    3. SIGSTOP DM，确认进程状态是 `T`。2 s 的 trace 窗口里，pCPU2/3 各至少 64 条记录；有挑选的话也只是自己的 vCPU，没有 PREEMPTED。
       VM2 的 shell 照常应答，两个 vCPU 的 `arch_timer` 计数在 2 s 内都增长。窗口结束时 DM 仍是 `T`。
    4. SIGCONT + SIGTERM：DM 退出码 0，日志正好 4 行（created、affinity 3,2 real-time、started、`real-time, left running`）。
       VM2 的定时器计数继续增长。
    5. VM2 `poweroff -f`，Service VM `vmop pause 2`、`vmop destroy 2` 都返回 0，后面的拉起测试照常用这个槽位。
- AMD Linux gate：同样的结构。带设备的 VM2 改为非实时；实时段用 `--rtvm --vcon` 测拒绝；VM2 的命令行有 `pci=off`，
  `/sys/bus/pci/devices` 为空；停住窗口看 pCPU4/5 的 trace 和 VM2 的 `LOC` 计数；退出后由 Service VM 暂停并销毁。
  停住窗口之前先把 pCPU4/5 的环读空 1 s：collector 停下到窗口开始之间，VM2 的 spin 会把 pCPU5 的环写满（第一次运行就是
  `found full 1 times` 失败），窗口必须从空环开始，才能保留 `found full 0` 的严格断言。

## 结果

| 检查 | 结果 | 关键证据 |
|---|---|---|
| `make host-test` | 0 | `guest_fdt` PASS 58、`dm_x86_load` PASS 42、`x86_io_fwd` PASS 30 |
| `make`、`make dm`、`make -s dm-x86` | 0 / 0 / 0 | 没有警告 |
| `make test` | 0 | ALL PASS；`service reported quiescence FAIL` 是故意的反向 oracle |
| `make test-linux` | 0 | `DM-013/ARM: --rtvm with --vblk refused; real-time VM2's tree apb-clk chosen cpus interrupt-controller@8000000 memory@40000000 pl011@9000000 psci timer; its DM stopped: pCPU2 1183, pCPU3 1183 trace entries in 2 s, picks 0/0 its own, none preempted, arch_timer (1562, 1511) -> (2091, 2041); SIGTERM: vm2 real-time, left running, arch_timer -> (2444, 2395); powered off, paused and destroyed by the Service VM` |
| `make test-x86` | 0 | 9 PASS |
| `make test-x86-linux` | 0（第二次） | `DM-013/AMD: --rtvm with --vcon refused; real-time VM2 with pci=off and no PCI0; its DM stopped: pCPU4 8000, pCPU5 7986 trace entries in 2 s, picks 0/0 its own, none preempted, LOC (25708, 25345) -> (27849, 27486); SIGTERM: vm2 real-time, left running, LOC -> (31236, 30874); powered off, paused and destroyed by the Service VM` |
| `make test-x86-dm` | 0 | `x86 DM PASS` |

停住窗口里没有挑选（`picks 0/0`）是预期的：实时 vCPU 独占 pCPU、没有量子，定时器退出原地返回 guest，不经过 `sched_loop`。
进展的证据是 trace 条目数（每个 pCPU 都远超 64）和 guest 自己的定时器计数。

**镜像**（合入时由架构师换到钉住的位置）：

| 文件 | sha256 | 变化 |
|---|---|---|
| ARM `../hv-artifacts/h156/arm/initramfs.cpio.gz`（换到 `/tmp/initramfs.cpio.gz`） | `4080687abc594ef68db0e6dca3f70baa9886249d751fc2958d3238f823647519` | 只换 `/hsm_test`、`/hyper-dm` |
| x86 `../hv-artifacts/h156/x86-linux-gate/bzImage` | `a845bd6de06bf6f32cda445f4566f5df03662b4c9b934c3a75e1d2e14a8d772d` | 不变（钉住的那份） |
| x86 `../hv-artifacts/h156/x86-linux-gate/initramfs.cpio.gz` | `faef317429c887f97fb44c381bd7c91bb34a914c501e6f53e926006f5270784f` | 只换 `/hsm_test`、`/bin/hyper-dm`（`/guest/` 里 VM2 的 initramfs 同样两处） |

x86 按 `tests/x86/linux/build.sh` 重建，但 bzImage 因构建时间必然变化，所以照 DM-006/AMD 的做法保留钉住的 bzImage，用 `build.sh` 的 `pack` 重新打包。
解开比对：只有上表的文件不同。

**变异**（各跑一次，直接在锁下运行 gate 脚本、只换镜像里的 DM；源文件随即恢复，恢复后编出的 DM 与镜像里的逐字节相同）：

| 变异 | gate | 结果 |
|---|---|---|
| `fdt.c`：`if (!dt->rtvm)` 改成 `if (1)`，实时 VM2 的树又有 `rtc` 与 `pcie` | `test-linux` | 退出码 1：VM2 到不了 shell（`timeout: 'vm2 interactive shell'`，尾部是 VM2 vCPU1 的 RCU stall）。正是本票要消除的情况：没有 io_req client，探测 DM 设备的 vCPU 永远等下去 |
| `core/launch.c`：`left = rc == 0 && ctx->rtvm` 改成 `left = 0`，DM 收到 SIGTERM 就销毁实时 VM | `test-x86-linux` | 退出码 1：DM 日志第 5 行是 `dm: vm2 destroyed`，不是 `dm: vm2 real-time, left running` |

## 没做的

- hypervisor 侧的 PCI 配置空间模拟（HV-037），以及 `--kernel` 启动的 VM 接直通设备（因此 D1 的白名单是空的）。
- 实时 VM 的墙上时间：没有 RTC，也没有 hypervisor 侧的 vRTC（D2）。
- 新的 DM 接管一个留下的实时 VM；hypervisor 拒绝暂停运行中的 RTVM（ACRN 的做法）。
- arm64 上实时 guest 的野访问仍会卡在没人收的 io_req 上（D3），没有加 hypervisor 的判断。
- 延迟保证（中断直通、关 tick）仍不在本票。

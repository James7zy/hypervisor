# HV-056：AMD-DM 出口门禁（make test-x86-dm）

**状态**：独立评审完成，修改已并入；`make test-x86-dm` 连续 3 次通过。
**Linear**：H-269（AMD-DM 的出口票；同时关闭 DM-011 的 AMD 列：DM VM 的 16550 控制台与焦点切换）。**时间盒**：一天。

## 目标

QEMU TCG 上，x86 Service VM（VM0）的用户态 DM 经 HSM 在运行期创建 VM2，装载 bzImage，经 virtio-pci 提供 console 和 blk，VM2 进入 shell；guest 的重启和关机都由 DM 处理。这一轮只加门禁，不改产品代码：被检查的通路已由 DM-002/004/005/012/014/006 的 AMD 切片落地。

## 改动

| 位置 | 内容 |
|---|---|
| `tests/run_x86_dm_test.py`（新） | 出口场景。QEMU 参数、`cmd`、`prompt`、`FORBIDDEN` 沿用 `run_x86_linux_test.py`，`Qemu` 沿用 `run_linux_xvm_test.py`。`--self-test` 检查 `/proc/interrupts` 与 `/proc/iomem` 两个解析函数 |
| `Makefile` | `test-x86-dm`：先按 `tests/x86-linux-gate.sha256` 校验镜像，再构建 stub、`objcopy`、自检，最后跑场景。不并入 `make test` |

镜像与 `make test-x86-linux` 共用，不需要重新构建：
- ext2 由内核的 ext4 驱动挂载（`CONFIG_EXT4_USE_FOR_EXT2`）；
- 磁盘映像在 VM0 里用 busybox `mke2fs -F` 现做，4 MB；
- `lspci` 用 busybox 自带的 applet。

## 场景

```mermaid
sequenceDiagram
    participant G as gate（Python）
    participant V0 as VM0 shell
    participant D as hyper-dm
    participant H as hypervisor
    participant V2 as VM2
    G->>V0: insmod hsm.ko；mke2fs -F /tmp/vda.img
    G->>V0: hyper-dm --vmid 2 --kernel … --vcon --vblk /tmp/vda.img &
    D->>H: 创建 VM2、装载、启动
    V2-->>G: x86 guest up: 2 cpu（计时：开机耗时）
    G->>V2: 焦点切到 VM2；dmesg -n 1
    G->>V2: CPU 在线、/proc/iomem、lspci -k、FORBIDDEN
    G->>V2: hvc0 回显；ext2 写入、重挂载、md5 比对；中断计数增长
    G->>V0: 焦点切回 VM0（hv.vm=0），再切到 VM2
    G->>V2: reboot -f
    H->>D: CF9 → GUEST_RESET 生命线事件
    D->>H: vm_reset、重新装载、启动
    V2-->>G: x86 guest up（计时：重启耗时）
    G->>V2: ext2 上的文件 md5 不变；hvc0 回显；中断
    G->>V2: poweroff -f
    H->>D: S5 → GUEST_OFF
    D->>H: 销毁 VM2，DM 退出 0
    G->>V0: DM 日志：两次 started 相同、reset → powered off → destroyed 的顺序、hvc0 / vda 计数、unhandled 0
```

## 检查项对照（H-269）

| 检查项 | 断言 |
|---|---|
| 两个 CPU | 出现 `x86 guest up: 2 cpu`，并且 `/sys/devices/system/cpu/online` 为 `0-1` |
| `/proc/iomem` 与 DM-004/AMD 一致 | 有以下各段：<br>- `00001000-0009fbff` 与 `00100000-07ffffff` 两段 System RAM，且 128 MB 以上没有 RAM；<br>- BIOS 洞 `0009fc00-000fffff : Reserved`；<br>- `c0000000-febfffff : PCI Bus 0000:00`；<br>- 01.0、02.0 的 BAR 依次是 `c0000000-c0003fff`、`c0004000-c0007fff`；<br>- `fec00000-fec003ff : IOAPIC 0` |
| `lspci` | 排序后正好三行：主桥 `1275:1275`、console `1af4:1043 virtio-pci`、disk `1af4:1042 virtio-pci` |
| IO-APIC 16–19 上的中断增长 | virtio 行恰为 `17-fasteoi virtio0` 和 `18-fasteoi virtio1`，两者在 hvc0 回显和磁盘读写之后都比之前大。设备没有 MSI-X，INTx 就是唯一的中断路径，所以不需要另跑 `pci=nomsi`。这也补上了 DM-005/AMD 推迟的运行时验收：`_PRT`，以及电平线在 EOI 时的再采样 |
| ext2 读写，重启后仍在 | 把 busybox 复制进 ext2，`fsync`、卸载、重挂载后 md5 与原文件相同；重启后再次挂载，md5 不变；DM 的 vda 计数里写和 flush 都大于 0 |
| `reboot` | 出现 hypervisor 的 `VM2 reset (port 0xcf9)` 行；DM 日志按顺序有 `reset by the guest`，两条 `started` 行完全相同（同一镜像重新装载）；VM2 重新进入 shell，hvc0 仍能回显 |
| `poweroff` | 出现 `VM2 power-off (S5)` 行；DM 日志有 `powered off`、`destroyed`，进程退出码为 0 |
| 焦点切换 | 焦点在 VM2 时 `/proc/cmdline` 有 `hv.vm=2`、没有 `pci=off`，两次开机都检查；切回 VM0 时有 `hv.vm=0`，并且 VM0 的 shell 能应答 |

## 报告（TCG）

数据来自 QEMU TCG，主机是开发机：
- VM2 冷启动：从 DM 启动到 VM2 的 `/init` 7–8 s；VM2 自己的时钟上 `Run /init` 在 3.6–3.8 s。
- 重启：从 CF9 到重新执行 `/init` 约 7 s。
- 到出现 shell 提示符还要再多不到一秒。

**真机上没有验证的项**：
- SVM / NPT 在真实 AMD CPU 上的行为，包括 NPF 的错误码位、decode assist；
- vIOAPIC 电平线在真实中断压力下的表现；
- TSC 频率校准（当前取自 `tsc_early_khz=`，以及 DM 读到的命令行）；
- 真实 PCI 主机桥与直通（本里程碑不做）；
- 多于两个 vCPU。

是否上真机由用户决定。

## 决定

- **新目标，不并入 `test-x86-linux`。** 出口门禁跑的是完整的 DM 生命周期（重启、关机），比 `test-x86-linux` 多数分钟。H-269 明确写了不并入 `make test`。两个场景共用镜像和辅助函数；`test-x86-linux` 保留 VM0 / VM1 的检查和 DM 的冒烟检查。
- **磁盘在 VM0 里现做。** 镜像本身不变，磁盘也不需要钉住。代价是依赖 busybox 的 `mke2fs`；它对普通文件需要 `-F`。
- **`lspci -k` 排序后比较。** busybox 按 sysfs 的目录顺序输出，而且只有加 `-k` 才打印驱动名。
- **两个 x86 门禁按顺序跑。** `test-x86-dm` 和 `test-x86-linux` 都会重新生成 `build/test-x86` 下的 ELF；并行跑时，一边的 `objcopy` 可能改写另一边正在装载的文件，结果是误报失败。

## 模式对照（GoF）

不涉及：这一轮只有测试脚本和构建目标。脚本复用两个已有 gate 脚本的辅助函数，没有新的抽象。

## 已知缺口

- virtio-net（H-269 的“不做”）。
- 真机（见上）。

## 验证

- `make test-x86-dm` 连续 3 次：结果见“评审”之后的记录。
- 不受影响的门禁：`make test-x86-linux`、`make test`、`make test-linux`、`make host-test`、boundary。

## 评审

独立评审由后台 subagent 完成，风险级别 R1：测试脚本和构建目标。结论是通过，并建议几处小改。

| # | 级别 | 发现 | 处理 |
|---|---|---|---|
| 1 | 小 | e820 的 BIOS 洞没有检查：如果它被写成 RAM，现有检查照样通过 | `IOMEM` 加 `0009fc00-000fffff : Reserved`；自检加反例 |
| 2 | 小 | 焦点检查只看“不是 VM0”，`pci=off` 被去掉这一点也只是间接得到 | 改为要求 `hv.vm=2` 且没有 `pci=off`，两次开机都检查 |
| 3 | 小 | Makefile 目标少了“镜像不存在”的提示，`.PHONY` 重复 | 补上存在性检查，删掉重复的 `.PHONY` |
| 4 | 小 | 两个 x86 门禁共用 `build/test-x86`，并行跑会误报 | 记入“决定”，并在 Makefile 注释里写明；gate 脚本本来就按顺序跑 |
| 5 | 细节 | 可选前缀让第一次开机的等待也能匹配 `[vm1]` | 由调用方传入确切的前缀 |
| 6 | 细节 | VM1 的 printk 没有压低；在被解析的输出里插入 VM1 的整行，只会误报失败 | 不改：这次运行里开机后 VM1 没有输出 |
| 7 | 细节 | 自检反例不全 | 补上：缺 BAR 行、16–19 以外的引脚、三列 CPU 计数 |
| 8 | 细节 | 计时到 `/init`，不是到 shell 提示符 | 报告和输出的措辞已改 |

评审确认没有问题的部分：
- 每个检查项都有真实的断言；
- pin 17 的增长有保证：hvc 申请了中断，回显的数据只能经 virtio0 的中断送到读者；
- `dmesg -n 1` 在每次被解析的命令之前都已生效；
- 重启和关机的 DM 日志顺序；
- `tx 24 rx 24` 是精确检查。

## 门禁记录

- 第一轮（评审前的脚本）：
  - `make test-x86-dm` 连续 3 次 PASS；
  - 随后按顺序跑 `make test-x86-linux`、`make host-test`、boundary、`make test`、`make test-linux`，全部通过。
- 第二轮（评审修改后的最终脚本）：`make test-x86-dm` 连续 3 次 PASS。每次 `io_req` 约 3000 次，`unhandled 0`；pin 18 的中断从 1 增长到 72–80；vda 每次 flush 11 次。

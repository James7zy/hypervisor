# XL-015：长时间并发压力 gate（`make test-soak`）

**状态**：实现完成，gate 全部通过，待关卡②（2026-12-03）。
**Linear**：H-215。**架构覆盖**：arm64（QEMU `virt`）。x86 不在本片范围。
**时间盒**：半天（12-03），另加一次 30 分钟的验收运行。到期没做完的部分记成已知缺口。
**报告**：[2026-12-03-xl015-soak.md](../../reports/2026-12-03-xl015-soak.md)。

## 目标

两台以上 VM 带负载、同时有 io_req 往返，连续运行 30 分钟；期间不得出现 panic 或 RCU stall，结果写进报告。
新目标 `make test-soak`，**不进** `make test` 聚合（ADR-0009）。

## 现状

- 并发测试只有 host 单测 `vcpu_state_race_test` 和 QEMU 场景 `test-qemu-pause-smp`，都是秒级；没有任何长时间运行。
- `make test-linux`（`tests/run_linux_xvm_test.py`）已有完整的串口驱动：`Qemu` 类（`send`/`wait`/`command`/`focus`/
  `reach_shell`）、hv shell 的 `vm_console N` 焦点切换、`timer_counts()`；VM0 里 `/hyper-dm` 启动 VM2，
  VM2 的 virtio-blk（`/vm2/disk.img`，ext2）与 virtio-rnd 都由 DM 服务。
- 固定镜像（`tests/linux-gate.sha256`）里的用户态只有 busybox：`taskset`、`nice`、`dd`、`md5sum`、`cmp`、`fsync`、
  `dmesg`、`timeout` 都在；没有 stress-ng。内核没有 `CONFIG_MAGIC_SYSRQ`（`/proc/sysrq-trigger` 不存在）。
- 拓扑：VM0（Service VM）与 VM1 各 2 个 vCPU，共用 pCPU0-1（10 ms 时间片）；VM2 的 2 个 vCPU 在 pCPU2-3。

## 决定

### 不改镜像，负载全部用已有 busybox，经串口下发

固定的 initramfs 是共享的 gate 镜像，另一张票正在替换它，所以本片不加 stress-ng，也不动 sha256。

| VM | 负载 |
|---|---|
| 全部 | 每个 vCPU 一个 `taskset -c N nice -n 19 sh -c 'while :; do :; done'`：vCPU 永不空闲，shell 仍能及时应答 |
| VM0、VM1 | `dd if=/dev/urandom bs=4k count=256 \| md5sum` 循环（系统调用密集）；VM0 同时运行服务 VM2 的 DM |
| VM2 | 磁盘循环：urandom → `/tmp/s` → `cp` 到 ext2 上的 `/mnt/soak` → `fsync` → `drop_caches` → `cmp` 回读；hwrng 循环：每次 `head -c 4096 /dev/hwrng` 必须读满 4096 字节 |

VM2 的每次设备访问都是一次经 DM 的 io_req 往返——这就是票里要求的 io_req 负载。磁盘循环同时是数据完整性检查：
写入、落盘、丢页缓存后读回必须一致。任何一步失败写一行到 VM 内的 `/tmp/soak.err`。
`drop_caches` 先写一次 4，关掉内核每次丢缓存打印的日志行。

### 健康检查：每 60 s 一轮，逐台 VM 往返

`sample()` 对每台 VM：`vm_console N` 切焦点，发一条带令牌的命令（沿用 `Qemu.command` 的 `GATE_n_BEGIN/END:rc` 协议），
30 s 内必须回答；命令内容是 `dmesg -c`、`/proc/interrupts` 的 `arch_timer` 与 `virtio` 行、`/tmp/soak.err` 必须为空；
VM0 另外 `kill -0` DM 的 pid（DM 仍活着）。判定：

1. **应答**：超时、返回码非 0（`soak.err` 非空或 DM 已退出）即失败；hv shell 不响应时 `focus()` 也会超时。
2. **控制台扫描**：`watch()` 在两轮之间持续读串口，按整行扫描全部输出（从 QEMU 启动起），第一条命中即失败并给出该行：
   `Kernel panic`、`Internal error:`、`Oops`、`BUG:`（含 `watchdog: BUG: soft lockup` 与 `[hv] BUG:`）、`rcu: INFO:`、
   `self-detected stall`、`detected stalls on CPUs`、`soft lockup`、`hard LOCKUP`、`!VEC`、`[hv] … panic/SError/vCPU parked`。
3. **进度**：每台 VM 的 `arch_timer` 计数（两个 CPU 之和）、VM2 每条 virtio 中断线的计数，每轮都必须严格增加；
   VM2 启动后必须恰好有磁盘和 hwrng 两条 virtio 线。
4. **收尾**：最后一轮之后 VM2 `poweroff -f`，DM 必须销毁它并以 0 退出；DM 的计数行里 `io_req N unhandled 0 hsm N`
   （每个请求都被应答，DM 与 HSM 计数一致）、`vda … errors 0`、`rng … refused 0`，且读、写、字节数都大于 0。

内核消息不上控制台（三台 VM 都 `echo 1 > /proc/sys/kernel/printk`），否则会把命令回复搅乱；KERN_EMERG 级别的 panic、
Oops、soft lockup 仍直接打印，KERN_ERR 级别的 RCU stall 通过每轮的 `dmesg -c` 进入串口、被扫描到。

### 输出

- 一行机器可读结果：`SOAK PASS seconds=… samples=… vm0=… vm1=… vm2=… io=…`（vmN 为整个运行期间该 VM 的
  `arch_timer` 增量，io 为 DM 统计的 io_req 总数）；失败时是 `SOAK FAIL <异常>: <证据>`。同一行写进
  `build/soak/summary.txt`，完整串口日志在 `build/soak/console.log`（不写 `/tmp`）。
- 每轮打印一行 `soak t=…s vm0={…} …` 计数，便于观察。
- 时长参数 `SOAK_SECONDS ?= 1800`；开发时用 `make test-soak SOAK_SECONDS=120` 冒烟。

### 结构

- 新驱动 `tests/run_linux_soak.py` **复用** `run_linux_xvm_test.py` 的 `Qemu` 与 `timer_counts`（import），不复制第二套串口驱动，
  也不改原文件。纯逻辑部分 `scan()`、`counters()`、`stalled()` 有 `--self-test`，接入 `make host-test` 与 `make test-soak` 的开头。
- Makefile：`test-linux` 原先的镜像存在性检查、sha256 校验与构建抽成 `linux-gate-images`，`test-linux` 与 `test-soak` 都依赖它；
  `test-linux` 的行为不变。

### GoF 对照

- 没有引入模式。健康检查是一个函数 + 三个纯函数；复用既有 `Qemu` 类（已经是对串口的 Facade）。
- **Strategy**（每台 VM 一个负载/检查策略对象）：放弃。三台 VM 的差别只是两三条 shell 字符串和一个 `kill -0`，用常量和一个条件表达足够。
- **Observer**（扫描器订阅 `Qemu.read` 的新数据）：放弃。要改 `run_linux_xvm_test.py` 的类；`watch()` 按 transcript 偏移增量扫描，效果相同。

## 不做

- **VM 创建/销毁循环**：动态 VM 落地后在本 gate 里加一个 DM 反复创建、启动、销毁 VM2 的循环；触发条件：动态 VM 的票合入。
- **网络负载**（virtio-net + tap0 ping 洪泛）：需要 tun.ko 与两端配置；io_req 路径已由磁盘与 hwrng 覆盖。需要验证 net 长时间稳定时再加。
- **hypervisor 级故障注入**：hv 的 `BUG`/`SError`/`!VEC` 行只在 `--self-test` 里用样例行验证，运行时无法从 guest 触发。
- **x86（AMD SVM）**：同样的驱动可移植到 `run_x86_dm_test.py` 的 `Qemu` 实例；触发条件：AMD 批次需要长时间稳定性证据时另开票。
- **真机**：只在 QEMU TCG 上跑过；RK3588 可用时重跑。
- **stress-ng 等专用压力工具**：镜像替换完成后，如需要更强负载，另开票把工具加进新镜像。

## 验证

- `make host-test`：含 `run_linux_soak.py --self-test`（干净日志通过；8 种故障行各自被找到且返回第一条；计数解析忽略 dmesg 里的
  `arch_timer:` 文本行；未增加或消失的计数被报告）。
- `make test`：4 项静态检查 + 39 个 QEMU 场景，列表未改。
- `make test-linux`：`run_linux_xvm_test.py` 未改，Makefile 的 `test-linux` 改为依赖 `linux-gate-images`，需要回归一次。
- `make test-soak SOAK_SECONDS=120` 冒烟，再完整跑一次 `make test-soak`（1800 s）。
- 变异（真实故障，第一轮之后注入）：VM1 的 PID 1 shell `exit`（真实内核 panic）、VM1 的 shell 被前台 `sleep` 占住（不应答）、
  VM0 里 `kill -STOP` DM（io_req 不再被应答）、`kill -9` DM（DM 死亡）。每个都必须让 soak 失败。

## 结果

30 分钟验收运行与变异的细节见[报告](../../reports/2026-12-03-xl015-soak.md)。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`soak self-test PASS` |
| `make test`（4 项静态检查 + 39 个 QEMU 场景，列表未改） | 退出码 0；唯一的 FAIL 行是 pause-fault 有意的反向判定 |
| `make test-linux`（`LINUX_INITRD=/tmp/initramfs-pre-hsm011.cpio.gz`，哈希 `285aa53c…` 与固定值一致） | 退出码 0；`Linux XVM PASS` |
| `make test-soak SOAK_SECONDS=120` × 2 | 退出码 0 |
| `make test-soak`（1800 s） | 退出码 0；`SOAK PASS seconds=1801 samples=30 vm0=617942 vm1=616255 vm2=677797 io=1239755` |
| 变异：VM1 内核 panic / VM1 不应答 / DM 冻结 / DM 被杀 | 四个都让 soak 失败，证据分别是 panic 行与健康命令超时 |

**已知缺口**：VM 创建/销毁循环（动态 VM 合入后加）；网络负载；hv 级故障只有样例行自测；x86；真机（见“不做”）。
